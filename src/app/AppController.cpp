#include "AppController.h"
#include <QDeadlineTimer>

#include "ArtworkService.h"
#include "DownloadManager.h"

#include "../common/AsyncTask.h"
#include "../common/LentFile.h"
#include "../common/StorageSpace.h"
#include "../common/TrimHeap.h"
#include "../diagnostics/Diagnostics.h"
#include "../platform/PlatformCapabilities.h"
#include "../platform/PlatformPaths.h"
#include "../player/PlayQueueController.h"
#include "../player/PlaybackFailurePolicy.h"
#include "../player/PlayerController.h"
#include "../provider/Catalog.h"
#include "../provider/GroupPlayback.h"
#include "../provider/ItemStateLedger.h"
#include "../provider/PlaybackSource.h"
#include "../provider/ProviderIssue.h"
#include "../provider/SourceHub.h"
#include "../provider/StreamQualityControl.h"
#include "BrowseSessionController.h"
#include "ContentModelController.h"
#include "GroupPlaybackController.h"
#include "HomeModelController.h"
#include "LibraryPrefetchController.h"
#include "LibraryQuery.h"
#include "PlayOutbox.h"
#include "SearchController.h"
#include "SettingsController.h"
#include "SettingsSchema.h"
#include "SettingsSyncController.h"
#include "UserItemStateController.h"

#include <QCoreApplication>
#include <QCoroSignal>
#include <QCoroTimer>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QGuiApplication>
#include <QPixmapCache>
#include <QPointer>
#include <QRandomGenerator>
#include <QSet>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>
#include <QVariantMap>
#include <QWindow>

#include <algorithm>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Spool {

namespace {

    constexpr int kLibraryPageSize = 100;
    constexpr int kQueueRows = 5000;
    // Bound requests even when a server claims a very large list.
    constexpr int kSongSearchPages = 200;
    // A group's echoed queue must fit the bridge's 5000 nodes and 256 KiB,
    // with an item ID and queue entry ID per row plus the event envelope.
    constexpr int kGroupRows = 1000;
    const QString QueueScope = QStringLiteral("play-queue");
    // Quick reconnects a live stream gets when it drops straight away.
    constexpr int kLiveReconnectAttempts = 3;
    const QString BrowseScope = QStringLiteral("library-browse");
    // Long enough to cover a slow negotiate, short enough that a stuck one does
    // not leave the shell holding a player surface over nothing.
    constexpr int kPlaybackTransitionTimeoutMs = 12000;
    // Away this long, the app asks again what other devices changed.
    constexpr qint64 kStaleAfterAwayMs = 60000;
    constexpr qint64 kPollAfterMs = 3 * 60'000;
    // Home is read again on a visit or a return to the window this long after
    // the last time. Rows may miss what no server announced until then.
    constexpr qint64 kHomeStaleMs = 10 * 60000;
    // The changed items are asked for before Home, whose reading then covers
    // the rows they would have refreshed. It waits this long for them.
    constexpr int kHomeAfterItemsMs = 5000;
    // Reopening a library within this window shows the cached page as-is;
    // a server refresh so soon after the last one only causes delegate churn.
    constexpr qint64 kFreshLibraryCacheMs = 30000;
    // A position read twice may differ a little; a viewer who seeks back goes further.
    constexpr qint64 kHandoverSlackTicks = 10'000'000;
    constexpr auto kRememberSeriesAudioTrackKey = "playback/rememberSeriesAudioTrack";
    // What a refused track is to UserErrorFormatter, whatever the server said.
    constexpr auto kTrackUnavailable = "track_unavailable";

    // Series navigation stays in the run the viewer chose, even at its ends.
    void keepEpisodeRun(std::vector<MovieItem>& episodes, bool specials)
    {
        std::erase_if(episodes, [specials](const MovieItem& item) { return (item.seasonNumber == 0) != specials; });
    }

    bool isBrowseContainer(const MovieItem& item)
    {
        return item.itemType == QStringLiteral("Playlist") || item.itemType == QStringLiteral("BoxSet")
            || item.itemType == QStringLiteral("Folder") || item.itemType == QStringLiteral("PhotoAlbum")
            || item.itemType == QStringLiteral("MusicAlbum") || item.itemType == QStringLiteral("MusicArtist");
    }

    bool fileRefused(const std::exception_ptr& error)
    {
        const auto code = exceptionMessage(error);
        const auto family = UserErrorFormatter::classify(code);
        return family == UserErrorFormatter::Family::NotFound || code == QStringLiteral("selected_variant_unavailable")
            || code == QStringLiteral("selected_variant_unplayable")
            || code == QStringLiteral("multipart_playback_unsupported")
            || code == QStringLiteral("playback_unavailable") || code == QStringLiteral("file_missing")
            || code == QStringLiteral("nothing_to_play");
    }

    // Whether an answer without a stream says something about the tracks asked
    // for, rather than about the connection or the account.
    bool refusesTracks(const std::exception_ptr& error)
    {
        using Family = UserErrorFormatter::Family;
        const Family family
            = UserErrorFormatter::classify(exceptionMessage(error), UserErrorFormatter::Context::Playback);
        return family != Family::Timeout && family != Family::Unreachable && family != Family::RateLimited
            && family != Family::Certificate && family != Family::SignIn && family != Family::OriginDenied;
    }

    // Whether a channel refused after a drop may open a moment later: the
    // connection or a tuner was away, and the source gave no reason of its own.
    bool mayOpenLater(const std::exception_ptr& error)
    {
        try {
            std::rethrow_exception(error);
        } catch (const ProviderIssue::PlaybackUnavailable&) {
            return false;
        } catch (...) {
        }
        using Family = UserErrorFormatter::Family;
        const QString code = exceptionMessage(error);
        const Family family = UserErrorFormatter::classify(code);
        return family == Family::Timeout || family == Family::Unreachable || family == Family::Conflict
            || (family == Family::Other && !UserErrorFormatter::readable(code));
    }

    // Fills in what the viewer has not chosen from what the series remembers,
    // where a title's streams show it.
    void addRememberedStreams(
        StreamChoice& choice, const QList<MediaStreamInfo>& streams, const SeriesTrackPreferences& remembered)
    {
        if (!choice.audio && remembered.audio)
            choice.audio = PlaybackTrackParser::streamFor(streams, TrackKind::Audio, *remembered.audio);
        // Off is the same in every title, whether its streams are known or not.
        if (!choice.subtitle && remembered.subtitle)
            choice.subtitle = PlaybackTrackParser::streamFor(streams, TrackKind::Subtitle, *remembered.subtitle);
    }

    // Off, or a file mpv loads itself: the server only has to draw nothing.
    bool besideTheStream(const PlaybackSession& session, int subtitle)
    {
        return subtitle < 0
            || std::any_of(
                session.mediaStreams.cbegin(), session.mediaStreams.cend(),
                [subtitle](const MediaStreamInfo& stream) {
                    return stream.index == subtitle && !stream.deliveryUrl.isEmpty();
                });
    }
    // Whether this answer was made for another track than the one wanted now,
    // which it can neither play nor was asked for.
    bool madeForAnother(const PlaybackSession& session, const StreamChoice& wanted, TrackKind kind)
    {
        const auto of = [kind](StreamChoice choice) { return choice.of(kind); };
        const std::optional<int> track = of(wanted);
        const std::optional<int> asked = of(session.requestedStreams);
        const std::optional<int> sent = of(session.deliveredStreams);
        if (!session.converted() || !track || track == asked || track == sent)
            return false;
        if (kind == TrackKind::Audio)
            return true;
        const std::optional<int> drawn = sent ? sent : asked;
        return !besideTheStream(session, *track) || !drawn || !besideTheStream(session, *drawn);
    }
    bool madeForOthers(const PlaybackSession& session, const StreamChoice& wanted)
    {
        return madeForAnother(session, wanted, TrackKind::Audio)
            || madeForAnother(session, wanted, TrackKind::Subtitle);
    }
    void nameMediaSource(MovieItem& item, const QString& id)
    {
        if (id.isEmpty() || !item.mediaSources.isEmpty())
            return;
        MediaSourceInfo source;
        source.id = id;
        item.mediaSources.append(source);
    }

    QCoro::Task<PlayQueueController::ResolvedItems> resolveQueueItems(QPointer<SourceHub> provider, QStringList ids)
    {
        if (!provider)
            co_return PlayQueueController::ResolvedItems { {}, true, {} };
        auto lookup = co_await provider->fetchItemLookup(std::move(ids));
        // A rejected sign-in says nothing about whether the saved items
        // still exist. Only queue restoration waits for that account.
        lookup.transientFailedAccounts.append(lookup.accountFailedAccounts);
        co_return PlayQueueController::ResolvedItems { std::move(lookup.items),
            lookup.hadTransientFailures || !lookup.accountFailedAccounts.isEmpty(),
            std::move(lookup.transientFailedAccounts) };
    }

}

