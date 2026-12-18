#include "PlayerController.h"
#include "app/SubtitleFetcher.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QCoroTimer>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QFileInfo>
#include <QLocale>
#include <QUuid>
#include <mpv/client.h>

namespace Spool {
namespace {
    // mpv can finish concurrent sub-add commands out of order. Keep the
    // provider positions aligned with the actual external file inventory.
    void orderSidecars(QList<MediaStreamInfo>& streams, const ParsedPlaybackTracks& tracks)
    {
        auto next = streams.begin();
        for (const auto& file : tracks.subtitleFiles) {
            if (file.isEmpty())
                continue;
            next = std::find_if(
                next, streams.end(), [](const auto& item) { return item.isExternal && item.type == "Subtitle"; });
            const auto match = std::find_if(next, streams.end(), [&](const auto& item) {
                return item.isExternal && item.type == "Subtitle" && item.deliveryUrl == file;
            });
            if (match == streams.end())
                continue;
            std::iter_swap(next, match);
            ++next;
        }
    }
}

void PlayerController::setSubtitleSources(SourceHub *hub, ProviderRegistry *registry)
{
    m_subtitleHub = hub;
    m_subtitleRegistry = registry;
    connect(hub, &SourceHub::capabilitySupportChanged, this, &PlayerController::tracksChanged);
}

bool PlayerController::subtitleSearchAvailable() const
{
    return m_sessionActive && m_mediaKind == "video" && !m_localPlaylist && !m_session.live && m_subtitleHub
        && m_subtitleHub->subtitleSearchAvailable(m_session.itemId);
}

void PlayerController::cancelSubtitleSearch()
{
    if (!m_subtitleScope.isEmpty()) {
        const auto scope = std::exchange(m_subtitleScope, {});
        m_subtitleRegistry->cancelSourceScope(m_subtitleHub->accountOf(m_session.itemId), scope);
    }
}

QStringList PlayerController::preferredSubtitleLanguages() const
{
    QStringList result;
    for (const auto& value :
        { m_subtitlePreferences.language, m_subtitlePreferences.audioLanguage, QLocale().name() }) {
        const auto code = subtitleLanguage(value);
        if (!code.isEmpty() && QLocale::codeToLanguage(code) != QLocale::AnyLanguage && !result.contains(code))
            result.append(code);
    }
    if (result.isEmpty())
        result.append("eng");
    return result;
}

void PlayerController::searchSubtitles(QStringList languages)
{
    if (!subtitleSearchAvailable())
        return;
    cancelSubtitleSearch();
    m_subtitleScope = QUuid::createUuid().toString();
    querySubtitles(languages, m_subtitleScope);
}

QCoro::Task<void> PlayerController::querySubtitles(QStringList languages, QString scope)
{
    QPointer<PlayerController> guard(this);
    SubtitleQuery query { m_session.itemId, m_session.mediaSourceId, languages, {} };
    if (m_subtitlePreferences.mode == "OnlyForced")
        query.prefer.insert("forced", true);
    try {
        auto results = co_await m_subtitleHub->searchSubtitles(query, scope);
        if (!guard || scope != m_subtitleScope)
            co_return;
        auto rank = [&](const QVariant& candidate) {
            const auto row = candidate.toMap();
            auto position = languages.indexOf(row.value("language").toString());
            return std::tuple { position < 0 ? languages.size() : position, !row.value("exactMatch").toBool(),
                query.prefer.contains("forced") && !row.value("forced").toBool() };
        };
        std::stable_sort(results.candidates.begin(), results.candidates.end(),
            [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
        emit subtitleResults(results.candidates, results.incomplete);
    } catch (const std::exception& e) {
        if (guard && scope == m_subtitleScope)
            emit subtitleFailed(QString::fromUtf8(e.what()));
    }
}

void PlayerController::downloadSubtitle(QString candidateId, QString language)
{
    if (!subtitleSearchAvailable())
        return;
    cancelSubtitleSearch();
    m_subtitleScope = QUuid::createUuid().toString();
    requestSubtitle(candidateId, language, m_subtitleScope);
}

QCoro::Task<void> PlayerController::requestSubtitle(QString candidateId, QString language, QString scope)
{
    QPointer<PlayerController> guard(this);
    SubtitleChoice choice { m_session.itemId, m_session.mediaSourceId, candidateId, {} };
    QDeadlineTimer deadline(60000);
    try {
        for (int i = 0; i < 12; ++i) {
            auto result = co_await m_subtitleHub->downloadSubtitle(choice, scope);
            if (!guard || scope != m_subtitleScope)
                co_return;
            if (deadline.hasExpired())
                break;
            if (result.pending.isEmpty()) {
                if (result.track.language.isEmpty())
                    result.track.language = language;
                AddedSubtitle added { {}, result.track, result.saved, true, candidateId, -1, true };
                co_await fetchSubtitle(added, scope);
                co_return;
            }
            if (i == 11 || deadline.remainingTime() <= result.retryAfterMs)
                break;
            choice.pending = result.pending;
            co_await QCoro::sleepFor(std::chrono::milliseconds(result.retryAfterMs));
            if (!guard || scope != m_subtitleScope)
                co_return;
            if (deadline.hasExpired())
                break;
        }
        emit subtitleFailed("subtitle_not_added");
    } catch (const std::exception& e) {
        if (guard && scope == m_subtitleScope)
            emit subtitleFailed(QString::fromUtf8(e.what()));
    }
}

QCoro::Task<void> PlayerController::fetchSubtitle(AddedSubtitle added, QString scope)
{
    QPointer<PlayerController> guard(this);
    const auto generation = m_playGeneration;
    SubtitleFetch request { m_subtitleHub->accountOf(m_session.itemId), m_session.itemId, m_session.mediaSourceId,
        added.candidateId, added.info };
    try {
        added.path = co_await SubtitleFetcher::fetch(m_subtitleRegistry, m_tlsTrust, request, scope);
        if (guard && generation == m_playGeneration && m_sessionActive && (!added.notify || scope == m_subtitleScope))
            addSubtitleFile(std::move(added));
    } catch (const std::exception& e) {
        if (guard && generation == m_playGeneration && m_sessionActive && (!added.notify || scope == m_subtitleScope))
            emit subtitleFailed(QString::fromUtf8(e.what()));
    }
}

void PlayerController::prepareSubtitles(bool sameItem)
{
    m_restoreSidecar.clear();
    m_restoreSubtitles.clear();
    m_readySubtitles.clear();
    m_loadingSubtitles.clear();
    m_failedSidecars.clear();
    if (sameItem) {
        for (auto added : std::as_const(m_addedSubtitles)) {
            added.notify = false;
            added.select = m_tracks.selectedSubtitleIndex() == m_tracks.subtitleIndex(added.mpvId);
            const MediaStreamInfo *match = nullptr;
            if (added.saved) {
                for (const auto& stream : std::as_const(m_session.mediaStreams)) {
                    if (!stream.isExternal || stream.type != "Subtitle")
                        continue;
                    if (stream.deliveryUrl == added.info.deliveryUrl) {
                        match = &stream;
                        break;
                    }
                    if (!match && stream.language == added.info.language && stream.isForced == added.info.isForced
                        && stream.hearingImpaired == added.info.hearingImpaired && stream.title == added.info.title)
                        match = &stream;
                }
            }
            if (match) {
                if (added.select)
                    m_restoreSidecar = match->deliveryUrl;
            } else
                m_restoreSubtitles.append(added);
        }
    }
    m_addedSubtitles.clear();
}

void PlayerController::restoreSubtitles(const ParsedPlaybackTracks& tracks)
{
    orderSidecars(m_session.mediaStreams, tracks);
    restoreInitialTrackSelection();
    if (m_restoreSidecar.isEmpty() && !m_tracks.explicitlySelected(TrackKind::Subtitle)
        && !std::any_of(
            m_restoreSubtitles.cbegin(), m_restoreSubtitles.cend(), [](const auto& item) { return item.select; })) {
        const auto preferred = subtitleLanguage(m_subtitlePreferences.language);
        const auto mode = m_subtitlePreferences.mode;
        for (const auto& stream : m_tracks.deferredSubtitles()) {
            const bool restore = m_session.restoreStreamSelection && stream.index >= 0
                && stream.index == m_session.subtitleStreamIndex;
            const bool language = preferred.isEmpty() || preferred == stream.language;
            const bool automatic = !m_session.restoreStreamSelection && !m_tracks.selectedSubtitleIndex()
                && mode != "None" && (mode != "OnlyForced" || stream.isForced) && language
                && (stream.isDefault || stream.isForced || mode == "Always"
                    || (mode == "Smart" && !preferred.isEmpty()
                        && preferred != subtitleLanguage(m_subtitlePreferences.audioLanguage)));
            if (restore || automatic) {
                m_restoreSidecar = stream.deliveryUrl;
                break;
            }
        }
    }
    if (!m_restoreSidecar.isEmpty()) {
        int index = tracks.subtitleFiles.indexOf(m_restoreSidecar);
        if (index < 0)
            index = m_tracks.deferredIndex(m_restoreSidecar);
        if (index > 0)
            selectSubtitle(index);
        m_restoreSidecar.clear();
    }
    const auto restore = std::exchange(m_restoreSubtitles, {});
    for (const auto& added : restore) {
        QFile file(added.path);
        if (!QFileInfo(file).isSymLink() && file.open(QIODevice::ReadOnly)) {
            file.setFileTime(QDateTime::currentDateTimeUtc(), QFileDevice::FileModificationTime);
            addSubtitleFile(added);
        } else if (m_subtitleHub)
            fetchSubtitle(added, "subtitle-restore");
    }
}

void PlayerController::beginSidecars()
{
    for (int i = 0; i < m_session.mediaStreams.size(); ++i) {
        const auto& stream = m_session.mediaStreams.at(i);
        if (!stream.isExternal || stream.deliveryUrl.isEmpty())
            continue;
        m_initialTrackSelectionPending = true;
        const auto reply = subtitleReplyKind | ++m_subtitleSerial;
        const QByteArray flags = stream.isForced ? "auto+forced" : "auto";
        if (mpvCommand(
                { "sub-add", stream.deliveryUrl.toUtf8(), flags, stream.title.toUtf8(), stream.language.toUtf8() },
                reply))
            m_initialSidecars.insert(reply, i);
        else
            m_failedSidecars.append(i);
    }
    if (m_initialSidecars.isEmpty() && m_initialTrackSelectionPending)
        subtitleReply(0, true);
}

void PlayerController::addSubtitleFile(AddedSubtitle added)
{
    for (const auto& loaded : std::as_const(m_addedSubtitles)) {
        if (loaded.path != added.path)
            continue;
        if (added.select)
            selectSubtitle(m_tracks.subtitleIndex(loaded.mpvId));
        if (added.notify)
            emit subtitleLoaded(loaded.saved);
        return;
    }
    for (auto& loading : m_loadingSubtitles) {
        if (loading.path == added.path) {
            loading.select |= added.select;
            loading.notify |= added.notify;
            return;
        }
    }
    for (auto& ready : m_readySubtitles) {
        if (ready.path == added.path) {
            ready.select |= added.select;
            ready.notify |= added.notify;
            return;
        }
    }
    const auto id = subtitleReplyKind | ++m_subtitleSerial;
    if (!mpvCommand(
            { "sub-add", added.path.toUtf8(), "auto", added.info.title.toUtf8(), added.info.language.toUtf8() }, id)) {
        emit subtitleFailed("subtitle_load_failed");
        return;
    }
    m_loadingSubtitles.insert(id, added);
}

void PlayerController::subtitleReply(quint64 id, bool success)
{
    if (!id || m_initialSidecars.contains(id)) {
        const auto position = m_initialSidecars.take(id);
        if (!success)
            m_failedSidecars.append(position);
        if (!m_initialSidecars.isEmpty())
            return;
        std::sort(m_failedSidecars.rbegin(), m_failedSidecars.rend());
        for (int index : std::as_const(m_failedSidecars))
            m_session.mediaStreams.removeAt(index);
        m_failedSidecars.clear();
        requestInitialTrackList();
        return;
    }
    if (!m_loadingSubtitles.contains(id))
        return;
    auto added = m_loadingSubtitles.take(id);
    if (success)
        m_readySubtitles.append(added);
    else
        emit subtitleFailed("subtitle_load_failed");
    if (!m_loadingSubtitles.isEmpty() || m_readySubtitles.isEmpty())
        return;
    auto *handle = m_mpvLifecycle.handle();
    if (!handle || mpv_get_property_async(handle, subtitleInventory, "track-list", MPV_FORMAT_NODE) < 0)
        finishSubtitleAdds(nullptr);
}

void PlayerController::finishSubtitleAdds(const ParsedPlaybackTracks *tracks)
{
    if (m_readySubtitles.isEmpty())
        return;
    auto ready = std::exchange(m_readySubtitles, {});
    int select = -1;
    std::optional<bool> notification;
    if (tracks) {
        m_tracks.applyParsedTracks(*tracks);
        for (int i = 1; i < tracks->subtitleFiles.size(); ++i) {
            auto it = std::find_if(
                ready.begin(), ready.end(), [&](const auto& item) { return item.path == tracks->subtitleFiles.at(i); });
            if (it == ready.end())
                continue;
            it->mpvId = tracks->subtitleIds.at(i);
            m_tracks.subtitleLoaded(it->info.deliveryUrl);
            m_session.mediaStreams.append(it->info);
            m_addedSubtitles.append(*it);
            if (it->select)
                select = i;
            if (it->notify)
                notification = it->saved;
            ready.erase(it);
        }
    }
    if (select > 0)
        selectSubtitle(select);
    updateReportedStreamSelection(true);
    emit tracksChanged();
    if (!ready.isEmpty())
        emit subtitleFailed("subtitle_load_failed");
    if (notification)
        emit subtitleLoaded(*notification);
}
}
