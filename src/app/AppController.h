#pragma once

#include "../cache/DatabaseManager.h"
#include "../common/RequestGeneration.h"
#include "../common/UserErrorFormatter.h"
#include "../media/MediaTypes.h"
#include "../models/LibraryListModel.h"
#include "../models/MovieGridModel.h"
#include "../models/WatchHistoryModel.h"
#include "../player/PlayQueueController.h"
#include "../player/PlayerController.h"
#include "../player/UpNextPolicy.h"
#include "BrowseSessionController.h"
#include "ContentModelController.h"
#include "HomeModelController.h"
#include "LibraryQuery.h"
#include "LiveSessionOpener.h"
#include "LiveTvController.h"
#include "PlaybackStopPolicy.h"
#include "RebufferMonitor.h"
#include "RemoteTargetsController.h"
#include "SearchController.h"
#include "SettingsController.h"

#include <QCoroTask>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QLockFile>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <optional>
#include <span>

#include <vector>

namespace Spool {

class ArtworkService;
class Catalog;
class GroupPlaybackController;
class LibraryPrefetchController;
class PlaybackSource;
class SourceHub;
class SettingsSyncController;
class StreamQualityControl;
class UserItemStateController;
class TlsTrustController;
// The composition root: it owns the source-agnostic controllers, wires them
// to the player and the queue, and reaches media only through the SourceHub,
// which stands for every enabled account at once.
class AppController final : public QObject {
    Q_OBJECT
    friend struct LiveTvAppTestAccess;
    friend struct PlaybackSourceSwitchTestAccess;
    Q_PROPERTY(Spool::WatchHistoryModel *watchHistory READ watchHistory CONSTANT)
    Q_PROPERTY(bool busy MEMBER m_busy NOTIFY busyChanged)
    // True only while the queue is stepping from one item to the next, so the
    // shell can hold the player surface up instead of dropping to the page
    // behind it for the length of a negotiate.
    Q_PROPERTY(bool playbackTransition MEMBER m_playbackTransition NOTIFY playbackTransitionChanged)
    Q_PROPERTY(QString playbackRetryMessage READ playbackRetryMessage NOTIFY playbackRetryMessageChanged)
    Q_PROPERTY(bool playbackRetrying READ playbackRetrying NOTIFY playbackRetryingChanged)
    Q_PROPERTY(bool hasOneShotFiles READ hasOneShotFiles NOTIFY localFilesChanged)
    Q_PROPERTY(QString busyText MEMBER m_busyText NOTIFY busyChanged)
    Q_PROPERTY(QString errorText MEMBER m_errorText NOTIFY errorTextChanged)
    Q_PROPERTY(QString startupError READ startupError NOTIFY startupErrorChanged)
    Q_PROPERTY(bool initialized READ initialized NOTIFY initializedChanged)
    Q_PROPERTY(QString connectionSpeedDescription READ connectionSpeedDescription NOTIFY streamingQualityChanged)