AppController::AppController(
    DatabaseManager *database, SourceHub *provider, ArtworkService *artwork, PlayerController *player, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_provider(provider)
    , m_catalog(provider->catalog())
    , m_ledger(provider->itemStates())
    , m_playback(provider->playback())
    , m_quality(provider->streamQuality())
    , m_artwork(artwork)
    , m_player(player)
    , m_watchHistory(persistentDataRoot() + QStringLiteral("/watch-history.json"))
{
    m_playQueue = new PlayQueueController(m_ledger, m_playback, this);
    connect(m_playQueue, &QAbstractItemModel::modelAboutToBeReset, this, &AppController::cancelListPages);
    m_playQueue->setPersistenceDatabase(database, [provider](const QString& id) {
        // A different viewer may replace or clear their own queue.
        const auto owner = provider->accountOf(id);
        return owner.isEmpty() || !provider->accountEnabled(owner);
    });
    if (m_database) {
        if (!m_database->initializationError().isEmpty())
            m_startupError = m_database->initializationError();
        connect(m_database, &DatabaseManager::initializationFailed, this, &AppController::setStartupError);
    }
    connect(provider, &SourceHub::startupSourcesReady, this, [this] {
        Async::runScoped(
            this, m_playQueue->restorePersistedQueue([this](QStringList ids) {
                return resolveQueueItems(m_provider, std::move(ids));
            }),
            [] {}, [](const std::exception_ptr&) {}, "restore local queue");
    });
    const auto updateReportingQueue = [this] {
        if (m_player->localPlaylist())
            return;
        QHash<QString, bool> audioItems;
        audioItems.reserve(m_playQueue->count());
        for (int row = 0; row < m_playQueue->count(); ++row) {
            const QModelIndex index = m_playQueue->index(row);
            const QString id = m_playQueue->data(index, PlayQueueController::ItemIdRole).toString();
            const QString type = m_playQueue->data(index, PlayQueueController::ItemTypeRole).toString();
            // The queue has already applied isPlayableItem; its audio classes
            // are Audio and AudioBook, with the remaining playable types video.
            audioItems.insert(id, type == QStringLiteral("Audio") || type == QStringLiteral("AudioBook"));
        }
        const auto ordered = m_playQueue->nowPlayingQueue();
        std::vector<SourceHub::ReportingQueueEntry> entries;
        entries.reserve(ordered.size());
        for (int i = 0; i < static_cast<int>(ordered.size()); ++i) {
            const auto& id = ordered[static_cast<size_t>(i)].itemId;
            entries.push_back({ id, m_playQueue->reportingEntryId(i), audioItems.value(id) });
        }
        m_provider->setPlaybackQueue(std::move(entries), m_playQueue->nowPlayingIndex());
    };
    connect(m_playQueue, &PlayQueueController::queueChanged, this, updateReportingQueue);
    connect(m_player, &PlayerController::localPlaylistChanged, this, [this, updateReportingQueue] {
        if (m_shuttingDown)
            return;
        // A library queue has taken over while the last file was still playing.
        // Neither a late playlist read nor its closing notification owns that queue.
        if (!m_activePlaybackItem.id.isEmpty()) {
            if (!m_player->localPlaylist())
                setLastLocalFiles({});
            updateReportingQueue();
            return;
        }
        if (!m_player->localPlaylist()) {
            m_playQueue->clear();
            m_playQueue->setPersistenceEnabled(!inGroup());
            return;
        }
        syncLocalQueue();
    });
    connect(m_player, &PlayerController::localFilesLoaded, this,
        [this](const QList<QUrl>& added, const QStringList& refused, bool opening) {
            if (!added.isEmpty())
                setLastLocalFiles(opening ? added : m_lastLocalFiles + added);
            if (!refused.isEmpty())
                showErrorToast(tr("Could not add %1.").arg(refused.join(QStringLiteral(", "))));
        });
    connect(m_player, &PlayerController::localEntrySkipped, this, [this](const QString& message) {
        showErrorToast(Diagnostics::userError(message, UserErrorFormatter::Context::Playback));
    });
    connect(m_player, &PlayerController::localEntryEnded, this, [this](const QString&, qint64, bool completed) {
        // mpv clears the playlist before the failure notification arrives.
        if (!m_player->errorText().isEmpty())
            rememberLocalQueue();
        // Skipping the entry cancels its timer. Only natural completion stops the list.
        if (m_playbackStopPolicy.takeCompleted(m_player->playbackItemId().toStdString())) {
            emit sleepTimerChanged();
            if (completed)
                stopPlayback();
        }
    });
    m_settings = new SettingsController(database, player, artwork, this);
    const auto applyWatchedThreshold = [this] {
        m_player->setWatchedThresholdPercent(
            m_settings->value(QStringLiteral("playback/watchedThresholdPercent")).toInt());
    };
    applyWatchedThreshold();
    connect(m_settings, &SettingsController::settingChanged, this, [applyWatchedThreshold](const QString& key) {
        if (key == QStringLiteral("playback/watchedThresholdPercent"))
            applyWatchedThreshold();
    });
    m_provider->setTrackPreferences([player = QPointer<PlayerController>(m_player)] {
        return player ? player->trackPreferences() : SubtitlePreferences {};
    });
    m_prefetch = new LibraryPrefetchController(m_catalog, m_ledger, artwork, this);
    m_browse = new BrowseSessionController(m_ledger, m_prefetch, this);
    m_home = new HomeModelController(database, m_catalog, m_ledger, m_prefetch, m_libraries, this);
    m_liveTv = new LiveTvController(provider, m_ledger,
        { [provider] { return provider->liveTvAccounts(); },
            [provider](const QString& id) { return provider->accountOf(id); },
            [this](const MovieItem& channel, bool pressed) { playChannel(channel, pressed); },
            // The channel presses came after whatever else is on its way.
            [this](const QString& from) {
                if (!playbackStarting() || (m_attempt->itemId == from && !reconnectingLive()))
                    return;
                keepScreenForChannel();
                cancelPendingPlaybackRequests();
                m_group->press();
            },
            platformCapabilities().isTV ? LiveTvController::kMaximumTelevisionChannels
                                        : LiveTvController::kMaximumChannels },
        m_catalog, this);
    connect(m_liveTv, &LiveTvController::loadErrorToast, this, &AppController::showPageErrorToast);
    connect(m_liveTv, &LiveTvController::keyFailed, this, &AppController::showErrorToast);
    // The step that kept the screen came to nothing.
    connect(
        m_liveTv, &LiveTvController::waitingForChannelsChanged, this,
        [this] {
            if (m_changingChannel && !playbackStarting() && !m_liveTv->stepping() && !m_liveTv->waitingForChannels())
                setPlaybackTransition(false);
        },
        Qt::QueuedConnection);
    m_liveSessions = new LiveSessionOpener(m_playback, this);
    m_home->attachSettings(m_settings);
    m_content = new ContentModelController(m_catalog, m_ledger, m_prefetch, this);
    connect(m_content, &ContentModelController::movieDetailsLoaded, this, [this](const QString& id) {
        m_pageReadAtMs = QDateTime::currentMSecsSinceEpoch();
        // Nothing is prepared for a phone in a pocket or a film for the TV.
        if (!m_busy && !m_player->sessionActive() && QGuiApplication::applicationState() > Qt::ApplicationHidden
            && (!m_remoteTargets || m_remoteTargets->selection().targetId.isEmpty()))
            m_provider->prepareMoviePlayback(id);
    });
    m_search = new SearchController(provider->search(), m_ledger, m_prefetch, this);
    m_itemState = new UserItemStateController(provider->itemState(), m_ledger, m_catalog, this, player->reporter());
    m_outbox = new PlayOutbox(database, provider, m_itemState, this);
    player->reporter()->setCheckPlace(
        [box = QPointer(m_outbox)](PastPlay play, bool newPause) {
            if (!box)
                throw std::runtime_error("source_changed");
            return box->checkPlace(std::move(play), newPause);
        },
        [box = QPointer(m_outbox)](QString itemId, qint64 ticks) -> QCoro::Task<void> {
            if (box)
                co_await box->rememberStop(std::move(itemId), ticks);
        });
    player->reporter()->setLookElsewhere([this, box = QPointer(m_outbox)](PastPlay play) {
        if (!box)
            throw std::runtime_error("source_changed");
        const QString origin = m_downloads ? m_downloads->originItemIds(play.itemId).value(0) : QString();
        return box->lookElsewhere(std::move(play), origin);
    });
    connect(player->reporter(), &PlaybackReporter::reached, m_outbox,
        [this](PastPlay play, quint64 reportId, qint64 stopDeviceAtMs) {
            // A download is reported to the library on this device only.
            const QStringList origins = m_downloads ? m_downloads->originItemIds(play.itemId) : QStringList {};
            if (origins.isEmpty() && reportId) {
                // The mark belongs to the stop. A download has no such report
                // at its origin, so it keeps the time the position last moved.
                if (play.played)
                    play.deviceAtMs = stopDeviceAtMs;
                m_outbox->add(play, reportId, !stopDeviceAtMs);
            }
            for (const QString& id : play.played ? origins : origins.mid(0, 1))
                m_outbox->add(
                    { id, play.deviceAtMs, play.positionTicks, play.runtimeTicks, play.played, {}, false, play.song });
            // A closing app can be cut off as soon as the stop goes out.
            if (m_shuttingDown)
                m_outbox->finishSaving();
        });
    connect(player->reporter(), &PlaybackReporter::placeTaken, m_outbox, &PlayOutbox::remove);
    connect(player->reporter(), &PlaybackReporter::wentOn, m_outbox,
        [this](const QString& itemId, const PastPlay::Known& held) {
            const QString origin = m_downloads ? m_downloads->originItemIds(itemId).value(0) : QString();
            if (!origin.isEmpty())
                m_outbox->follow(origin, held);
        });
    connect(m_itemState, &UserItemStateController::playUnsent, m_outbox,
        [this](const PastPlay& play, quint64 id) { m_outbox->add(play, id); });
    connect(m_itemState, &UserItemStateController::playSuperseded, m_outbox, &PlayOutbox::remove);
    connect(m_outbox, &PlayOutbox::markDeferred, this, [this] { showToast(tr("This change will be sent later.")); });
    connect(m_outbox, &PlayOutbox::markRefused, this, &AppController::setErrorText);
    connect(m_outbox, &PlayOutbox::settled, m_itemState, &UserItemStateController::playDelivered);
    connect(m_player, &PlayerController::sessionActiveChanged, m_outbox,
        [this] { m_outbox->setHeld(m_shuttingDown || m_player->sessionActive()); });
    connect(m_itemState, &UserItemStateController::playbackStopped, m_home, &HomeModelController::notePlaybackStopped);
    connect(m_itemState, &UserItemStateController::itemsRead, m_content, &ContentModelController::refreshItems);
    connect(m_content, &ContentModelController::loadedDuringChange, m_itemState,
        &UserItemStateController::noteSourceChanges);
    connect(provider, &SourceHub::accountChanged, this, &AppController::followAccount);
    provider->setInUse([guard = QPointer(this)] {
        QStringList accounts;
        if (!guard)
            return accounts;
        if (guard->m_group->enabled())
            accounts.append(guard->m_group->accountId());
        if (guard->m_remoteTargets)
            accounts.append(guard->m_remoteTargets->selection().accountId);
        if (guard->m_player->sessionActive())
            accounts.append(guard->m_provider->accountOf(guard->m_player->playbackItemId()));
        if (guard->m_playbackTransition)
            accounts.append(guard->m_provider->accountOf(guard->m_activePlaybackItem.id));
        return accounts;
    });
    // Told at every start as well, for a removal that was saved after the app
    // had stopped following accounts.
    connect(provider, &SourceHub::homeOwnersChanged, m_playQueue, [this](const QSet<QString>& owners) {
        m_playQueue->forgetItems([owners](const QString& id) {
            return SourceHub::rawId(id) != id && std::ranges::none_of(owners, [&id](const QString& owner) {
                return SourceHub::belongsTo(id, owner);
            });
        });
    });
    // A new configuration replaces a running source without asking for a hold.
    connect(provider, &SourceHub::sourceStopped, m_itemState, &UserItemStateController::holdAccount);
    connect(provider, &SourceHub::sourceAvailable, this, [this](const QString& id) {
        // A request from the previous viewer can finish after the switch.
        if (!m_provider->accountEnabled(id) || !m_provider->source(id))
            return;
        retryQueue(id);
        m_itemState->keepAccount(id);
        // It heard this first, and may have passed over what is only kept now.
        m_outbox->send();
        forgetPlayProblems([&id](const QString& accountId, const QVariantList&) { return accountId == id; });
        offerOtherSource();
    });
    m_libraryRetry.setSingleShot(true);
    connect(&m_libraryRetry, &QTimer::timeout, this, [this] {
        if (!m_shuttingDown)
            loadLibraries(true);
    });
    m_sleepTimerClock.start();
    m_sleepTimer.setInterval(1000);
    connect(&m_sleepTimer, &QTimer::timeout, this, [this]() {
        if (!stopIfSleepTimerExpired())
            emit sleepTimerChanged();
    });
    connect(m_player, &PlayerController::watchedPersistenceRequested, m_itemState,
        &UserItemStateController::persistPlaybackWatched);
    connect(
        m_player, &PlayerController::playbackStopAccepted, m_itemState, &UserItemStateController::playbackStopAccepted);
    m_player->setAdvancesAfterEnd([guard = QPointer(this)](const QString& itemId, bool autoAdvanceAllowed) {
        return guard && guard->advancesAfterEnd(itemId, autoAdvanceAllowed);
    });
    connect(m_player, &PlayerController::playbackEndedBySource, this, [this](const QVariantMap& issue) {
        qInfo() << "app: the source ended playback" << issue.value(QStringLiteral("code")).toString();
        showPlaybackFailure(issue.value(QStringLiteral("summary")).toString());
    });
    connect(m_player, &PlayerController::pictureFailed, this, [this](const QString& message, qint64 ticks) {
        // As a stream that broke: whatever is on its way instead says how it went.
        if (replacing() || m_openingReplaced || m_liveTv->stepping())
            return;
        if (!m_lastLocalFiles.isEmpty() || (!m_activePlaybackLive && ticks > 0))
            m_retryPositionTicks = ticks;
        endAttempt();
        showPlaybackFailure(message);
    });
    // Changes made elsewhere while the app was away may never be announced: a
    // closed socket replays nothing and some sources have none.
    if (auto *application = qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        connect(application, &QCoreApplication::aboutToQuit, this, [this] {
            shutdown();
            finishReports(1500);
        });
        // Install after platform setup so a mobile video pause is already pending.
        QTimer::singleShot(0, this, [this, application] {
            connect(application, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
                if (state != Qt::ApplicationActive)
                    m_player->reportForBackground();
            });
        });
        connect(application, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            if (state != Qt::ApplicationActive) {
                if (state == Qt::ApplicationHidden || state == Qt::ApplicationSuspended)
                    m_playQueue->flushPersistence();
                if (m_awaySinceMs == 0)
                    m_awaySinceMs = now;
                return;
            }
            checkForWake({ now });
            const qint64 awaySince = std::exchange(m_awaySinceMs, 0);
            const bool away = awaySince > 0 && now - awaySince >= kStaleAfterAwayMs;
            if (away || (awaySince && m_pageReadAtMs && now - m_pageReadAtMs >= kStaleAfterAwayMs))
                refreshAfterAway();
            if (homeIsOld())
                m_homeOutdated.start(away ? kHomeAfterItemsMs : 0);
        });
        auto *wakeTimer = new QTimer(this);
        connect(wakeTimer, &QTimer::timeout, this, [this] { checkForWake({}); });
        wakeTimer->start(30'000);
    }
    m_homeOutdated.setSingleShot(true);
    // homeIsDue() goes by the time that is left, which a coarse timer rounds up.
    m_homeOutdated.setTimerType(Qt::PreciseTimer);
    connect(&m_homeOutdated, &QTimer::timeout, this, [this] {
        // Behind a film nobody sees it, and a film that plays or is about to
        // needs the line.
        m_homeWaitsForPlayer = homeCovered();
        if (!m_homeWaitsForPlayer && !m_shuttingDown)
            refreshHome();
    });
    const auto coverChanged = [this] {
        m_itemState->setRefreshHeld(homeCovered());
        if (m_homeWaitsForPlayer && !homeCovered() && !homeIsDue())
            m_homeOutdated.start(kHomeAfterItemsMs);
    };
    connect(m_player, &PlayerController::visibleChanged, this, coverChanged);
    connect(this, &AppController::playbackStartingChanged, this, coverChanged);
    connect(this, &AppController::playbackTransitionChanged, this, coverChanged);
    connect(m_itemState, &UserItemStateController::playbackRowsStale, this, [this] {
        if (homeCovered())
            m_itemState->notePlaybackRowsChanged(); // Again once nothing plays.
        else if (homeIsDue())
            m_homeOutdated.start(0);
        else
            m_home->refreshPlaybackRows();
    });
    m_group = new GroupPlaybackController(provider, player, m_playQueue, this);
    connect(
        m_group, &GroupPlaybackController::membershipNotice, this, [this](const QString& text) { showToast(text); });
    connect(m_player, &PlayerController::positionChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_player, &PlayerController::playbackStateChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_player, &PlayerController::segmentsChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_player, &PlayerController::effectivePlaybackSpeedChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_playQueue, &PlayQueueController::queueChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_group, &GroupPlaybackController::groupChanged, this, &AppController::playbackSourcesChanged);
    connect(provider, &SourceHub::sourceRanksChanged, this, &AppController::playbackSourcesChanged);
    connect(provider, &SourceHub::serversUnavailableChanged, this, &AppController::playbackSourcesChanged);
    connect(m_group, &GroupPlaybackController::groupChanged, this, &AppController::scheduleUpNextUpdate);
    connect(this, &AppController::busyChanged, this, &AppController::scheduleUpNextUpdate);
    connect(this, &AppController::sleepTimerChanged, this, &AppController::scheduleUpNextUpdate);
    connect(this, &AppController::playbackTransitionChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_settings, &SettingsController::settingChanged, this, [this](const QString& key) {
        if (key == QLatin1String(kAutoAdvanceEpisodesKey))
            scheduleUpNextUpdate();
    });
    connect(provider, &SourceHub::accountEvent, this,
        [this](const QString& accountId, const QString& type, const QVariantMap& payload) {
            if (type == QStringLiteral("remote")) {
                // The viewer's switch decides here, whatever a provider announced.
                if (m_settings->remoteControlTargetEnabled())
                    handleRemoteCommand(accountId, payload);
                else
                    qInfo() << "remote: refused, remote control is off";
            } else if (type == QStringLiteral("userStateStale")) {
                m_itemState->refreshAccount(accountId);
                // Several accounts reconnect together, and some do it often:
                // Home is read once for them all, and not every minute.
                if (m_homeReadAtMs > 0 && !m_homeOutdated.isActive()) {
                    const qint64 age = QDateTime::currentMSecsSinceEpoch() - m_homeReadAtMs;
                    m_homeOutdated.start(
                        int(qBound<qint64>(kHomeAfterItemsMs, kStaleAfterAwayMs - age, kStaleAfterAwayMs)));
                }
                m_prefetch->expirePages();
                m_browse->noteContentChanged(BrowseSessionController::Outdated::All);
            } else if (type == QStringLiteral("playbackQueueStatus")
                && payload.value(QStringLiteral("state")).toString() == QStringLiteral("unavailable"))
                showToast(tr("This provider could not synchronize the playback queue. Playback continues."));
        });
    connect(provider, &SourceHub::streamingQualityChanged, this, &AppController::streamingQualityChanged);
    // Probes and background library prefetches must not compete with playback or foreground catalogue requests.
    const auto updateProbeActivity = [this] {
        const bool active = m_busy || m_playbackTransition || m_player->sessionActive() || m_browse->loadingMore()
            || m_search->busy() || m_search->suggestionsBusy() || m_home->loading() || m_content->detailRowsBusy()
            || m_content->personItemsBusy();
        m_provider->setPlaybackActive(active);
        m_prefetch->setPaused(active);
    };
    connect(this, &AppController::busyChanged, this, updateProbeActivity);
    connect(this, &AppController::playbackTransitionChanged, this, updateProbeActivity);
    connect(m_player, &PlayerController::sessionActiveChanged, this, updateProbeActivity);
    connect(m_player, &PlayerController::sessionActiveChanged, this, [this] {
        if (m_player->sessionActive()) {
            clearPlaybackRetry();
            m_browse->cancelPendingRetries();
        } else {
            setPlaybackRetrying(false);
            m_playingAccountId.clear();
            if (std::exchange(m_retryQueueWhenStopped, false))
                retryQueue({});
        }
    });
    connect(m_browse, &BrowseSessionController::pagingChanged, this, updateProbeActivity);
    connect(m_search, &SearchController::busyChanged, this, updateProbeActivity);
    connect(m_search, &SearchController::suggestionsChanged, this, updateProbeActivity);
    connect(m_home, &HomeModelController::loadingChanged, this, updateProbeActivity);
    connect(m_content, &ContentModelController::detailRowsChanged, this, updateProbeActivity);
    connect(m_content, &ContentModelController::personItemsChanged, this, updateProbeActivity);
    connect(m_playQueue, &PlayQueueController::successorLookupFinished, this,
        [this](bool ready, const std::exception_ptr& error) {
            if (error && playbackStarting() && !inGroup()) {
                setPlaybackTransition(false);
                startFailed(error);
                return;
            }
            if (!ready || inGroup() || !autoAdvanceEpisodes()) {
                endAttempt();
                setPlaybackTransition(false);
                return;
            }
            // The start has waited for them since the last episode ended.
            if (!playbackStarting())
                return;
            m_attempt->itemId = m_playQueue->currentItem().id;
            playQueueCurrent();
        });
    connect(m_playQueue, &PlayQueueController::queueChanged, this, [this]() {
        m_player->setQueueState(
            m_playQueue->nowPlayingQueue(), inGroup() ? QString() : m_playQueue->repeatMode(), m_playQueue->shuffled());
    });
    connect(m_group, &GroupPlaybackController::groupChanged, this, [this]() {
        if (m_shuttingDown)
            return;
        if (m_listInGroup && *m_listInGroup != inGroup()) {
            cancelListPages();
            if (m_attempt && m_attempt->lookingUp())
                endAttempt();
        }
        m_playQueue->setPersistenceEnabled(!inGroup() && !m_player->localPlaylist());
        m_player->setGroupPlaybackActive(inGroup());
        // The server owns group repetition; local modes must not leak out of it.
        if (inGroup()) {
            clearPlaybackRetry();
            if (m_playbackRetrying)
                cancelPendingPlaybackRequests();
            cancelSleepTimer();
            m_playQueue->setRepeatMode(QStringLiteral("RepeatNone"));
        }
        m_player->setQueueState(
            m_playQueue->nowPlayingQueue(), inGroup() ? QString() : m_playQueue->repeatMode(), m_playQueue->shuffled());
    });
    connect(m_browse, &BrowseSessionController::reloadRequested, this, [this]() { beginBrowse(); });
    connect(m_browse, &BrowseSessionController::moreItemsRequested, this, &AppController::loadMoreCurrentItems);
    connect(m_browse, &BrowseSessionController::blockRequested, this, &AppController::loadBrowseBlock);
    connect(m_browse, &BrowseSessionController::blockAbandoned, this,
        [this](int start) { m_catalog->cancelBrowseJump(m_browse->descriptor(), start); });
    connect(m_browse, &BrowseSessionController::indexRequested, this, &AppController::loadBrowseIndex);
    connect(m_database, &DatabaseManager::recoveryNotice, this, [this](const QString& message) { showToast(message); });
    {
        connect(m_group, &GroupPlayback::queuePlaybackRequested, this, [this](qint64 positionTicks) {
            QPointer<AppController> guard(this);
            MovieItem item = m_playQueue->currentItem();
            if (item.id.isEmpty())
                return;
            item.resumeTicks = std::max<qint64>(0, positionTicks);
            const auto join = [this, guard, item] {
                const auto generation = lookUp(tr("Joining the group…"));
                m_attempt->grouped = true;
                m_attempt->run = [this] { rejoinGroup(); };
                if (m_player->sessionActive() && m_activePlaybackItem.id != item.id)
                    m_player->stopWithReason(QStringLiteral("syncplay-group-switch"), true);
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    return;
                if (m_playerMinimized && !m_player->sessionActive())
                    setPlaybackTransition(true);
                m_activePlaybackItem = item;
                setStage(PlayAttempt::Stage::Starting);
                Async::runScoped(
                    this, startPlayback(item, true), []() {},
                    [this](const std::exception_ptr& error) {
                        // The film the group starts again must not go on without it.
                        m_player->stopWithReason(QStringLiteral("syncplay-group-switch"));
                        startFailed(error);
                    },
                    "group playback startup");
            };
            // What the viewer gave the group to play is still their Play.
            if (playbackStarting() && m_attempt->playedId == item.id) {
                m_qualityFallbackBitrate = -1;
                setPlaybackTransition(false);
                join();
            } else {
                startAttempt({ .asker = PlayAttempt::Asker::Group, .itemId = item.id, .local = true, .run = join });
            }
        });
    }
    connect(
        m_content, &ContentModelController::errorOccurred, this, [this](const QString& error) { showFailure(error); });
    connect(m_search, &SearchController::errorOccurred, this, [this](const QString& error) { showFailure(error); });
    connect(m_itemState, &UserItemStateController::errorOccurred, this, &AppController::setErrorText);
    connect(m_settings, &SettingsController::errorOccurred, this, [this](const QString& error) { showFailure(error); });
    connect(m_provider, &Provider::toastRequested, this, &AppController::showToast);
    connect(m_provider, &Provider::errorOccurred, this, &AppController::setErrorText);
    connect(m_provider, &SourceHub::browseSourcesChanged, this, [this] {
        m_libraryListGeneration.invalidate();
        m_librariesLoading = true;
        m_home->setLibrariesLoading(true);
        QSet<QString> accounts;
        for (Provider *source : m_provider->sources())
            accounts.insert(source->id());
        const auto isAvailable
            = [this, &accounts](const QString& id) { return accounts.contains(m_provider->accountOf(id)); };
        std::vector<LibraryItem> libraries;
        for (const LibraryItem& library : m_libraries.libraries()) {
            if (isAvailable(library.id))
                libraries.push_back(library);
        }
        m_libraries.setLibraries(libraries);
    });
    connect(m_provider, &Provider::contentChanged, this, [this](const QString& changedItemId) {
        // One item changed: a watched mark or favourite, here or elsewhere,
        // or an edit, perhaps of the list on screen. Servers send one per
        // item, so the grid refreshes once a burst while it is on screen and
        // once on its return otherwise.
        if (!changedItemId.isEmpty()) {
            m_itemState->noteSourceChange(changedItemId);
            m_browse->noteContentChanged(BrowseSessionController::Outdated::OnTheirWay);
            return;
        }
        // No item: an account came or went, or a whole library changed, so
        // the library list and home rows are rebuilt too.
        m_home->invalidate();
        noteHomeRead();
        loadLibraries();
        if (!m_provider->offline()) {
            // The first page is read now, the rows further down as they are seen.
            m_browse->noteContentChanged(BrowseSessionController::Outdated::All);
            refreshBrowse();
        }
    });
    connect(m_provider, &Provider::userStateChanged, this, [this](const QString& itemId, const UserState& state) {
        // Every copy shows it already; only rows it may join or leave are
        // asked for. A grid may list favourites through a filter or because
        // its source says so.
        const bool shown = m_itemState->applySourceState(itemId, state);
        const bool rowsKept = shown && m_home->keepsPlaybackRows(itemId, state);
        if (!shown)
            m_itemState->noteSourceChange(itemId);
        else if (!rowsKept)
            m_itemState->notePlaybackRowsChanged();
        if (!rowsKept || state.favorite || libraryQueryFollowsPlays(m_browse->query()))
            m_browse->noteContentChanged();
    });
    connect(m_browse, &BrowseSessionController::refreshRequested, this, [this] {
        // Beginning anew for every change would never let a slow answer in.
        if (m_firstPageLoad && m_libraryLoadGeneration.isCurrent(*m_firstPageLoad))
            m_refreshBrowseAgain = true;
        else
            refreshBrowse();
    });
    connect(m_provider, &Provider::sessionStarted, this, [this]() {
        m_home->loadCachedPayload();
        noteHomeRead();
        loadLibraries();
    });

    connect(m_player, &PlayerController::stopRequested, this, [this](const QString& reason) {
        appendShuffledPages();
        cancelListPages();
        m_upNextPolicy = {};
        // A group switch retires only the old session. A newer channel
        // press may already be gathering while the first one opens.
        if (reason == QStringLiteral("syncplay-group-switch"))
            return;
        // A channel that would not open closes the one before it; its own
        // start is what says so, unless the viewer has stepped on already.
        const bool channelFailed = reason == QStringLiteral("live channel failed");
        if (!channelFailed || !m_liveTv->stepping())
            m_liveTv->cancelPending();
        cancelSleepTimer();
        if (!channelFailed)
            cancelPendingPlaybackRequests(true);
    });
    connect(&m_watchHistory, &WatchHistoryModel::saveFailed, this, [this] {
        const bool full = StorageSpace::isLow(persistentDataRoot());
        showErrorToast(full
                ? QString(StorageSpace::FullNotice)
                : tr("Spool couldn’t save your watch history here. Check storage permissions and try again."));
    });
    m_storageCheck.setSingleShot(true);
    m_storageCheck.setInterval(30000);
    connect(&m_storageCheck, &QTimer::timeout, this, &AppController::checkStorage);
    connect(m_player, &PlayerController::sessionActiveChanged, this, &AppController::checkStorage);
    connect(&m_watchHistory, &WatchHistoryModel::savedHistoryLocked, this, &AppController::showErrorToast);
    connect(m_player, &PlayerController::playbackCheckpoint, this,
        [this](const QString& itemId, qint64 positionTicks, qint64 durationTicks, bool watched) {
            if (m_historyPlaybackItem.id == itemId)
                m_watchHistory.record(
                    m_historyPlaybackAccount, m_historyPlaybackItem, positionTicks, durationTicks, watched);
        });
    connect(m_player, &PlayerController::playbackStopped, this, &AppController::handlePlaybackStopped);
    connect(m_player, &PlayerController::playbackSeekInsideStream, this, [this] {
        // Only a seek has a fixed target. Quality and track changes follow the new position.
        if (!m_seekGeneration || !m_playbackLoadGeneration.isCurrent(m_seekGeneration))
            return;
        m_playbackLoadGeneration.invalidate();
        m_retryPositionTicks = playbackPositionTicks(m_player->positionSeconds());
        playsOn();
    });
    connect(m_player, &PlayerController::playbackSeekOutsideStream, this,
        [this](const QString& itemId, qint64 positionTicks) {
            if (itemId != m_activePlaybackItem.id || !m_player->sessionActive() || replacing())
                return;
            const MovieItem seekItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
            setBusy(true, QStringLiteral("Seeking…"));
            Async::runScoped(
                this, startPlayback(seekItem, false, false, PlayStart::Seek), []() {},
                [this](const std::exception_ptr& error) { restartFailed(error); }, "seek outside stream");
        });
    // A dropped connection used to look like the end of the episode: it was
    // marked played and the next one started. Pick up where the stream broke
    // instead, holding the surface as a queue advance would.
    connect(m_player, &PlayerController::playbackInterrupted, this,
        [this](
            const QString& itemId, qint64 positionTicks, bool resumable, std::optional<bool> retryMute, bool paused) {
            if (noteBrokenCopy(itemId, positionTicks, paused))
                return;
            if (itemId.isEmpty() || itemId != m_activePlaybackItem.id || replacing() || m_openingReplaced)
                return;
            if (!m_activePlaybackLive && positionTicks > 0)
                m_retryPositionTicks = positionTicks;
            if (!m_activePlaybackLive)
                prepareRetryAttempt(positionTicks);
            if ((!resumable && !m_activePlaybackLive) || inGroup()) {
                streamFailed(QStringLiteral("stream_broken"));
                return;
            }
            reconnectPlayback(
                PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks), paused, retryMute, resumable);
        });
    // The device has just shown it cannot sustain the picture it was asked
    // for. Move down one rung and say so plainly; the setting persists, so
    // the next thing that plays starts where this one ended up rather than
    // dropping frames again on the way to the same conclusion.
    connect(m_player, &PlayerController::renderQualityStrained, this, [this](qint64 droppedFrames) {
        if (!m_settings || m_player->localPlaylist() || !m_player->sessionActive() || !m_player->fileLoaded() || m_busy)
            return;
        const QString lowered = m_settings->stepDownRenderQuality();
        if (lowered.isEmpty())
            return;
        qInfo() << "player: lowering picture quality to" << lowered << "after" << droppedFrames << "dropped frames";
        showToast(tr("Switched to faster playback for this device."));
        const qint64 positionTicks = playbackPositionTicks(m_player->positionSeconds());
        const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
        setBusy(true, tr("Switching to faster playback…"));
        Async::runScoped(
            this, startPlayback(resumeItem, m_player->paused(), false, PlayStart::Replace), []() {},
            [this](const std::exception_ptr& error) { restartFailed(error); }, "render quality fallback");
    });
    connect(m_player, &PlayerController::playbackStateChanged, this, [this]() {
        // The old renderer can still report state while a replacement is
        // negotiating. A new render failure must re-enable its own button.
        if (m_busy && (m_playbackRetrying || m_qualityFallbackBitrate >= 0))
            return;
        if (m_player->fileLoaded() && m_player->errorText().isEmpty())
            m_qualityFallbackBitrate = -1;
        if (m_player->fileLoaded() || !m_player->errorText().isEmpty())
            setPlaybackRetrying(false);
    });
    connectSourceSwitching();
    connectPlayProblems();
    // The player is closed once nothing plays and nothing is to follow. Which
    // it is shows only when everyone has answered the end of an item.
    const auto playerClosed
        = [this] { return !m_player->sessionActive() && !playbackStarting() && !m_playbackTransition; };
    const auto playerMayHaveClosed = [this, playerClosed] {
        if (!playerClosed())
            return;
        QMetaObject::invokeMethod(
            this,
            [this, playerClosed] {
                if (playerClosed())
                    m_player->restoreLevels();
            },
            Qt::QueuedConnection);
    };
    connect(m_player, &PlayerController::sessionActiveChanged, this, playerMayHaveClosed);
    connect(this, &AppController::playbackStartingChanged, this, playerMayHaveClosed);
    connect(this, &AppController::playbackTransitionChanged, this, playerMayHaveClosed);
    // A stuck start must not hold a full-screen surface over nothing.
    // The mini bar leaves the page and Stop usable until the attempt ends.
    m_playbackTransitionTimer.setSingleShot(true);
    connect(&m_playbackTransitionTimer, &QTimer::timeout, this, [this] {
        const bool stepping = m_changingChannel && (m_liveTv->stepping() || m_liveTv->waitingForChannels());
        if (stepping || ((m_playerMinimized || reconnectingLive() || m_changingChannel) && playbackStarting()))
            m_playbackTransitionTimer.start(); // looks again
        else
            setPlaybackTransition(false);
    });
    connect(m_player, &PlayerController::visibleChanged, this, [this]() {
        if (m_player->visible())
            setPlaybackTransition(false);
    });
    connect(m_player, &PlayerController::awaitedTracksChanged, this, &AppController::restartForTracks);
    connect(m_player, &PlayerController::trackUnavailable, this,
        [this] { showFailure(QString::fromLatin1(kTrackUnavailable), UserErrorFormatter::Context::Playback); });
    connect(m_player, &PlayerController::seriesTrackPreferenceChanged, this,
        [this](const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference) {
            if (kind == TrackKind::Audio
                && !m_settings->value(QString::fromLatin1(kRememberSeriesAudioTrackKey)).toBool())
                return;
            m_database->saveSeriesTrackPreference(scope, kind, preference);
        });
    connect(m_player, &PlayerController::playbackLoadFailed, this,
        [this](const QString& itemId, qint64 positionTicks, const QString& message, bool retryableCodecFailure,
            std::optional<bool> retryMute, bool paused, int httpStatus) {
            if (noteBrokenCopy(itemId, positionTicks, paused))
                return;
            // A newer start took its place, on its way or failed since.
            if (replacing() || m_openingReplaced)
                return;
            if (retryWithoutDownload(itemId))
                return;
            if (!m_lastLocalFiles.isEmpty()) {
                m_retryPositionTicks = positionTicks;
                offerPlaybackRetry(Diagnostics::userError(message, UserErrorFormatter::Context::Playback));
                return;
            }
            const bool syncPlayActive = inGroup();
            if (itemId.isEmpty() || itemId != m_activePlaybackItem.id)
                return;
            if (!m_activePlaybackLive && positionTicks > 0)
                m_retryPositionTicks = positionTicks;
            if (!m_activePlaybackLive)
                prepareRetryAttempt(positionTicks);
            // Emby answers 500 now and then when another stream has just been dropped.
            if (httpStatus >= 500 && !syncPlayActive && !(m_attempt && m_attempt->askedAgain)) {
                reconnectPlayback(PlaybackFailurePolicy::retryItem(m_activePlaybackItem, m_retryPositionTicks), paused,
                    retryMute, false);
                if (m_attempt)
                    m_attempt->askedAgain = true;
                return;
            }
            const bool fileMissing = httpStatus == 404 || httpStatus == 410;
            if (fileMissing && !m_activePlaybackLive && !m_remainingVersions.isEmpty()) {
                auto item = m_activePlaybackItem;
                item.resumeTicks = m_retryPositionTicks;
                continueAttempt(tr("Trying another version…"));
                setPlaybackRetrying(true);
                m_player->forgetAwaitedTracks();
                Async::runScoped(
                    this,
                    startPlayback(item, paused, false, PlayStart::Fresh, retryMute, {}, false, false, {},
                        std::exchange(m_remainingVersions, {})),
                    []() {}, [this](const std::exception_ptr& error) { startFailed(error); }, "missing playback file");
                return;
            }
            // A quality the server cannot deliver should cost the viewer the
            // quality, not the thing they were watching.
            if (restorePreviousQuality() && !syncPlayActive) {
                const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
                continueAttempt(tr("Restoring the previous quality…"));
                setPlaybackRetrying(true);
                Async::runScoped(
                    this, startPlayback(resumeItem, paused, false, PlayStart::Rejoin, retryMute), []() {},
                    [this](const std::exception_ptr& error) { startFailed(error); }, "playback quality restore");
                return;
            }
            if (retryableCodecFailure && syncPlayActive) {
                endAttempt();
                setPlaybackRetrying(false);
                m_group->leaveGroup();
                showErrorToast(tr("This stream needs conversion. You left Watch together. Start it again to "
                                  "use server transcoding."));
                return;
            }
            if (!PlaybackFailurePolicy::shouldStartCodecFallback(
                    retryableCodecFailure, m_codecFallbackAttempted, syncPlayActive)) {
                streamFailed(message);
                return;
            }
            m_codecFallbackAttempted = true;
            const MovieItem retryItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
            m_player->teardownMpv(MpvCore::Retirement::Replace);
            continueAttempt(tr("Trying another version…"));
            setPlaybackRetrying(true);
            Async::runScoped(
                this, startPlayback(retryItem, paused, true, PlayStart::Rejoin, retryMute), []() {},
                [this](const std::exception_ptr& error) { startFailed(error); }, "playback codec fallback");
        });
}

