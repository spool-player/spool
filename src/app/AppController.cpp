#include "AppController.h"

#include "ArtworkService.h"

#include "../common/AsyncTask.h"
#include "../common/LentFile.h"
#include "../diagnostics/Diagnostics.h"
#include "../platform/PlatformPaths.h"
#include "../player/PlayQueueController.h"
#include "../player/PlaybackFailurePolicy.h"
#include "../player/PlayerController.h"
#include "../provider/Catalog.h"
#include "../provider/GroupPlayback.h"
#include "../provider/PlaybackSource.h"
#include "../provider/SourceHub.h"
#include "../provider/StreamQualityControl.h"
#include "BrowseSessionController.h"
#include "ContentModelController.h"
#include "GroupPlaybackController.h"
#include "HomeModelController.h"
#include "LibraryPrefetchController.h"
#include "LibraryQuery.h"
#include "SearchController.h"
#include "SettingsController.h"
#include "SettingsSchema.h"
#include "SettingsSyncController.h"
#include "UserItemStateController.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QGuiApplication>
#include <QPixmapCache>
#include <QPointer>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QUuid>
#include <QVariantMap>
#include <QWindow>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <utility>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace Spool {

namespace {

    constexpr int kLibraryPageSize = 100;
    // Quick reconnects a live stream gets when it drops straight away.
    constexpr int kLiveReconnectAttempts = 3;
    const QString BrowseScope = QStringLiteral("library-browse");
    // Long enough to cover a slow negotiate, short enough that a stuck one does
    // not leave the shell holding a player surface over nothing.
    constexpr int kPlaybackTransitionTimeoutMs = 12000;
    // Away this long, the app asks again what other devices changed.
    constexpr qint64 kStaleAfterAwayMs = 60000;
    // Reopening a library within this window shows the cached page as-is;
    // a server refresh so soon after the last one only causes delegate churn.
    constexpr qint64 kFreshLibraryCacheMs = 30000;
    // A position read twice may differ a little; a viewer who seeks back goes further.
    constexpr qint64 kHandoverSlackTicks = 10'000'000;
    constexpr auto kRememberSeriesAudioTrackKey = "playback/rememberSeriesAudioTrack";

    bool isBrowseContainer(const MovieItem& item)
    {
        return item.itemType == QStringLiteral("Playlist") || item.itemType == QStringLiteral("BoxSet")
            || item.itemType == QStringLiteral("Folder") || item.itemType == QStringLiteral("PhotoAlbum")
            || item.itemType == QStringLiteral("MusicAlbum") || item.itemType == QStringLiteral("MusicArtist");
    }