    Q_PROPERTY(QString sleepTimerMode READ sleepTimerMode NOTIFY sleepTimerChanged)
    Q_PROPERTY(int sleepTimerMinutes READ sleepTimerMinutes NOTIFY sleepTimerChanged)
    Q_PROPERTY(int sleepTimerRemainingSeconds READ sleepTimerRemainingSeconds NOTIFY sleepTimerChanged)
    Q_PROPERTY(Spool::MovieItem upNextItem READ upNextItem NOTIFY upNextItemChanged)
    Q_PROPERTY(QString upNextEpisodeCode READ upNextEpisodeCode NOTIFY upNextItemChanged)
    Q_PROPERTY(int upNextRemainingSeconds READ upNextRemainingSeconds NOTIFY upNextCountdownChanged)
    Q_PROPERTY(double upNextProgress READ upNextProgress NOTIFY upNextCountdownChanged)
    // The playing item and its other copies (empty when it has none, or when
    // a group or live stream pins the source).
    Q_PROPERTY(QString playingItemId READ playingItemId NOTIFY playbackSourcesChanged)
    Q_PROPERTY(QStringList playbackAlternates READ playbackAlternates NOTIFY playbackSourcesChanged)
    // {itemId, name, quality, message} while a better copy is offered after
    // heavy buffering; empty otherwise.
    Q_PROPERTY(QVariantMap bufferingPrompt READ bufferingPrompt NOTIFY bufferingPromptChanged)
    // AppControllerPlayProblem.cpp. Why a Play the viewer asked for could not
    // start, while its dialog is up: {itemId, accountId, sourceName, issue,
    // retry, otherSource}; empty otherwise. Once every copy has refused it
    // names no source and offers only trying again.
    Q_PROPERTY(QVariantMap playProblem READ playProblem NOTIFY playProblemChanged)
    // The last such problem of each title, by item ID, until a Play of it
    // starts, its account's issues change or the account restarts.
    Q_PROPERTY(QVariantMap playProblems READ playProblems NOTIFY playProblemChanged)
    // The title a Play the viewer asked for is starting, while busy says it is.
    Q_PROPERTY(QString startingPlayItemId READ startingPlayItemId NOTIFY startingPlayItemIdChanged)

public:
    AppController(DatabaseManager *database, SourceHub *provider, ArtworkService *artwork, PlayerController *player,
        QObject *parent = nullptr);
    void attachSettingsSync(SettingsSyncController *sync)
    {
        m_settingsSync = sync;
    }
    void attachRemoteTargets(RemoteTargetsController *targets)
    {
        m_remoteTargets = targets;
    }
    void revokeAccountIdentity(const QString& accountId, bool restarting = false);

    WatchHistoryModel *watchHistory()
    {
        return &m_watchHistory;
    }
    ArtworkService *artwork() const
    {
        return m_artwork;
    }
    LibraryListModel *libraries()
    {
        return &m_libraries;
    }
    // Consecutive library listings that missed an account.
    int libraryRetries() const
    {
        return m_libraryRetries;
    }
    BrowseSessionController *browse()
    {
        return m_browse;
    }
    HomeModelController *home()
    {
        return m_home;
    }
    LiveTvController *liveTv()
    {
        return m_liveTv;
    }
    ContentModelController *content()
    {
        return m_content;
    }
    UserItemStateController *itemState()
    {
        return m_itemState;
    }
    SearchController *search()
    {
        return m_search;
    }
    PlayerController *player()
    {
        return m_player;
    }
    PlayQueueController *playQueue()
    {
        return m_playQueue;
    }
    SettingsController *settings()
    {
        return m_settings;
    }
    SettingsSyncController *settingsSync()
    {
        return m_settingsSync;
    }
    GroupPlaybackController *group()
    {
        return m_group;
    }
    bool initialized() const
    {
        return m_initialized;
    }