int AppController::claimInstanceSlot()
{
#if defined(SPOOL_ANDROID) || defined(SPOOL_APPLE_MOBILE) || defined(SPOOL_WEBOS)
    // These platforms run one app and may suspend it between launches.
    return 0;
#else
    constexpr int kMaxLocalInstances = 8;
    const QString dataRoot = persistentDataRoot();
    for (int slot = 0; slot < kMaxLocalInstances; ++slot) {
        auto lock = std::make_unique<InstanceLock>(QStringLiteral("%1/instance-%2.lock").arg(dataRoot).arg(slot));
        if (lock->take() == FileLock::State::Mine) {
            m_instanceLock = std::move(lock);
            return slot;
        }
    }
    return -1;
#endif
}

void AppController::checkForWake(ClockSample now)
{
    if (!now.gapSince(std::exchange(m_lastTick, now), kStaleAfterAwayMs)) {
        if (m_awaySinceMs || QGuiApplication::applicationState() != Qt::ApplicationActive || m_player->sessionActive()
            || homeCovered() || !m_pageReadAtMs || now.wall - m_pageReadAtMs < kPollAfterMs)
            return;
        const auto accounts = m_provider->accountsToPoll();
        if (!accounts.isEmpty()) {
            m_pageReadAtMs = now.wall;
            for (const auto& account : accounts)
                m_itemState->refreshAccount(account);
            const auto& page = m_browse->descriptor();
            if (accounts.contains(m_provider->accountOf(page)))
                m_browse->noteContentChanged(BrowseSessionController::Outdated::All);
        }
        return;
    }
    if (m_awaySinceMs)
        m_awaySinceMs = now.wall;
    emit woke();
    refreshAfterAway();
    m_homeOutdated.start(kHomeAfterItemsMs);
}

bool AppController::homeIsOld() const
{
    return m_homeReadAtMs > 0 && QDateTime::currentMSecsSinceEpoch() - m_homeReadAtMs >= kHomeStaleMs;
}

bool AppController::homeIsDue() const
{
    return m_homeOutdated.isActive() && m_homeOutdated.remainingTime() <= kHomeAfterItemsMs;
}

bool AppController::homeCovered() const
{
    return m_player->visible() || playbackStarting() || m_playbackTransition;
}

void AppController::noteHomeRead()
{
    m_pageReadAtMs = m_homeReadAtMs = QDateTime::currentMSecsSinceEpoch();
    m_homeOutdated.stop();
    m_homeWaitsForPlayer = false;
}

void AppController::refreshAfterAway()
{
    m_pageReadAtMs = QDateTime::currentMSecsSinceEpoch();
    if (m_artwork)
        m_artwork->retryFailed();
    m_outbox->send();
    m_itemState->refreshFromSource();
    m_prefetch->expirePages();
    m_browse->noteContentChanged(BrowseSessionController::Outdated::All);
}

void AppController::initialize()
{
    Async::runScoped(
        this, initializeAsync(), []() {},
        [this](const std::exception_ptr& error) { setErrorText(exceptionMessage(error)); }, "app initialize");
}

QCoro::Task<void> AppController::initializeAsync()
{
    const QPointer<AppController> guard(this);
    Diagnostics::Task task(QStringLiteral("app_initialize"));
    if (!m_startupError.isEmpty())
        co_return;
    StartupState startupState = co_await m_database->loadStartupStateAsync(
        SettingsController::localSettingKeys() << QString(VersionChoicesKey));
    if (!guard)
        co_return;
    if (!m_startupError.isEmpty() || (m_database && m_database->hasInitializationFailed())) {
        if (m_startupError.isEmpty() && m_database)
            setStartupError(m_database->initializationError());
        co_return;
    }

    if (startupState.values.isEmpty()) {
        setStartupError(tr("Spool couldn’t read your saved settings. Restart Spool to try again."));
        co_return;
    }
#ifdef Q_OS_TVOS
    // The database worker may have restored the file after this model opened.
    m_watchHistory.reload();
    connect(&m_watchHistory, &WatchHistoryModel::saved, m_database, &DatabaseManager::historySaved);
#endif
    m_provider->loadVersionChoices(startupState.values.value(QString(VersionChoicesKey)).toString());
    QString deviceId = std::move(startupState.deviceId);
    if (deviceId.isEmpty()) {
        deviceId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        m_database->saveDeviceId(deviceId);
    }
    // Servers key a session on the device id, so two instances sharing one
    // collapse into a single session and receive each other's socket
    // messages. Every extra instance gets its own, derived from the stored
    // one so the first is unchanged.
    const int instanceSlot = claimInstanceSlot();
    if (instanceSlot < 0) {
        // No free or lockable slot. Keep this identity private to the window.
        deviceId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    } else if (instanceSlot > 0) {
        deviceId += QStringLiteral("-%1").arg(instanceSlot + 1);
        qInfo() << "app: another instance holds the stored device identity; running as instance" << instanceSlot + 1;
    }
    m_settings->applyLocalValues(startupState.values);
    if (!guard)
        co_return;
    m_player->setWatchedThresholdPercent(m_settings->value(QStringLiteral("playback/watchedThresholdPercent")).toInt());
    if (m_settingsSync)
        co_await m_settingsSync->loadLocalAsync();
    if (!guard)
        co_return;
    emit deviceIdentityReady(deviceId);

    if (!guard)
        co_return;
    m_initialized = true;
    emit initializedChanged();
    checkStorage();
}

void AppController::resetVisibleModels()
{
    m_prefetch->stop();
    if (m_artwork)
        m_artwork->cancelRequests();
    m_libraries.clear();
    m_librariesLoading = false;
    m_libraryRetry.stop();
    m_libraryRetries = 0;
    m_unconfirmedEmptyAccounts.clear();
    m_unansweredAccounts.reset();
    m_browse->clear();
    m_home->reset();
    m_content->reset();
    m_search->reset();
    m_libraryLoadGeneration.invalidate();
    m_libraryFilterOptionsGeneration.invalidate();
    m_catalog->cancelRequests(BrowseScope);
    m_libraryListGeneration.invalidate();
    setErrorText({});
}

void AppController::retryQueue(const QString& accountId, bool rolledBack)
{
    if (m_shuttingDown || !m_playQueue->hasDeferredRestore())
        return;
    // Only a failed removal is restoring the queue of this very session.
    if (m_player->sessionActive() && !rolledBack) {
        m_retryQueueWhenStopped = true;
        return;
    }
    Async::runScoped(
        this, m_playQueue->retryDeferredRestore(accountId), [] { }, [](const std::exception_ptr&) { },
        "retry local queue restore");
}

void AppController::followAccount(const AccountTransition& change)
{
    const QString& id = change.accountId;
    if (change.data == AccountData::Hold)
        m_itemState->holdAccount(id);
    // Only a removal that failed can restore during playback. A disabled viewer
    // may not become available again until a much later sign-in.
    if (change.from == AccountPhase::Removing && change.to != AccountPhase::Gone && m_player->sessionActive()
        && m_provider->accountEnabled(id) && m_provider->source(id))
        retryQueue(id, true);
    if (m_shuttingDown || change.data < AccountData::Hide)
        return;

    // Another account can share the digits an item ID starts with. Asked once,
    // here: the saved queue is searched on the database's own thread.
    const bool owner = m_ledger->owns(id, SourceHub::scoped(id, QStringLiteral("item")));
    const auto owned = [id, owner](const QString& itemId) { return owner && SourceHub::belongsTo(itemId, id); };
    // A removal that is not saved yet can fail, so playback, its timer and the
    // group carry on until it is.
    const bool leaves = change.data >= AccountData::Suspend;
    if (leaves) {
        // Its source is still there to take the last report, also when the
        // account is gone. That tells nobody anything new: the report goes to
        // the server the account belongs to, and ends the play it knows of.
        const bool ownsPending = owned(m_activePlaybackItem.id);
        if (ownsPending)
            cancelPendingPlaybackRequests();
        if (m_playingAccountId == id || owned(m_player->playbackItemId())) {
            cancelSleepTimer();
            m_player->stopWithReason(QStringLiteral("account-identity-changed"));
        }
        m_player->reporter()->hurryStops(owned);
        if (ownsPending) {
            m_activePlaybackItem = {};
            // Nothing is left to retry once its account is gone.
            clearPlaybackRetry();
            emit playbackSourcesChanged();
        }
    }
    if (change.data == AccountData::Forget) {
        m_itemState->forgetAccount(id);
        m_playQueue->forgetItems(owned);
    } else {
        m_itemState->hideAccount(id);
        // A group's rows are saved nowhere, so they stay for as long as it does.
        if (leaves || !inGroup())
            m_playQueue->suspendItems(
                owned, [this](QStringList ids) { return resolveQueueItems(m_provider, std::move(ids)); });
    }
    if (leaves) {
        forgetPlayProblems([&id](const QString& accountId, const QVariantList&) { return accountId == id; }, true);
        m_group->forgetAccount(id);
        m_liveTv->dropAccount(id);
    } else {
        m_liveTv->dropOnNow(id);
    }
    resetVisibleModels();
    // Removal changes the answers. A viewer switch must also forget the question.
    if (auto *search = m_browse->gridSearch(); search && change.data != AccountData::Suspend)
        search->submit();
    else
        m_browse->reset();
}

void AppController::goHome()
{
    if (!m_provider->ready())
        return;

    qInfo() << "app: go home viewKind=" << m_browse->viewKind();
    m_libraryLoadGeneration.invalidate();
    m_libraryFilterOptionsGeneration.invalidate();
    m_browse->cancelPendingRetries();
    m_catalog->cancelRequests(BrowseScope);
    if (homeIsOld())
        refreshHome();
    else if (m_librariesLoading || hasUnansweredSource())
        loadLibraries();
    else
        m_home->refresh(m_libraries.libraries());
}

void AppController::refreshHome()
{
    if (!m_provider->ready())
        return;
    m_home->invalidate();
    noteHomeRead();
    loadLibraries();
}

void AppController::refreshLibrary()
{
    beginBrowse(m_browse->rowCount() > 0 ? BrowseLoad::Refresh : BrowseLoad::Reset);
}

void AppController::openLibrary(int index)
{
    openLibraryById(m_libraries.libraryAt(index).id);
}

bool AppController::openLibraryById(const QString& libraryId, const QString& seed)
{
    const LibraryItem library = m_libraries.libraryById(libraryId);
    if (library.id.isEmpty())
        return false;
    const QVariantMap defaultQuery = defaultLibraryQuery(library);
    m_browse->enterLibrary(library, m_provider->accountOf(library.id), defaultQuery, seed);
    m_home->recordLibraryUse(library);
    const bool deferBrowse = m_browse->filterActiveCount() > 0;
    if (deferBrowse) {
        m_libraryLoadGeneration.invalidate();
        m_browse->clear();
        m_browse->setLoadingMore(true);
    } else {
        beginBrowse(m_browse->query() == defaultQuery ? BrowseLoad::UseCache : BrowseLoad::Reset);
    }
    loadLibraryFilterOptions(library, deferBrowse);
    return true;
}

void AppController::playChannel(const MovieItem& channel, bool pressed)
{
    if (!pressed)
        keepScreenForChannel();
    startAttempt({ .asker = pressed ? PlayAttempt::Asker::Viewer : PlayAttempt::Asker::Channel,
        .itemId = channel.id,
        .fromStart = true,
        .run = [this, channel] { playQueuedItem(channel); } });
    m_channelTakesOver = false;
}

// A step to another channel while one is on its way back: the player stays on
// screen, and the next press counts as well.
void AppController::keepScreenForChannel()
{
    if (!m_changingChannel && !(reconnectingLive() && m_playbackTransition))
        return;
    m_channelTakesOver = true;
    if (std::exchange(m_changingChannel, true))
        return;
    emit changingChannelChanged();
}

void AppController::playItemId(const QString& itemId, bool fromStart, bool explicitSource)
{
    // The page may already show how far the title has been watched.
    MovieItem shown = m_content->detailItem();
    if (shown.id != itemId) {
        shown = {};
        shown.id = itemId;
    }
    startAttempt({ .itemId = itemId,
        .fromStart = fromStart,
        .explicitSource = explicitSource,
        .position = fromStart ? std::nullopt : knownPosition(shown),
        .run = [this] { fetchPlayItem(); } });
}

void AppController::playLocalItemId(const QString& itemId, bool fromStart, bool muted)
{
    startAttempt({ .asker = PlayAttempt::Asker::Device,
        .itemId = itemId,
        .fromStart = fromStart,
        .local = true,
        .muted = muted,
        .run = [this] { fetchPlayItem(); } });
}

void AppController::playItemIdFrom(const QString& itemId, qint64 positionTicks, qint64 runtimeTicks)
{
    playCopy(itemId, { .position = PlayAttempt::Position { positionTicks, runtimeTicks } });
}

void AppController::playFromHistory(const QString& accountId, const QString& itemId)
{
    const auto positionTicks = m_watchHistory.resumePosition(accountId, itemId);
    if (!positionTicks || m_provider->accountOf(itemId) != accountId || !m_provider->source(accountId)) {
        showErrorToast(tr("This item’s account is not available."));
        return;
    }
    if (inGroup()) {
        showErrorToast(tr("Leave Watch together before playing from local history."));
        return;
    }
    // Local history never relays a position or play request to a remote device.
    startAttempt({ .itemId = itemId,
        .local = true,
        .position = PlayAttempt::Position { *positionTicks, 0 },
        .positionAsked = true,
        .run = [this, accountId] { fetchPlayItem(accountId); } });
}

bool AppController::playsFromDevice(const QString& itemId) const
{
    const auto destination = userPlayDestination();
    return m_downloads && !inGroup() && (!destination || destination->targetId.isEmpty())
        && !m_downloads->playbackCopy(itemId).isEmpty();
}

QString AppController::playbackCopy(const QString& id) const
{
    if (!m_downloads || !m_attempt || !m_attempt->allowsDownload(inGroup()))
        return {};
    return m_downloads->playbackCopy(id);
}

// Keep the queue in the source's IDs. Each step chooses its own file.
QCoro::Task<MovieItem> AppController::itemForPlay(QString id, QString copy)
{
    if (!copy.isEmpty()) {
        const QPointer<AppController> guard(this);
        try {
            MovieItem item = co_await m_catalog->fetchItemDetails(copy);
            if (!guard)
                co_return {};
            if (item.id.isEmpty())
                throw std::runtime_error("item_not_found");
            item.id = id;
            item.seriesId = m_downloads->originalSeries(id);
            item.mediaSources.clear();
            co_return item;
        } catch (const std::exception&) {
            if (!guard)
                co_return {};
        }
    }
    co_return co_await m_catalog->fetchItemDetails(id);
}

bool AppController::retryWithoutDownload(const QString& id)
{
    if (!m_attempt || m_attempt->downloadedFrom.isEmpty() || m_attempt->playedId != id
        || m_attempt->stage == PlayAttempt::Stage::Playing)
        return false;
    m_attempt->explicitSource = true;
    m_attempt->downloadedFrom.clear();
    m_player->forgetAwaitedTracks();
    playQueueCurrent();
    return true;
}

void AppController::fetchPlayItem(const QString& historyAccount)
{
    const auto generation = lookUp(tr("Loading item for playback…"));
    // A local item lookup and playback negotiation can both complete inline.
    // Do not enter the player's render-surface handoff on the input stack.
    QMetaObject::invokeMethod(
        this,
        [this, historyAccount, generation] {
            if (m_shuttingDown || !m_playbackLoadGeneration.isCurrent(generation) || !attemptGoesOn())
                return;
            Async::runLatest(
                this,
                itemForPlay(m_attempt->itemId, historyAccount.isEmpty() ? playbackCopy(m_attempt->itemId) : QString()),
                m_playbackLoadGeneration, generation,
                [this, historyAccount, quiet = asking(m_provider->accountOf(m_attempt->itemId))](
                    const MovieItem& item) {
                    if (!attemptGoesOn())
                        return;
                    if (item.id.isEmpty()) {
                        startFailed(std::make_exception_ptr(std::runtime_error("item_not_found")));
                        return;
                    }
                    if (!historyAccount.isEmpty()) {
                        const auto kept = m_watchHistory.resumePosition(historyAccount, m_attempt->itemId);
                        if (!kept || item.id != m_attempt->itemId || m_provider->accountOf(item.id) != historyAccount) {
                            endAttempt();
                            return;
                        }
                        m_attempt->position = PlayAttempt::Position { *kept, 0 };
                    }
                    if (const auto& from = m_attempt->position; from && m_attempt->positionAsked) {
                        const auto runtime = m_provider->resumeRuntime(item);
                        // History and this title's own item position are already on the saved file's timeline.
                        const bool own = (from->runtimeTicks > 0 && from->ticks >= from->runtimeTicks)
                            || (!SourceRanking::sameRuntime(runtime, item.runtimeTicks)
                                && SourceRanking::sameRuntime(from->runtimeTicks, item.runtimeTicks));
                        const auto ticks
                            = own ? from->ticks : SourceRanking::mapPosition(from->ticks, from->runtimeTicks, runtime);
                        m_attempt->startTicks = normalizedResumeTicks(ticks, inGroup() ? item.runtimeTicks : 0);
                    }
                    playQueuedItem(item);
                },
                [this](const std::exception_ptr& error) {
                    if (attemptGoesOn())
                        startFailed(error);
                },
                "play item by id");
        },
        Qt::QueuedConnection);
}

