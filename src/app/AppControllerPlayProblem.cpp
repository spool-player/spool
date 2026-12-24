// Why a Play the viewer asked for could not start: a dialog that names the
// source, the reason and the fix, and the same sentence kept for the title's
// page afterwards, instead of a toast that is gone in two seconds.
#include "AppController.h"

#include "../player/PlayerController.h"
#include "../provider/ProviderIssue.h"
#include "../provider/SourceHub.h"
#include "ContentModelController.h"
#include "PlayProblem.h"

#include <algorithm>

namespace Spool {

void AppController::connectPlayProblems()
{
    // A changed note or a restart may be the very fix the problem asked for.
    // Not a note that changes while the dialog is up: nothing can have been
    // fixed behind it, and a provider often reports the cause just as the
    // failed Play returns.
    connect(m_provider, &SourceHub::homeProvidersChanged, this, [this] {
        if (const auto shown = m_playProblems.find(m_playProblemItem); shown != m_playProblems.end())
            shown->accountIssues
                = m_provider->accountHealth(shown->problem.value(QStringLiteral("accountId")).toString())
                      .value(QStringLiteral("issues"))
                      .toList();
        forgetPlayProblems([this](const QString& accountId, const QVariantList& issues) {
            return m_provider->accountHealth(accountId).value(QStringLiteral("issues")).toList() != issues;
        });
        offerOtherSource();
    });
    connect(m_provider, &SourceHub::sourceRanksChanged, this, &AppController::offerOtherSource);
    connect(m_provider, &SourceHub::sourceAvailable, this, [this](const QString& restarted) {
        forgetPlayProblems(
            [&restarted](const QString& accountId, const QVariantList&) { return accountId == restarted; });
        offerOtherSource();
    });
    connect(m_player, &PlayerController::playbackStateChanged, this, [this] {
        if (!m_openingItemId.isEmpty() && m_player->fileLoaded() && m_player->playbackItemId() == m_openingItemId)
            playStarted(std::exchange(m_openingItemId, {}));
    });
    // Leaving the player before the file opens calls the Play off.
    connect(m_player, &PlayerController::stopRequested, this, [this] {
        if (!m_openingItemId.isEmpty())
            endViewerPlay();
    });
    connect(m_player, &PlayerController::tracksChanged, this, [this] {
        if (m_player->sessionActive() && m_player->fileLoaded() && !m_player->playbackItemId().isEmpty())
            m_playedTracks.insert(m_player->playbackItemId(), m_player->selectedTrackPreferences());
    });
}

QVariantMap AppController::playProblem() const
{
    const RememberedProblem shown = m_playProblems.value(m_playProblemItem);
    const std::vector<Refusal>& refusals = shown.play.refusals;
    if (refusals.size() < 2 || !shown.problem.value(QStringLiteral("otherSource")).toMap().isEmpty())
        return shown.problem;
    // Every copy has been asked: one answer for all of them, and no way back
    // to a copy that has already refused.
    QStringList names;
    QStringList reasons;
    for (const Refusal& refusal : refusals) {
        if (!names.contains(refusal.sourceName))
            names.append(refusal.sourceName);
        reasons.append(refusal.summary.contains(refusal.sourceName) ? refusal.summary
                                                                    : refusal.sourceName + u": " + refusal.summary);
    }
    const QString last = names.takeLast();
    const QString everyone = names.isEmpty() ? last : tr("%1 and %2").arg(names.join(QStringLiteral(", ")), last);
    QVariantMap problem = shown.problem;
    problem.insert(QStringLiteral("sourceName"), QString());
    problem.insert(QStringLiteral("retry"), true);
    problem.insert(QStringLiteral("issue"),
        ProviderIssue::make(QStringLiteral("no_copy_plays"), QStringLiteral("error"),
            tr("%1 couldn't play this title.").arg(everyone), reasons));
    return problem;
}

// Which copy the open dialog offers. It stays the one the button names while
// that copy can still play; a copy that refused in this attempt never returns.
void AppController::offerOtherSource()
{
    const auto shown = m_playProblems.find(m_playProblemItem);
    if (m_playProblemItem.isEmpty() || shown == m_playProblems.end())
        return;
    QStringList refused;
    for (const Refusal& refusal : shown->play.refusals)
        refused.append(refusal.itemId);
    const QString copy = shown->play.container ? shown->play.playedId : shown->play.itemId;
    const QString key = QStringLiteral("otherSource");
    const QVariantMap before = shown->problem.value(key).toMap();
    const QVariantMap other
        = m_provider->otherPlayableSource(copy, refused, before.value(QStringLiteral("itemId")).toString());
    if (shown->problem.contains(key) && other == before)
        return;
    shown->problem.insert(key, other);
    emit playProblemChanged();
}

QVariantMap AppController::playProblems() const
{
    QVariantMap problems;
    for (auto it = m_playProblems.cbegin(); it != m_playProblems.cend(); ++it)
        problems.insert(it.key(), it->problem);
    return problems;
}

void AppController::beginViewerPlay(ViewerPlay play)
{
    dismissPlayProblem();
    forgetPlayForSignIn();
    const bool changed = m_viewerPlay.itemId != play.itemId || !m_openingItemId.isEmpty();
    m_openingItemId.clear();
    m_viewerPlay = std::move(play);
    m_viewerPlay.playedId = m_viewerPlay.itemId;
    m_viewerPlay.refusals = std::exchange(m_carriedRefusals, {});
    if (changed)
        emit startingPlayItemIdChanged();
}

bool AppController::viewerPlayPending(const QString& itemId, bool fromStart) const
{
    return m_busy && !itemId.isEmpty() && m_viewerPlay.itemId == itemId && m_viewerPlay.fromStart == fromStart;
}

std::optional<AppController::CarriedPosition> AppController::knownPosition(MovieItem item) const
{
    m_catalog->applyLocalPlaybackState(item);
    return isMeaningfulResumePosition(item.resumeTicks, item.runtimeTicks)
        ? std::optional(CarriedPosition { item.resumeTicks, item.runtimeTicks })
        : std::nullopt;
}

void AppController::noteViewerPlayItem(const MovieItem& item)
{
    if (item.id.isEmpty() || m_viewerPlay.playedId != item.id)
        return;
    // Without progress of its own a title resumes nowhere, and another copy
    // may still know where the viewer was.
    m_viewerPlay.position = !m_viewerPlay.fromStart && item.resumeTicks > 0
        ? std::optional(CarriedPosition { item.resumeTicks, item.runtimeTicks })
        : std::nullopt;
    if (!m_viewerPlay.series.isValid() && item.itemType == QStringLiteral("Episode"))
        m_viewerPlay.series = { m_provider->accountOf(item.id), item.seriesId };
}

void AppController::viewerPlayRuns(const QString& itemId, const QString& playedId)
{
    if (!itemId.isEmpty() && m_viewerPlay.itemId == itemId)
        m_viewerPlay.playedId = playedId;
}

void AppController::endViewerPlay()
{
    if (m_viewerPlay.itemId.isEmpty())
        return;
    m_viewerPlay = {};
    m_openingItemId.clear();
    emit startingPlayItemIdChanged();
}

bool AppController::viewerPlayFailed(const QString& playedId, const std::exception_ptr& error)
{
    if (playedId.isEmpty() || m_viewerPlay.playedId != playedId)
        return false;
    const QString code = exceptionMessage(error);
    ViewerPlay play = m_viewerPlay;
    const QString itemId = play.itemId;
    endViewerPlay();
    // A Play the viewer called off, such as by closing the source's own picker,
    // needs no words. One whose account changed under it still toasts.
    if (PlayProblem::cancelled(code))
        return code != QLatin1String("source_changed");
    std::optional<QVariantMap> answer;
    try {
        std::rethrow_exception(error);
    } catch (const ProviderIssue::PlaybackUnavailable& unavailable) {
        answer = unavailable.issue();
    } catch (...) {
    }
    const QString accountId = m_provider->accountOf(itemId);
    const QVariantMap health = m_provider->accountHealth(accountId);
    PlayProblem::Account account { m_provider->sourceNameOf(itemId), health.value(QStringLiteral("issues")).toList(),
        health.value(QStringLiteral("hasSettings")).toBool() };
    const PlayProblem::Reason reason = PlayProblem::reasonFor(code, answer, account);
    // What the page knows the copy by: the list that was pressed, or the title.
    const QString copy = play.container ? playedId : itemId;
    const Refusal refusal { copy, account.sourceName, reason.issue.value(QStringLiteral("summary")).toString(),
        reason.retry || reason.issue.value(QStringLiteral("action")).toString() == QLatin1String("retry") };
    const auto earlier = std::find_if(play.refusals.begin(), play.refusals.end(),
        [&copy](const Refusal& candidate) { return candidate.itemId == copy; });
    if (earlier == play.refusals.end())
        play.refusals.push_back(refusal);
    else
        *earlier = refusal;
    if (!play.tracks) {
        if (const auto tracks = m_playedTracks.constFind(playedId); tracks != m_playedTracks.cend())
            play.tracks = *tracks;
    }
    const QVariantMap problem { { QStringLiteral("itemId"), itemId }, { QStringLiteral("accountId"), accountId },
        { QStringLiteral("sourceName"), account.sourceName }, { QStringLiteral("issue"), reason.issue },
        { QStringLiteral("retry"), reason.retry } };
    m_playProblems.insert(itemId, { problem, account.issues, play });
    m_playProblemItem = itemId;
    offerOtherSource();
    return true;
}

void AppController::showAccountProblem(const QString& message, bool background, const QString& accountId)
{
    // The Play that is starting, or the stream that is reconnecting, gives its
    // own answer about this account.
    const QString asked = !m_viewerPlay.itemId.isEmpty() ? m_viewerPlay.itemId
        : m_playbackRetrying                             ? m_activePlaybackItem.id
                                                         : QString();
    if (background && !accountId.isEmpty() && !asked.isEmpty() && m_provider->accountOf(asked) == accountId)
        return;
    showProblem(message, background);
}

void AppController::playStarted(const QString& playedId)
{
    QString itemId = playedId;
    if (m_viewerPlay.playedId == playedId) {
        itemId = m_viewerPlay.itemId;
        endViewerPlay();
    }
    if (!m_playProblems.remove(itemId))
        return;
    if (m_playProblemItem == itemId)
        m_playProblemItem.clear();
    emit playProblemChanged();
}

void AppController::forgetPlayProblems(
    const std::function<bool(const QString& accountId, const QVariantList& issues)>& stale)
{
    bool changed = false;
    for (auto it = m_playProblems.begin(); it != m_playProblems.end();) {
        const bool gone = stale(it->problem.value(QStringLiteral("accountId")).toString(), it->accountIssues);
        // Never from under a finger on OK: an open dialog closes first.
        if (gone && m_playProblemItem != it.key()) {
            it = m_playProblems.erase(it);
            changed = true;
        } else {
            it->outdated |= gone;
            ++it;
        }
    }
    if (changed)
        emit playProblemChanged();
}

void AppController::dismissPlayProblem()
{
    if (m_playProblemItem.isEmpty())
        return;
    const auto shown = m_playProblems.constFind(std::exchange(m_playProblemItem, {}));
    if (shown != m_playProblems.cend() && shown->outdated)
        m_playProblems.erase(shown);
    emit playProblemChanged();
}

void AppController::retryPlay(const QString& requested)
{
    QString itemId = requested.isEmpty() ? m_playProblemItem : requested;
    if (itemId.isEmpty())
        return;
    // From the dialog it is still the same attempt; from the page a new one.
    std::vector<Refusal> refusals;
    ViewerPlay play = m_playProblems.value(itemId).play;
    if (requested.isEmpty()) {
        refusals = play.refusals;
        // With every copy asked, the one that may answer differently now.
        if (refusals.size() > 1 && playProblem().value(QStringLiteral("otherSource")).toMap().isEmpty()) {
            const auto again = std::find_if(
                refusals.crbegin(), refusals.crend(), [](const Refusal& refusal) { return refusal.retry; });
            if (again != refusals.crend() && again->itemId != itemId) {
                itemId = again->itemId;
                play.replay = m_playProblems.value(itemId).play.replay;
            }
        }
    }
    dismissPlayProblem();
    m_carriedRefusals = std::move(refusals);
    if (play.replay)
        play.replay();
    else
        playCopy(itemId, play);
    m_carriedRefusals.clear();
}

void AppController::playOtherSource()
{
    const RememberedProblem shown = m_playProblems.value(m_playProblemItem);
    // The copy the button names, whatever ranking says by now.
    const QString other
        = shown.problem.value(QStringLiteral("otherSource")).toMap().value(QStringLiteral("itemId")).toString();
    if (other.isEmpty())
        return;
    dismissPlayProblem();
    m_carriedRefusals = shown.play.refusals;
    playCopy(other, shown.play);
    m_carriedRefusals.clear();
}

void AppController::playCopy(const QString& itemId, const ViewerPlay& asked)
{
    if (viewerPlayPending(itemId, asked.fromStart))
        return;
    ViewerPlay play = asked;
    play.itemId = itemId;
    play.container = false;
    play.replay = {};
    play.replay = [this, itemId, play] { playCopy(itemId, play); };
    beginViewerPlay(play);
    fetchPlayItem(
        itemId, asked.fromStart, asked.local ? PlayDestination() : userPlayDestination(), {}, false, asked.position);
}

void AppController::keepPlayForSignIn()
{
    if (!m_playProblemItem.isEmpty())
        m_playForSignIn = m_playProblems.value(m_playProblemItem).play;
}

void AppController::playAfterSignIn(const QString& accountId)
{
    if (!m_playForSignIn || m_provider->accountOf(m_playForSignIn->itemId) != accountId)
        return;
    const ViewerPlay play = *std::exchange(m_playForSignIn, std::nullopt);
    m_carriedRefusals = play.refusals;
    // This copy has a new answer to give.
    std::erase_if(
        m_carriedRefusals, [&](const Refusal& refusal) { return m_provider->accountOf(refusal.itemId) == accountId; });
    if (play.replay)
        play.replay();
    else
        playCopy(play.itemId, play);
    m_carriedRefusals.clear();
}

void AppController::forgetPlayForSignIn()
{
    m_playForSignIn.reset();
}

} // namespace Spool