    Q_INVOKABLE void initialize();
    void shutdown();
    // Waits for the last stop report and item writes on their way to a source,
    // which go with the providers. Runs its own event loop.
    void finishReports(int timeoutMs);
    Q_INVOKABLE void goHome();
    Q_INVOKABLE void openLibrary(int index);
    Q_INVOKABLE bool openLibraryById(const QString& libraryId);
    Q_INVOKABLE void playFromModel(QObject *model, int index, bool fromStart = false);
    Q_INVOKABLE void playFromHistory(const QString& accountId, const QString& itemId);
    Q_INVOKABLE void playItemId(const QString& itemId, bool fromStart = false);
    // Explicit local launch path: inbound/CLI playback must never be relayed.
    void playLocalItemId(const QString& itemId, bool fromStart = false, bool muted = false);
    // Another copy of a title, from the progress made on the copy shown:
    // `positionTicks` into a cut `runtimeTicks` long.
    Q_INVOKABLE void playItemIdFrom(const QString& itemId, qint64 positionTicks, qint64 runtimeTicks);
    Q_INVOKABLE void playLocalFiles(const QList<QUrl>& urls, bool append = false);
    bool playExternalFiles(const QList<QUrl>& urls, bool append, qint64 startTicks, bool muted, bool retrying = false);
    // Validated same-user automation; shares group/local semantics with inbound controls.
    bool handleLocalControl(const QVariantMap& command);
    Q_INVOKABLE void transferPlaybackToRemote();
    void stopPlayback();
    Q_INVOKABLE void retryPlayback();
    bool hasOneShotFiles() const;
    QString playbackRetryMessage() const
    {
        return m_playbackRetryMessage;
    }
    bool playbackRetrying() const
    {
        return m_playbackRetrying;
    }
    void stepLocalPlaybackQueue(int direction);
    Q_INVOKABLE void playQueueNext();
    Q_INVOKABLE void playQueuePrevious();
    Q_INVOKABLE void playQueueItem(int index);
    Q_INVOKABLE void setRepeatMode(const QString& mode);
    QString sleepTimerMode() const;
    int sleepTimerMinutes() const
    {
        return m_playbackStopPolicy.durationMinutes();
    }
    int sleepTimerRemainingSeconds() const;
    Q_INVOKABLE void setSleepTimerMinutes(int minutes);
    Q_INVOKABLE void stopAfterCurrentItem();
    const MovieItem& upNextItem() const
    {
        return m_upNextItem;
    }
    QString upNextEpisodeCode() const
    {
        return itemEpisodeCode(m_upNextItem);
    }
    int upNextRemainingSeconds() const
    {
        return m_upNextCountdown.remainingSeconds;
    }
    double upNextProgress() const
    {
        return m_upNextCountdown.progress;
    }
    Q_INVOKABLE void setUpNextScrubbing(bool scrubbing);
    Q_INVOKABLE void playUpNext();
    Q_INVOKABLE void watchUpNextCredits();
    Q_INVOKABLE void dismissUpNext();
    // The queue panel edits through these rather than reaching for the
    // PlayQueue singleton, so a SyncPlay group cannot be desynchronised by a
    // drag that never passed a guard. A reorder gesture previews locally on
    // every step — waiting on a round trip per step would make a held D-pad key
    // unusable — and publishes once, on drop.
    Q_INVOKABLE bool previewQueueMoveRange(int from, int count, int to);
    Q_INVOKABLE void commitQueueMoveRange(int from, int count, int to);
    Q_INVOKABLE void removeQueueItem(int index);
    Q_INVOKABLE void playNextFromItem(const MovieItem& item);
    Q_INVOKABLE void addToQueueFromItem(const MovieItem& item);
    // Queue every episode of a season or series without opening it first.
    Q_INVOKABLE void queueEpisodicContainer(const QString& seriesId, const QString& seasonId, bool next);
    Q_INVOKABLE void playModel(MovieGridModel *model, bool shuffled = false);
    Q_INVOKABLE void playEpisodicContainer(const QString& seriesId, const QString& seasonId = {});
    Q_INVOKABLE void cancelEpisodicPlaybackSelection();
    // What the browse grid is showing, for the route it is left on, and that
    // listing back again. There is one grid, so another visit may have
    // replaced it; false when nothing had to change.
    Q_INVOKABLE QVariantMap browsePlace() const;
    Q_INVOKABLE bool returnToBrowse(const QVariantMap& place);
    Q_INVOKABLE void openNamedCollection(const QString& kind, const QString& name, const QString& collectionType = {});
    Q_INVOKABLE void onMemoryPressure(const QString& level);
    Q_INVOKABLE void clearError();
    QString startupError() const
    {
        return m_startupError;
    }
    void setStartupError(const QString& message);
    Q_INVOKABLE void quitWithFailure();
    Q_INVOKABLE void clearLogs();
    Q_INVOKABLE QString diagnosticsPreview() const;
    Q_INVOKABLE QString saveDiagnosticsReport();
    // Copy written for the viewer by Spool or a provider (including successes
    // and names) is shown as written. Raw failure detail must go through
    // showFailure instead: the formatter rejects or reclassifies anything that
    // is not a plain sentence. Background problems share a cooldown; explicit
    // actions bypass it for immediate retry.
    void showToast(const QString& message, bool isError = false);
    Q_INVOKABLE void showErrorToast(const QString& message);
    void showPageErrorToast(const QString& message);
    void showProblem(const QString& message, bool background = false);
    // The same, except while a Play the viewer asked for is starting from that
    // account: how that Play ends says it.
    void showAccountProblem(const QString& message, bool background, const QString& accountId);
    void showFailure(const QString& detail, UserErrorFormatter::Context context = UserErrorFormatter::Context::General);
    void showPageFailure(
        const QString& detail, UserErrorFormatter::Context context = UserErrorFormatter::Context::General);