void AppController::playFromModel(QObject *model, int index, bool fromStart, bool explicitSource)
{
    if (!model)
        return;
    if (auto *queue = qobject_cast<PlayQueueController *>(model)) {
        const QString id = queue == m_playQueue ? queue->itemAt(index).id : QString();
        if (id.isEmpty()) {
            showErrorToast(tr("This item is no longer in the play queue."));
            return;
        }
        // The page the player returns to is opened from the queue.
        startAttempt(
            { .itemId = id, .fromStart = fromStart, .explicitSource = explicitSource, .run = [this, index, id] {
                 if (m_playQueue->itemAt(index).id != id) {
                     fetchPlayItem();
                     return;
                 }
                 if (const auto& target = m_attempt->destination; target && !target->targetId.isEmpty()) {
                     std::vector<MovieItem> items;
                     items.reserve(size_t(m_playQueue->count()));
                     for (int row = 0; row < m_playQueue->count(); ++row)
                         items.push_back(m_playQueue->itemAt(row));
                     playQueuedItems(items, index);
                 } else if (m_playQueue->playAt(index)) {
                     startQueuedPlayback();
                 } else {
                     endAttempt();
                     showErrorToast(tr("This item is no longer in the play queue."));
                 }
             } });
        return;
    }

    auto *movieModel = qobject_cast<MovieGridModel *>(model);
    if (!movieModel) {
        showErrorToast(tr("This item cannot be played from the current list."));
        return;
    }
    const MovieItem item = movieModel->movieAt(index);
    if (isBrowseContainer(item)) {
        // A container row without an ID neither opens nor plays.
        if (item.id.isEmpty())
            return;
        // One that opens plays nothing, and is another page.
        if (m_browse->enterItem(item)) {
            leavePage();
            beginBrowse();
            return;
        }
    }
    if (item.id.isEmpty()) {
        showErrorToast(tr("Spool couldn’t add this to the queue. Refresh the list and try again."));
        return;
    }
    // Try again starts the list at the same row while it still holds the
    // title, else the title alone.
    startAttempt({ .itemId = item.id,
        .fromStart = fromStart,
        .explicitSource = explicitSource,
        .run = [this, list = QPointer<MovieGridModel>(movieModel), index, id = item.id] {
            if (list && list->movieAt(index).id == id)
                playRow(list, index);
            else
                fetchPlayItem();
        } });
}

void AppController::playRow(MovieGridModel *model, int index)
{
    const MovieItem item = model->movieAt(index);
    const bool ordered = modelIsOrderedList(model);
    const bool episode = item.itemType == QStringLiteral("Episode") && !item.seriesId.isEmpty();
    const bool collection = model == m_browse->items()
        ? m_browse->descriptor().kind == BrowseKind::Playlist || m_browse->descriptor().kind == BrowseKind::BoxSet
        : model == m_content->detailSeasons() && m_content->detailItem().itemType == QStringLiteral("BoxSet");
    if (item.itemType == QStringLiteral("Audio") && !item.albumId.isEmpty() && !ordered) {
        auto album = BrowseDescriptor::folderChildren(item.albumId);
        album.openedFrom = item.id;
        playList({ item }, 0, {}, { std::move(album), {}, 0, item.id });
    } else if (ordered && (!episode || collection) && !isBrowseContainer(item)) {
        playList(model->movies(), index, {}, listPages(model));
    } else {
        playQueuedItem(item);
    }
}

// Whether the list a track was picked out of is one the user assembled or
// opened on purpose, or just a shelf it happened to appear on. Playing a song
// off the home screen should queue its album; playing one out of a playlist
// should keep the playlist. Deciding by model identity keeps the rule here
// rather than spreading a flag across every call site in QML.
bool AppController::modelIsOrderedList(MovieGridModel *model) const
{
    if (!model)
        return false;
    if (model == m_content->detailSeasons())
        return true;
    if (model != m_browse->items())
        return false;
    switch (m_browse->descriptor().kind) {
    case BrowseKind::FolderChildren:
    case BrowseKind::Playlist:
    case BrowseKind::BoxSet:
    case BrowseKind::SeasonEpisodes:
    case BrowseKind::ArtistAlbums:
        return true;
    default:
        return false;
    }
}

AppController::ListPages AppController::listPages(MovieGridModel *model) const
{
    if (!modelIsOrderedList(model))
        return {};
    if (model == m_browse->items() && m_browse->hasMore())
        return { m_browse->descriptor(), m_browse->nextCursor(), m_browse->nextStartIndex(), {} };
    if (model == m_content->detailSeasons() && m_content->detailNextCursor()) {
        const auto item = m_content->detailItem();
        const auto descriptor = item.itemType == QStringLiteral("BoxSet") ? BrowseDescriptor::boxSet(item.id)
                                                                          : BrowseDescriptor::folderChildren(item.id);
        return { descriptor, m_content->detailNextCursor(), model->rowCount(), {} };
    }
    return {};
}

void AppController::cancelListPages()
{
    if (!m_listInGroup)
        return;
    m_listInGroup.reset();
    m_listStep.reset();
    m_shuffledPages.clear();
    m_listGeneration.invalidate();
    m_catalog->cancelRequests(QueueScope);
}

void AppController::appendShuffledPages()
{
    if (!m_shuffledPages.empty())
        m_playQueue->extendList(std::exchange(m_shuffledPages, {}));
}

void AppController::takeListStep()
{
    if (!m_listStep || !m_playQueue->canGoNext())
        return;
    const auto step = *m_listStep;
    m_listStep.reset();
    if (step.afterEnd ? m_playQueue->advanceAfterCompletion() : m_playQueue->next())
        playQueueStep(false, true, step.afterEnd, step.asker);
}

void AppController::playList(
    const std::vector<MovieItem>& items, int start, std::optional<bool> shuffled, ListPages pages)
{
    const bool group = inGroup();
    const int limit = group ? kGroupRows : kQueueRows;
    if (int(items.size()) > limit) {
        const int first = std::max(0, start - limit + 1);
        playQueuedItems({ items.begin() + first, items.begin() + first + limit }, start - first, shuffled);
        return;
    }
    if (!pages.descriptor.isValid() || pages.offset >= limit) {
        playQueuedItems(items, start, shuffled);
        return;
    }

    // A group or remote device gets a single queue command. Locally the
    // selected song can start before we know where it belongs in its album.
    std::vector<MovieItem> batch;
    if (group || (m_attempt->destination && !m_attempt->destination->targetId.isEmpty())) {
        batch = items;
        lookUp(group ? tr("Updating the group’s queue…") : tr("Loading item for playback…"));
    } else if (!playQueuedItems(items, start, shuffled, true)) {
        return;
    } else {
        shuffled = m_playQueue->shuffled();
    }
    m_listInGroup = group;
    const auto generation = m_listGeneration.next();
    Async::runLatest(
        this, loadListPages(std::move(pages), generation, std::move(batch), start, shuffled), m_listGeneration,
        generation,
        [this] {
            m_listInGroup.reset();
            const auto step = std::exchange(m_listStep, {});
            if (!step)
                return;
            if (step->afterEnd) {
                advanceBeyondQueue();
                return;
            }
            const auto current = m_playQueue->currentItem();
            if (current.itemType == QStringLiteral("Episode") && !current.seriesId.isEmpty())
                playAdjacentEpisode(1, step->local, step->asker);
            else
                showToast(tr("End of queue."));
        },
        [this](const std::exception_ptr&) { cancelListPages(); }, "queue pages");
}

QCoro::Task<void> AppController::loadListPages(ListPages pages, RequestGeneration::Token generation,
    std::vector<MovieItem> batch, int start, std::optional<bool> shuffled)
{
    const bool publish = !batch.empty();
    const int limit = inGroup() ? kGroupRows : kQueueRows;
    const QPointer<AppController> guard(this);
    QSet<QString> seen;
    std::vector<MovieItem> earlier;
    // A song can stand further down than the queue is long. Then only the last rows before it stay.
    int dropped = 0;
    int emptyPages = 0;
    QSet<QString> passed; // songs before the one looked for
    int searched = 0;
    int total = 0;
    bool failed = false;
    while (!pages.track.isEmpty() || pages.offset - dropped < limit) {
        if (pages.cursor) {
            if (pages.cursor->isEmpty() || seen.contains(*pages.cursor))
                break;
            seen.insert(*pages.cursor);
        }
        PagedMovieItems page;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt > 0) {
                co_await QCoro::sleepFor(std::chrono::seconds(2));
                if (!guard || !m_listGeneration.isCurrent(generation))
                    co_return;
            }
            try {
                page = co_await m_catalog->fetchBrowsePage(pages.descriptor, pages.offset,
                    pages.track.isEmpty() ? std::min(kLibraryPageSize, limit - pages.offset + dropped)
                                          : kLibraryPageSize,
                    {}, pages.cursor, QueueScope);
                failed = false;
                break;
            } catch (const std::exception&) {
                if (!guard || !m_listGeneration.isCurrent(generation))
                    co_return;
                failed = true;
            }
        }
        if (!guard || !m_listGeneration.isCurrent(generation))
            co_return;
        if (failed)
            break;
        if (page.items.empty() && ++emptyPages > 8)
            break;
        if (!page.items.empty())
            emptyPages = 0;
        pages.offset += int(page.items.size());
        // A source that does not know the length says there is one more.
        if (page.localTotal || page.totalRecordCount != pages.offset + 1)
            total = page.totalRecordCount;
        if (!pages.track.isEmpty()) {
            const auto track = std::find_if(page.items.begin(), page.items.end(),
                [&pages](const MovieItem& item) { return item.id == pages.track; });
            const bool found = track != page.items.end();
            const auto known = passed.size();
            for (const auto& item : page.items)
                passed.insert(item.id);
            const bool useLimit = !page.localTotal || total <= 0;
            if (!found
                && ((useLimit && ++searched >= kSongSearchPages) || (total > 0 && pages.offset >= total)
                    || (!page.items.empty() && passed.size() == known)))
                break;
            earlier.insert(earlier.end(), page.items.begin(), track);
            if (int(earlier.size()) >= limit || (found && dropped > 0)) {
                const int over = std::max(0, int(earlier.size()) - limit / 2);
                earlier.erase(earlier.begin(), earlier.begin() + over);
                dropped += over;
            }
            if (found) {
                if (publish) {
                    start = int(earlier.size());
                    batch.insert(batch.begin(), earlier.begin(), earlier.end());
                } else {
                    m_playQueue->extendList(earlier, true);
                }
                pages.track.clear();
                page.items.erase(page.items.begin(), track + 1);
                if (const int over = pages.offset - dropped - limit; over > 0)
                    page.items.resize(page.items.size() - size_t(std::min<int>(over, page.items.size())));
            }
        }
        if (pages.track.isEmpty()) {
            if (!guard || !m_listGeneration.isCurrent(generation))
                co_return;
            if (publish || shuffled.value_or(false)) {
                auto& pending = publish ? batch : m_shuffledPages;
                pending.insert(pending.end(), page.items.begin(), page.items.end());
            } else {
                m_playQueue->extendList(page.items);
                if (guard && m_listGeneration.isCurrent(generation))
                    takeListStep();
            }
        }
        if (!guard || !m_listGeneration.isCurrent(generation) || page.exhausted || !page.nextCursor)
            break;
        pages.cursor = std::move(page.nextCursor);
    }
    if (!guard || !m_listGeneration.isCurrent(generation))
        co_return;
    if (failed)
        showToast(tr("Could not load the rest of the queue."), true);
    if (!guard || !m_listGeneration.isCurrent(generation))
        co_return;
    if (!publish && shuffled.value_or(false)) {
        appendShuffledPages();
        if (guard && m_listGeneration.isCurrent(generation))
            takeListStep();
    } else if (publish && attemptGoesOn()) {
        m_listInGroup.reset();
        playQueuedItems(batch, start, shuffled);
    }
}

RequestGeneration::Token AppController::cancelPendingPlaybackRequests(bool cancelGroup, bool pressed)
{
    const QPointer<AppController> guard(this);
    if (pressed) {
        m_press.next();
        m_waitingRemotePlay = {};
    }
    const auto generation = m_playbackLoadGeneration.next();
    m_qualityFallbackBitrate = -1;
    m_playQueue->cancelEpisodeSuccessors();
    m_player->forgetAwaitedTracks();
    if (cancelGroup) {
        cancelListPages();
        m_group->cancelPendingPlayback();
    }
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return generation;
    if (!std::exchange(m_channelTakesOver, false))
        setPlaybackTransition(false);
    clearPlaybackRetry();
    setPlaybackRetrying(false);
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return generation;
    endAttempt();
    setBusy(false);
    return generation;
}

void AppController::stopPlayback()
{
    cancelPendingPlaybackRequests();
    m_player->stop();
}

bool AppController::hasOneShotFiles() const
{
    // Stopping the session gives Android's open descriptors back to the lending app.
    return std::any_of(m_lastLocalFiles.cbegin(), m_lastLocalFiles.cend(),
        [](const QUrl& url) { return url.scheme() == QLatin1String("content"); });
}

void AppController::setLastLocalFiles(QList<QUrl> files)
{
    if (m_lastLocalFiles == files)
        return;
    m_lastLocalFiles = std::move(files);
    emit localFilesChanged();
}

void AppController::syncLocalQueue()
{
    m_playQueue->setPersistenceEnabled(false);
    std::vector<MovieItem> items;
    int currentIndex = -1;
    const QVariantList entries = m_player->localPlaylistEntries();
    items.reserve(entries.size());
    for (const QVariant& value : entries) {
        const QVariantMap row = value.toMap();
        MovieItem item;
        item.playlistItemId = row.value(QStringLiteral("id")).toString();
        item.id = QStringLiteral("local-playlist:") + item.playlistItemId;
        item.title = row.value(QStringLiteral("title")).toString();
        item.itemType = row.value(QStringLiteral("audio")).toBool() ? QStringLiteral("Audio") : QStringLiteral("Video");
        if (row.value(QStringLiteral("current")).toBool())
            currentIndex = static_cast<int>(items.size());
        items.push_back(std::move(item));
    }
    m_playQueue->setShuffled(false);
    if (!items.empty())
        m_playQueue->playNow(items, std::max(0, currentIndex), true);
    else
        m_playQueue->clear();
}

void AppController::attachDownloads(DownloadManager *downloads)
{
    m_downloads = downloads;
    m_itemState->attachDownloads(downloads);
    connect(m_ledger, &ItemStateLedger::itemRead, this, [this](const MovieItem& item) {
        const QString copy = m_downloads->finishedCopy(item.id);
        if (copy.isEmpty() || (m_player->sessionActive() && copy == m_player->playbackItemId())
            || m_outbox->pending(item.id) || !m_itemState->mayWritePlay(item.id))
            return;
        emit m_downloads->downloadStateRead(SourceHub::rawId(copy), item.played, item.resumeTicks);
    });
}

void AppController::rememberLocalQueue()
{
    // mpv owns entry order and can expand a playlist or move/remove its rows.
    // Read the current occurrence, including when a path occurs more than once.
    QList<QUrl> remaining;
    for (const auto& value : m_player->localPlaylistEntries()) {
        const auto row = value.toMap();
        if (remaining.isEmpty() && !row.value("current").toBool())
            continue;
        const QString path = row.value("filename").toString();
        // A descriptor belongs to this core. Its lender may only allow one open.
        if (path.startsWith(QLatin1String("fd://")))
            return;
        remaining.append(QDir::isAbsolutePath(path) ? QUrl::fromLocalFile(path) : QUrl::fromEncoded(path.toUtf8()));
    }
    if (!remaining.isEmpty())
        setLastLocalFiles(std::move(remaining));
}

void AppController::retryPlayback()
{
    const bool renderError = m_player->sessionActive() && !m_player->errorText().isEmpty();
    if (inGroup() || m_playbackRetrying || (!renderError && m_playbackRetryMessage.isEmpty()))
        return;
    m_liveTv->dropPending();
    const qint64 positionTicks
        = renderError ? playbackPositionTicks(m_player->positionSeconds()) : m_retryPositionTicks;
    if (!m_lastLocalFiles.isEmpty()) {
        if (renderError)
            rememberLocalQueue();
        if (hasOneShotFiles())
            return;
        const auto files = m_lastLocalFiles;
        playExternalFiles(files, false, positionTicks, m_lastLocalMuted, true);
        return;
    }
    if (m_activePlaybackItem.id.isEmpty())
        return;
    const bool live = renderError ? m_player->live() : m_activePlaybackItem.itemType == QStringLiteral("TvChannel");
    m_liveReconnects = 0;
    const MovieItem retryItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, live ? 0 : positionTicks);
    const StreamChoice awaited = m_player->awaitedTracks();
    if (m_remoteTargets)
        m_remoteTargets->cancelReconnect();
    cancelPendingPlaybackRequests();
    m_player->awaitTracks(awaited);
    setPlaybackRetrying(true);
    continueAttempt(QStringLiteral("Starting…"));
    Async::runScoped(
        this, startPlayback(retryItem, false, false, m_retryStart), []() {},
        [this](const std::exception_ptr& error) { startFailed(error); }, "playback manual retry");
}

void AppController::playLocalFiles(const QList<QUrl>& urls, bool append)
{
    playExternalFiles(urls, append, 0, false);
}

bool AppController::playExternalFiles(
    const QList<QUrl>& urls, bool append, qint64 startTicks, bool muted, bool retrying)
{
    if (urls.isEmpty())
        return false;
    for (const QUrl& url : urls) {
        const QString scheme = url.scheme();
        const bool local = scheme == QLatin1String("file") && !url.toLocalFile().isEmpty();
        const bool web = (scheme == QLatin1String("http") || scheme == QLatin1String("https")) && !url.host().isEmpty()
            && url.userInfo().isEmpty();
        if (url.isValid() && LentFile::is(url))
            continue;
        if (!url.isValid() || (!local && !web)) {
            showErrorToast(tr("That address cannot be opened here."));
            return false;
        }
    }
    if (append) {
        const bool appended = m_player->appendLocalFiles(urls);
        if (!appended)
            showErrorToast(tr("Add to queue is available during local file playback."));
        return appended;
    }
    // Explicit local play never routes through a selected remote target or inherits provider authorization.
    if (inGroup()) {
        showErrorToast(tr("Leave Watch together before opening local files."));
        return false;
    }
    cancelPendingPlaybackRequests();
    if (m_player->sessionActive())
        m_player->stopWithReason(QStringLiteral("local-file-switch"));
    if (!beginAttempt({ .asker = PlayAttempt::Asker::Queue, .local = true }))
        return false;
    m_activePlaybackItem = {};
    m_activePlaybackLive = false;
    setPlaybackRetrying(retrying);
    m_retryPositionTicks = std::max<qint64>(0, startTicks);
    setLastLocalFiles(urls);
    m_lastLocalMuted = muted;
    m_playingAccountId.clear();
    m_playQueue->setPersistenceEnabled(false);
    m_playQueue->clear();
    m_settings->preparePlayback({});
    m_player->playLocalFiles(urls, startTicks, muted);
    if (m_playerMinimized && !retrying && m_player->sessionActive())
        emit expandPlayerRequested();
    if (!m_player->sessionActive())
        endAttempt();
    else if (playbackStarting())
        setStage(PlayAttempt::Stage::Opening);
    if (!m_player->localPlaylist())
        m_playQueue->setPersistenceEnabled(!inGroup());
    if (!m_player->sessionActive() && !m_player->errorText().isEmpty())
        offerPlaybackRetry(Diagnostics::userError(m_player->errorText(), UserErrorFormatter::Context::Playback));
    return m_player->sessionActive();
}

void AppController::stepLocalPlaybackQueue(int direction)
{
    stepPlaybackQueue(direction, true);
}

void AppController::playQueueNext()
{
    stepPlaybackQueue(1, false);
}

void AppController::playQueuePrevious()
{
    stepPlaybackQueue(-1, false);
}

void AppController::stepPlaybackQueue(int direction, bool local, PlayAttempt::Asker asker)
{
    const bool next = direction > 0;
    if (m_player->localPlaylist()) {
        if (m_remoteTargets)
            m_remoteTargets->cancelReconnect();
        cancelPendingPlaybackRequests();
        m_player->stepLocalPlaylist(direction);
    } else if (!local && m_remoteTargets && !m_remoteTargets->selection().targetId.isEmpty()) {
        cancelPendingPlaybackRequests();
        m_remoteTargets->send(
            { { QStringLiteral("action"), next ? QStringLiteral("next") : QStringLiteral("previous") } });
    } else if (!(next ? m_playQueue->canGoNext() : m_playQueue->canGoPrevious())) {
        if (next && m_listInGroup == false)
            m_listStep = PendingListStep { asker, local, false };
        else
            playAdjacentEpisode(next ? 1 : -1, local, asker);
    } else if (inGroup()) {
        playGroupRow(next ? m_playQueue->nextIndex() : m_playQueue->currentIndex() - 1, next, asker);
    } else if (next ? m_playQueue->next() : m_playQueue->previous()) {
        playQueueStep(!next, next, false, asker);
    }
}

void AppController::playAdjacentEpisode(int direction, bool local, PlayAttempt::Asker asker)
{
    const MovieItem current = m_playQueue->currentItem();
    if (current.itemType != QStringLiteral("Episode") || current.seriesId.isEmpty())
        return;
    startAttempt({ .asker = asker,
        .itemId = current.id,
        .fromStart = true,
        .local = local,
        .autoAdvance = direction > 0,
        .run = [this, current, direction] { playEpisodeWithContext(current, direction); } });
}

void AppController::playQueueStep(bool fromStart, bool autoAdvance, bool transition, PlayAttempt::Asker asker)
{
    m_listStep.reset();
    const QString id = m_playQueue->currentItem().id;
    startAttempt({ .asker = asker,
        .itemId = id,
        .fromStart = fromStart,
        .local = true,
        .queueStep = true,
        .autoAdvance = autoAdvance,
        .afterEnd = transition,
        .run = [this, id, transition] { playQueueRow(id, transition); } });
}

void AppController::playQueueRow(const QString& id, bool transition)
{
    // Asked again once the queue has gone elsewhere.
    if (m_playQueue->currentItem().id != id)
        return fetchPlayItem();
    // Hold the surface across the gap while the item is negotiated and decoded.
    if (transition || (m_playerMinimized && !m_player->visible()))
        setPlaybackTransition(true);
    startQueuedPlayback();
}

void AppController::playGroupRow(int index, bool autoAdvance, PlayAttempt::Asker asker)
{
    const QString entry = queueEntryId(index);
    if (!m_group->hasEntry(entry)) {
        // The group never took this queue, so it is sent again from here.
        if (m_playQueue->playAt(index))
            playQueueStep(false, autoAdvance, false, asker);
        return;
    }
    // Jumping the group, not just this client.
    startAttempt({ .asker = asker, .itemId = m_playQueue->itemAt(index).id, .local = true, .run = [this, entry] {
                      waitForGroup(tr("Asking the group…"));
                      m_group->requestPlayItem(entry);
                  } });
}