    // Whether an answer without a stream says something about the tracks asked
    // for, rather than about the connection or the account.
    bool refusesTracks(const std::exception_ptr& error)
    {
        using Category = UserErrorFormatter::Category;
        const Category category
            = UserErrorFormatter::category(exceptionMessage(error), UserErrorFormatter::Context::Playback);
        return category != Category::Timeout && category != Category::Unreachable && category != Category::Tls
            && category != Category::SignInExpired && category != Category::OriginDenied;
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
        if (id.isEmpty())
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
    , m_playback(provider->playback())
    , m_quality(provider->streamQuality())
    , m_artwork(artwork)
    , m_player(player)
    , m_watchHistory(persistentDataRoot() + QStringLiteral("/watch-history.json"))
{
    m_playQueue = new PlayQueueController(m_playback, this);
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
    const auto retryQueue = [this](const QString& accountId, bool rolledBack = false) {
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
    };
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
        int current = m_playQueue->currentIndex();
        const auto currentRow = m_playQueue->index(current);
        const QString currentId = m_playQueue->data(currentRow, PlayQueueController::ItemIdRole).toString();
        const QString currentEntry = m_playQueue->data(currentRow, PlayQueueController::PlaylistItemIdRole).toString();
        int matchedIndex = -1;
        int matches = 0;
        for (const auto& item : ordered) {
            if (item.itemId == currentId && item.playlistItemId == currentEntry) {
                matchedIndex = static_cast<int>(entries.size());
                ++matches;
            }
            entries.push_back({ item.itemId, item.playlistItemId, audioItems.value(item.itemId) });
        }
        // The public queue model does not expose the shuffled occurrence index.
        // Never guess which anonymous duplicate is current.
        if (m_playQueue->shuffled())
            current = matches == 1 ? matchedIndex : -1;
        m_provider->setPlaybackQueue(std::move(entries), current);
    };
    connect(m_playQueue, &PlayQueueController::queueChanged, this, updateReportingQueue);
    connect(m_player, &PlayerController::localPlaylistChanged, this, [this] {
        if (m_shuttingDown)
            return;
        if (!m_player->localPlaylist()) {
            m_playQueue->clear();
            m_playQueue->setPersistenceEnabled(!inGroup());
            return;
        }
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
            item.itemType
                = row.value(QStringLiteral("audio")).toBool() ? QStringLiteral("Audio") : QStringLiteral("Video");
            if (row.value(QStringLiteral("current")).toBool())
                currentIndex = static_cast<int>(items.size());
            items.push_back(std::move(item));
        }
        m_playQueue->setShuffled(false);
        if (!items.empty())
            m_playQueue->playNow(items, std::max(0, currentIndex), true);
        else
            m_playQueue->clear();
    });
    connect(m_player, &PlayerController::localEntrySkipped, this, [this](const QString& message) {
        showErrorToast(Diagnostics::userError(message, UserErrorFormatter::Context::Playback));
    });
    connect(m_player, &PlayerController::localEntryEnded, this, [this] {
        // mpv clears the playlist before the failure notification arrives.
        if (!m_player->errorText().isEmpty())
            rememberLocalQueue();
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
    m_prefetch = new LibraryPrefetchController(m_catalog, artwork, this);
    m_browse = new BrowseSessionController(m_prefetch, this);
    m_home = new HomeModelController(database, m_catalog, m_prefetch, m_libraries, this);
    m_liveTv = new LiveTvController(provider,
        { [provider] { return provider->liveTvAccounts(); },
            [provider](const QString& id) { return provider->accountOf(id); },
            [this](const MovieItem& channel) { playQueuedItem(channel, true, userPlayDestination()); } },
        m_catalog, this);
    connect(m_liveTv, &LiveTvController::loadErrorToast, this, &AppController::showPageErrorToast);
    m_liveSessions = new LiveSessionOpener(m_playback, this);
    m_home->attachSettings(m_settings);
    m_content = new ContentModelController(m_catalog, m_prefetch, this);
    m_search = new SearchController(provider->search(), m_prefetch, this);
    m_itemState = new UserItemStateController(
        provider->itemState(), m_browse, m_home, m_content, m_search, m_catalog, this, player->reporter());
    // A rejected save can reveal the queue again. Leave playback, its
    // timer and the group alone until the registry commits the removal.
    connect(provider, &SourceHub::accountRemovalStarted, this, [this](const QString& id) {
        if (m_shuttingDown)
            return;
        suspendAccountItems(id);
        resetVisibleModels();
    });
    connect(provider, &SourceHub::accountRemovalFailed, this, [this, retryQueue](const QString& id) {
        // Only this rollback can restore during playback. A disabled viewer
        // may not become available again until a much later sign-in.
        if (m_player->sessionActive() && m_provider->accountEnabled(id) && m_provider->source(id))
            retryQueue(id, true);
    });
    connect(provider, &SourceHub::sourceRestarting, m_itemState, &UserItemStateController::suspendAccount);
    connect(provider, &SourceHub::sourceAvailable, this, [this, retryQueue](const QString& id) {
        // A request from the previous viewer can finish after the switch.
        if (!m_provider->accountEnabled(id) || !m_provider->source(id))
            return;
        retryQueue(id);
        m_itemState->resumeAccount(id);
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
    connect(m_player, &PlayerController::visibleChanged, m_itemState,
        [this] { m_itemState->setRefreshHeld(m_player->visible()); });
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
                if (state == Qt::ApplicationHidden || state == Qt::ApplicationSuspended)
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
            const qint64 awaySince = std::exchange(m_awaySinceMs, 0);
            if (awaySince > 0 && now - awaySince >= kStaleAfterAwayMs) {
                for (const auto& entry : m_playQueue->nowPlayingQueue())
                    m_staleQueueItems.insert(entry.itemId);
                m_itemState->refreshFromSource();
                m_browse->noteContentChanged();
            }
        });
    }
    connect(m_itemState, &UserItemStateController::playedChanged, m_playQueue, &PlayQueueController::updatePlayed);
    m_group = new GroupPlaybackController(provider, player, m_playQueue, this);
    connect(m_player, &PlayerController::positionChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_player, &PlayerController::playbackStateChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_player, &PlayerController::segmentsChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_player, &PlayerController::effectivePlaybackSpeedChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_playQueue, &PlayQueueController::queueChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_group, &GroupPlaybackController::groupChanged, this, &AppController::scheduleUpNextUpdate);
    connect(this, &AppController::busyChanged, this, &AppController::scheduleUpNextUpdate);
    connect(this, &AppController::sleepTimerChanged, this, &AppController::scheduleUpNextUpdate);
    connect(this, &AppController::playbackTransitionChanged, this, &AppController::scheduleUpNextUpdate);
    connect(m_settings, &SettingsController::settingChanged, this, [this](const QString& key) {
        if (key == QLatin1String(kAutoAdvanceEpisodesKey))
            scheduleUpNextUpdate();
    });
    connect(m_group, &GroupPlaybackController::errorText, this, &AppController::showErrorToast);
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
            } else if (type == QStringLiteral("playbackQueueStatus")
                && payload.value(QStringLiteral("state")).toString() == QStringLiteral("unavailable"))
                showToast(
                    QStringLiteral("This provider could not synchronize the playback queue. Playback continues."));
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
    connect(m_player, &PlayerController::sessionActiveChanged, this, [this, retryQueue] {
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
    connect(m_playQueue, &PlayQueueController::successorLookupFinished, this, [this](bool ready) {
        if (!ready || inGroup() || !autoAdvanceEpisodes()) {
            setPlaybackTransition(false);
            return;
        }
        playQueueCurrent(false, {}, false, true);
    });
    connect(m_playQueue, &PlayQueueController::queueChanged, this, [this]() {
        m_player->setQueueState(
            m_playQueue->nowPlayingQueue(), inGroup() ? QString() : m_playQueue->repeatMode(), m_playQueue->shuffled());
    });
    connect(m_group, &GroupPlaybackController::groupChanged, this, [this]() {
        if (m_shuttingDown)
            return;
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
            const auto generation = cancelPendingPlaybackRequests();
            if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                return;
            item.resumeTicks = std::max<qint64>(0, positionTicks);
            if (m_player->sessionActive() && m_activePlaybackItem.id != item.id)
                m_player->stopWithReason(QStringLiteral("syncplay-group-switch"));
            if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                return;
            m_activePlaybackItem = item;
            setBusy(true, QStringLiteral("Joining the group…"));
            if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                return;
            Async::runScoped(
                this, startPlayback(item, true), []() {},
                [this](const std::exception_ptr& error) { playbackStartFailed(error); }, "group playback startup");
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
            markQueueItemStale(changedItemId);
            m_itemState->noteSourceChange(changedItemId);
            m_browse->noteContentChanged();
            return;
        }
        // No item: an account came or went, or a whole library changed, so
        // the library list and home rows are rebuilt too.
        m_home->invalidate();
        loadLibraries();
        refreshBrowse();
    });
    connect(m_provider, &Provider::userStateChanged, this, [this](const QString& itemId, const UserState& state) {
        markQueueItemStale(itemId);
        // The cards show it already; only rows it may join or leave are asked
        // for. A grid may list favourites through a filter or because its
        // source says so.
        const bool rowsKept = m_itemState->noteSourceState(itemId, state);
        if (!rowsKept || state.favorite || libraryQueryFollowsPlays(m_browse->query()))
            m_browse->noteContentChanged();
    });
    connect(m_browse, &BrowseSessionController::refreshRequested, this, &AppController::refreshBrowse);
    connect(m_provider, &Provider::sessionStarted, this, [this]() {
        m_home->loadCachedPayload();
        loadLibraries();
    });

    connect(m_player, &PlayerController::stopRequested, this, [this](const QString& reason) {
        m_upNextPolicy = {};
        m_liveTv->cancelPending();
        // The group-switch callback already retired the old App request and
        // owns the new handoff. Other Stops must retire every pending lookup.
        if (reason == QStringLiteral("syncplay-group-switch"))
            return;
        cancelSleepTimer();
        cancelPendingPlaybackRequests(true);
    });
    connect(&m_watchHistory, &WatchHistoryModel::saveFailed, this,
        [this] { showErrorToast(tr("Could not save watch history on this device.")); });
    connect(&m_watchHistory, &WatchHistoryModel::savedHistoryLocked, this, &AppController::showErrorToast);
    connect(m_player, &PlayerController::playbackCheckpoint, this,
        [this](const QString& itemId, qint64 positionTicks, qint64 durationTicks, bool watched) {
            if (m_historyPlaybackItem.id == itemId)
                m_watchHistory.record(
                    m_historyPlaybackAccount, m_historyPlaybackItem, positionTicks, durationTicks, watched);
        });
    connect(m_player, &PlayerController::playbackStopped, this, &AppController::handlePlaybackStopped);
    connect(m_player, &PlayerController::playbackSeekOutsideStream, this,
        [this](const QString& itemId, qint64 positionTicks) {
            if (itemId != m_activePlaybackItem.id || !m_player->sessionActive())
                return;
            const MovieItem seekItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
            setBusy(true, QStringLiteral("Seeking…"));
            Async::runScoped(
                this, startPlayback(seekItem, false, false, PlayStart::Seek), []() {},
                [this](const std::exception_ptr& error) { playbackStartFailed(error); }, "seek outside stream");
        });
    // A dropped connection used to look like the end of the episode: it was
    // marked played and the next one started. Pick up where the stream broke
    // instead, holding the surface as a queue advance would.
    connect(m_player, &PlayerController::playbackInterrupted, this,
        [this](const QString& itemId, qint64 positionTicks, bool resumable, std::optional<bool> retryMute) {
            if (itemId.isEmpty() || itemId != m_activePlaybackItem.id)
                return;
            if (!m_activePlaybackLive && positionTicks > 0)
                m_retryPositionTicks = positionTicks;
            // A dropped live stream is rejoined at once if it had been
            // playing, and after a growing pause a few times if it keeps
            // dropping straight away, so a dead tuner cannot spin forever.
            int delayMs = 0;
            if (m_activePlaybackLive && !inGroup()) {
                m_liveReconnects = resumable ? 0 : m_liveReconnects + 1;
                if (m_liveReconnects > kLiveReconnectAttempts) {
                    m_liveReconnects = 0;
                    offerPlaybackRetry(tr("The channel stopped broadcasting. Try again in a moment."));
                    return;
                }
                delayMs = m_liveReconnects * 2000;
                resumable = true;
            }
            if (!resumable || inGroup()) {
                offerPlaybackRetry(tr("Playback was interrupted."));
                return;
            }
            const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
            setPlaybackTransition(true);
            setPlaybackRetrying(true);
            setBusy(true, QStringLiteral("Reconnecting…"));
            auto reconnect = [this, resumeItem, retryMute] {
                Async::runScoped(
                    this, startPlayback(resumeItem, false, false, PlayStart::Rejoin, retryMute), []() {},
                    [this](const std::exception_ptr& error) { playbackStartFailed(error); },
                    "interrupted playback resume");
            };
            if (delayMs == 0) {
                reconnect();
                return;
            }
            // Stop, Back or another play while it waits retires the attempt.
            const RequestGeneration::Token current = m_playbackLoadGeneration.current();
            QTimer::singleShot(delayMs, this, [this, itemId, reconnect, current] {
                if (!m_playbackLoadGeneration.isCurrent(current))
                    return;
                if (m_activePlaybackItem.id != itemId || m_player->sessionActive() || inGroup()) {
                    setPlaybackRetrying(false);
                    return;
                }
                reconnect();
            });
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
        showToast(QStringLiteral("Switched to faster playback for this device."));
        const qint64 positionTicks = playbackPositionTicks(m_player->positionSeconds());
        const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
        setBusy(true, QStringLiteral("Switching to faster playback…"));
        Async::runScoped(
            this, startPlayback(resumeItem, m_player->paused(), false, PlayStart::Replace), []() {},
            [this](const std::exception_ptr& error) { playbackStartFailed(error); }, "render quality fallback");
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
    connect(m_player, &PlayerController::visibleChanged, this, [this]() {
        if (m_player->visible())
            setPlaybackTransition(false);
    });
    connect(m_player, &PlayerController::awaitedTracksChanged, this, &AppController::restartForTracks);
    connect(m_player, &PlayerController::trackUnavailable, this, [this](TrackKind kind, const MediaStreamInfo& stream) {
        const StreamChoice missing
            = kind == TrackKind::Audio ? StreamChoice { stream.index, {} } : StreamChoice { {}, stream.index };
        sayUnavailable(missing, { stream });
    });
    connect(m_player, &PlayerController::seriesTrackPreferenceChanged, this,
        [this](const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference) {
            if (kind == TrackKind::Audio
                && !m_settings->value(QString::fromLatin1(kRememberSeriesAudioTrackKey)).toBool())
                return;
            m_database->saveSeriesTrackPreference(scope, kind, preference);
        });
    connect(m_player, &PlayerController::playbackLoadFailed, this,
        [this](const QString& itemId, qint64 positionTicks, const QString& message, bool retryableCodecFailure,
            std::optional<bool> retryMute) {
            if (!m_lastLocalFiles.isEmpty()) {
                m_retryPositionTicks = positionTicks;
                offerPlaybackRetry(Diagnostics::userError(message, UserErrorFormatter::Context::Playback));
                return;
            }
            const bool syncPlayActive = inGroup();
            if (itemId.isEmpty() || itemId != m_activePlaybackItem.id || m_playbackLookupPending)
                return;
            if (!m_activePlaybackLive && positionTicks > 0)
                m_retryPositionTicks = positionTicks;
            // A quality the server cannot deliver should cost the viewer the
            // quality, not the thing they were watching.
            if (restorePreviousQuality() && !syncPlayActive) {
                const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
                setBusy(true, QStringLiteral("Restoring the previous quality…"));
                setPlaybackRetrying(true);
                Async::runScoped(
                    this, startPlayback(resumeItem, false, false, PlayStart::Rejoin, retryMute), []() {},
                    [this](const std::exception_ptr& error) { playbackStartFailed(error); },
                    "playback quality restore");
                return;
            }
            if (retryableCodecFailure && syncPlayActive) {
                setPlaybackRetrying(false);
                m_group->leaveGroup();
                showErrorToast(
                    QStringLiteral("This stream is not directly compatible. Leaving SyncPlay; start it again to "
                                   "use server transcoding."));
                return;
            }
            if (!PlaybackFailurePolicy::shouldStartCodecFallback(
                    retryableCodecFailure, m_codecFallbackAttempted, syncPlayActive)) {
                offerPlaybackRetry(Diagnostics::userError(message, UserErrorFormatter::Context::Playback));
                return;
            }
            m_codecFallbackAttempted = true;
            const MovieItem retryItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
            m_player->teardownMpv();
            setBusy(true, QStringLiteral("Trying a compatible server stream…"));
            setPlaybackRetrying(true);
            Async::runScoped(
                this, startPlayback(retryItem, false, true, PlayStart::Rejoin, retryMute), []() {},
                [this](const std::exception_ptr& error) { playbackStartFailed(error); }, "playback codec fallback");
        });
}

int AppController::claimInstanceSlot()
{
    // QLockFile only treats a lock as stale once its owner is gone, so the
    // slot a running instance holds stays taken. A read-only data root leaves
    // every attempt failing, which lands on the stored identity as before.
    constexpr int kMaxLocalInstances = 8;
    const QString dataRoot = persistentDataRoot();
    for (int slot = 0; slot < kMaxLocalInstances; ++slot) {
        auto lock = std::make_unique<QLockFile>(QStringLiteral("%1/instance-%2.lock").arg(dataRoot).arg(slot));
        if (lock->tryLock(0)) {
            m_instanceLock = std::move(lock);
            return slot;
        }
    }
    qWarning() << "app: no free instance slot; sharing the stored device identity";
    return 0;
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
    StartupState startupState = co_await m_database->loadStartupStateAsync(SettingsController::localSettingKeys());
    if (!guard)
        co_return;
    if (!m_startupError.isEmpty() || (m_database && m_database->hasInitializationFailed())) {
        if (m_startupError.isEmpty() && m_database)
            setStartupError(m_database->initializationError());
        co_return;
    }

    if (startupState.values.isEmpty()) {
        setStartupError(tr("Spool couldn't read your saved settings. Restart Spool to try again."));
        co_return;
    }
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
    if (instanceSlot > 0) {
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
    m_browse->clear();
    m_home->reset();
    m_content->reset();
    m_search->reset();
    m_staleQueueItems.clear();
    m_libraryLoadGeneration.invalidate();
    m_libraryFilterOptionsGeneration.invalidate();
    m_catalog->cancelRequests(BrowseScope);
    m_libraryListGeneration.invalidate();
    m_browse->reset();
    setBusy(false);
    setErrorText({});
}

void AppController::suspendAccountItems(const QString& accountId)
{
    m_itemState->suspendAccount(accountId);
    m_playQueue->suspendItems([accountId](const QString& id) { return SourceHub::belongsTo(id, accountId); },
        [this](QStringList ids) { return resolveQueueItems(m_provider, std::move(ids)); });
}

void AppController::revokeAccountIdentity(const QString& accountId, bool restarting)
{
    if (m_shuttingDown)
        return;
    // The registry emits this before removing the old source, while opaque IDs
    // still resolve through the hub. Unrelated providers retain their playback.
    const bool ownsPending = m_provider->accountOf(m_activePlaybackItem.id) == accountId;
    if (ownsPending)
        cancelPendingPlaybackRequests();
    if (m_playingAccountId == accountId || SourceHub::belongsTo(m_player->playbackItemId(), accountId)) {
        cancelSleepTimer();
        m_player->stopWithReason(QStringLiteral("account-identity-changed"));
    }
    if (ownsPending) {
        m_activePlaybackItem = {};
        // Nothing is left to retry once its account is gone.
        clearPlaybackRetry();
    }
    if (restarting) {
        suspendAccountItems(accountId);
    } else {
        m_itemState->forgetAccount(accountId);
        // Compared by the id itself: an account that did not start owns waiting rows.
        m_playQueue->forgetItems([accountId](const QString& id) { return SourceHub::belongsTo(id, accountId); });
        m_playQueue->setRepeatMode(QStringLiteral("RepeatNone"));
    }
    m_group->forgetAccount(accountId);
    resetVisibleModels();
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
    setBusy(false);
    if (m_librariesLoading || hasMissingSourceLibraries())
        loadLibraries();
    else
        m_home->refresh(m_libraries.libraries());
}

void AppController::openLibrary(int index)
{
    openLibraryById(m_libraries.libraryAt(index).id);
}

bool AppController::openLibraryById(const QString& libraryId)
{
    const LibraryItem library = m_libraries.libraryById(libraryId);
    if (library.id.isEmpty())
        return false;
    const QVariantMap defaultQuery = defaultLibraryQuery(library);
    m_browse->enterLibrary(library, m_provider->accountOf(library.id), defaultQuery);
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

void AppController::playOrOpen(const MovieItem& item, bool fromStart)
{
    if (item.id.isEmpty())
        return;
    if (m_browse->enterItem(item)) {
        beginBrowse();
    } else {
        playQueuedItem(item, fromStart, userPlayDestination());
    }
}
void AppController::playItemId(const QString& itemId, bool fromStart)
{
    fetchPlayItem(itemId, fromStart, userPlayDestination());
}

void AppController::playLocalItemId(const QString& itemId, bool fromStart, bool muted)
{
    fetchPlayItem(itemId, fromStart, std::nullopt, {}, muted);
}

void AppController::playItemIdFrom(const QString& itemId, qint64 positionTicks, qint64 runtimeTicks)
{
    fetchPlayItem(itemId, false, userPlayDestination(), {}, false, CarriedPosition { positionTicks, runtimeTicks });
}

void AppController::playFromHistory(const QString& accountId, const QString& itemId)
{
    if (!m_watchHistory.resumePosition(accountId, itemId) || m_provider->accountOf(itemId) != accountId
        || !m_provider->source(accountId)) {
        showErrorToast(tr("This item's account is not available."));
        return;
    }
    if (inGroup()) {
        showErrorToast(tr("Leave the playback group before playing from local history."));
        return;
    }
    // Local history never relays a position or play request to a remote device.
    fetchPlayItem(itemId, false, std::nullopt, accountId);
}

void AppController::fetchPlayItem(const QString& itemId, bool fromStart, PlayDestination destination,
    const QString& historyAccount, bool muted, std::optional<CarriedPosition> carried)
{
    if (itemId.isEmpty() || !m_catalog || m_shuttingDown)
        return;
    const QPointer<AppController> guard(this);
    const auto generation = cancelPendingPlaybackRequests();
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return;
    m_playbackLookupPending = true;
    setBusy(true, QStringLiteral("Loading item for playback…"));
    if (!guard)
        return;
    // A local item lookup and playback negotiation can both complete inline.
    // Do not enter the player's render-surface handoff on the input stack.
    QMetaObject::invokeMethod(
        this,
        [this, itemId, fromStart, destination, historyAccount, generation, muted, carried] {
            if (m_shuttingDown || !m_playbackLoadGeneration.isCurrent(generation))
                return;
            Async::runLatest(
                this, m_catalog->fetchItemDetails(itemId), m_playbackLoadGeneration, generation,
                [this, itemId, fromStart, destination, historyAccount, muted, carried](const MovieItem& item) {
                    m_playbackLookupPending = false;
                    setBusy(false);
                    if (!destinationIsCurrent(destination))
                        return;
                    if (item.id.isEmpty()) {
                        showErrorToast(QStringLiteral("Item not found."));
                        return;
                    }
                    std::optional<qint64> position;
                    if (!historyAccount.isEmpty()) {
                        position = m_watchHistory.resumePosition(historyAccount, itemId);
                        if (!position || item.id != itemId || m_provider->accountOf(item.id) != historyAccount
                            || inGroup())
                            return;
                        position = normalizedResumeTicks(*position, item.runtimeTicks);
                    }
                    if (carried) {
                        position = normalizedResumeTicks(SourceRanking::mapPosition(carried->positionTicks,
                                                             carried->runtimeTicks, item.runtimeTicks),
                            item.runtimeTicks);
                    }
                    playQueuedItem(item, fromStart, destination, position, muted);
                },
                [this, destination](const std::exception_ptr& error) {
                    m_playbackLookupPending = false;
                    setBusy(false);
                    if (!destinationIsCurrent(destination))
                        return;
                    showFailure(exceptionMessage(error));
                },
                "play item by id");
        },
        Qt::QueuedConnection);
}

void AppController::playFromModel(QObject *model, int index, bool fromStart)
{
    if (!model)
        return;
    const auto destination = userPlayDestination();

    if (auto *queue = qobject_cast<PlayQueueController *>(model)) {
        if (queue != m_playQueue) {
            showErrorToast(QStringLiteral("This item is no longer in the play queue."));
            return;
        }
        if (destination && !destination->targetId.isEmpty()) {
            std::vector<MovieItem> items;
            items.reserve(size_t(queue->count()));
            for (int row = 0; row < queue->count(); ++row)
                items.push_back(queue->itemAt(row));
            dispatchRemotePlay(destination, items, index, fromStart);
            return;
        }
        if (!queue->playAt(index)) {
            showErrorToast(QStringLiteral("This item is no longer in the play queue."));
            return;
        }
        startQueuedPlayback(fromStart);
        return;
    }

    auto *movieModel = qobject_cast<MovieGridModel *>(model);
    if (!movieModel) {
        showErrorToast(QStringLiteral("This item cannot be played from the current list."));
        return;
    }
    const MovieItem item = movieModel->movieAt(index);
    if (isBrowseContainer(item))
        playOrOpen(item, fromStart);
    else if (item.itemType == QStringLiteral("Episode") && !item.seriesId.isEmpty())
        playQueuedItem(item, fromStart, destination);
    else if (item.itemType == QStringLiteral("Audio") && !item.albumId.isEmpty() && !modelIsOrderedList(movieModel))
        playAlbumFrom(item, fromStart, destination);
    else if (modelIsOrderedList(movieModel))
        playQueuedItems(movieModel->movies(), index, fromStart, destination);
    else
        playQueuedItem(item, fromStart, destination);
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

void AppController::playAlbumFrom(const MovieItem& track, bool fromStart, PlayDestination destination)
{
    if (track.albumId.isEmpty()) {
        playQueuedItem(track, fromStart, destination);
        return;
    }

    cancelPendingPlaybackRequests();
    const quint64 generation = m_albumQueueGeneration;
    m_playbackLookupPending = true;
    setBusy(true, QStringLiteral("Loading album…"));
    // The same descriptor ContentModelController uses for album children, so
    // there is one definition of what an album contains.
    Async::runScoped(
        this, m_catalog->fetchBrowsePage(BrowseDescriptor::folderChildren(track.albumId), 0, 200, {}, std::nullopt),
        [this, generation, track, fromStart, destination](const PagedMovieItems& page) {
            if (generation != m_albumQueueGeneration)
                return;
            m_playbackLookupPending = false;
            setBusy(false);
            if (!destinationIsCurrent(destination))
                return;
            const auto found = std::find_if(page.items.cbegin(), page.items.cend(),
                [&track](const MovieItem& candidate) { return candidate.id == track.id; });
            if (found == page.items.cend()) {
                playQueuedItem(track, fromStart, destination);
                return;
            }
            playQueuedItems(
                page.items, static_cast<int>(std::distance(page.items.cbegin(), found)), fromStart, destination);
        },
        [this, generation, track, fromStart, destination](const std::exception_ptr&) {
            if (generation != m_albumQueueGeneration)
                return;
            m_playbackLookupPending = false;
            setBusy(false);
            if (!destinationIsCurrent(destination))
                return;
            // The track is still what the user asked for; losing the rest of
            // the album is a worse outcome than not playing at all.
            playQueuedItem(track, fromStart, destination);
        });
}

RequestGeneration::Token AppController::cancelPendingPlaybackRequests(bool cancelGroup)
{
    const QPointer<AppController> guard(this);
    // Item details, album/episode expansion and negotiation are stages of the
    // same play request. A newer request or Stop retires every earlier stage.
    const auto generation = m_playbackLoadGeneration.next();
    m_qualityFallbackBitrate = -1;
    ++m_albumQueueGeneration;
    ++m_episodeQueueGeneration;
    m_episodeQueuePending = false;
    m_playbackLookupPending = false;
    m_playQueue->cancelEpisodeSuccessors();
    m_player->forgetAwaitedTracks();
    m_remotePlaybackRequestGeneration.invalidate();
    m_syncPlayQueueRequestGeneration.invalidate();
    if (cancelGroup)
        m_group->cancelPendingPlayback();
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return generation;
    setPlaybackTransition(false);
    clearPlaybackRetry();
    setPlaybackRetrying(false);
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return generation;
    setBusy(false);
    return generation;
}

void AppController::stopPlayback()
{
    setPlaybackRetrying(false);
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
    cancelPendingPlaybackRequests();
    m_player->awaitTracks(awaited);
    setPlaybackRetrying(true);
    setBusy(true, QStringLiteral("Negotiating playback…"));
    Async::runScoped(
        this, startPlayback(retryItem, false, false, m_retryStart), []() {},
        [this](const std::exception_ptr& error) { playbackStartFailed(error); }, "playback manual retry");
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
        if (appended)
            setLastLocalFiles(m_lastLocalFiles + urls);
        else
            showErrorToast(QStringLiteral("Add to queue is available during local file playback."));
        return appended;
    }
    // Explicit local play never routes through a selected remote target or inherits provider authorization.
    if (inGroup()) {
        showErrorToast(QStringLiteral("Leave the playback group before opening local files."));
        return false;
    }
    cancelPendingPlaybackRequests();
    if (m_player->sessionActive())
        m_player->stopWithReason(QStringLiteral("local-file-switch"));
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
    if (!m_player->localPlaylist())
        m_playQueue->setPersistenceEnabled(!inGroup());
    if (!m_player->sessionActive() && !m_player->errorText().isEmpty())
        offerPlaybackRetry(Diagnostics::userError(m_player->errorText(), UserErrorFormatter::Context::Playback));
    return m_player->sessionActive();
}

void AppController::stepLocalPlaybackQueue(int direction)
{
    if (m_player->localPlaylist())
        m_player->stepLocalPlaylist(direction);
    else if (direction > 0)
        playLocalQueueNext(std::nullopt);
    else
        playLocalQueuePrevious(std::nullopt);
}

void AppController::playQueueNext()
{
    if (m_player->localPlaylist()) {
        m_player->stepLocalPlaylist(1);
        return;
    }
    if (m_remoteTargets && !m_remoteTargets->selection().targetId.isEmpty()) {
        m_remoteTargets->send({ { QStringLiteral("action"), QStringLiteral("next") } });
        return;
    }
    playLocalQueueNext(userPlayDestination());
}

void AppController::playLocalQueueNext(PlayDestination destination)
{
    if (!m_playQueue->canGoNext()) {
        playEpisodeWithContext(m_playQueue->currentItem(), 1, true, destination);
        return;
    }
    if (inGroup()) {
        m_group->requestNextItem();
        return;
    }
    if (!m_playQueue->next())
        return;
    cancelPendingPlaybackRequests();
    playQueueCurrent(false, {}, false, true);
}

void AppController::playQueuePrevious()
{
    if (m_player->localPlaylist()) {
        m_player->stepLocalPlaylist(-1);
        return;
    }
    if (m_remoteTargets && !m_remoteTargets->selection().targetId.isEmpty()) {
        m_remoteTargets->send({ { QStringLiteral("action"), QStringLiteral("previous") } });
        return;
    }
    playLocalQueuePrevious(userPlayDestination());
}

void AppController::playLocalQueuePrevious(PlayDestination destination)
{
    if (!m_playQueue->canGoPrevious()) {
        playEpisodeWithContext(m_playQueue->currentItem(), -1, true, destination);
        return;
    }
    if (inGroup()) {
        m_group->requestPreviousItem();
        return;
    }
    if (!m_playQueue->previous())
        return;
    cancelPendingPlaybackRequests();
    playQueueCurrent(true);
}

void AppController::playQueueItem(int index)
{
    if (m_player->localPlaylist()) {
        m_player->selectLocalPlaylistEntry(queueEntryId(index));
        return;
    }
    if (m_remoteTargets && !m_remoteTargets->selection().targetId.isEmpty()) {
        playFromModel(m_playQueue, index, false);
        return;
    }
    // A second click on the row already playing used to tear mpv down and
    // restart the same track from the top, which is never what the click meant.
    if (index == m_playQueue->currentIndex() && m_player->sessionActive()) {
        cancelPendingPlaybackRequests();
        return;
    }

    if (inGroup()) {
        // Jumping the group, not just this client.
        cancelPendingPlaybackRequests();
        m_group->requestPlayItem(queueEntryId(index));
        return;
    }
    if (!m_playQueue->playAt(index))
        return;
    cancelPendingPlaybackRequests();
    playQueueCurrent(false);
}

void AppController::setRepeatMode(const QString& mode)
{
    // In a group, repeat is the group's policy, not this client's.
    if (inGroup())
        m_group->requestRepeatMode(mode);
    else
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

void AppController::stopAfterCurrentItem()
{
    if (inGroup() || !m_player->sessionActive()
        || !m_playbackStopPolicy.setAfterCurrent(m_activePlaybackItem.id.toStdString()))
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
    showToast(QStringLiteral("Sleep timer finished."));
    return true;
}

bool AppController::autoAdvanceEpisodes() const
{
    return m_settings->value(QString::fromLatin1(kAutoAdvanceEpisodesKey)).toBool();
}

bool AppController::upNextEligible() const
{
    return !m_shuttingDown && !inGroup() && !m_busy && !m_playbackLookupPending && !m_playbackTransition
        && m_playbackStopPolicy.mode() != PlaybackStopPolicy::Mode::AfterCurrent && m_player->sessionActive()
        && m_activePlaybackItem.itemType == QStringLiteral("Episode")
        && m_player->playbackItemId() == m_activePlaybackItem.id
        && m_playQueue->currentItem().id == m_activePlaybackItem.id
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

void AppController::updateUpNext()
{
    const bool eligible = upNextEligible();
    MovieItem next = eligible ? m_playQueue->itemAt(m_playQueue->nextIndex()) : MovieItem {};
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
    if (m_upNextItem != next) {
        m_upNextItem = std::move(next);
        emit upNextItemChanged();
    }
    const bool countdownChanged = m_upNextCountdown.remainingSeconds != countdown.remainingSeconds
        || m_upNextCountdown.progress != countdown.progress;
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
        || m_playQueue->itemAt(m_playQueue->nextIndex()).id != m_upNextItem.id || stopIfSleepTimerExpired())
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
bool AppController::previewQueueMoveRange(int from, int count, int to)
{
    if (m_player->localPlaylist())
        return m_player->moveLocalPlaylistRange(from, count, to);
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
    cancelPendingPlaybackRequests();
    playQueueCurrent(false);
}

void AppController::playNextFromItem(const MovieItem& item)
{
    if (dispatchRemotePlay(userPlayDestination(), std::span(&item, 1), 0, true, QStringLiteral("next")))
        return;
    if (enqueueForGroup(item, true))
        return;
    if (!m_playQueue->playNext(item))
        setErrorText(QStringLiteral("This item cannot be queued."));
}

void AppController::addToQueueFromItem(const MovieItem& item)
{
    if (dispatchRemotePlay(userPlayDestination(), std::span(&item, 1), 0, true, QStringLiteral("last")))
        return;
    if (enqueueForGroup(item, false))
        return;
    if (!m_playQueue->addToQueue(item))
        setErrorText(QStringLiteral("This item cannot be queued."));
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
    const RequestGeneration::Token loadGeneration = m_libraryLoadGeneration.current();
    const QString cacheKey = m_browse->cacheKey();
    const QVariantMap query = m_libraryQueryPlan.providerQuery;
    Async::runLatest(
        this, m_catalog->fetchBrowsePage(descriptor, start, m_browse->blockSize(), query, std::nullopt),
        m_libraryLoadGeneration, loadGeneration,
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

void AppController::playQueuedItems(const std::vector<MovieItem>& items, int startIndex, bool fromStart,
    PlayDestination destination, std::optional<qint64> explicitPositionTicks, bool muted)
{
    cancelPendingPlaybackRequests();
    if (dispatchRemotePlay(destination, items, startIndex, fromStart))
        return;
    if (!m_playQueue->playNow(items, startIndex)) {
        showErrorToast(QStringLiteral("This item cannot be queued."));
        return;
    }
    startQueuedPlayback(fromStart, explicitPositionTicks, muted);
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

void AppController::playModel(MovieGridModel *model, bool shuffled)
{
    if (!model)
        return;
    const std::vector<MovieItem>& items = model->movies();
    const auto firstPlayable = std::find_if(
        items.begin(), items.end(), [](const MovieItem& item) { return !item.id.isEmpty() && isPlayableItem(item); });
    if (firstPlayable == items.end()) {
        showErrorToast(QStringLiteral("This list has no playable items."));
        return;
    }
    const auto destination = userPlayDestination();
    // The shuffled order keeps its current item first, so the start is the
    // random part.
    const int startIndex
        = shuffled ? randomPlayableIndex(items) : static_cast<int>(std::distance(items.begin(), firstPlayable));
    if (dispatchRemotePlay(
            destination, items, startIndex, false, shuffled ? QStringLiteral("shuffle") : QStringLiteral("now")))
        return;
    cancelPendingPlaybackRequests();
    if (!m_playQueue->playNow(items, startIndex)) {
        showErrorToast(QStringLiteral("This item cannot be queued."));
        return;
    }
    // Shuffled once this list is the queue, so a play that goes no further
    // leaves the old queue's order alone, and before playback starts, so the
    // session and a group's queue are shuffled from the first request.
    if (shuffled)
        m_playQueue->setShuffled(true);
    startQueuedPlayback(false);
}

void AppController::queueEpisodicContainer(const QString& seriesId, const QString& seasonId, bool next)
{
    if (seriesId.isEmpty())
        return;
    const auto destination = userPlayDestination();
    Async::runScoped(
        this, m_catalog->fetchEpisodes(seriesId, seasonId),
        [this, next, destination](const std::vector<MovieItem>& episodes) {
            if (!destinationIsCurrent(destination))
                return;
            if (episodes.empty()) {
                setErrorText(QStringLiteral("There is nothing here to queue."));
                return;
            }
            if (dispatchRemotePlay(
                    destination, episodes, 0, true, next ? QStringLiteral("next") : QStringLiteral("last")))
                return;
            if (!enqueueItems(episodes, next))
                setErrorText(QStringLiteral("This item cannot be queued."));
        },
        [this, destination](const std::exception_ptr&) {
            if (!destinationIsCurrent(destination))
                return;
            qWarning("queue: episode lookup failed");
            setErrorText(QStringLiteral("Could not reach the server to queue that."));
        });
}

void AppController::playEpisodicContainer(const QString& seriesId, const QString& seasonId)
{
    if (seriesId.isEmpty())
        return;
    cancelPendingPlaybackRequests();
    m_episodeQueuePending = true;
    m_playbackLookupPending = true;
    const auto destination = userPlayDestination();

    const quint64 generation = m_episodeQueueGeneration;
    setBusy(true,
        seasonId.isEmpty() ? QStringLiteral("Finding the next episode…")
                           : QStringLiteral("Finding the next episode in this season…"));
    Async::runScoped(
        this, m_catalog->fetchEpisodes(seriesId, seasonId),
        [this, generation, destination](std::vector<MovieItem> episodes) {
            if (generation != m_episodeQueueGeneration)
                return;
            m_episodeQueuePending = false;
            m_playbackLookupPending = false;
            setBusy(false);
            if (!destinationIsCurrent(destination))
                return;
            for (MovieItem& episode : episodes)
                m_catalog->applyLocalPlaybackState(episode);
            const int startIndex = episodicPlaybackStartIndex(episodes);
            if (startIndex < 0) {
                setBusy(false);
                const bool watchedEpisode = std::any_of(
                    episodes.cbegin(), episodes.cend(), [](const MovieItem& episode) { return episode.played; });
                showToast(watchedEpisode
                        ? QStringLiteral("There is no unplayed episode after the last watched episode.")
                        : QStringLiteral("No playable episodes are available."));
                return;
            }
            playQueuedItems(episodes, startIndex, false, destination);
        },
        [this, generation, destination](const std::exception_ptr& error) {
            if (generation != m_episodeQueueGeneration)
                return;
            m_episodeQueuePending = false;
            m_playbackLookupPending = false;
            setBusy(false);
            if (!destinationIsCurrent(destination))
                return;
            showFailure(exceptionMessage(error));
        },
        "episodic container playback");
}

void AppController::cancelEpisodicPlaybackSelection()
{
    if (!m_episodeQueuePending)
        return;
    ++m_episodeQueueGeneration;
    m_episodeQueuePending = false;
    m_playbackLookupPending = false;
    setBusy(false);
}

void AppController::playQueuedItem(const MovieItem& item, bool fromStart, PlayDestination destination,
    std::optional<qint64> explicitPositionTicks, bool muted)
{
    // A programme on now plays its channel, at the live edge.
    if (item.itemType == QStringLiteral("TvProgram")) {
        if (isAiringProgramme(item, QDateTime::currentMSecsSinceEpoch()))
            playQueuedItem(liveChannelItem(item), true, destination);
        else
            showErrorToast(tr("This programme isn't on now."));
        return;
    }
    if (item.itemType == QStringLiteral("Episode") && !item.seriesId.isEmpty()) {
        playEpisodeWithContext(item, 0, fromStart, destination, explicitPositionTicks, muted);
        return;
    }
    cancelPendingPlaybackRequests();
    if (dispatchRemotePlay(destination, std::span(&item, 1), 0, fromStart))
        return;
    if (!m_playQueue->playNow(item)) {
        showErrorToast(QStringLiteral("This item cannot be queued."));
        return;
    }
    startQueuedPlayback(fromStart, explicitPositionTicks, muted);
}

void AppController::playEpisodeWithContext(const MovieItem& episode, int direction, bool fromStart,
    PlayDestination destination, std::optional<qint64> explicitPositionTicks, bool muted)
{
    if (episode.itemType != QStringLiteral("Episode") || episode.seriesId.isEmpty()) {
        if (direction == 0)
            playQueuedItems({ episode }, 0, fromStart, destination, explicitPositionTicks, muted);
        return;
    }

    cancelPendingPlaybackRequests();
    const quint64 generation = m_episodeQueueGeneration;
    m_episodeQueuePending = true;
    m_playbackLookupPending = true;
    setBusy(true, direction == 0 ? QStringLiteral("Loading episode queue…") : QStringLiteral("Finding episode…"));
    Async::runScoped(
        this, m_catalog->fetchEpisodes(episode.seriesId),
        [this, generation, episode, direction, fromStart, destination, explicitPositionTicks, muted](
            std::vector<MovieItem> episodes) {
            if (generation != m_episodeQueueGeneration)
                return;
            m_episodeQueuePending = false;
            m_playbackLookupPending = false;
            setBusy(false);
            if (!destinationIsCurrent(destination) || (explicitPositionTicks && inGroup()))
                return;
            for (MovieItem& item : episodes)
                m_catalog->applyLocalPlaybackState(item);
            auto current = std::find_if(episodes.begin(), episodes.end(), [&episode](const MovieItem& candidate) {
                return itemCoversId(candidate, episode.id) || itemCoversId(episode, candidate.id);
            });
            if (current == episodes.end()) {
                current = std::find_if(episodes.begin(), episodes.end(), [&episode](const MovieItem& candidate) {
                    return candidate.seasonNumber == episode.seasonNumber && itemsShareMediaFile(candidate, episode);
                });
            }
            if (current == episodes.end()) {
                setBusy(false);
                if (direction == 0)
                    playQueuedItems({ episode }, 0, fromStart, destination, explicitPositionTicks, muted);
                else
                    showErrorToast(QStringLiteral("This episode was not found in its series."));
                return;
            }
            if (direction == 0) {
                // The selected item's state is newer than a series listing;
                // a stop during this request is newer still.
                if (current->id == episode.id || episode.resumeTicks > current->resumeTicks)
                    current->resumeTicks = episode.resumeTicks;
                if (current->id == episode.id)
                    current->played = episode.played;
                m_catalog->applyLocalPlaybackState(*current);
            }

            int targetIndex = static_cast<int>(std::distance(episodes.begin(), current));
            if (direction != 0) {
                int candidate = targetIndex + direction;
                while (candidate >= 0 && candidate < static_cast<int>(episodes.size())
                    && !isPlayableItem(episodes[static_cast<size_t>(candidate)])) {
                    candidate += direction;
                }
                if (candidate < 0 || candidate >= static_cast<int>(episodes.size())) {
                    setBusy(false);
                    showToast(direction < 0 ? QStringLiteral("There is no previous episode.")
                                            : QStringLiteral("There is no next episode."));
                    return;
                }
                targetIndex = candidate;
            }
            if (dispatchRemotePlay(destination, episodes, targetIndex, direction == 0 ? fromStart : true))
                return;

            if (!m_playQueue->playNow(episodes, targetIndex)) {
                setBusy(false);
                showErrorToast(QStringLiteral("The adjacent episode could not be queued."));
                return;
            }
            qInfo() << "play queue: loaded episode context" << episodes.size() << "items, target" << targetIndex;
            startQueuedPlayback(direction == 0 ? fromStart : true, explicitPositionTicks, muted, direction > 0);
        },
        [this, generation, episode, direction, fromStart, destination, explicitPositionTicks, muted](
            const std::exception_ptr& error) {
            if (generation != m_episodeQueueGeneration)
                return;
            m_episodeQueuePending = false;
            m_playbackLookupPending = false;
            setBusy(false);
            if (!destinationIsCurrent(destination) || (explicitPositionTicks && inGroup()))
                return;
            if (direction == 0) {
                playQueuedItems({ episode }, 0, fromStart, destination, explicitPositionTicks, muted);
                return;
            }
            showFailure(exceptionMessage(error));
        },
        "episode queue context");
}

void AppController::startQueuedPlayback(
    bool fromStart, std::optional<qint64> explicitPositionTicks, bool muted, bool autoAdvance)
{
    if (!inGroup()) {
        playQueueCurrent(fromStart, explicitPositionTicks, muted, autoAdvance);
        return;
    }

    const std::vector<PlaybackQueueItem> queue = m_playQueue->nowPlayingQueue();
    QStringList itemIds;
    itemIds.reserve(static_cast<qsizetype>(queue.size()));
    for (const PlaybackQueueItem& item : queue)
        itemIds.push_back(item.itemId);

    MovieItem item = m_playQueue->currentItem();
    if (!explicitPositionTicks && !fromStart)
        m_catalog->applyLocalPlaybackState(item);
    const qint64 startPositionTicks = explicitPositionTicks.value_or(
        fromStart || !isMeaningfulResumePosition(item.resumeTicks, item.runtimeTicks) ? 0 : item.resumeTicks);
    setBusy(true, QStringLiteral("Updating SyncPlay queue…"));
    const RequestGeneration::Token generation = m_syncPlayQueueRequestGeneration.next();
    // Arm this before SetNewQueue: the websocket PlayQueue update can arrive
    // before or after the HTTP response. Waiting for the response allowed an
    // old loaded session to consume the pending unpause request.
    m_group->requestUnpauseWhenReady();
    Async::runScoped(
        this, m_group->publishQueue(itemIds, m_playQueue->currentIndex(), startPositionTicks), []() {},
        [this, generation](const std::exception_ptr& error) {
            if (!m_syncPlayQueueRequestGeneration.isCurrent(generation))
                return;
            m_group->cancelPendingUnpause();
            setBusy(false);
            showFailure(exceptionMessage(error));
        },
        "syncplay queue update");
}

void AppController::playQueueCurrent(
    bool fromStart, std::optional<qint64> explicitPositionTicks, bool muted, bool autoAdvance)
{
    MovieItem item = m_playQueue->currentItem();
    if (item.id.isEmpty())
        return;
    if (explicitPositionTicks) {
        item.resumeTicks = std::max<qint64>(0, *explicitPositionTicks);
    } else {
        m_catalog->applyLocalPlaybackState(item);
        if (fromStart || !isMeaningfulResumePosition(item.resumeTicks, item.runtimeTicks))
            item.resumeTicks = 0;
    }
    m_upNextPolicy = {};
    m_activePlaybackItem = item;
    if (item.itemType == QStringLiteral("Movie") && item.people.isEmpty()) {
        const QString itemId = item.id;
        Async::runScoped(
            this, m_catalog->fetchItemDetails(itemId),
            [this, itemId](const MovieItem& details) { m_playQueue->updatePeople(itemId, details.people); },
            [](const std::exception_ptr&) { qInfo("app: movie credits unavailable"); }, "movie credits");
    }
    setBusy(true, QStringLiteral("Negotiating playback…"));
    Async::runScoped(
        this,
        startPlayback(item, false, false, PlayStart::Fresh, muted ? std::optional(true) : std::nullopt, {},
            !fromStart && !explicitPositionTicks, autoAdvance),
        []() {}, [this](const std::exception_ptr& error) { playbackStartFailed(error); }, "playback startup");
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

void AppController::sayUnavailable(const StreamChoice& tracks, const QList<MediaStreamInfo>& streams)
{
    const auto name = [&streams](std::optional<int> index) {
        const auto stream = std::find_if(streams.cbegin(), streams.cend(),
            [&index](const MediaStreamInfo& other) { return index && *index >= 0 && other.index == *index; });
        return stream == streams.cend() ? QString() : PlaybackTrackParser::trackName(*stream);
    };
    const QString audio = name(tracks.audio);
    const QString subtitle = name(tracks.subtitle);
    if (!audio.isEmpty() && !subtitle.isEmpty())
        showToast(tr("%1 audio and %2 subtitles are not available here").arg(audio, subtitle));
    else if (!audio.isEmpty())
        showToast(tr("%1 audio is not available here").arg(audio));
    else if (!subtitle.isEmpty())
        showToast(tr("%1 subtitles are not available here").arg(subtitle));
    else if (tracks.audio || tracks.subtitle.value_or(-1) >= 0)
        showToast(tr("The chosen tracks are not available here"));
}

// Asks for a stream with the tracks that are chosen or remembered, again when
// the viewer changes them before it answers, and without them when the server
// refuses and nothing else plays. Empty when there is nothing left to change.
QCoro::Task<std::optional<PlaybackSession>> AppController::resolveWithTracks(MovieItem item, bool forceTranscode,
    PlayStart start, SeriesTrackPreferences remembered, bool autoAdvance, RequestGeneration::Token generation)
{
    const QPointer<AppController> guard(this);
    QList<MediaStreamInfo> streams;
    if (!item.mediaSources.isEmpty())
        streams = item.mediaSources.constFirst().streams;
    // The answer that plays if one with the remembered tracks is refused.
    std::optional<PlaybackSession> playable;
    StreamChoice refused;
    StreamChoice refusedChoice;
    // What the stream should have by now, chosen on this device or another.
    const auto wanted = [&] {
        if (start != PlayStart::Fresh && !refused.any())
            return m_player->wantedStreams();
        StreamChoice choice = m_player->awaitedTracks();
        if (start == PlayStart::Fresh)
            addRememberedStreams(choice, streams, remembered);
        return choice;
    };
    for (;;) {
        if (start == PlayStart::Replace || start == PlayStart::Tracks)
            item.resumeTicks = playbackPositionTicks(m_player->positionSeconds());
        const StreamChoice awaited = m_player->awaitedTracks();
        const StreamChoice asked = wanted();
        // Stream numbers mean something only within the file they are from.
        if (start != PlayStart::Fresh && asked.any() && item.mediaSources.isEmpty())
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
                    sayUnavailable(asked, streams);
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
        if (refused.any()) {
            StreamChoice missing = refused;
            if (missing.subtitle && besideTheStream(*session, *missing.subtitle))
                missing.subtitle.reset();
            sayUnavailable(missing, streams);
        }
        // The viewer went back past the start of this stream meanwhile.
        if ((start == PlayStart::Replace || start == PlayStart::Tracks)
            && playbackPositionTicks(m_player->positionSeconds()) + kHandoverSlackTicks < session->timelineOriginTicks)
            continue;
        if (start == PlayStart::Fresh && streams.isEmpty() && session->converted() && !session->live) {
            // Nothing listed this title's streams before the answer did.
            streams = session->mediaStreams;
            const bool drawnAnyway = asked.subtitle == -1 && session->deliveredStreams.subtitle.value_or(-1) >= 0;
            if ((wanted() != asked || drawnAnyway) && playable) {
                qInfo() << "app: asked once more for the remembered tracks; playing what came, subtitle drawn"
                        << session->deliveredStreams.subtitle.value_or(-1);
            } else if (wanted() != asked || drawnAnyway) {
                if (item.mediaSources.isEmpty())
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
    bool resumeQueueItem, bool autoAdvance)
{
    if (m_shuttingDown || stopIfSleepTimerExpired())
        co_return;
    m_playQueue->cancelEpisodeSuccessors();
    Diagnostics::Task task(QStringLiteral("playback_negotiate"),
        { { QStringLiteral("itemId"), playItem.id }, { QStringLiteral("title"), playItem.title },
            { QStringLiteral("type"), playItem.itemType } });
    const QPointer<AppController> guard(this);
    const RequestGeneration::Token generation = m_playbackLoadGeneration.next();
    m_negotiation = generation;
    const auto negotiated = qScopeGuard([guard, generation] {
        if (guard && guard->m_negotiation == generation)
            guard->m_negotiation.reset();
    });
    const bool restartActive = start != PlayStart::Fresh && start != PlayStart::Rejoin;

    if (!forceTranscode)
        m_codecFallbackAttempted = false;
    if (start == PlayStart::Fresh)
        m_retryStart = PlayStart::Fresh;
    clearPlaybackRetry();
    setLastLocalFiles({});
    m_lastLocalMuted = false;
    PlaybackSession session;
    const bool liveChannel = playItem.itemType == QStringLiteral("TvChannel");
    m_retryPositionTicks = liveChannel ? 0 : std::max<qint64>(0, playItem.resumeTicks);
    try {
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
            if (resumeQueueItem && m_staleQueueItems.contains(playItem.id)) {
                auto rows = co_await m_catalog->fetchItemsByIds(itemCoveredIds(playItem));
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
                if (rows.empty())
                    throw std::runtime_error("source_unavailable");
                const auto fresh = collapseMultiEpisodeItems(std::move(rows)).front();
                playItem.resumeTicks = normalizedResumeTicks(fresh.resumeTicks, playItem.runtimeTicks);
                m_activePlaybackItem.resumeTicks = playItem.resumeTicks;
                m_retryPositionTicks = playItem.resumeTicks;
                m_staleQueueItems.remove(playItem.id);
                m_playQueue->updateResumeTicks(playItem.id, playItem.resumeTicks);
            }
            SeriesTrackPreferences remembered = carriedTracks.value_or(SeriesTrackPreferences {});
            const SeriesTrackScope scope = m_provider->seriesTrackScope(playItem);
            if (start == PlayStart::Fresh && !carriedTracks && scope.isValid()) {
                remembered = co_await rememberedTracks(scope);
                if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                    co_return;
            }
            std::optional<PlaybackSession> resolved = co_await resolveWithTracks(
                playItem, forceTranscode, start, std::move(remembered), autoAdvance, generation);
            if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
                co_return;
            if (!resolved) {
                setBusy(false);
                co_return;
            }
            session = std::move(*resolved);
        }
    } catch (const std::exception&) {
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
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
    if (session.seriesTrackScope.isValid()) {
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
            setBusy(false);
            co_return;
        }
        // Chosen after the last answer was checked: asked for once this plays.
        StreamChoice latest = m_player->wantedStreams();
        for (const TrackKind kind : { TrackKind::Audio, TrackKind::Subtitle }) {
            if (madeForAnother(session, latest, kind))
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
    if (!restartActive && !forceTranscode) {
        co_await m_settings->applyDeferredTrackDefaults();
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
    }
    session.repeatMode = inGroup() ? QString() : m_playQueue->repeatMode();
    session.shuffled = m_playQueue->shuffled();
    m_activeMediaSourceId = session.mediaSourceId;
    m_activeSourceBitrate = session.sourceBitrate;
    m_activeSourceHeight = session.sourceHeight;
    m_activeSourceWidth = session.sourceWidth;
    m_activePlayMethod = session.playMethod;
    const int fileAudioDelayMs = restartActive ? m_player->fileAudioDelayMs() : 0;
    const int subtitleDelayMs = restartActive ? m_player->subtitleDelayMs() : 0;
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
        co_return;
    }
    m_settings->preparePlayback(m_provider->accountOf(session.itemId));
    session.initialMute = initialMute;
    session.autoAdvance = autoAdvance;
    m_activePlaybackLive = session.live;
    if (session.live)
        m_retryPositionTicks = 0;
    m_liveTv->notePlaying(playItem);
    liveClaim.handOff();
    m_retryStart = PlayStart::Rejoin;
    m_player->play(session, startPaused, restartActive);
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        co_return;
    if (!m_player->sessionActive() && !m_player->errorText().isEmpty()) {
        offerPlaybackRetry(Diagnostics::userError(m_player->errorText(), UserErrorFormatter::Context::Playback));
        co_return;
    }
    m_playingAccountId = m_provider->accountOf(session.itemId);
    emit playbackSourcesChanged();
    m_historyPlaybackAccount = m_playingAccountId;
    m_historyPlaybackItem = playItem;
    if (restartActive) {
        m_player->setFileAudioDelayMs(fileAudioDelayMs);
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
        m_player->setSubtitleDelayMs(subtitleDelayMs);
        if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
            co_return;
    }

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
    if (m_artwork)
        m_artwork->releaseMemory(aggressive);
    QPixmapCache::clear();
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
    if (aggressive)
        emit aggressiveMemoryPressure();
}

void AppController::shutdown()
{
    Diagnostics::Phase phase(QStringLiteral("shutdown"), QStringLiteral("app_controller_shutdown"));
    if (m_shuttingDown)
        return;
    m_shuttingDown = true;
    qInfo() << "app: shutdown requested";
    m_playQueue->flushPersistence();
    m_playQueue->setPersistenceEnabled(false);
    cancelSleepTimer();
    m_player->prepareForShutdown();
    m_prefetch->stop();
    m_libraryRetry.stop();
    m_provider->shutdown();
    m_player->teardownMpv();
}

void AppController::finishReports(int timeoutMs)
{
    const auto busy = [this] { return m_player->reporter()->stopInFlight() || m_itemState->writesPending(); };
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
    showToast(QStringLiteral("Logs cleared."));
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
        showErrorToast(QStringLiteral("Could not save diagnostics."));
        return {};
    }
#ifdef SPOOL_ANDROID
    emit diagnosticsReportSaved(path);
#else
    showToast(QStringLiteral("Diagnostics saved."));
#endif
    return path;
}

void AppController::setBusy(bool busy, const QString& busyText)
{
    if (m_busy == busy && m_busyText == busyText)
        return;
    m_busy = busy;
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
    const QString resolved
        = message.trimmed().isEmpty() ? QStringLiteral("Could not open the application database") : message.trimmed();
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
    if (!message.trimmed().isEmpty())
        emit toastMessage(message, isError);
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

void AppController::markQueueItemStale(const QString& itemId)
{
    for (int row = 0; row < m_playQueue->count(); ++row) {
        const auto item = m_playQueue->itemAt(row);
        if (itemCoversId(item, itemId))
            m_staleQueueItems.insert(item.id);
    }
}

void AppController::showFailure(const QString& detail, UserErrorFormatter::Context context)
{
    showErrorToast(Diagnostics::userError(detail, context));
}

void AppController::showPageFailure(const QString& detail, UserErrorFormatter::Context context)
{
    showPageErrorToast(Diagnostics::userError(detail, context));
}

// A play that failed before it reached the player ends every loading state,
// a queue step's included, and leaves the player showing the error.
void AppController::playbackStartFailed(const std::exception_ptr& error)
{
    // Try again repeats a request that left nothing playing, waiting tracks included.
    if (m_player->sessionActive() && m_player->playbackItemId() == m_activePlaybackItem.id)
        m_player->forgetAwaitedTracks();
    showPlaybackFailure(Diagnostics::userError(exceptionMessage(error), UserErrorFormatter::Context::Playback));
}

void AppController::showPlaybackFailure(const QString& message)
{
    setPlaybackTransition(false);
    setPlaybackRetrying(false);
    setBusy(false);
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

bool AppController::hasMissingSourceLibraries() const
{
    QSet<QString> loadedAccounts;
    for (const LibraryItem& library : m_libraries.libraries())
        loadedAccounts.insert(m_provider->accountOf(library.id));
    for (Provider *source : m_provider->sources()) {
        if (!loadedAccounts.contains(source->id()))
            return true;
    }
    return false;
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
    Async::runLatest(
        this, m_provider->fetchLibraryListing(m_libraries.libraries(), m_unconfirmedEmptyAccounts),
        m_libraryListGeneration, generation,
        [this, retry](const SourceHub::LibraryListing& listing) {
            m_unconfirmedEmptyAccounts = listing.unconfirmedEmptyAccounts;
            const std::vector<LibraryItem> previous = m_libraries.libraries();
            m_libraries.setLibraries(listing.libraries);
            if (!retry) {
                setBusy(false);
                m_librariesLoading = false;
            }
            if (!retry || listing.complete() || m_libraries.libraries() != previous)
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
            setBusy(false);
            m_librariesLoading = false;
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
            || planLibraryQuery(m_browse->query(), options) != m_libraryQueryPlan)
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
        for (MovieItem& item : page.items)
            m_catalog->applyLocalPlaybackState(item);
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
        setBusy(false);
        const QString message = Diagnostics::userError(QString::fromUtf8(error.what()));
        if (append || !m_browse->failLoad(message))
            showPageErrorToast(message);
        return;
    }
    // Keep the warm cache in sync with what the user just saw so the next
    // open of this library can skip the refresh while the data is fresh.
    if (!append && page.startIndex == 0 && m_prefetch && m_libraryQueryPlan.localFilters.isEmpty())
        m_prefetch->storePage(cacheKey, page);
    setBusy(false);
}

void AppController::beginBrowse(BrowseLoad mode)
{
    const BrowseDescriptor descriptor = m_browse->descriptor();
    if (!descriptor.isValid() || !m_catalog->signedIn())
        return;

    const RequestGeneration::Token generation = m_libraryLoadGeneration.next();
    m_catalog->cancelRequests(BrowseScope);
    const QVariantMap query = descriptor.kind == BrowseKind::Library ? m_browse->query() : QVariantMap {};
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
                qInfo() << "library open: cache fresh, skipping refresh" << descriptor.name << cachedCount
                        << "age_ms=" << ageMs;
                m_browse->setLoadingMore(false);
                return;
            }
            qInfo() << "library open: showing cached page while refreshing" << descriptor.name << cachedCount;
        }
    } else if (mode == BrowseLoad::Reset) {
        m_browse->clear();
        m_browse->setLoadingMore(true);
    }

    Async::runLatest(
        this, fetchCurrentBrowsePage(descriptor, m_libraryQueryPlan, 0, 0, std::nullopt, generation),
        m_libraryLoadGeneration, generation,
        [this, cacheKey](const BrowsePageResult& result) {
            m_librarySourceOffset = result.nextSourceOffset;
            showCurrentItemsPage(result.page, cacheKey, false);
        },
        [this](const std::exception_ptr& error) {
            const QString message = Diagnostics::userError(exceptionMessage(error));
            if (!m_browse->failLoad(message))
                showPageErrorToast(message);
        });
}

void AppController::refreshBrowse()
{
    const QString libraryId = m_browse->libraryId();
    const QString containerId = m_browse->containerId();
    // Rows stay up while their replacements load, unless what they came from is gone.
    const bool available = libraryId.isEmpty()
        ? !containerId.isEmpty() && m_provider->source(m_provider->accountOf(containerId))
        : !m_libraries.libraryById(libraryId).id.isEmpty();
    beginBrowse(available ? BrowseLoad::Refresh : BrowseLoad::Reset);
}

QVariantMap AppController::browsePlace() const
{
    const BrowseDescriptor descriptor = m_browse->descriptor();
    if (!descriptor.isValid())
        return {};
    return { { QStringLiteral("browseKind"), m_browse->viewKind() }, { QStringLiteral("browseId"), descriptor.id },
        { QStringLiteral("browseName"), m_browse->title() },
        { QStringLiteral("browseCollection"), m_browse->libraryCollectionType() } };
}

bool AppController::returnToBrowse(const QVariantMap& place)
{
    const QString kind = place.value(QStringLiteral("browseKind")).toString();
    const QString id = place.value(QStringLiteral("browseId")).toString();
    const QString name = place.value(QStringLiteral("browseName")).toString();
    const QString collectionType = place.value(QStringLiteral("browseCollection")).toString();
    if (kind.isEmpty())
        return false;
    const BrowseDescriptor current = m_browse->descriptor();
    // A genre or studio has no ID of its own; its name and kind of title tell it apart.
    if (current.isValid() && m_browse->viewKind() == kind && current.id == id
        && (!id.isEmpty() || (m_browse->title() == name && m_browse->libraryCollectionType() == collectionType)))
        return false;
    if (kind == QStringLiteral("library"))
        return openLibraryById(id);
    if (kind == QStringLiteral("genre") || kind == QStringLiteral("studio")) {
        openNamedCollection(kind, name, collectionType);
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

void AppController::openNamedCollection(const QString& kind, const QString& value, const QString& collectionType)
{
    const QString name = value.trimmed();
    if (name.isEmpty() || (kind != QStringLiteral("genre") && kind != QStringLiteral("studio")))
        return;
    m_browse->enterNamedCollection(kind, name, collectionType);
    beginBrowse();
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
        { QStringLiteral("label"), QStringLiteral("Auto") },
        { QStringLiteral("detail"), m_quality ? m_quality->autoDescription() : QStringLiteral("Direct Play") },
        { QStringLiteral("bitrate"), 0 },
        { QStringLiteral("height"), 0 },
        { QStringLiteral("selected"), override <= 0 && heightOverride <= 0 },
    });

    const SourceAnalysis source = typedSourceAnalysis();
    const qint64 sourceBitrate = source.bitrate;
    const int sourceHeight = source.qualityHeight;

    options.push_back(QVariantMap {
        { QStringLiteral("label"), QStringLiteral("Original") },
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
    // audio and subtitle tracks they had selected.
    if (m_playbackLookupPending || !m_player->sessionActive() || m_activePlaybackItem.id.isEmpty())
        return;
    const qint64 positionTicks = playbackPositionTicks(m_player->positionSeconds());
    const MovieItem resumeItem = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
    m_qualityFallbackBitrate = previousBitrate;
    m_qualityFallbackHeight = previousHeight;
    // Resolving again is a network round trip. Leaving the old core up for it
    // keeps the picture on screen until the replacement is ready to start;
    // play() still tears it down synchronously before the new one begins.
    setBusy(true, QStringLiteral("Changing quality…"));
    Async::runScoped(
        this, startPlayback(resumeItem, false, false, PlayStart::Replace), []() {},
        [this](const std::exception_ptr& error) {
            restorePreviousQuality();
            const StreamChoice awaited = m_player->awaitedTracks();
            playbackStartFailed(error);
            // The quality failed, not the track chosen meanwhile.
            if (awaited.any() && !m_player->awaitedTracks().any()) {
                m_player->awaitTracks(awaited);
                restartForTracks(awaited.audio ? TrackKind::Audio : TrackKind::Subtitle);
            }
        },
        "playback quality change");
}

void AppController::awaitOrSelectTrack(TrackKind kind, int streamIndex)
{
    // Meant for the film that is about to play, not the one it replaces.
    const bool opening = m_negotiation && m_playbackLoadGeneration.isCurrent(*m_negotiation)
        && (!m_player->sessionActive() || m_player->playbackItemId() != m_activePlaybackItem.id);
    if (m_playbackLookupPending || opening)
        m_player->awaitTrack(kind, streamIndex);
    else if (kind == TrackKind::Audio)
        m_player->selectAudioStreamIndex(streamIndex);
    else
        m_player->selectSubtitleStreamIndex(streamIndex);
}

void AppController::restartForTracks(TrackKind kind)
{
    if (!m_player->awaitedTracks().any())
        return;
    if (m_playbackLookupPending || m_player->playbackItemId() != m_activePlaybackItem.id) {
        // Another film is on its way; these are not its tracks.
        m_player->forgetAwaitedTracks();
        return;
    }
    // The answer under way is checked against what is awaited before it plays.
    if (m_negotiation && m_playbackLoadGeneration.isCurrent(*m_negotiation))
        return;
    const MovieItem resumeItem
        = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, playbackPositionTicks(m_player->positionSeconds()));
    setBusy(true, kind == TrackKind::Audio ? tr("Changing audio…") : tr("Changing subtitles…"));
    Async::runScoped(
        this, startPlayback(resumeItem, false, false, PlayStart::Tracks), []() {},
        [this](const std::exception_ptr& error) {
            // The stream without it still plays, and the track can be tried again.
            const StreamChoice awaited = m_player->awaitedTracks();
            if (!refusesTracks(error)) {
                playbackStartFailed(error);
                return;
            }
            m_player->forgetAwaitedTracks();
            setBusy(false);
            sayUnavailable(awaited, m_player->sourceStreams());
        },
        "playback track change");
}

void AppController::handlePlaybackStopped(const QString& itemId, qint64 positionTicks, bool watched, bool reachedEnd,
    quint64 reportId, bool autoAdvanceAllowed)
{
    qInfo() << "app: playback stopped" << itemId << positionTicks << watched << reachedEnd;
    const MovieItem successor = watched && itemId == m_activePlaybackItem.id
        ? m_playQueue->nextUnplayedEpisode(m_activePlaybackItem)
        : MovieItem {};
    m_itemState->recordPlaybackStopped(m_activePlaybackItem, itemId, positionTicks, watched, successor, reportId);
    m_playQueue->updateResumeTicks(itemId, watched ? 0 : positionTicks);
    if (itemId == m_activePlaybackItem.id && !m_activePlaybackLive && positionTicks > 0)
        m_retryPositionTicks = watched ? 0 : positionTicks;
    if (!reachedEnd || m_activePlaybackItem.id != itemId || m_playbackLookupPending || inGroup()) {
        setPlaybackTransition(false);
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
    // A track of the film that ended says nothing about the next one.
    m_player->forgetAwaitedTracks();
    const bool continueQueue = m_playQueue->advanceAfterCompletion();
    if (continueQueue) {
        // Hold the surface across the gap while the next (or repeated) item is
        // negotiated and decoded.
        setPlaybackTransition(true);
        playQueueCurrent(repeatCurrent, {}, false, !repeatCurrent);
    } else {
        setPlaybackTransition(true);
        m_playQueue->enqueueEpisodeSuccessors(m_activePlaybackItem);
    }
}

bool AppController::mayAdvanceAtEnd(bool autoAdvanceAllowed) const
{
    if (m_playQueue->repeatMode() == QStringLiteral("RepeatOne")
        || m_activePlaybackItem.itemType != QStringLiteral("Episode"))
        return true;
    if (!autoAdvanceAllowed || !m_upNextPolicy.allowsEpisodeAdvanceAtEnd())
        return false;
    const MovieItem next = m_playQueue->itemAt(m_playQueue->nextIndex());
    return autoAdvanceEpisodes() || (!next.id.isEmpty() && next.itemType != QStringLiteral("Episode"));
}

bool AppController::advancesAfterEnd(const QString& itemId, bool autoAdvanceAllowed) const
{
    const auto stop = m_playbackStopPolicy.mode();
    const bool stopping = stop == PlaybackStopPolicy::Mode::AfterCurrent
        || (stop == PlaybackStopPolicy::Mode::Timed && sleepTimerRemainingSeconds() == 0);
    return !m_shuttingDown && m_activePlaybackItem.id == itemId && !m_playbackLookupPending && !inGroup() && !stopping
        && m_playQueue->repeatMode() != QStringLiteral("RepeatOne") && m_playQueue->canGoNext()
        && mayAdvanceAtEnd(autoAdvanceAllowed);
}

void AppController::setPlaybackTransition(bool transition)
{
    if (m_playbackTransition == transition)
        return;
    m_playbackTransition = transition;
    emit playbackTransitionChanged();
    if (!transition)
        return;

    // Normally the next item becoming visible clears this. If it never
    // arrives — a negotiate that fails or hangs — the shell must not be left
    // holding a player surface over nothing.
    const quint64 generation = ++m_playbackTransitionGeneration;
    QTimer::singleShot(kPlaybackTransitionTimeoutMs, this, [this, generation]() {
        if (generation == m_playbackTransitionGeneration)
            setPlaybackTransition(false);
    });
}

void AppController::offerPlaybackRetry(const QString& message)
{
    setPlaybackRetrying(false);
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