    // Quality picker for the player overlay. Row zero is Auto and carries a
    // description of where the automatic ceiling came from; the rest are fixed
    // ceilings below the source bitrate. Choosing one restarts the stream at
    // the current position because the server decides direct play against the
    // ceiling it was handed at negotiation time.
    Q_INVOKABLE QVariantList streamingQualityOptions() const;
    QVariantMap streamingQualitySource() const;
    Q_INVOKABLE void selectStreamingQuality(qint64 bitrate, int height = 0);
    QString connectionSpeedDescription() const;
    Q_INVOKABLE void refreshConnectionSpeed();

    // AppControllerSources.cpp: playing another copy of the same title.
    QString playingItemId() const
    {
        return m_activePlaybackItem.id;
    }
    QStringList playbackAlternates() const;
    QVariantMap bufferingPrompt() const
    {
        return m_bufferingPrompt;
    }
    // Restarts on another copy at the same position, carrying the audio and
    // subtitle choice over by language.
    Q_INVOKABLE void switchPlaybackSource(const QString& itemId);
    Q_INVOKABLE void acceptBufferingPrompt();
    Q_INVOKABLE void dismissBufferingPrompt();

    // AppControllerPlayProblem.cpp.
    QVariantMap playProblem() const;
    QVariantMap playProblems() const;
    QString startingPlayItemId() const
    {
        // The player shows its own progress once it has the stream.
        return m_openingItemId.isEmpty() ? m_viewerPlay.itemId : QString();
    }
    // Closes the dialog; the title's page keeps the problem.
    Q_INVOKABLE void dismissPlayProblem();
    // Makes a title's failed request again, or the dialog's when none is named.
    Q_INVOKABLE void retryPlay(const QString& itemId = {});
    // Plays the copy the dialog offers, as the viewer asked for the first one.
    Q_INVOKABLE void playOtherSource();
    // Signing in again is part of the same request: it is kept while the
    // viewer signs in, and goes on once that account is back.
    Q_INVOKABLE void keepPlayForSignIn();
    Q_INVOKABLE void playAfterSignIn(const QString& accountId);
    Q_INVOKABLE void forgetPlayForSignIn();

signals:
    void busyChanged();
    void playbackTransitionChanged();
    void playbackRetryMessageChanged();
    void playbackRetryingChanged();
    void localFilesChanged();
    void sleepTimerChanged();
    void upNextItemChanged();
    void upNextCountdownChanged();
    void streamingQualityChanged();
    void playbackSourcesChanged();
    void bufferingPromptChanged();
    void playProblemChanged();
    void startingPlayItemIdChanged();
    void errorTextChanged();
    void startupErrorChanged();
    void initializedChanged();
    void aggressiveMemoryPressure();
    void toastMessage(const QString& message, bool isError);
    void pageErrorToast(const QString& message);
    void remoteUiActionRequested(const QString& action);
    void remoteMessageRequested(const QString& message);
    void remoteContentRequested(const QString& itemId, const QString& itemType, const QString& title);
    // The stored or per-instance device identity is known; providers start.
    void deviceIdentityReady(const QString& deviceId);
    void clearLogsRequested();
    void diagnosticsReportSaved(const QString& path);

private:
    int claimInstanceSlot();
    void setBusy(bool busy, const QString& busyText = {});
    void setPlaybackRetrying(bool retrying);
    void offerPlaybackRetry(const QString& message);
    void clearPlaybackRetry();
    void rememberLocalQueue();
    void setLastLocalFiles(QList<QUrl> files);
    void setErrorText(const QString& errorText);
    QCoro::Task<void> initializeAsync();
    void resetVisibleModels();
    void suspendAccountItems(const QString& accountId);
    // A retry refreshes Home only when the list changes or becomes complete.
    void loadLibraries(bool retry = false);
    bool hasMissingSourceLibraries() const;
    void loadMoreCurrentItems();
    void loadBrowseBlock(int start);
    void loadBrowseIndex();
    void showCurrentItemsPage(const PagedMovieItems& page, const QString& cacheKey, bool append);
    void loadLibraryFilterOptions(const LibraryItem& library, bool deferBrowse);
    enum class BrowseLoad { Reset, UseCache, Refresh };
    struct BrowsePageResult {
        PagedMovieItems page;
        int nextSourceOffset = 0;
    };
    QCoro::Task<BrowsePageResult> fetchCurrentBrowsePage(BrowseDescriptor descriptor, LibraryQueryPlan plan,
        int startIndex, int sourceOffset, std::optional<QString> cursor, RequestGeneration::Token generation);
    void beginBrowse(BrowseLoad mode = BrowseLoad::Reset);
    void refreshBrowse();
    // Lets the playing live channel go and waits for its stream to close.
    QCoro::Task<void> releaseLiveStream();
    QCoro::Task<void> startPlayback(MovieItem playItem, bool startPaused = false, bool forceTranscode = false,
        int audioStreamIndex = -2, int subtitleStreamIndex = -2, bool restartActive = false,
        std::optional<bool> initialMute = {}, std::optional<SeriesTrackPreferences> carriedTracks = {},
        bool resumeQueueItem = false, bool autoAdvance = false);
    // nullopt is an explicitly local internal operation. A user operation captures
    // even the local selection, so a later target change invalidates its lookup.
    using PlayDestination = std::optional<RemoteTargetsController::Selection>;
    PlayDestination userPlayDestination() const;
    bool destinationIsCurrent(const PlayDestination& destination) const;
    // A Play whose destination changed while it was being looked up is over.
    bool destinationGone(const PlayDestination& destination);
    bool dispatchRemotePlay(const PlayDestination& destination, std::span<const MovieItem> items, int startIndex,
        bool fromStart, const QString& mode = QStringLiteral("now"),
        std::optional<qint64> positionTicks = std::nullopt);
    struct CarriedPosition {
        qint64 positionTicks = 0;
        qint64 runtimeTicks = 0;
    };
    void fetchPlayItem(const QString& itemId, bool fromStart, PlayDestination destination,
        const QString& historyAccount = {}, bool muted = false, std::optional<CarriedPosition> carried = {});
    // One play request spans item details, album/episode expansion and
    // negotiation. A newer request or an explicit Stop retires every earlier
    // stage and its callbacks.
    RequestGeneration::Token cancelPendingPlaybackRequests(bool cancelGroup = false);
    void cancelSleepTimer();
    bool stopIfSleepTimerExpired();
    bool autoAdvanceEpisodes() const;
    bool upNextEligible() const;
    void scheduleUpNextUpdate();
    void updateUpNext();
    void chooseUpNext(UpNextPolicy::Choice choice);
    QString containerOf(const MovieGridModel *model) const;
    void playList(const QString& containerId, const std::shared_ptr<const std::vector<MovieItem>>& items,
        int startIndex, bool shuffled);
    void playQueuedItems(const std::vector<MovieItem>& items, int startIndex, bool fromStart,
        PlayDestination destination, std::optional<qint64> explicitPositionTicks = {}, bool muted = false);
    bool modelIsOrderedList(MovieGridModel *model) const;
    void playAlbumFrom(const MovieItem& track, bool fromStart, PlayDestination destination);
    bool inGroup() const;
    void groupOrLocalTogglePause();
    void setPlaybackTransition(bool transition);
    bool restorePreviousQuality();
    // Its saved position is asked for again before the queue resumes it.
    void markQueueItemStale(const QString& itemId);
    void playbackStartFailed(const std::exception_ptr& error, const QString& itemId = {});
    void showPlaybackFailure(const QString& message);
    void endPlaybackStart();
    void streamFailed(const QString& detail);
    // Whether the end of the playing item may move the queue on, and whether
    // it will, to an item already in the queue.
    bool mayAdvanceAtEnd(bool autoAdvanceAllowed) const;
    bool advancesAfterEnd(const QString& itemId, bool autoAdvanceAllowed) const;
    QString queueEntryId(int index) const;
    bool enqueueForGroup(const MovieItem& item, bool queueNext);
    // Into the group's queue while in a group, otherwise the local one.
    bool enqueueItems(const std::vector<MovieItem>& items, bool next);
    // A uniformly random playable row, or -1 when there is none.
    static int randomPlayableIndex(const std::vector<MovieItem>& items);
    void playQueuedItem(const MovieItem& item, bool fromStart, PlayDestination destination,
        std::optional<qint64> explicitPositionTicks = {}, bool muted = false);
    void playEpisodeWithContext(const MovieItem& episode, int direction, bool fromStart, PlayDestination destination,
        std::optional<qint64> explicitPositionTicks = {}, bool muted = false);
    void playLocalQueueNext(PlayDestination destination);
    void playLocalQueuePrevious(PlayDestination destination);
    // `autoAdvance`: Spool moved on by itself or by "next"; the viewer did not
    // open this item.
    void playQueueCurrent(bool fromStart = false, std::optional<qint64> explicitPositionTicks = {}, bool muted = false,
        bool autoAdvance = false);
    void startQueuedPlayback(bool fromStart = false, std::optional<qint64> explicitPositionTicks = {},
        bool muted = false, bool autoAdvance = false);
    // AppControllerRemote.cpp: commands another client sent through a source.
    void handleRemoteCommand(const QString& accountId, const QVariantMap& command);
    void playRemoteItems(const QString& accountId, const QVariantMap& command);
    void queueRemoteItems(const QStringList& itemIds, bool next);
    // A channel the viewer pressed, or the next one while zapping.
    void playChannel(const MovieItem& channel, bool pressed);
    void handlePlaybackStopped(const QString& itemId, qint64 positionTicks, bool watched, bool reachedEnd,
        quint64 reportId, bool autoAdvanceAllowed);