void AppController::playQueueItem(int index)
{
    if (m_player->localPlaylist()) {
        if (m_remoteTargets)
            m_remoteTargets->cancelReconnect();
        cancelPendingPlaybackRequests();
        m_player->selectLocalPlaylistEntry(queueEntryId(index));
        return;
    }
    if (m_remoteTargets && !m_remoteTargets->selection().targetId.isEmpty()) {
        playFromModel(m_playQueue, index, false);
        return;
    }
    // A second click on the row already playing used to tear mpv down and
    // restart the same track from the top, which is never what the click meant.
    // The selected row may still be one on its way.
    if (index == m_playQueue->currentIndex() && m_player->sessionActive()
        && m_player->playbackItemId() == m_playQueue->itemAt(index).id && !(inGroup() && beforeOpening())) {
        cancelPendingPlaybackRequests();
        m_liveTv->dropPending();
        return;
    }

    if (inGroup()) {
        playGroupRow(index);
        return;
    }
    if (m_playQueue->playAt(index))
        playQueueStep();
}

void AppController::setRepeatMode(const QString& mode)
{
    // In a group, repeat is the group's policy, not this client's.
    if (inGroup())
        m_group->requestRepeatMode(mode);
    else if (!m_player->localPlaylist())
        m_playQueue->setRepeatMode(mode);
}

QString AppController::sleepTimerMode() const
{
    switch (m_playbackStopPolicy.mode()) {
    case PlaybackStopPolicy::Mode::AfterCurrent:
        return QStringLiteral("afterCurrent");
    case PlaybackStopPolicy::Mode::Timed:
        return QStringLiteral("timed");
    case PlaybackStopPolicy::Mode::Off:
        return QStringLiteral("off");
    }
    return QStringLiteral("off");
}

int AppController::sleepTimerRemainingSeconds() const
{
    return m_playbackStopPolicy.remainingSeconds(m_sleepTimerClock.elapsed());
}

void AppController::setSleepTimerMinutes(int minutes)
{
    if (minutes == 0) {
        cancelSleepTimer();
        return;
    }
    if (minutes < 0) {
        stopAfterCurrentItem();
        return;
    }
    if (inGroup() || !m_player->sessionActive()
        || !m_playbackStopPolicy.setDuration(minutes, m_sleepTimerClock.elapsed()))
        return;
    m_sleepTimer.start();
    emit sleepTimerChanged();
}

void AppController::extendSleepTimer()
{
    if (m_playbackStopPolicy.extend(m_sleepTimerClock.elapsed()))
        emit sleepTimerChanged();
}

void AppController::stopAfterCurrentItem()
{
    if (inGroup() || !m_player->sessionActive()
        || !m_playbackStopPolicy.setAfterCurrent(m_player->playbackItemId().toStdString()))
        return;
    m_sleepTimer.stop();
    emit sleepTimerChanged();
}

void AppController::cancelSleepTimer()
{
    if (!m_playbackStopPolicy.cancel())
        return;
    m_sleepTimer.stop();
    emit sleepTimerChanged();
}

bool AppController::stopIfSleepTimerExpired()
{
    if (!m_playbackStopPolicy.takeExpired(m_sleepTimerClock.elapsed()))
        return false;
    m_sleepTimer.stop();
    emit sleepTimerChanged();
    stopPlayback();
    showToast(tr("Sleep timer finished."));
    return true;
}

bool AppController::autoAdvanceEpisodes() const
{
    return m_settings->value(QString::fromLatin1(kAutoAdvanceEpisodesKey)).toBool();
}

bool AppController::upNextEligible() const
{
    return !m_shuttingDown && !inGroup() && !m_busy && !playbackStarting() && !m_playbackTransition
        && m_playbackStopPolicy.mode() != PlaybackStopPolicy::Mode::AfterCurrent && m_player->sessionActive()
        && m_activePlaybackItem.itemType == QStringLiteral("Episode")
        && m_player->playbackItemId() == m_activePlaybackItem.id
        && (m_playQueue->currentItem().id == m_activePlaybackItem.id
            || (m_attempt && m_attempt->downloadedFrom == m_playQueue->currentItem().id))
        && m_playQueue->repeatMode() != QStringLiteral("RepeatOne") && autoAdvanceEpisodes();
}

void AppController::scheduleUpNextUpdate()
{
    if (m_upNextUpdatePending)
        return;
    m_upNextUpdatePending = true;
    // The player may still be updating its state when it publishes position.
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_upNextUpdatePending = false;
            updateUpNext();
        },
        Qt::QueuedConnection);
}

bool AppController::readingUpNext()
{
    // Give the source ten seconds before the countdown, also when the
    // credits start early. A seek back out of the window earns a new look.
    const auto credits = m_player->creditsStartSeconds();
    const double position = m_player->positionSeconds();
    const double speed = m_player->effectivePlaybackSpeed();
    const double duration = m_player->durationSeconds();
    if (!m_player->positionAdvancing()
        || ((duration <= 0 || duration - position > 20 * speed) && (!credits || *credits - position > 10 * speed))) {
        m_checkedEpisodes.clear();
        return false;
    }
    const int first = m_playQueue->nextIndex();
    if (!m_playQueue->automaticEpisode(first))
        return false;
    if (m_readingUpNext)
        return true;
    // One question covers a few consecutive episodes. Ask for another
    // batch only if everyone in this one has already been watched.
    int index = first;
    while (m_playQueue->automaticEpisode(index)) {
        const auto item = m_playQueue->itemAt(index);
        if (!m_checkedEpisodes.contains(item.id))
            break;
        if (!m_playQueue->newlyWatched(index))
            return false;
        ++index;
    }
    QStringList ids;
    for (; ids.size() < 8 && m_playQueue->automaticEpisode(index); ++index) {
        const auto item = m_playQueue->itemAt(index);
        ids.append(itemCoveredIds(item));
        m_checkedEpisodes.insert(item.id);
    }
    if (ids.isEmpty())
        return false;
    m_readingUpNext = true;
    const auto done = [this] {
        m_readingUpNext = false;
        scheduleUpNextUpdate();
    };
    Async::runScoped(
        this, m_itemState->readNow(ids), done, [done](const std::exception_ptr&) { done(); }, "next episode");
    return true;
}

void AppController::updateUpNext()
{
    const bool eligible = upNextEligible();
    const bool reading = eligible && readingUpNext();
    MovieItem next = eligible ? m_playQueue->itemAt(m_playQueue->advanceIndex()) : MovieItem {};
    // The first offer waits for its answer. On resuming, keep the one we already made.
    if (reading && next.id != m_offeredEpisodeId)
        next = {};
    if (next.itemType != QStringLiteral("Episode") || next.id == m_activePlaybackItem.id
        || itemCoversId(m_activePlaybackItem, next.id) || itemCoversId(next, m_activePlaybackItem.id)
        || itemsShareMediaFile(m_activePlaybackItem, next))
        next = {};

    const auto countdown = m_upNextPolicy.update({
        .nextEpisodeId = next.id,
        .enabled = eligible,
        .playing = !m_player->scrubbing() && m_player->positionAdvancing(),
        .seeking = m_player->seeking(),
        .positionSeconds = m_player->positionSeconds(),
        .durationSeconds = m_player->durationSeconds(),
        .speed = m_player->effectivePlaybackSpeed(),
        .creditsStartSeconds = next.id.isEmpty() ? std::nullopt : m_player->creditsStartSeconds(),
    });

    if (countdown.remainingSeconds == 0)
        next = {};
    else
        m_offeredEpisodeId = next.id;
    if (m_upNextItem != next) {
        m_upNextItem = std::move(next);
        emit upNextItemChanged();
    }
    const bool countdownChanged = m_upNextCountdown.remainingSeconds != countdown.remainingSeconds
        || m_upNextCountdown.progress != countdown.progress || m_upNextCountdown.hasCredits != countdown.hasCredits;
    m_upNextCountdown = countdown;
    if (countdownChanged)
        emit upNextCountdownChanged();
    if (countdown.advance && !stopIfSleepTimerExpired())
        m_player->finishForUpNext();
}

void AppController::setUpNextScrubbing(bool scrubbing)
{
    if (m_player->scrubbing() == scrubbing)
        return;
    m_player->setScrubbing(scrubbing);
    scheduleUpNextUpdate();
}

void AppController::playUpNext()
{
    if (m_upNextItem.id.isEmpty() || !upNextEligible() || m_player->scrubbing() || !m_player->positionAdvancing()
        || m_playQueue->itemAt(m_playQueue->advanceIndex()).id != m_upNextItem.id || stopIfSleepTimerExpired())
        return;
    m_player->finishForUpNext();
}

void AppController::chooseUpNext(UpNextPolicy::Choice choice)
{
    if (m_upNextItem.id.isEmpty() || !upNextEligible() || m_player->scrubbing() || !m_player->positionAdvancing())
        return;
    m_upNextPolicy.choose(choice);
    updateUpNext();
}

void AppController::watchUpNextCredits()
{
    chooseUpNext(UpNextPolicy::Choice::WatchCredits);
}

void AppController::dismissUpNext()
{
    chooseUpNext(UpNextPolicy::Choice::Dismiss);
}

// Previewed locally even in a group. Waiting on a round trip per step would
// make a held D-pad key and a pointer drag both unusable; the group's own
// PlayQueue broadcast is what settles the order a moment later.
bool AppController::previewQueueMoveRange(int from, int count, int to, bool continuing)
{
    if (m_player->localPlaylist())
        return m_player->moveLocalPlaylistRange(from, count, to, continuing);
    return m_playQueue->moveRange(from, count, to);
}

void AppController::commitQueueMoveRange(int from, int count, int to)
{
    if (m_player->localPlaylist())
        return;
    if (from == to || count <= 0 || !inGroup())
        return;
    // The preview has already laid the block down at `to`, so publish the rows
    // where they now sit, top down, which is the order the group will apply.
    for (int offset = 0; offset < count; ++offset)
        m_group->requestMoveItem(queueEntryId(to + offset), to + offset);
}

void AppController::removeQueueItem(int index)
{
    if (m_player->localPlaylist()) {
        m_player->removeLocalPlaylistEntry(queueEntryId(index));
        return;
    }
    if (inGroup()) {
        // No local edit: a removal is a single action with nothing to animate,
        // so let the group's broadcast be the one thing that changes the queue.
        m_group->requestRemoveItems({ queueEntryId(index) });
        return;
    }

    const bool removingCurrent = index == m_playQueue->currentIndex();
    if (!m_playQueue->removeItem(index))
        return;
    if (!removingCurrent)
        return;

    // The model hands the cursor to whatever followed the removed row, but it
    // has no player to act on it — the row that was playing is gone, so
    // something has to take its place or stop.
    if (m_playQueue->currentIndex() < 0) {
        stopPlayback();
        return;
    }
    playQueueStep();
}

void AppController::playNextFromItem(const MovieItem& item)
{
    if (item.itemType == u"MusicAlbum" || item.itemType == u"Playlist")
        return queueContainer(item, true);
    if (dispatchRemotePlay(userPlayDestination(), std::span(&item, 1), 0, true, QStringLiteral("next")))
        return;
    if (enqueueForGroup(item, true))
        return;
    if (!m_playQueue->playNext(item))
        setErrorText(tr("This item cannot be queued."));
}

void AppController::addToQueueFromItem(const MovieItem& item)
{
    if (item.itemType == u"MusicAlbum" || item.itemType == u"Playlist")
        return queueContainer(item, false);
    if (dispatchRemotePlay(userPlayDestination(), std::span(&item, 1), 0, true, QStringLiteral("last")))
        return;
    if (enqueueForGroup(item, false))
        return;
    if (!m_playQueue->addToQueue(item))
        setErrorText(tr("This item cannot be queued."));
}

void AppController::loadMoreCurrentItems()
{
    if (m_browse->loadingMore() || !m_browse->hasMore())
        return;
    if (!m_catalog->signedIn())
        return;
    const BrowseDescriptor descriptor = m_browse->descriptor();
    if (!descriptor.isValid())
        return;

    const int startIndex = std::max(m_browse->nextStartIndex(), m_browse->rowCount());
    const RequestGeneration::Token loadGeneration = m_libraryLoadGeneration.current();
    const QString cacheKey = m_browse->cacheKey();
    if (m_artwork)
        m_artwork->cancelPrefetches();
    m_browse->setLoadingMore(true);

    const auto onDone = [this, cacheKey](const BrowsePageResult& result) {
        m_librarySourceOffset = result.nextSourceOffset;
        showCurrentItemsPage(result.page, cacheKey, true);
    };
    const auto onError = [this](const std::exception_ptr& error) {
        m_browse->setLoadingMore(false);
        showPageFailure(exceptionMessage(error));
    };

    Async::runLatest(this,
        fetchCurrentBrowsePage(
            descriptor, m_libraryQueryPlan, startIndex, m_librarySourceOffset, m_browse->nextCursor(), loadGeneration),
        m_libraryLoadGeneration, loadGeneration, onDone, onError);
}

void AppController::loadBrowseBlock(int start)
{
    const BrowseDescriptor descriptor = m_browse->descriptor();
    if (!descriptor.isValid() || !m_catalog->signedIn()) {
        m_browse->blockFailed(start);
        return;
    }
    const QString cacheKey = m_browse->cacheKey();
    const QVariantMap query = m_libraryQueryPlan.providerQuery;
    Async::runLatest(
        this, m_catalog->fetchBrowsePage(descriptor, start, m_browse->blockSize(), query, std::nullopt),
        m_browse->listing(), m_browse->listing().current(),
        [this, start, cacheKey](const PagedMovieItems& page) { m_browse->applyBlock(start, page, cacheKey); },
        [this, start](const std::exception_ptr& error) {
            if (const QString message = exceptionMessage(error); message != QLatin1String("action_cancelled"))
                qWarning() << "browse block failed" << start << message;
            m_browse->blockFailed(start);
        });
}

void AppController::loadBrowseIndex()
{
    const BrowseDescriptor descriptor = m_browse->descriptor();
    if (!descriptor.isValid() || !m_catalog->signedIn() || !m_libraryQueryPlan.localFilters.isEmpty())
        return;
    const RequestGeneration::Token loadGeneration = m_libraryLoadGeneration.current();
    const QString cacheKey = m_browse->cacheKey();
    QVariantMap query = m_libraryQueryPlan.providerQuery;
    Async::runLatest(
        this, m_catalog->fetchBrowseIndex(descriptor, std::move(query), BrowseScope), m_libraryLoadGeneration,
        loadGeneration,
        [this, cacheKey](const std::vector<BrowseIndexEntry>& entries) { m_browse->setExactIndex(entries, cacheKey); },
        [this, cacheKey](const std::exception_ptr&) {
            qWarning("browse index failed");
            m_browse->indexFailed(cacheKey);
        });
}

bool AppController::playQueuedItems(
    const std::vector<MovieItem>& items, int startIndex, std::optional<bool> shuffled, bool more)
{
    if (dispatchRemotePlay(m_attempt->destination, items, startIndex, m_attempt->fromStart,
            shuffled.value_or(false) ? QStringLiteral("shuffle") : QStringLiteral("now"), m_attempt->startTicks))
        return false;
    if (m_attempt->fromHistory() && inGroup()) {
        endAttempt();
        showErrorToast(tr("Leave Watch together before playing from local history."));
        return false;
    }
    // playNow records who owns the new queue, even when it replaces loose files.
    m_playQueue->setPersistenceEnabled(!inGroup());
    const auto list = m_playQueue->listId();
    if (!m_playQueue->playNow(items, startIndex, false, more)) {
        endAttempt();
        showErrorToast(tr("Spool couldn’t add this to the queue. Refresh the list and try again."));
        return false;
    }
    // Shuffled once this list is the queue, so a play that goes no further
    // leaves the old queue's order alone, and before playback starts, so the
    // session and a group's queue are shuffled from the first request.
    m_playQueue->setShuffled(shuffled.value_or(m_playQueue->shuffled() && m_playQueue->listId() == list));
    startQueuedPlayback();
    return true;
}

int AppController::randomPlayableIndex(const std::vector<MovieItem>& items)
{
    std::vector<int> rows;
    for (int row = 0; row < static_cast<int>(items.size()); ++row) {
        if (!items[size_t(row)].id.isEmpty() && isPlayableItem(items[size_t(row)]))
            rows.push_back(row);
    }
    return rows.empty() ? -1 : rows[size_t(QRandomGenerator::global()->bounded(static_cast<int>(rows.size())))];
}

// What the viewer pressed when a list plays as a whole.
QString AppController::containerOf(const MovieGridModel *model) const
{
    if (model == m_content->detailSeasons())
        return m_content->detailItem().id;
    return model == m_browse->items() ? m_browse->containerId() : QString();
}

void AppController::playModel(MovieGridModel *model, bool shuffled)
{
    if (!model)
        return;
    const std::vector<MovieItem>& items = model->movies();
    const auto firstPlayable = std::find_if(
        items.begin(), items.end(), [](const MovieItem& item) { return !item.id.isEmpty() && isPlayableItem(item); });
    if (firstPlayable == items.end()) {
        showErrorToast(tr("Nothing here can play. Open one item to try it alone."));
        return;
    }
    const QString container = containerOf(model);
    // The shuffled order keeps its current item first, so the start is the
    // random part.
    startAttempt({ .itemId = container.isEmpty() ? firstPlayable->id : container,
        .container = true,
        .run = [this, list = std::make_shared<const std::vector<MovieItem>>(items),
                   startIndex = shuffled ? randomPlayableIndex(items)
                                         : static_cast<int>(std::distance(items.begin(), firstPlayable)),
                   shuffled, pages = listPages(model)] { playList(*list, startIndex, shuffled, pages); } });
}

void AppController::queueEpisodicContainer(const QString& seriesId, const QString& seasonId, bool next)
{
    if (seriesId.isEmpty())
        return;
    queueList(seasonId.isEmpty() ? seriesId : seasonId, {}, next,
        [&](int) { return m_catalog->fetchEpisodes(seriesId, seasonId); });
}

void AppController::queueContainer(const MovieItem& item, bool next)
{
    queueList(item.id, item.title, next, [&](int limit) {
        return m_provider->fetchPlayableList(item.id, item.itemType, QStringLiteral("enqueue-list"), limit);
    });
}

int AppController::queueRoom() const
{
    return std::max(0, (inGroup() ? kGroupRows : kQueueRows) - m_playQueue->count());
}

void AppController::queueList(const QString& id, const QString& title, bool next,
    const std::function<QCoro::Task<std::vector<MovieItem>>(int)>& load)
{
    const QString key = id + (next ? QStringLiteral(" next") : QStringLiteral(" last"));
    if (m_queueingLists.contains(key))
        return;
    const auto destination = userPlayDestination();
    const bool remote = destination && !destination->targetId.isEmpty();
    const int limit = remote ? kQueueRows : queueRoom();
    if (limit == 0) {
        setErrorText(tr("The queue is full."));
        return;
    }
    m_queueingLists.insert(key);
    showToast(title.isEmpty() ? tr("Adding to the queue…") : tr("Adding %1…").arg(title));
    const auto cut = [this](int rows) { showToast(tr("The queue is full. Only the first %1 were added.").arg(rows)); };
    Async::runScoped(
        // One more tells whether there is more than fits.
        this, load(limit + 1),
        [this, next, destination, key, remote, cut](std::vector<MovieItem> rows) {
            m_queueingLists.remove(key);
            if (!destinationIsCurrent(destination))
                return;
            if (rows.empty()) {
                setErrorText(tr("There is nothing here to queue."));
                return;
            }
            const int found = int(rows.size());
            if (remote && found > kQueueRows)
                rows.resize(kQueueRows);
            if (dispatchRemotePlay(
                    destination, rows, 0, true, next ? QStringLiteral("next") : QStringLiteral("last"))) {
                if (found > kQueueRows)
                    cut(kQueueRows);
                return;
            }
            const int added = enqueueItems(std::move(rows), next);
            if (!added)
                setErrorText(queueRoom() ? tr("This item cannot be queued.") : tr("The queue is full."));
            else if (added < found)
                cut(added);
            else
                showToast(tr("Added to the queue."));
        },
        [this, destination, key](const std::exception_ptr&) {
            m_queueingLists.remove(key);
            if (!destinationIsCurrent(destination))
                return;
            qWarning("queue: list lookup failed");
            setErrorText(tr("Could not reach the server to queue that."));
        });
}

void AppController::playEpisodicContainer(const QString& seriesId, const QString& seasonId)
{
    if (seriesId.isEmpty())
        return;
    startAttempt(
        { .itemId = seasonId.isEmpty() ? seriesId : seasonId, .container = true, .run = [this, seriesId, seasonId] {
             const auto generation = lookUp(
                 seasonId.isEmpty() ? tr("Finding the next episode…") : tr("Finding the next episode in this season…"));
             Async::runLatest(
                 this, m_catalog->fetchEpisodes(seriesId, seasonId), m_playbackLoadGeneration, generation,
                 [this, quiet = asking(m_provider->accountOf(seriesId))](std::vector<MovieItem> episodes) {
                     if (!attemptGoesOn())
                         return;
                     const bool regular = std::any_of(episodes.begin(), episodes.end(),
                         [](const MovieItem& item) { return item.seasonNumber != 0 && isPlayableItem(item); });
                     keepEpisodeRun(episodes, !regular);
                     const int startIndex = episodicPlaybackStartIndex(episodes);
                     if (startIndex < 0) {
                         endAttempt();
                         showToast(tr("No playable episodes are available."));
                         return;
                     }
                     const auto& start = episodes[size_t(startIndex)];
                     if (start.played && !placeOf(start))
                         m_attempt->fromStart = true;
                     playQueuedItems(episodes, startIndex);
                 },
                 [this](const std::exception_ptr& error) {
                     if (attemptGoesOn())
                         startFailed(error);
                 },
                 "episodic container playback");
         } });
}

void AppController::playQueuedItem(const MovieItem& item)
{
    // A programme on now plays its channel, at the live edge.
    if (item.itemType == QStringLiteral("TvProgram")) {
        if (isAiringProgramme(item, QDateTime::currentMSecsSinceEpoch())) {
            m_attempt->startTicks = 0;
            playQueuedItem(liveChannelItem(item));
        } else {
            endAttempt();
            showErrorToast(tr("This programme isn’t on now."));
        }
        return;
    }
    if (item.itemType == QStringLiteral("Episode") && !item.seriesId.isEmpty())
        playEpisodeWithContext(item, 0);
    else
        playQueuedItems({ item }, 0);
}

void AppController::playEpisodeWithContext(const MovieItem& episode, int direction)
{
    const auto generation = lookUp(direction == 0 ? tr("Loading episode queue…") : tr("Finding episode…"));
    Async::runLatest(
        this, m_catalog->fetchEpisodes(episode.seriesId), m_playbackLoadGeneration, generation,
        [this, episode, direction, quiet = asking(m_provider->accountOf(episode.id))](std::vector<MovieItem> episodes) {
            if (!attemptGoesOn())
                return;
            keepEpisodeRun(episodes, episode.seasonNumber == 0);
            auto current = std::find_if(episodes.begin(), episodes.end(), [&episode](const MovieItem& candidate) {
                return itemCoversId(candidate, episode.id) || itemCoversId(episode, candidate.id);
            });
            if (current == episodes.end()) {
                current = std::find_if(episodes.begin(), episodes.end(), [&episode](const MovieItem& candidate) {
                    return candidate.seasonNumber == episode.seasonNumber && itemsShareMediaFile(candidate, episode);
                });
            }
            if (current == episodes.end()) {
                if (direction == 0) {
                    playQueuedItems({ episode }, 0);
                } else {
                    endAttempt();
                    showErrorToast(tr("This episode was not found in its series."));
                }
                return;
            }
            int targetIndex = static_cast<int>(std::distance(episodes.begin(), current));
            if (direction == 0) {
                // The selected item's state is newer than a series listing;
                // a stop during this request is newer still.
                if (current->id == episode.id || episode.resumeTicks > current->resumeTicks)
                    current->resumeTicks = episode.resumeTicks;
                if (current->id == episode.id) {
                    current->played = episode.played;
                    if (episode.mediaSources.size() > current->mediaSources.size())
                        current->mediaSources = episode.mediaSources;
                }
                m_ledger->overlay(*current);
            } else {
                do {
                    targetIndex += direction;
                } while (targetIndex >= 0 && targetIndex < static_cast<int>(episodes.size())
                    && !isPlayableItem(episodes[static_cast<size_t>(targetIndex)]));
                if (targetIndex < 0 || targetIndex >= static_cast<int>(episodes.size())) {
                    endAttempt();
                    showToast(direction < 0 ? tr("There is no previous episode.") : tr("There is no next episode."));
                    return;
                }
                // From here on it is the found episode that is played, and
                // asked for again from the queue it is in.
                const QString id = episodes[static_cast<size_t>(targetIndex)].id;
                m_attempt->itemId = id;
                m_attempt->run = [this, id] { playQueueRow(id); };
            }
            qInfo() << "play queue: loaded episode context" << episodes.size() << "items, target" << targetIndex;
            playQueuedItems(episodes, targetIndex);
        },
        [this, episode, direction](const std::exception_ptr& error) {
            if (!attemptGoesOn())
                return;
            if (direction == 0)
                playQueuedItems({ episode }, 0);
            else
                startFailed(error);
        },
        "episode queue context");
}

MovieItem AppController::queueItemToPlay()
{
    MovieItem item = m_playQueue->currentItem();
    if (m_attempt->startTicks)
        item.resumeTicks = std::max<qint64>(0, *m_attempt->startTicks);
    else
        item.resumeTicks = m_attempt->fromStart ? 0 : placeOf(item);
    // The group gets the place before opening the file, even for a remote start.
    if (inGroup())
        item.resumeTicks = m_provider->startIn(item, item.runtimeTicks);
    noteAttemptItem(item);
    return item;
}

void AppController::startQueuedPlayback()
{
    if (!m_attempt)
        return;
    if (!inGroup()) {
        playQueueCurrent();
        return;
    }

    const std::vector<PlaybackQueueItem> queue = m_playQueue->nowPlayingQueue();
    QStringList itemIds;
    itemIds.reserve(static_cast<qsizetype>(queue.size()));
    for (const PlaybackQueueItem& item : queue)
        itemIds.push_back(item.itemId);

    const MovieItem item = queueItemToPlay();
    waitForGroup(tr("Updating the group’s queue…"));
    const auto generation = m_playbackLoadGeneration.current();
    // Arm this before SetNewQueue: the websocket PlayQueue update can arrive
    // before or after the HTTP response. Waiting for the response allowed an
    // old loaded session to consume the pending unpause request.
    m_group->requestUnpauseWhenReady();
    Async::runScoped(
        this, m_group->publishQueue(itemIds, m_playQueue->nowPlayingIndex(), item.resumeTicks),
        [this, generation, itemId = item.id] {
            // The group answers with the item to start, unless it plays here.
            if (!m_playbackLoadGeneration.isCurrent(generation) || !playbackStarting() || !m_player->sessionActive()
                || m_player->playbackItemId() != itemId)
                return;
            if (m_player->playbackStarted()) {
                setStage(PlayAttempt::Stage::Playing);
            } else {
                setStage(PlayAttempt::Stage::Opening);
                setBusy(false);
            }
        },
        [this, generation](const std::exception_ptr& error) {
            if (!m_playbackLoadGeneration.isCurrent(generation))
                return;
            startFailed(error);
            m_group->endPress();
        },
        "syncplay queue update");
}

void AppController::playQueueCurrent()
{
    if (!m_attempt)
        return;
    if (m_playQueue->currentItem().id.isEmpty()) {
        endAttempt();
        return;
    }
    MovieItem item = queueItemToPlay();
    if (const auto copy = playbackCopy(item.id); !copy.isEmpty()) {
        m_attempt->downloadedFrom = item.id;
        item.id = copy;
        item.mediaSources.clear();
        item.versionCount = 0;
        noteAttemptItem(item);
    }
    setStage(PlayAttempt::Stage::Starting);
    if (!m_attempt)
        return;
    m_upNextPolicy = {};
    m_offeredEpisodeId.clear();
    m_checkedEpisodes.clear();
    m_activePlaybackItem = item;
    if (m_attempt->downloadedFrom.isEmpty() && item.itemType == QStringLiteral("Movie") && item.people.isEmpty()
        && !m_provider->needsVersionDetails(item)) {
        const QString itemId = item.id;
        const MovieItem details = m_content->detailItem();
        if (details.id == itemId) {
            // The page already asked for credits. An empty cast is an answer too.
            m_playQueue->updatePeople(itemId, details.people);
        } else {
            Async::runScoped(
                this, m_catalog->fetchItemDetails(itemId),
                [this, itemId](const MovieItem& movie) { noteDetails(itemId, movie); },
                [quiet = asking(m_provider->accountOf(itemId))](
                    const std::exception_ptr&) { qInfo("app: movie credits unavailable"); },
                "movie credits");
        }
    }
    setBusy(true, QStringLiteral("Starting…"));
    if (!m_attempt)
        return;
    Async::runScoped(
        this,
        startPlayback(item, false, false, PlayStart::Fresh, m_attempt->muted ? std::optional(true) : std::nullopt,
            m_attempt->tracks, !m_attempt->fromStart && !m_attempt->startTicks, m_attempt->autoAdvance),
        []() {}, [this](const std::exception_ptr& error) { startFailed(error); }, "playback startup");
}

void AppController::reconnectPlayback(
    MovieItem item, bool paused, std::optional<bool> mute, bool immediate, const std::exception_ptr& error)
{
    // A stable stream earns an immediate rejoin. A refusal, timeout or
    // another quick drop spends one of the same three delayed tries.
    const bool live = m_activePlaybackLive;
    if (live) {
        if (m_liveTv->stepping())
            return;
        if (error && !mayOpenLater(error))
            return startFailed(error);
        m_liveReconnects = immediate ? 0 : m_liveReconnects + 1;
        if (m_liveReconnects > kLiveReconnectAttempts) {
            if (error)
                return startFailed(error);
            streamFailed(tr("The channel stopped broadcasting. Try again in a moment."));
            return;
        }
        // The server may still open what nobody waited for, and nothing can
        // close that. So one more open is the last.
        if (error && UserErrorFormatter::classify(exceptionMessage(error)) == UserErrorFormatter::Family::Timeout)
            m_liveReconnects = kLiveReconnectAttempts;
    }
    setPlaybackTransition(true);
    setPlaybackRetrying(true);
    continueAttempt(tr("Reconnecting…"));
    auto reconnect = [this, item, paused, mute, live] {
        Async::runScoped(
            this, startPlayback(item, paused, false, PlayStart::Rejoin, mute), []() {},
            [this, item, paused, mute, live](const std::exception_ptr& error) {
                if (live && !inGroup())
                    reconnectPlayback(item, paused, mute, false, error);
                else
                    startFailed(error);
            },
            "interrupted playback resume");
    };
    if (immediate)
        return reconnect();
    // Stop, Back or another play while it waits retires the attempt.
    const auto current = m_playbackLoadGeneration.current();
    QTimer::singleShot(live ? m_liveReconnects * 2000 : 1000, this, [this, id = item.id, reconnect, current] {
        if (!m_playbackLoadGeneration.isCurrent(current))
            return;
        if (m_activePlaybackItem.id != id || m_player->sessionActive() || inGroup()) {
            setPlaybackRetrying(false);
            endAttempt();
            return;
        }
        reconnect();
    });
}

// The credits, and the files a row left out. What plays goes on; the player can offer the others.
void AppController::noteDetails(const QString& itemId, const MovieItem& details)
{
    m_playQueue->updatePeople(itemId, details.people);
    if (m_activePlaybackItem.id != itemId || !m_activePlaybackItem.mediaSources.isEmpty()
        || details.mediaSources.size() < 2)
        return;
    m_activePlaybackItem.mediaSources = details.mediaSources;
    emit playbackSourcesChanged();
}

QCoro::Task<void> AppController::releaseLiveStream()
{
    if (!m_player)
        co_return;
    const quint64 reportId = m_player->releaseLiveStream();
    co_await stopSettled(m_player, &PlayerController::playbackStopSettled, reportId);
}

QCoro::Task<SeriesTrackPreferences> AppController::rememberedTracks(SeriesTrackScope scope)
{
    const QPointer<AppController> guard(this);
    SeriesTrackPreferences tracks = co_await m_database->loadSeriesTrackPreferences(std::move(scope));
    if (guard && !m_settings->value(QString::fromLatin1(kRememberSeriesAudioTrackKey)).toBool())
        tracks.audio.reset();
    co_return tracks;
}

// Asks for a stream with the tracks that are chosen or remembered, again when
// the viewer changes them before it answers, and without them when the server
// refuses and nothing else plays. Empty when there is nothing left to change.
QCoro::Task<std::optional<PlaybackSession>> AppController::resolveWithTracks(MovieItem item, bool forceTranscode,
    PlayStart start, SeriesTrackPreferences remembered, bool autoAdvance, RequestGeneration::Token generation)
{
    const QPointer<AppController> guard(this);
    QList<MediaStreamInfo> streams;
    if (!item.mediaSources.isEmpty()) {
        streams = item.mediaSources.constFirst().streams;
        // Only the chosen file goes to the hub, including on a track retry.
        item.mediaSources.resize(1);
    }
    // The answer that plays if a second one, with tracks it made known, is refused.
    std::optional<PlaybackSession> playable;
    StreamChoice refused;
    StreamChoice refusedChoice;
    std::optional<int> sound; // the audio the server sends unasked
    // What the stream should have by now, chosen on this device or another.
    const auto wanted = [&] {
        StreamChoice choice = m_player->awaitedTracks();
        if (refused.any())
            return choice;
        if (start != PlayStart::Fresh)
            return m_player->wantedStreams();
        addRememberedStreams(choice, streams, remembered);
        if (!choice.audio)
            choice.audio = m_player->audioBySetting(streams, sound);
        if (!choice.subtitle)
            choice.subtitle = m_player->subtitleBySetting(streams, choice.audio ? choice.audio : sound);
        return choice;
    };
    for (;;) {
        if (start == PlayStart::Replace || start == PlayStart::Tracks)
            item.resumeTicks = playbackPositionTicks(m_player->positionSeconds());
        const StreamChoice awaited = m_player->awaitedTracks();
        const StreamChoice asked = wanted();
        // Stream numbers mean something only within the file they are from.
        if (start != PlayStart::Fresh && asked.any())
            nameMediaSource(item, m_activeMediaSourceId);
        std::optional<PlaybackSession> session;
        std::exception_ptr failure;
        try {
            session = co_await m_playback->resolvePlayback(item, forceTranscode, autoAdvance, asked);
        } catch (const std::exception&) {
            failure = std::current_exception();
        }
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return std::nullopt;
        if (start == PlayStart::Tracks && !m_player->awaitedTracks().any())
            co_return std::nullopt;
        // Chosen meanwhile. Direct play needs no other stream for that.
        if (failure ? wanted() != asked : madeForOthers(*session, wanted())) {
            refused = {};
            continue;
        }
        if (failure) {
            if (playable) {
                if (refusesTracks(failure))
                    showFailure(QString::fromLatin1(kTrackUnavailable), UserErrorFormatter::Context::Playback);
                co_return playable;
            }
            const bool stillPlays = start != PlayStart::Fresh && start != PlayStart::Rejoin;
            if (stillPlays || !asked.any() || !refusesTracks(failure)) {
                // It fails without the tracks too, so they were not the reason:
                // Try again asks for the viewer's choice once more.
                if (refused.any() && !m_player->awaitedTracks().any())
                    m_player->awaitTracks(refusedChoice);
                std::rethrow_exception(failure);
            }
            refused = asked;
            refusedChoice = awaited;
            remembered = {};
            m_player->forgetAwaitedTracks();
            continue;
        }
        if (refused.audio || (refused.subtitle && !besideTheStream(*session, *refused.subtitle)))
            showFailure(QString::fromLatin1(kTrackUnavailable), UserErrorFormatter::Context::Playback);
        // The viewer went back past the start of this stream meanwhile.
        if ((start == PlayStart::Replace || start == PlayStart::Tracks)
            && playbackPositionTicks(m_player->positionSeconds()) + kHandoverSlackTicks < session->timelineOriginTicks)
            continue;
        if (start == PlayStart::Fresh && session->converted() && !session->live && !playable) {
            // Only the answer says which audio plays, and at times which streams there are.
            const bool unlisted = streams.isEmpty();
            if (unlisted)
                streams = session->mediaStreams;
            sound = session->deliveredStreams.audio;
            const bool drawnAnyway
                = unlisted && asked.subtitle == -1 && session->deliveredStreams.subtitle.value_or(-1) >= 0;
            if (drawnAnyway || madeForOthers(*session, wanted())) {
                nameMediaSource(item, session->mediaSourceId);
                playable = std::move(session);
                continue;
            }
        }
        co_return session;
    }
}