    struct SourceAnalysis {
        qint64 bitrate = 0;
        int width = 0;
        int height = 0;
        int qualityHeight = 0;
    };
    SourceAnalysis typedSourceAnalysis() const;
    void connectSourceSwitching();
    void observeBuffering();
    void offerBetterSource(const QString& itemId);
    void setBufferingPrompt(const QVariantMap& prompt);

    // AppControllerPlayProblem.cpp. A copy that would not start.
    struct Refusal {
        QString itemId;
        QString sourceName;
        QString summary;
        bool retry = false;
    };
    // What the viewer asked to play: one title or list, from one place, in
    // one choice of languages. "Play from", "Try again" and "Sign in again"
    // all hand this on as it is. playbackStartFailed says who answers when it
    // can't start.
    struct ViewerPlay {
        QString itemId = {};
        QString playedId = {}; // the item that plays for it, usually the same
        bool fromStart = false;
        bool container = false; // an album, a show or a season
        bool local = false; // never sent to a selected device
        std::optional<CarriedPosition> position = {}; // where it resumes, once known
        std::optional<SeriesTrackPreferences> tracks = {}; // picked on another copy
        SeriesTrackScope series = {}; // whose remembered tracks count otherwise
        std::vector<Refusal> refusals = {}; // the copies that refused in this attempt
        std::function<void()> replay = {}; // exactly this request again
    };
    void beginViewerPlay(ViewerPlay play);
    // The title asked for plays as another item: a programme as its channel,
    // an episode as the file that holds it, a show as its next episode.
    void viewerPlayRuns(const QString& itemId, const QString& playedId);
    // `item` is about to be asked for, with the position it will resume at.
    void noteViewerPlayItem(const MovieItem& item);
    std::optional<CarriedPosition> knownPosition(MovieItem item) const;
    void endViewerPlay();
    // The same Play is already on its way; another press adds nothing.
    bool viewerPlayPending(const QString& itemId, bool fromStart) const;
    // `itemId`, played as `asked` was.
    void playCopy(const QString& itemId, const ViewerPlay& asked);
    void offerOtherSource();
    // True when the failure was the viewer's Play, so it needs no toast: it is
    // now a problem, or the viewer called the Play off.
    bool viewerPlayFailed(const QString& playedId, const std::exception_ptr& error);
    void playStarted(const QString& playedId);
    void connectPlayProblems();
    void forgetPlayProblems(const std::function<bool(const QString& accountId, const QVariantList& issues)>& stale);