QCoro::Task<void> AppController::startPlayback(MovieItem playItem, bool startPaused, bool forceTranscode,
    PlayStart start, std::optional<bool> initialMute, std::optional<SeriesTrackPreferences> carriedTracks,
    bool resumeQueueItem, bool autoAdvance, std::optional<qint64> switchingFromRuntime, QList<int> remainingVersions)
{
    if (m_shuttingDown || stopIfSleepTimerExpired())
        co_return;
    m_playQueue->cancelEpisodeSuccessors();
    // Opened again before its first picture, as for another quality: the gap
    // between the two streams is not the end of the start.
    if (attemptPlays(playItem.id))
        setStage(PlayAttempt::Stage::Starting);
    Diagnostics::Task task(QStringLiteral("playback_negotiate"),
        { { QStringLiteral("itemId"), playItem.id }, { QStringLiteral("title"), playItem.title },
            { QStringLiteral("type"), playItem.itemType } });
    const QPointer<AppController> guard(this);
    const RequestGeneration::Token generation = m_playbackLoadGeneration.next();
    const bool restartActive = start != PlayStart::Fresh && start != PlayStart::Rejoin;
    if (start == PlayStart::Seek)
        m_seekGeneration = generation;
    const bool parkedSeek = start == PlayStart::Seek && m_player->pauseRequested();
    const auto quiet = asking(m_provider->accountOf(playItem.id));

    if (!forceTranscode)
        m_codecFallbackAttempted = false;
    if (start == PlayStart::Fresh) {
        m_liveReconnects = 0;
        m_retryStart = PlayStart::Fresh;
        if (std::exchange(m_loweredForBuffering, false)) {
            m_quality->setOverride(0, 0);
            emit streamingQualityChanged();
        }
    }
    clearPlaybackRetry();
    if (!m_player->localPlaylist())
        setLastLocalFiles({});
    PlaybackSession session;
    const bool liveChannel = playItem.itemType == QStringLiteral("TvChannel");
    m_retryPositionTicks = liveChannel ? 0 : std::max<qint64>(0, playItem.resumeTicks);
    try {
        if (m_downloads && m_provider->accountOf(playItem.id) == QStringLiteral("spool-downloads")) {
            const bool canStream = m_attempt && !m_attempt->downloadedFrom.isEmpty();
            const QDeadlineTimer deadline(canStream ? 3000 : 10000);
            while (true) {
                const auto available = m_downloads->fileAvailable(playItem.id);
                if (available) {
                    if (!*available)
                        throw std::runtime_error("playback_unavailable");
                    break;
                }
                if (deadline.hasExpired()) {
                    if (canStream)
                        throw std::runtime_error("playback_unavailable");
                    throw std::runtime_error("drive_unresponsive");
                }
                // Back and a later Play invalidate this start even if the
                // operating system never returns from the file check.
                co_await qCoro(m_downloads, &DownloadManager::changed, std::chrono::milliseconds(250));
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
            }
        }
        if (liveChannel) {
            // A channel change lets the playing channel go first: one tuner
            // cannot hold both. A quality change on the same channel shares
            // its stream instead.
            std::function<QCoro::Task<void>()> release;
            if (!restartActive && m_activePlaybackLive)
                release = [this] { return releaseLiveStream(); };
            const StreamChoice liveStreams
                = start == PlayStart::Fresh ? m_player->awaitedTracks() : m_player->wantedStreams();
            std::optional<PlaybackSession> opened
                = co_await m_liveSessions->open(playItem, forceTranscode, liveStreams, std::move(release),
                    [guard, this, generation] { return guard && m_playbackLoadGeneration.isCurrent(generation); });
            if (!opened)
                co_return;
            session = std::move(*opened);
        } else {
            constexpr auto anywhere = std::numeric_limits<qint64>::max();
            if (resumeQueueItem && keepsPlace(playItem.itemType, playItem.runtimeTicks, anywhere)
                && m_itemState->awaitsSource(playItem)) {
                co_await m_itemState->readNow(itemCoveredIds(playItem));
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
                playItem.resumeTicks = m_playQueue->currentItem().resumeTicks;
                playItem.resumeTicks = placeOf(playItem);
                m_activePlaybackItem.resumeTicks = playItem.resumeTicks;
                m_retryPositionTicks = playItem.resumeTicks;
                if (attemptPlays(playItem.id))
                    noteAttemptItem(playItem);
            }
            // Queue and library rows may omit the list of files entirely.
            if (start == PlayStart::Fresh && playItem.mediaSources.isEmpty()
                && (playItem.itemType == QStringLiteral("Movie") || playItem.itemType == QStringLiteral("Episode"))) {
                auto details = m_content->detailItem();
                if (details.id != playItem.id && m_provider->needsVersionDetails(playItem)) {
                    // Keep the unqualified play available even if the catalog stalls.
                    // Once the timer is gone, a late reply only fills the player's menu.
                    QTimer deadline;
                    deadline.setSingleShot(true);
                    deadline.start(2000);
                    const QPointer<QTimer> waiting(&deadline);
                    Async::runScoped(
                        this, m_catalog->fetchItemDetails(playItem.id),
                        [this, waiting, &details, itemId = playItem.id](const MovieItem& reply) {
                            noteDetails(itemId, reply);
                            if (waiting) {
                                details = reply;
                                waiting->start(0);
                            }
                        },
                        [waiting](const std::exception_ptr&) {
                            if (waiting)
                                waiting->start(0);
                        },
                        "playback versions");
                    co_await qCoro(&deadline, &QTimer::timeout);
                    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                        co_return;
                    if (details.id != playItem.id && m_provider->hasVersionChoice(playItem))
                        showToast(tr("The version you chose could not be looked up. The default one plays."));
                }
                if (details.id == playItem.id) {
                    playItem.mediaSources = details.mediaSources;
                    m_activePlaybackItem.mediaSources = details.mediaSources;
                    if (playItem.people.isEmpty())
                        m_playQueue->updatePeople(playItem.id, details.people);
                }
            }
            const SeriesTrackScope scope = m_provider->seriesTrackScope(playItem);
            const SeriesTrackScope asked = attemptPlays(playItem.id) ? m_attempt->series : scope;
            // Another server's copy of the episode the viewer asked for is
            // played the way they watch the series there.
            if (!forceTranscode && !carriedTracks && asked.isValid() && asked != scope) {
                const SeriesTrackPreferences tracks = co_await rememberedTracks(asked);
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
                if (tracks.audio || tracks.subtitle)
                    carriedTracks = tracks;
            }
            SeriesTrackPreferences remembered = carriedTracks.value_or(SeriesTrackPreferences {});
            if (start == PlayStart::Fresh && !carriedTracks && scope.isValid()) {
                remembered = co_await rememberedTracks(scope);
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
            }
            // Choose before looking up language preferences. Stream numbers are file-local.
            QList<int> versions = remainingVersions.isEmpty() ? m_provider->versions(playItem, false, remembered.audio)
                                                              : std::move(remainingVersions);
            const auto firstLength = playItem.mediaSources.isEmpty() ? 0 : playItem.mediaSources.first().runtimeTicks;
            const auto firstRuntime = firstLength > 0 ? firstLength : playItem.runtimeTicks;
            if (inGroup() && !versions.isEmpty()
                && !SourceRanking::sameRuntime(firstRuntime, playItem.mediaSources.at(versions.first()).runtimeTicks))
                versions = m_provider->versions(playItem, true, remembered.audio);
            if (start != PlayStart::Fresh && m_activeMediaSourceId.isEmpty() && playItem.mediaSources.size() > 1) {
                // The source never said which of them runs, so none is named to it.
                playItem.mediaSources.clear();
                versions.clear();
            } else if (start != PlayStart::Fresh) {
                for (int i = 0; i < playItem.mediaSources.size(); ++i)
                    if (playItem.mediaSources.at(i).id == m_activeMediaSourceId)
                        versions = { i };
            }
            for (;;) {
                MovieItem request = playItem;
                qint64 runtime = 0;
                if (!versions.isEmpty()) {
                    request.mediaSources.move(versions.first(), 0);
                    runtime = request.mediaSources.constFirst().runtimeTicks;
                    if (runtime > 0)
                        request.runtimeTicks = runtime;
                }
                if (!inGroup() && start == PlayStart::Fresh)
                    request.resumeTicks = m_provider->startIn(playItem, runtime);
                std::optional<PlaybackSession> resolved;
                try {
                    resolved = co_await resolveWithTracks(
                        request, forceTranscode, start, remembered, autoAdvance, generation);
                } catch (const std::exception&) {
                    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                        co_return;
                    if (start != PlayStart::Fresh || versions.size() < 2 || !fileRefused(std::current_exception()))
                        throw;
                    versions.removeFirst();
                    m_player->forgetAwaitedTracks();
                    setBusy(true, tr("Trying another version…"));
                    continue;
                }
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
                if (!resolved) {
                    playsOn();
                    co_return;
                }
                session = std::move(*resolved);
                remainingVersions = versions.mid(1);
                if (!session.segmentsVariantId.isEmpty() && session.segmentsVariantId != session.mediaSourceId)
                    session.segments.clear();
                if (playItem.mediaSources.size() > 1) {
                    if (session.sourceRuntimeTicks > 0)
                        session.runtimeTicks = session.sourceRuntimeTicks;
                    playItem.runtimeTicks = session.runtimeTicks > 0 ? session.runtimeTicks : request.runtimeTicks;
                    if (!SourceRanking::sameRuntime(firstRuntime, playItem.runtimeTicks)) {
                        if (session.segmentsVariantId.isEmpty())
                            session.segments.clear();
                        session.segmentsProvided = true;
                    }
                    m_activePlaybackItem = playItem;
                }
                if (playItem.resumeTicks != request.resumeTicks) {
                    playItem.resumeTicks = request.resumeTicks;
                    m_activePlaybackItem.resumeTicks = request.resumeTicks;
                    m_retryPositionTicks = request.resumeTicks;
                }
                if (!switchingFromRuntime)
                    break;
                // Map the latest moment in the first copy into the other cut.
                co_await m_settings->applyDeferredTrackDefaults();
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
                if (!m_attempt || !m_attempt->switchingFrom)
                    co_return;
                const auto ticks = m_player->sessionActive() ? playbackPositionTicks(m_player->positionSeconds())
                                                             : m_attempt->switchingFrom->positionTicks;
                const auto position = SourceRanking::mapPosition(ticks, *switchingFromRuntime, playItem.runtimeTicks);
                if (position >= session.timelineOriginTicks) {
                    session.startTimeTicks = m_retryPositionTicks = position;
                    break;
                }
                // A backward seek needs a stream that includes the new position.
                if (position >= playItem.resumeTicks)
                    throw std::runtime_error("playback_unavailable");
                playItem.resumeTicks = position;
            }
        }
    } catch (const std::exception&) {
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
        if (retryWithoutDownload(playItem.id))
            co_return;
        // The channel before this one is already gone; nothing is left to
        // play behind the error.
        if (liveChannel && m_player->liveStreamReleased())
            m_player->stopWithReason(QStringLiteral("live channel failed"));
        throw;
    }
    // Resolving opened the live stream; anything short of playing it closes it.
    LiveSessionClaim liveClaim(m_liveSessions, session);
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        co_return;
    const QPointer<Provider> source
        = session.seriesTrackScope.isValid() ? m_provider->source(session.seriesTrackScope.accountId) : nullptr;
    if (session.seriesTrackScope.isValid() && !carriedTracks) {
        session.seriesTrackPreferences = co_await rememberedTracks(session.seriesTrackScope);
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
    }
    // Another copy of the same title: stream indexes differ between files,
    // languages do not.
    if (carriedTracks) {
        session.switchingSource = true;
        session.seriesTrackPreferences = *carriedTracks;
    }
    if (restartActive) {
        // Stop/navigation during negotiation must not resurrect this stream.
        // So must a track nobody waits for any more.
        if (!m_player->sessionActive() || m_activePlaybackItem.id != playItem.id
            || (start == PlayStart::Tracks && !m_player->awaitedTracks().any())) {
            playsOn();
            co_return;
        }
        // Chosen after the last answer was checked: asked for once this plays.
        StreamChoice awaited = m_player->awaitedTracks();
        StreamChoice latest = m_player->wantedStreams();
        for (const TrackKind kind : { TrackKind::Audio, TrackKind::Subtitle }) {
            if (!awaited.of(kind) && madeForAnother(session, latest, kind))
                m_player->awaitTrack(kind, *latest.of(kind));
        }
        startPaused = m_player->paused();
        // The film ran on while the server answered.
        if (start != PlayStart::Seek && !session.live)
            session.startTimeTicks
                = std::max(session.timelineOriginTicks, playbackPositionTicks(m_player->positionSeconds()));
        m_retryPositionTicks = session.startTimeTicks;
    }
    const StreamChoice streams = start == PlayStart::Fresh ? StreamChoice {} : m_player->wantedStreams();
    const std::vector<PlaybackQueueItem> queue = m_playQueue->nowPlayingQueue();
    if (forceTranscode) {
        PlaybackFailurePolicy::prepareFallbackSession(session, queue, streams);
    } else {
        session.nowPlayingQueue = queue;
        // A restart that is not a codec fallback - a quality change - still has
        // to land on the tracks the viewer had chosen.
        session.restore(streams);
    }
    if (!restartActive && !forceTranscode && !switchingFromRuntime) {
        co_await m_settings->applyDeferredTrackDefaults();
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
    }
    session.repeatMode = inGroup() ? QString() : m_playQueue->repeatMode();
    session.shuffled = m_playQueue->shuffled();
    session.listId = m_playQueue->listId();
    session.albumInOrder = m_playQueue->albumInOrder();
    m_remainingVersions = std::move(remainingVersions);
    m_activeMediaSourceId = session.mediaSourceId;
    m_activeSourceBitrate = session.sourceBitrate;
    m_activeSourceHeight = session.sourceHeight;
    m_activeSourceWidth = session.sourceWidth;
    m_activePlayMethod = session.playMethod;
    // Both file delays survive a quality change and follow episodes of the same
    // series until playback stops. At EOF the player closes before the next start.
    const bool keepDelays = restartActive || (start == PlayStart::Rejoin && m_player->playbackItemId() == playItem.id)
        || ((m_player->sessionActive() || (m_attempt && m_attempt->afterEnd))
            && m_player->playbackItemId() == m_historyPlaybackItem.id && playItem.itemType == QStringLiteral("Episode")
            && !playItem.seriesId.isEmpty() && playItem.seriesId == m_historyPlaybackItem.seriesId);
    const int fileAudioDelayMs = keepDelays ? m_player->fileAudioDelayMs() : 0;
    const int subtitleDelayMs = keepDelays ? m_player->subtitleDelayMs() : 0;
    // Network replies may run before the timer event after a blocked loop.
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation) || stopIfSleepTimerExpired())
        co_return;
    if (m_playbackStopPolicy.playbackStarting(playItem.id.toStdString()))
        emit sleepTimerChanged();
    setBusy(false);
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        co_return;
    if (session.seriesTrackScope.isValid()
        && (!source || m_provider->source(session.seriesTrackScope.accountId) != source
            || m_provider->accountOf(session.itemId) != session.seriesTrackScope.accountId)) {
        setPlaybackRetrying(false);
        endAttempt();
        co_return;
    }
    m_settings->preparePlayback(m_provider->accountOf(session.itemId));
    session.initialMute = initialMute;
    session.autoAdvance = autoAdvance;
    session.played = playItem.played;
    session.datePlayed = playItem.datePlayed;
    m_activePlaybackLive = session.live;
    if (session.live)
        m_retryPositionTicks = 0;
    m_liveTv->notePlaying(playItem);
    liveClaim.handOff();
    m_retryStart = PlayStart::Rejoin;
    const bool starting = attemptPlays(playItem.id);
    m_openingReplaced = false;
    if (switchingFromRuntime && m_attempt && m_attempt->switchingFrom) {
        startPaused = m_player->sessionActive() ? m_player->pauseRequested() : m_attempt->switchingFrom->paused;
        m_attempt->switchingFrom.reset();
    }
    m_player->play(session, startPaused, start != PlayStart::Fresh, parkedSeek);
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        co_return;
    // A new Play can replace audio without changing the player's visibility.
    // Keep queue steps and retries in the bar.
    if (m_playerMinimized && m_player->sessionActive() && m_attempt
        && (m_attempt->justPressed() || (m_attempt->remoteList && start == PlayStart::Fresh)))
        emit expandPlayerRequested();
    if (!m_player->sessionActive() && !m_player->errorText().isEmpty()) {
        // Unless the player has said so already.
        if (!starting || attemptPlays(playItem.id))
            streamFailed(m_player->errorText());
        co_return;
    }
    if (attemptPlays(playItem.id))
        setStage(PlayAttempt::Stage::Opening);
    m_playingAccountId = m_provider->accountOf(session.itemId);
    emit playbackSourcesChanged();
    m_historyPlaybackAccount = m_playingAccountId;
    m_historyPlaybackItem = playItem;
    m_outbox->begin(m_downloads ? m_downloads->originItemIds(playItem.id) : QStringList {});
    if (keepDelays) {
        m_player->setFileAudioDelayMs(fileAudioDelayMs);
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
        m_player->setSubtitleDelayMs(subtitleDelayMs);
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
    }

    // A provider can return the skip markers with the stream, including
    // an empty list when there are none. Only ask if it omitted the list.
    if (session.segmentsProvided)
        co_return;
    const QString itemId = playItem.id;
    Async::runScoped(
        this, m_playback->fetchMediaSegments(itemId),
        [this, itemId, generation](const std::vector<MediaSegment>& segments) {
            if (m_playbackLoadGeneration.isCurrent(generation) && m_player && !segments.empty())
                m_player->setMediaSegments(itemId, segments);
        },
        [](const std::exception_ptr&) { qInfo("app: media segments unavailable"); });
}

void AppController::onMemoryPressure(const QString& level)
{
    const QString normalized = level.trimmed().toLower();
    if (normalized != QStringLiteral("low") && normalized != QStringLiteral("critical")) {
        return;
    }

    const bool aggressive = normalized == QStringLiteral("critical");
    qInfo() << "memory pressure:" << normalized << "aggressive=" << aggressive;
    m_player->releaseStreamingMemory();
    if (m_artwork)
        m_artwork->releaseMemory(aggressive);
    emit releasePreviewMemory();
    QPixmapCache::clear();
    if (aggressive)
        emit aggressiveMemoryPressure();
#if defined(__GLIBC__)
    QThreadPool::globalInstance()->start(trimHeap);
#endif
}

void AppController::shutdown(bool windowClosed)
{
    Diagnostics::Phase phase(QStringLiteral("shutdown"), QStringLiteral("app_controller_shutdown"));
    if (m_shuttingDown)
        return;
    m_shuttingDown = true;
    m_player->reporter()->prepareForShutdown();
    appendShuffledPages();
    cancelListPages();
    // Closing the window still counts as an explicit stop. Its report must
    // see that this is the last chance to save.
    if (windowClosed)
        stopPlayback();
    m_settings->flushLevels();
    qInfo() << "app: shutdown requested";
    m_playQueue->flushPersistence();
    m_playQueue->setPersistenceEnabled(false);
    cancelSleepTimer();
    // Before the player stops, so that the others do not wait for this member.
    m_group->leaveGroup();
    m_player->prepareForShutdown();
    m_outbox->finishSaving(); // A stop may already have been in flight.
    m_prefetch->stop();
    m_libraryRetry.stop();
    m_provider->shutdown();
    m_player->teardownMpv(MpvCore::Retirement::SkipTrim);
}

void AppController::finishReports(int timeoutMs)
{
    const auto busy = [this] {
        return m_player->reporter()->stopInFlight() || m_itemState->writesPending() || m_group->leaveInFlight();
    };
    if (!busy())
        return;
    QEventLoop loop;
    QTimer poll;
    connect(&poll, &QTimer::timeout, &loop, [&] {
        if (!busy())
            loop.quit();
    });
    poll.start(10);
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    loop.exec(QEventLoop::ExcludeUserInputEvents);
}

void AppController::clearError()
{
    setErrorText({});
}

void AppController::clearLogs()
{
    emit clearLogsRequested();
    showToast(tr("Logs cleared."));
}
// The export dialog says how the file leaves the device; this is the file.
QString AppController::diagnosticsPreview() const
{
    return Diagnostics::supportReportPreview();
}

QString AppController::saveDiagnosticsReport()
{
    const QString path = Diagnostics::saveSupportReport();
    if (path.isEmpty()) {
        showErrorToast(tr("Could not save diagnostics."));
        return {};
    }
#if defined(SPOOL_ANDROID) || (defined(Q_OS_IOS) && !defined(Q_OS_TVOS))
    emit diagnosticsReportSaved(path);
#else
    showToast(tr("Diagnostics saved."));
#endif
    return path;
}

void AppController::setBusy(bool busy, const QString& busyText)
{
    if (m_busy == busy && m_busyText == busyText)
        return;
    m_busy = busy;
    if (!busy)
        m_seekGeneration = 0;
    m_busyText = busyText;
    emit busyChanged();
}

void AppController::setErrorText(const QString& errorText)
{
    const QString message = Diagnostics::userError(errorText);
    if (m_errorText == message)
        return;
    m_errorText = message;
    emit errorTextChanged();
}

void AppController::setStartupError(const QString& message)
{
    const QString resolved = message.trimmed().isEmpty() ? tr("Spool couldn’t open its storage. Restart Spool; if it "
                                                              "keeps failing, check free space and folder permissions.")
                                                         : message.trimmed();
    if (m_startupError == resolved)
        return;
    m_startupError = resolved;
    setBusy(false);
    emit startupErrorChanged();
}

void AppController::quitWithFailure()
{
    QCoreApplication::exit(1);
}

void AppController::showToast(const QString& message, bool isError)
{
    if (message == StorageSpace::FullNotice) {
        if (std::exchange(m_storageNotice, std::max(m_storageNotice, StorageNotice::Shown)) == StorageNotice::None)
            emit storageNotice(message, true);
        m_storageCheck.start();
    } else if (!message.trimmed().isEmpty()) {
        emit toastMessage(message, isError);
    }
}

void AppController::checkStorage()
{
    if (StorageSpace::isFull(persistentDataRoot())) {
        showToast(StorageSpace::FullNotice);
    } else {
        if (m_storageNotice == StorageNotice::Shown && m_database->unsavedReason().isEmpty()) {
            m_storageNotice = StorageNotice::Withdrawn;
            emit storageNotice(StorageSpace::FullNotice, false);
        }
        if (m_player->sessionActive())
            m_storageCheck.start();
        else
            m_storageCheck.stop();
    }
}

void AppController::showErrorToast(const QString& message)
{
    showToast(message, true);
}

void AppController::showPageErrorToast(const QString& message)
{
    if (!message.trimmed().isEmpty())
        emit pageErrorToast(message);
}

void AppController::showFailure(const QString& detail, UserErrorFormatter::Context context)
{
    showErrorToast(Diagnostics::userError(detail, context));
}

void AppController::showPageFailure(const QString& detail, UserErrorFormatter::Context context)
{
    showPageErrorToast(Diagnostics::userError(detail, context));
}

// The way the playing item was opened anew failed: another quality, a seek
// outside its stream. It is not a start, and may not even stop what plays.
void AppController::restartFailed(const std::exception_ptr& error)
{
    // Nothing is left to go on with.
    if (m_player->conversionEnded()) {
        m_player->stopWithReason(QStringLiteral("conversion ended"));
        return startFailed(error);
    }
    showPlaybackFailure(Diagnostics::userError(exceptionMessage(error), UserErrorFormatter::Context::Playback));
    playsOn();
}

// What plays goes on with the stream it has: a start that had not shown its
// first picture, and a track chosen while something else was asked for.
void AppController::playsOn()
{
    setBusy(false);
    if (attemptPlays(m_activePlaybackItem.id) && m_player->sessionActive())
        setStage(PlayAttempt::Stage::Opening);
    noteFirstPicture();
    restartForTracks();
}

void AppController::clearPlaybackWait()
{
    // Nothing plays here, so the group must not wait for this member.
    if (!m_player->sessionActive())
        m_group->stopFollowing();
    // Another channel press is gathering, and has the screen.
    if (!m_changingChannel || !m_liveTv->stepping())
        setPlaybackTransition(false);
    setPlaybackRetrying(false);
    setBusy(false);
}

void AppController::showPlaybackFailure(const QString& message)
{
    clearPlaybackWait();
    if (m_player->sessionActive() && m_player->playbackItemId() == m_activePlaybackItem.id) {
        // Renegotiation left the current stream intact. A failed renderer
        // already owns its message and retry button.
        m_retryStart = PlayStart::Rejoin;
        if (m_player->errorText().isEmpty())
            showErrorToast(message);
        return;
    }
    m_player->reportStartFailure(message);
    offerPlaybackRetry(message);
}

void AppController::showProblem(const QString& message, bool background)
{
    QElapsedTimer now;
    now.start();
    if (!message.trimmed().isEmpty()
        && (!background || m_problemCooldown.shouldShow(message, now.msecsSinceReference())))
        showErrorToast(message);
}

bool AppController::hasUnansweredSource() const
{
    // One with no library has answered as well: the downloads often have none.
    const auto sources = m_provider->sources();
    return !m_unansweredAccounts || std::any_of(sources.cbegin(), sources.cend(), [this](const Provider *source) {
        return m_unansweredAccounts->contains(source->id());
    });
}

void AppController::loadLibraries(bool retry)
{
    m_libraryRetry.stop();
    if (!retry) {
        m_libraryRetries = 0;
        m_prefetch->stop();
        m_librariesLoading = true;
        m_home->setLibrariesLoading(true);
    }
    const RequestGeneration::Token generation = m_libraryListGeneration.next();
    std::function<void(const SourceHub::LibraryListing&)> partial;
    if (!retry) {
        partial = [this, guard = QPointer(this), generation](const SourceHub::LibraryListing& listing) {
            if (!guard || !m_libraryListGeneration.isCurrent(generation))
                return;
            m_libraries.setLibraries(listing.libraries);
            m_home->publishLibraries(m_libraries.libraries(), listing.unansweredAccounts(), false);
        };
    }
    Async::runLatest(
        this, m_provider->fetchLibraryListing(m_libraries.libraries(), m_unconfirmedEmptyAccounts, std::move(partial)),
        m_libraryListGeneration, generation,
        [this, retry](const SourceHub::LibraryListing& listing) {
            const bool answersChanged
                = std::exchange(m_unansweredAccounts, listing.unansweredAccounts()) != listing.unansweredAccounts();
            m_unconfirmedEmptyAccounts = listing.unconfirmedEmptyAccounts;
            const std::vector<LibraryItem> previous = m_libraries.libraries();
            m_libraries.setLibraries(listing.libraries);
            if (!retry)
                m_librariesLoading = false;
            if (!retry || answersChanged || m_libraries.libraries() != previous)
                m_home->publishLibraries(m_libraries.libraries(), listing.unansweredAccounts());
            if (listing.complete()) {
                m_libraryRetries = 0;
                return;
            }
            // A server that failed once, even on a slow start, answers later;
            // waiting for the next visit to Home would leave its libraries out.
            m_libraryRetry.start(std::min(2000 << std::min(m_libraryRetries, 5), 60000));
            ++m_libraryRetries;
        },
        [this, retry](const std::exception_ptr& error) {
            if (retry)
                return;
            m_librariesLoading = false;
            m_unansweredAccounts.reset();
            m_home->setLibrariesLoading(false);
            setErrorText(exceptionMessage(error));
        });
}

void AppController::loadLibraryFilterOptions(const LibraryItem& library, bool deferBrowse)
{
    if (!m_catalog->signedIn() || library.id.isEmpty())
        return;

    const auto generation = m_libraryFilterOptionsGeneration.next();
    const auto loadGeneration = m_libraryLoadGeneration.current();
    const auto applyOptions = [this, libraryId = library.id, deferBrowse, loadGeneration](const QVariantMap& options) {
        if (libraryId != m_browse->libraryId())
            return;
        m_browse->setFilterOptions(options);
        if ((deferBrowse && m_libraryLoadGeneration.isCurrent(loadGeneration))
            || planLibraryQuery(m_browse->listingQuery(), options) != m_libraryQueryPlan)
            beginBrowse();
    };
    Async::runLatest(this, m_catalog->fetchLibraryFilterOptions(library.id, library.collectionType),
        m_libraryFilterOptionsGeneration, generation, applyOptions, [applyOptions](const std::exception_ptr&) {
            qWarning("library filters: failed");
            applyOptions({});
        });
}

QCoro::Task<AppController::BrowsePageResult> AppController::fetchCurrentBrowsePage(BrowseDescriptor descriptor,
    LibraryQueryPlan plan, int startIndex, int sourceOffset, std::optional<QString> cursor,
    RequestGeneration::Token generation)
{
    if (plan.localFilters.isEmpty()) {
        co_return BrowsePageResult { co_await m_catalog->fetchBrowsePage(
            descriptor, startIndex, kLibraryPageSize, std::move(plan.providerQuery), std::move(cursor), BrowseScope) };
    }

    // A residual predicate applies to the entire server listing, not just
    // one page. Consume its cursor until there is something to display or
    // the source is exhausted. Filtered rows have no server offsets or total.
    QPointer<AppController> guard(this);
    QSet<QString> seen;
    if (cursor)
        seen.insert(*cursor);
    while (true) {
        auto page = co_await m_catalog->fetchBrowsePage(
            descriptor, sourceOffset, kLibraryPageSize, plan.providerQuery, cursor, BrowseScope);
        if (!guard || !guard->m_libraryLoadGeneration.isCurrent(generation))
            co_return BrowsePageResult {};
        // Check the source page before local filtering discards its total.
        if (!cursor && missingFirstPage(page))
            throw std::runtime_error("invalid_pagination");
        sourceOffset += static_cast<int>(page.items.size());
        if (!page.exhausted) {
            if (!page.nextCursor || page.nextCursor->isEmpty() || seen.contains(*page.nextCursor))
                throw std::runtime_error("invalid_pagination");
            seen.insert(*page.nextCursor);
        }
        std::erase_if(
            page.items, [&](const MovieItem& item) { return !matchesLibraryFilters(item, plan.localFilters); });
        if (page.exhausted || !page.items.empty()) {
            page.startIndex = startIndex;
            page.totalRecordCount = 0;
            page.seekable = false;
            co_return BrowsePageResult { std::move(page), sourceOffset };
        }
        cursor = std::move(page.nextCursor);
    }
}

void AppController::showCurrentItemsPage(const PagedMovieItems& page, const QString& cacheKey, bool append)
{
    try {
        m_browse->setPage(page, cacheKey, append);
    } catch (const std::exception& error) {
        const QString message = Diagnostics::userError(QString::fromUtf8(error.what()));
        if (append || !m_browse->failLoad(message))
            showPageErrorToast(message);
        return;
    }
    // Keep the warm cache in sync with what the user just saw so the next
    // open of this library can skip the refresh while the data is fresh.
    if (!append && page.startIndex == 0 && m_prefetch && m_libraryQueryPlan.localFilters.isEmpty())
        m_prefetch->storePage(cacheKey, page);
}

void AppController::beginBrowse(BrowseLoad mode)
{
    const BrowseDescriptor descriptor = m_browse->descriptor();
    if (!descriptor.isValid() || !m_catalog->signedIn())
        return;

    const RequestGeneration::Token generation = m_libraryLoadGeneration.next();
    m_catalog->cancelRequests(BrowseScope);
    const QVariantMap query = descriptor.kind == BrowseKind::Library ? m_browse->listingQuery() : QVariantMap {};
    m_libraryQueryPlan = planLibraryQuery(query, m_browse->providerFilterOptions());
    m_librarySourceOffset = 0;
    QString cacheKey = descriptor.cacheKey(query);
    if (descriptor.kind == BrowseKind::Library) {
        LibraryItem library;
        library.id = m_browse->libraryId();
        library.collectionType = m_browse->libraryCollectionType();
        cacheKey = libraryCacheKey(library, query);
    }

    if (mode == BrowseLoad::Refresh)
        m_browse->beginRefresh();
    else
        m_browse->resetPaging(cacheKey);
    m_prefetch->stop();
    if (m_artwork)
        m_artwork->cancelPrefetches();
    if (mode == BrowseLoad::UseCache) {
        const int cachedCount = m_browse->applyCachedPage(cacheKey);
        m_browse->setLoadingMore(true);
        if (cachedCount > 0) {
            const qint64 ageMs = m_prefetch ? m_prefetch->pageAgeMs(cacheKey) : -1;
            if (ageMs >= 0 && ageMs < kFreshLibraryCacheMs) {
                qInfo() << "library open: cache fresh, skipping refresh" << descriptor.id << cachedCount
                        << "age_ms=" << ageMs;
                m_browse->setLoadingMore(false);
                return;
            }
            qInfo() << "library open: showing cached page while refreshing" << descriptor.id << cachedCount;
        }
    } else if (mode == BrowseLoad::Reset) {
        m_browse->clear();
        m_browse->setLoadingMore(true);
    }

    m_firstPageLoad = generation;
    m_refreshBrowseAgain = false;
    const auto loaded = [this] {
        m_firstPageLoad.reset();
        if (std::exchange(m_refreshBrowseAgain, false))
            m_browse->noteContentChanged();
    };
    Async::runLatest(
        this, fetchCurrentBrowsePage(descriptor, m_libraryQueryPlan, 0, 0, std::nullopt, generation),
        m_libraryLoadGeneration, generation,
        [this, cacheKey, loaded](const BrowsePageResult& result) {
            m_pageReadAtMs = QDateTime::currentMSecsSinceEpoch();
            m_librarySourceOffset = result.nextSourceOffset;
            showCurrentItemsPage(result.page, cacheKey, false);
            loaded();
        },
        [this, loaded](const std::exception_ptr& error) {
            const QString message = Diagnostics::userError(exceptionMessage(error));
            if (!m_browse->failLoad(message))
                showPageErrorToast(message);
            loaded();
        });
}

void AppController::refreshBrowse()
{
    if (auto *search = m_browse->gridSearch())
        return search->submit();
    const QString libraryId = m_browse->libraryId();
    const BrowseDescriptor descriptor = m_browse->descriptor();
    // A different server may have returned first. Keep the open page until
    // its own account can refresh it.
    const QString owner = descriptor.id.isEmpty() ? descriptor.accountId : m_provider->ownerOf(descriptor.id);
    if (!owner.isEmpty() && m_provider->accountEnabled(owner) && !m_provider->source(owner))
        return;
    // Rows stay up while their replacements load, unless what they came from is gone.
    const bool available = libraryId.isEmpty() ? m_provider->source(owner) != nullptr
                                               : !m_libraries.libraryById(libraryId).id.isEmpty()
            || (m_librariesLoading && m_provider->source(m_provider->accountOf(libraryId)));
    beginBrowse(available ? BrowseLoad::Refresh : BrowseLoad::Reset);
}

QVariantMap AppController::browsePlace() const
{
    const BrowseDescriptor descriptor = m_browse->descriptor();
    const auto *search = m_browse->gridSearch();
    if (!descriptor.isValid() && !search)
        return {};
    return { { QStringLiteral("browseKind"), m_browse->viewKind() },
        { QStringLiteral("browseId"), search ? search->query() : descriptor.id },
        { QStringLiteral("browseName"), m_browse->title() },
        { QStringLiteral("browseCollection"), m_browse->libraryCollectionType() },
        { QStringLiteral("browseAccount"), descriptor.accountId }, { QStringLiteral("browseSeed"), m_browse->seed() },
        { QStringLiteral("browseVisit"), m_browse->visit() } };
}

bool AppController::returnToBrowse(const QVariantMap& place)
{
    const QString kind = place.value(QStringLiteral("browseKind")).toString();
    const QString id = place.value(QStringLiteral("browseId")).toString();
    const QString name = place.value(QStringLiteral("browseName")).toString();
    const QString collectionType = place.value(QStringLiteral("browseCollection")).toString();
    const QString accountId = place.value(QStringLiteral("browseAccount")).toString();
    if (kind.isEmpty() || place.value(QStringLiteral("browseVisit")).toInt() == m_browse->visit())
        return false;
    if (kind == QStringLiteral("library"))
        return openLibraryById(id, place.value(QStringLiteral("browseSeed")).toString());
    if (kind == QStringLiteral("genre") || kind == QStringLiteral("studio")) {
        m_browse->enterNamedCollection(kind, name, collectionType, accountId);
        beginBrowse();
        return true;
    }
    if (kind == QStringLiteral("search")) {
        openSearchKind(id, collectionType, name);
        return true;
    }
    static const QHash<QString, QString> containers { { QStringLiteral("playlist"), QStringLiteral("Playlist") },
        { QStringLiteral("boxset"), QStringLiteral("BoxSet") }, { QStringLiteral("folder"), QStringLiteral("Folder") },
        { QStringLiteral("artist"), QStringLiteral("MusicArtist") } };
    MovieItem container;
    container.id = id;
    container.title = name;
    container.itemType = containers.value(kind);
    if (id.isEmpty() || !m_browse->enterItem(container))
        return false;
    beginBrowse();
    return true;
}

void AppController::openNamedCollection(
    const QString& kind, const QString& value, const QString& collectionType, const QString& itemId)
{
    const QString name = value.trimmed();
    if (name.isEmpty() || (kind != QStringLiteral("genre") && kind != QStringLiteral("studio")))
        return;
    m_browse->enterNamedCollection(kind, name, collectionType, m_provider->ownerOf(itemId));
    beginBrowse();
}

void AppController::openSearchKind(const QString& query, const QString& kind, const QString& title)
{
    const QString trimmed = query.trimmed();
    if (trimmed.isEmpty() || kind.isEmpty())
        return;
    m_libraryLoadGeneration.invalidate();
    m_catalog->cancelRequests(BrowseScope);
    m_browse->enterSearch(m_provider->search(), trimmed, kind, title);
}

QString AppController::connectionSpeedDescription() const
{
    return m_provider->speedTestDescription();
}

void AppController::refreshConnectionSpeed()
{
    m_provider->refreshSpeedTests();
}

AppController::SourceAnalysis AppController::typedSourceAnalysis() const
{
    SourceAnalysis analysis { m_activeSourceBitrate, m_activeSourceWidth, m_activeSourceHeight,
        std::max(m_activeSourceHeight, m_activeSourceWidth * 9 / 16) };
    const bool needsResolution = analysis.width <= 0 && analysis.height <= 0;
    if (analysis.bitrate > 0 && !needsResolution)
        return analysis;

    // Resolved original-source dimensions take precedence over cached item
    // metadata. Never infer the original from the player's transcoded output.
    for (const MediaSourceInfo& source : m_activePlaybackItem.mediaSources) {
        if (!m_activeMediaSourceId.isEmpty() && source.id != m_activeMediaSourceId)
            continue;
        if (analysis.bitrate <= 0)
            analysis.bitrate = source.bitRate;
        if (needsResolution) {
            for (const MediaStreamInfo& stream : source.streams) {
                if (stream.type != QStringLiteral("Video"))
                    continue;
                const int qualityHeight = std::max(stream.height, stream.width * 9 / 16);
                if (qualityHeight > analysis.qualityHeight) {
                    analysis.width = stream.width;
                    analysis.height = stream.height;
                    analysis.qualityHeight = qualityHeight;
                }
            }
        }
        break;
    }
    return analysis;
}

QVariantMap AppController::streamingQualitySource() const
{
    // The last negotiation's source outlives its session (and a failed play
    // never replaces it): only a running session has a source.
    const bool active = m_player->sessionActive();
    const SourceAnalysis source = active ? typedSourceAnalysis() : SourceAnalysis {};
    return {
        { QStringLiteral("active"), active },
        { QStringLiteral("sourceId"), active ? m_activeMediaSourceId : QString() },
        { QStringLiteral("bitrate"), source.bitrate },
        { QStringLiteral("width"), source.width },
        { QStringLiteral("height"), source.height },
        { QStringLiteral("qualityHeight"), source.qualityHeight },
        { QStringLiteral("resolution"), StreamQualityControl::describeResolution(source.qualityHeight) },
        { QStringLiteral("playMethod"), active ? m_activePlayMethod : QString() },
    };
}

QVariantList AppController::streamingQualityOptions() const
{
    const qint64 override = m_quality ? m_quality->bitrateOverride() : m_genericBitrateOverride;
    const int heightOverride = m_quality ? m_quality->heightOverride() : m_genericHeightOverride;
    QVariantList options;
    options.push_back(QVariantMap {
        { QStringLiteral("label"), tr("Auto") },
        { QStringLiteral("detail"), m_quality ? m_quality->autoDescription() : tr("Direct Play") },
        { QStringLiteral("bitrate"), 0 },
        { QStringLiteral("height"), 0 },
        { QStringLiteral("selected"), override <= 0 && heightOverride <= 0 },
    });

    const SourceAnalysis source = typedSourceAnalysis();
    const qint64 sourceBitrate = source.bitrate;
    const int sourceHeight = source.qualityHeight;

    options.push_back(QVariantMap {
        { QStringLiteral("label"), tr("Original") },
        { QStringLiteral("detail"),
            sourceBitrate > 0 ? StreamQualityControl::formatBitrate(sourceBitrate) : QString() },
        { QStringLiteral("bitrate"), 1'000'000'000LL },
        { QStringLiteral("height"), std::max(4320, sourceHeight) },
        { QStringLiteral("selected"), override == 1'000'000'000LL && heightOverride == std::max(4320, sourceHeight) },
    });

    std::vector<StreamQualityControl::Rung> rungs;
    if (m_quality)
        rungs = m_quality->ladder(sourceBitrate, sourceHeight);
    if (rungs.empty())
        rungs = StreamQualityControl::defaultLadder(sourceBitrate, sourceHeight);

    for (const StreamQualityControl::Rung& rung : rungs) {
        options.push_back(QVariantMap {
            { QStringLiteral("label"), rung.label },
            { QStringLiteral("detail"), QString() },
            { QStringLiteral("bitrate"), rung.bitrate },
            { QStringLiteral("height"), rung.height },
            { QStringLiteral("selected"),
                override == rung.bitrate && (heightOverride == 0 || heightOverride == rung.height) },
        });
    }
    return options;
}

bool AppController::restorePreviousQuality()
{
    if (m_qualityFallbackBitrate < 0)
        return false;
    const auto bitrate = std::exchange(m_qualityFallbackBitrate, -1);
    const auto height = std::exchange(m_qualityFallbackHeight, 0);
    if (m_quality)
        m_quality->setOverride(bitrate, height);
    else {
        m_genericBitrateOverride = bitrate;
        m_genericHeightOverride = height;
    }
    emit streamingQualityChanged();
    return true;
}

void AppController::selectStreamingQuality(qint64 bitrate, int height)
{
    m_loweredForBuffering = false;
    const qint64 previousBitrate = m_quality ? m_quality->bitrateOverride() : m_genericBitrateOverride;
    const int previousHeight = m_quality ? m_quality->heightOverride() : m_genericHeightOverride;
    if (previousBitrate == bitrate && previousHeight == height)
        return;
    if (m_quality)
        m_quality->setOverride(bitrate, height);
    else {
        m_genericBitrateOverride = bitrate;
        m_genericHeightOverride = height;
    }
    emit streamingQualityChanged();

    // The source chose direct play or transcoding against the ceiling it was
    // given when the stream was resolved, so a new ceiling only takes effect
    // through a fresh resolution. Resume where the viewer was, asking for the
    // audio and subtitle tracks they had selected. A title that did not open
    // is not what plays.
    if (replacing() || !m_player->sessionActive() || m_activePlaybackItem.id.isEmpty()
        || m_player->playbackItemId() != m_activePlaybackItem.id)
        return;
    const qint64 positionTicks = playbackPositionTicks(m_player->positionSeconds());
    const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
    m_qualityFallbackBitrate = previousBitrate;
    m_qualityFallbackHeight = previousHeight;
    // Resolving again is a network round trip. Leaving the old core up for it
    // keeps the picture on screen until the replacement is ready to start;
    // play() still tears it down synchronously before the new one begins.
    setBusy(true, tr("Changing quality…"));
    Async::runScoped(
        this, startPlayback(resumeItem, false, false, PlayStart::Replace), []() {},
        [this](const std::exception_ptr& error) {
            restorePreviousQuality();
            restartFailed(error);
        },
        "playback quality change");
}

void AppController::awaitOrSelectTrack(TrackKind kind, int streamIndex)
{
    // Meant for the film that is about to play, not the one it replaces.
    if (beforeOpening()
        && (replacing() || !m_player->sessionActive() || m_player->playbackItemId() != m_activePlaybackItem.id))
        m_player->awaitTrack(kind, streamIndex);
    else if (kind == TrackKind::Audio)
        m_player->selectAudioStreamIndex(streamIndex);
    else
        m_player->selectSubtitleStreamIndex(streamIndex);
}

void AppController::restartForTracks()
{
    const StreamChoice awaited = m_player->awaitedTracks();
    if (!awaited.any() || !m_player->sessionActive())
        return;
    if (replacing() || m_player->playbackItemId() != m_activePlaybackItem.id) {
        // Another film is on its way; these are not its tracks.
        m_player->forgetAwaitedTracks();
        return;
    }
    // The answer under way is checked against what is awaited before it plays.
    if (m_busy)
        return;
    const MovieItem resumeItem
        = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, playbackPositionTicks(m_player->positionSeconds()));
    setBusy(true, awaited.audio ? tr("Changing audio…") : tr("Changing subtitles…"));
    Async::runScoped(
        this, startPlayback(resumeItem, false, false, PlayStart::Tracks), []() {},
        [this](const std::exception_ptr& error) {
            // The stream without it still plays, and the track can be tried again.
            m_player->forgetAwaitedTracks();
            restartFailed(
                refusesTracks(error) ? std::make_exception_ptr(std::runtime_error(kTrackUnavailable)) : error);
        },
        "playback track change");
}

void AppController::handlePlaybackStopped(const QString& itemId, qint64 positionTicks, bool watched, bool reachedEnd,
    quint64 reportId, bool autoAdvanceAllowed)
{
    qInfo() << "app: playback stopped" << itemId << positionTicks << watched << reachedEnd;
    // The new lookup can own m_activePlaybackItem while the old title is still playing.
    const MovieItem& stopped = m_historyPlaybackItem.id == itemId ? m_historyPlaybackItem : m_activePlaybackItem;
    const MovieItem successor
        = watched && itemId == stopped.id ? m_playQueue->nextUnplayedEpisode(stopped) : MovieItem {};
    m_itemState->recordPlaybackStopped(stopped, itemId, positionTicks, watched, successor, reportId);
    if (reachedEnd && m_attempt && m_attempt->switchingFrom && m_attempt->switchingFrom->itemId == itemId) {
        cancelPendingPlaybackRequests();
        return;
    }
    if (itemId == m_activePlaybackItem.id && !m_activePlaybackLive && positionTicks > 0)
        m_retryPositionTicks = watched ? 0 : positionTicks;
    if (!reachedEnd || m_activePlaybackItem.id != itemId || beforeOpening()) {
        setPlaybackTransition(false);
        return;
    }
    if (inGroup()) {
        // Keep minimized audio while the server chooses the next entry.
        setPlaybackTransition(m_playerMinimized && autoAdvanceAllowed && !m_group->endsQueue(itemId));
        return;
    }
    if (stopIfSleepTimerExpired())
        return;
    if (m_playbackStopPolicy.takeCompleted(m_activePlaybackItem.id.toStdString())) {
        emit sleepTimerChanged();
        stopPlayback();
        return;
    }
    const bool repeatCurrent = m_playQueue->repeatMode() == QStringLiteral("RepeatOne");
    if (!mayAdvanceAtEnd(autoAdvanceAllowed)) {
        setPlaybackTransition(false);
        return;
    }
    const bool continueQueue = m_playQueue->advanceAfterCompletion();
    if (continueQueue) {
        playQueueStep(repeatCurrent, !repeatCurrent, true);
    } else if (m_listInGroup == false) {
        m_listStep = PendingListStep { PlayAttempt::Asker::Queue, true, true };
        setPlaybackTransition(true);
    } else {
        advanceBeyondQueue();
    }
}

void AppController::advanceBeyondQueue()
{
    const QString itemId = m_activePlaybackItem.id;
    if (beginAttempt({ .asker = PlayAttempt::Asker::Queue,
            .itemId = itemId,
            .local = true,
            .autoAdvance = true,
            .afterEnd = true,
            .run = [this, ended = m_activePlaybackItem] { playEpisodeWithContext(ended, 1); } })) {
        setPlaybackTransition(true);
        m_playQueue->enqueueEpisodeSuccessors(m_activePlaybackItem, asking(m_provider->accountOf(itemId)));
    }
}

bool AppController::mayAdvanceAtEnd(bool autoAdvanceAllowed) const
{
    if (m_playQueue->repeatMode() == QStringLiteral("RepeatOne")
        || m_activePlaybackItem.itemType != QStringLiteral("Episode"))
        return true;
    if (!autoAdvanceAllowed || !m_upNextPolicy.allowsEpisodeAdvanceAtEnd())
        return false;
    const MovieItem next = m_playQueue->itemAt(m_playQueue->advanceIndex());
    return autoAdvanceEpisodes() || (!next.id.isEmpty() && next.itemType != QStringLiteral("Episode"));
}

bool AppController::advancesAfterEnd(const QString& itemId, bool autoAdvanceAllowed) const
{
    const auto stop = m_playbackStopPolicy.mode();
    const bool stopping = stop == PlaybackStopPolicy::Mode::AfterCurrent
        || (stop == PlaybackStopPolicy::Mode::Timed && sleepTimerRemainingSeconds() == 0);
    return !m_shuttingDown && m_activePlaybackItem.id == itemId && !beforeOpening() && !inGroup() && !stopping
        && m_playQueue->repeatMode() != QStringLiteral("RepeatOne") && m_playQueue->advanceIndex() >= 0
        && mayAdvanceAtEnd(autoAdvanceAllowed);
}

void AppController::setPlaybackTransition(bool transition)
{
    if (m_playbackTransition == transition)
        return;
    m_playbackTransition = transition;
    if (!transition && std::exchange(m_changingChannel, false))
        emit changingChannelChanged();
    if (transition)
        m_playbackTransitionTimer.start(kPlaybackTransitionTimeoutMs);
    else
        m_playbackTransitionTimer.stop();
    emit playbackTransitionChanged();
}

void AppController::offerPlaybackRetry(const QString& message)
{
    clearPlaybackWait();
    endAttempt();
    if (inGroup() || (m_activePlaybackItem.id.isEmpty() && m_lastLocalFiles.isEmpty()) || hasOneShotFiles()) {
        showErrorToast(message);
        return;
    }
    if (m_playbackRetryMessage == message)
        return;
    m_playbackRetryMessage = message;
    emit playbackRetryMessageChanged();
}

void AppController::clearPlaybackRetry()
{
    if (m_playbackRetryMessage.isEmpty())
        return;
    m_playbackRetryMessage.clear();
    emit playbackRetryMessageChanged();
}

void AppController::setPlaybackRetrying(bool retrying)
{
    if (retrying)
        clearPlaybackRetry();
    if (m_playbackRetrying == retrying)
        return;
    m_playbackRetrying = retrying;
    emit playbackRetryingChanged();
}

} // namespace Spool