    DatabaseManager *m_database = nullptr;
    SourceHub *m_provider = nullptr;
    Catalog *m_catalog = nullptr;
    PlaybackSource *m_playback = nullptr;
    // Null when the provider lacks the matching capability.
    StreamQualityControl *m_quality = nullptr;
    GroupPlaybackController *m_group = nullptr;
    RemoteTargetsController *m_remoteTargets = nullptr;
    ArtworkService *m_artwork = nullptr;
    PlayerController *m_player = nullptr;
    PlayQueueController *m_playQueue = nullptr;
    QSet<QString> m_staleQueueItems;
    ContentModelController *m_content = nullptr;
    BrowseSessionController *m_browse = nullptr;
    HomeModelController *m_home = nullptr;
    LiveTvController *m_liveTv = nullptr;
    LiveSessionOpener *m_liveSessions = nullptr;
    SettingsController *m_settings = nullptr;
    SettingsSyncController *m_settingsSync = nullptr;
    LibraryPrefetchController *m_prefetch = nullptr;
    UserItemStateController *m_itemState = nullptr;
    SearchController *m_search = nullptr;
    quint64 m_episodeQueueGeneration = 0;
    quint64 m_albumQueueGeneration = 0;
    bool m_episodeQueuePending = false;
    LibraryListModel m_libraries;
    bool m_librariesLoading = false;
    // A listing that missed an account is retried, backing off to a minute,
    // until every browsed account has answered.
    QTimer m_libraryRetry;
    int m_libraryRetries = 0;
    QSet<QString> m_unconfirmedEmptyAccounts;
    WatchHistoryModel m_watchHistory;
    // A new lookup may replace m_activePlaybackItem before the old player
    // session emits its final checkpoint, including when the IDs are equal.
    MovieItem m_historyPlaybackItem;
    QString m_historyPlaybackAccount;
    MovieItem m_activePlaybackItem;
    // The active stream is live, and how many times in a row it dropped
    // before playing for long enough to count as recovered.
    bool m_activePlaybackLive = false;
    int m_liveReconnects = 0;
    QString m_activeMediaSourceId;
    qint64 m_activeSourceBitrate = 0;
    int m_activeSourceHeight = 0;
    int m_activeSourceWidth = 0;
    QString m_activePlayMethod;
    QString m_playingAccountId;
    bool m_retryQueueWhenStopped = false;
    // -2 leaves track selection to preferences. -1 explicitly disables subtitles.
    int m_activeAudioStreamIndex = -2;
    int m_activeSubtitleStreamIndex = -2;
    RebufferMonitor m_rebuffer;
    QElapsedTimer m_rebufferClock;
    QTimer m_rebufferTick;
    QString m_rebufferItemId;
    QVariantMap m_bufferingPrompt;
    QTimer m_bufferingPromptExpiry;
    QSet<QString> m_dismissedSourcePrompts; // by the title's first copy
    ViewerPlay m_viewerPlay;
    // Handed to the player, whose file has not opened yet.
    QString m_openingItemId;
    std::vector<Refusal> m_carriedRefusals; // for the next viewer Play, which the dialog starts
    std::optional<ViewerPlay> m_playForSignIn;
    // The tracks each title last played with, for its other copies.
    QHash<QString, SeriesTrackPreferences> m_playedTracks;
    struct RememberedProblem {
        QVariantMap problem;
        // When it failed, or when the dialog last saw them change.
        QVariantList accountIssues;
        ViewerPlay play;
        bool outdated = false; // no longer holds; goes when its dialog does
    };
    QHash<QString, RememberedProblem> m_playProblems; // by item ID
    QString m_playProblemItem; // the one the dialog shows
    bool m_busy = false;
    bool m_playbackTransition = false;
    QString m_playbackRetryMessage;
    bool m_playbackRetrying = false;
    qint64 m_retryPositionTicks = 0;
    QList<QUrl> m_lastLocalFiles;
    bool m_lastLocalMuted = false;
    quint64 m_playbackTransitionGeneration = 0;
    // A lookup accepted on the user's behalf is still the current intent;
    // completion notifications must not treat its target as stale.
    bool m_playbackLookupPending = false;
    PlaybackStopPolicy m_playbackStopPolicy;
    UpNextPolicy m_upNextPolicy;
    UpNextPolicy::Countdown m_upNextCountdown;
    MovieItem m_upNextItem;
    bool m_upNextUpdatePending = false;
    QElapsedTimer m_sleepTimerClock;
    // Wall-clock time the app left the foreground; a monotonic clock stops
    // while the device sleeps.
    qint64 m_awaySinceMs = 0;
    QTimer m_sleepTimer;
    bool m_initialized = false;
    QString m_busyText;
    QString m_errorText;
    QString m_startupError;
    ToastCooldown m_problemCooldown;
    RequestGeneration m_libraryLoadGeneration;
    RequestGeneration m_libraryFilterOptionsGeneration;
    LibraryQueryPlan m_libraryQueryPlan;
    int m_librarySourceOffset = 0;
    RequestGeneration m_libraryListGeneration;
    RequestGeneration m_playbackLoadGeneration;
    RequestGeneration m_syncPlayQueueRequestGeneration;
    RequestGeneration m_remotePlaybackRequestGeneration;
    // Remote appends; only a new session retires them.
    RequestGeneration m_remoteQueueGeneration;
    bool m_shuttingDown = false;
    bool m_codecFallbackAttempted = false;
    // The ceiling a quality change moved away from, kept only until that
    // stream loads, so a stream the server cannot deliver falls back to the
    // one that was playing instead of ending playback.
    qint64 m_qualityFallbackBitrate = -1;
    int m_qualityFallbackHeight = 0;
    qint64 m_genericBitrateOverride = 0;
    int m_genericHeightOverride = 0;
    // Held for the process lifetime so a second local instance picks the next
    // slot and reports a device identity of its own.
    std::unique_ptr<QLockFile> m_instanceLock;
};

} // namespace Spool
