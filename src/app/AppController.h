#pragma once

#include "../cache/DatabaseManager.h"
#include "../common/ClockSample.h"
#include "../common/FileLock.h"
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
#include "PlayAttempt.h"
#include "PlaybackStopPolicy.h"
#include "RebufferMonitor.h"
#include "RemoteTargetsController.h"
#include "SearchController.h"
#include "SettingsController.h"

#include <QCoroTask>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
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
class DownloadManager;
class GroupPlaybackController;
class LibraryPrefetchController;
class PlaybackSource;
class PlayOutbox;
class SourceHub;
class SettingsSyncController;
class StreamQualityControl;
class ItemStateLedger;
class UserItemStateController;
class TlsTrustController;
// The composition root: it owns the source-agnostic controllers, wires them
// to the player and the queue, and reaches media only through the SourceHub,
// which stands for every enabled account at once.
class AppController final : public QObject {
    Q_OBJECT
    friend struct AppControllerTestAccess;
    friend struct LiveTvAppTestAccess;
    friend struct PlaybackSourceSwitchTestAccess;
    friend struct PlaySequenceTestAccess;
    Q_PROPERTY(Spool::WatchHistoryModel *watchHistory READ watchHistory CONSTANT)
    Q_PROPERTY(bool busy MEMBER m_busy NOTIFY busyChanged)
    // A play is on its way: from the tap until its first picture, a failure or
    // a cancel. Only the play itself sets and clears it, so Back can rely on it.
    Q_PROPERTY(bool playbackStarting READ playbackStarting NOTIFY playbackStartingChanged)
    // True only while the queue is stepping from one item to the next, so the
    // shell can hold the player surface up instead of dropping to the page
    // behind it for the length of a negotiate.
    Q_PROPERTY(bool playbackTransition MEMBER m_playbackTransition NOTIFY playbackTransitionChanged)
    Q_PROPERTY(QString playbackRetryMessage READ playbackRetryMessage NOTIFY playbackRetryMessageChanged)
    Q_PROPERTY(bool playbackRetrying READ playbackRetrying NOTIFY playbackRetryingChanged)
    Q_PROPERTY(bool reconnectingLive READ reconnectingLive NOTIFY playbackRetryingChanged)
    // The player keeps the screen for a channel stepped to while reconnecting.
    Q_PROPERTY(bool changingChannel READ changingChannel NOTIFY changingChannelChanged)
    Q_PROPERTY(bool hasOneShotFiles READ hasOneShotFiles NOTIFY localFilesChanged)
    Q_PROPERTY(QString busyText MEMBER m_busyText NOTIFY busyChanged)
    Q_PROPERTY(QString errorText MEMBER m_errorText NOTIFY errorTextChanged)
    Q_PROPERTY(QString startupError READ startupError NOTIFY startupErrorChanged)
    Q_PROPERTY(bool initialized READ initialized NOTIFY initializedChanged)
    Q_PROPERTY(QString connectionSpeedDescription READ connectionSpeedDescription NOTIFY streamingQualityChanged)

    Q_PROPERTY(QString sleepTimerMode READ sleepTimerMode NOTIFY sleepTimerChanged)
    Q_PROPERTY(int sleepTimerRemainingSeconds READ sleepTimerRemainingSeconds NOTIFY sleepTimerChanged)
    Q_PROPERTY(Spool::MovieItem upNextItem READ upNextItem NOTIFY upNextItemChanged)
    Q_PROPERTY(QString upNextEpisodeCode READ upNextEpisodeCode NOTIFY upNextItemChanged)
    Q_PROPERTY(int upNextRemainingSeconds READ upNextRemainingSeconds NOTIFY upNextCountdownChanged)
    Q_PROPERTY(double upNextProgress READ upNextProgress NOTIFY upNextCountdownChanged)
    Q_PROPERTY(bool upNextHasCredits READ upNextHasCredits NOTIFY upNextCountdownChanged)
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
    // The shell's word that playback goes on behind the pages.
    Q_PROPERTY(bool playerMinimized MEMBER m_playerMinimized)
    // The last such problem of each title, by item ID, until a Play of it
    // starts, its account's issues change or the account restarts.
    Q_PROPERTY(QVariantMap playProblems READ playProblems NOTIFY playProblemChanged)
    // The title a Play the viewer asked for is starting, while busy says it is.
    Q_PROPERTY(QString startingPlayItemId READ startingPlayItemId NOTIFY playbackStartingChanged)

public:
    AppController(DatabaseManager *database, SourceHub *provider, ArtworkService *artwork, PlayerController *player,
        QObject *parent = nullptr);
    void attachSettingsSync(SettingsSyncController *sync)
    {
        m_settingsSync = sync;
    }
    void attachDownloads(DownloadManager *downloads);
    void attachRemoteTargets(RemoteTargetsController *targets);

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
    void shutdown(bool windowClosed = false);
    // Waits for the last stop report, item writes and the group's farewell on
    // their way to a source, which go with the providers. Runs its own event loop.
    void finishReports(int timeoutMs);
    Q_INVOKABLE void goHome();
    Q_INVOKABLE void openLibrary(int index);
    // What a viewer asks for by hand: everything on Home, or the listing on
    // screen, asked for again while what is there stays until the answer.
    Q_INVOKABLE void refreshHome();
    Q_INVOKABLE void refreshLibrary();
    // Calls off what is still on its way to playing, up to its first picture.
    // False when nothing is, or when it is only the current stream changing.
    Q_INVOKABLE bool cancelPendingPlayback();
    // Back, before it moves a page: takes back what the viewer pressed here
    // while it is still on its way. False when there is nothing like that.
    Q_INVOKABLE bool callOffPlay();
    bool playbackStarting() const
    {
        return m_attempt && m_attempt->starting();
    }
    // Another page took the screen: the dialog and a Play still on its way
    // belong to the one before.
    Q_INVOKABLE void leavePage();
    // `seed` returns to the random order of an earlier visit.
    Q_INVOKABLE bool openLibraryById(const QString& libraryId, const QString& seed = {});
    Q_INVOKABLE void playFromModel(QObject *model, int index, bool fromStart = false, bool explicitSource = false);
    Q_INVOKABLE void playFromHistory(const QString& accountId, const QString& itemId);
    Q_INVOKABLE bool playsFromDevice(const QString& itemId) const;
    Q_INVOKABLE void playItemId(const QString& itemId, bool fromStart = false, bool explicitSource = false);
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
    bool reconnectingLive() const
    {
        return m_activePlaybackLive && m_playbackRetrying;
    }
    bool changingChannel() const
    {
        return m_changingChannel;
    }
    Q_INVOKABLE void stepLocalPlaybackQueue(int direction);
    Q_INVOKABLE void playQueueNext();
    Q_INVOKABLE void playQueuePrevious();
    Q_INVOKABLE void playQueueItem(int index);
    Q_INVOKABLE void setRepeatMode(const QString& mode);
    QString sleepTimerMode() const;
    int sleepTimerRemainingSeconds() const;
    Q_INVOKABLE void setSleepTimerMinutes(int minutes);
    Q_INVOKABLE void extendSleepTimer();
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
    bool upNextHasCredits() const
    {
        return m_upNextCountdown.hasCredits;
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
    Q_INVOKABLE bool previewQueueMoveRange(int from, int count, int to, bool continuing = false);
    Q_INVOKABLE void commitQueueMoveRange(int from, int count, int to);
    Q_INVOKABLE void removeQueueItem(int index);
    Q_INVOKABLE void playNextFromItem(const MovieItem& item);
    Q_INVOKABLE void addToQueueFromItem(const MovieItem& item);
    // Queue every episode of a season or series without opening it first.
    Q_INVOKABLE void queueEpisodicContainer(const QString& seriesId, const QString& seasonId, bool next);
    Q_INVOKABLE void playModel(MovieGridModel *model, bool shuffled = false);
    Q_INVOKABLE void playEpisodicContainer(const QString& seriesId, const QString& seasonId = {});
    // What the browse grid is showing, for the route it is left on, and that
    // listing back again. There is one grid, so another visit may have
    // replaced it; false when nothing had to change.
    Q_INVOKABLE QVariantMap browsePlace() const;
    Q_INVOKABLE bool returnToBrowse(const QVariantMap& place);
    // `itemId`: the title it was opened from, whose account it stays with.
    Q_INVOKABLE void openNamedCollection(
        const QString& kind, const QString& name, const QString& collectionType, const QString& itemId);
    Q_INVOKABLE void openSearchKind(const QString& query, const QString& kind, const QString& title = {});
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
    void checkStorage();
    Q_INVOKABLE void showErrorToast(const QString& message);
    void showPageErrorToast(const QString& message);
    void showProblem(const QString& message, bool background = false);
    // The same, except while something is starting from that account: how that
    // ends says it.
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
    Q_INVOKABLE QVariantList versionRows(const QString& itemId, bool playing) const;
    Q_INVOKABLE void selectVersion(const QString& itemId, const QString& file, bool playing, bool fromStart);
    Q_INVOKABLE QVariantMap versionInfo(const QString& language) const;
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
    // What the viewer asked to play, while their page is all there is to see.
    QString startingPlayItemId() const;
    // Closes the dialog; the title's page keeps the problem.
    Q_INVOKABLE void dismissPlayProblem();
    // Makes a title's failed request again, or the dialog's when none is named.
    Q_INVOKABLE void retryPlay(const QString& itemId = {});
    // Plays the copy the dialog offers, as the viewer asked for the first one.
    Q_INVOKABLE void playOtherSource();
    // Signing in again is part of the same request: it is kept while the
    // viewer signs in, and goes on, or ends, with the sign-in.
    Q_INVOKABLE void keepPlayForSignIn();
    Q_INVOKABLE void playAfterSignIn(const QString& accountId, bool signedIn);

signals:
    void woke();
    void busyChanged();
    void expandPlayerRequested();
    void playbackTransitionChanged();
    void changingChannelChanged();
    void playbackStartingChanged();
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
    void errorTextChanged();
    void startupErrorChanged();
    void initializedChanged();
    void releasePreviewMemory();
    void aggressiveMemoryPressure();
    void toastMessage(const QString& message, bool isError);
    // At most once a session, and taken back when saving works again.
    void storageNotice(const QString& message, bool shown);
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
    void offerPlaybackRetry(const QString& message, std::optional<PlayAttempt> refused = {});
    void clearPlaybackRetry();
    void syncLocalQueue();
    void rememberLocalQueue();
    void setLastLocalFiles(QList<QUrl> files);
    void setErrorText(const QString& errorText);
    QCoro::Task<void> initializeAsync();
    void resetVisibleModels();
    void followAccount(const AccountTransition& change);
    void retryQueue(const QString& accountId, bool rolledBack = false);
    // A retry refreshes Home only when the list changes or becomes complete.
    void loadLibraries(bool retry = false);
    bool hasUnansweredSource() const;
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
    // `error` is why the open before this one failed.
    void reconnectPlayback(
        MovieItem item, bool paused, std::optional<bool> mute, bool immediate, const std::exception_ptr& error = {});
    QCoro::Task<void> releaseLiveStream();
    enum class PlayStart {
        Fresh, // a title, with the tracks its series remembers
        Version, // another file of the same play, with its own stream numbers
        Rejoin, // the same film, which stopped, from the given position
        Seek, // the playing film, from the given position
        Replace, // the playing film in another stream, wherever it is by then
        Tracks, // the same, for as long as the viewer waits for a track
    };
    QCoro::Task<void> startPlayback(MovieItem playItem, bool startPaused = false, bool forceTranscode = false,
        PlayStart start = PlayStart::Fresh, std::optional<bool> initialMute = {},
        std::optional<SeriesTrackPreferences> carriedTracks = {}, bool resumeQueueItem = false,
        bool autoAdvance = false, std::optional<qint64> switchingFromRuntime = {}, QList<int> remainingVersions = {});
    void noteDetails(const QString& itemId, const MovieItem& details);
    void updatePeople(const QString& itemId, const QList<PersonItem>& people);
    QCoro::Task<SeriesTrackPreferences> rememberedTracks(SeriesTrackScope scope);
    void restartForTracks();
    void playsOn();
    void awaitOrSelectTrack(TrackKind kind, int streamIndex);
    QCoro::Task<std::optional<PlaybackSession>> resolveWithTracks(MovieItem item, bool forceTranscode, PlayStart start,
        SeriesTrackPreferences remembered, bool autoAdvance, RequestGeneration::Token generation);
    using PlayDestination = PlayAttempt::Destination;
    PlayDestination userPlayDestination() const;
    bool destinationIsCurrent(const PlayDestination& destination) const;
    bool dispatchRemotePlay(const PlayDestination& destination, std::span<const MovieItem> items, int startIndex,
        bool fromStart, const QString& mode = QStringLiteral("now"),
        std::optional<qint64> positionTicks = std::nullopt);
    // Retires everything on its way to the player, the start (PlayAttempt)
    // that owns it included, before another takes its place or on a Stop.
    RequestGeneration::Token cancelPendingPlaybackRequests(bool cancelGroup = false, bool pressed = true);

    // One start, in the steps below. Each reads what was asked from m_attempt,
    // and an answer for a step or a start that is over is dropped.
    void startAttempt(PlayAttempt attempt);
    // The same without its first step; false when something took its place.
    bool beginAttempt(PlayAttempt attempt);
    // The playing item is opened again, for whoever still waits for it.
    void continueAttempt(const QString& busyText);
    void endAttempt();
    std::optional<PlayAttempt> takeAttempt();
    void setAttempt(std::optional<PlayAttempt> attempt);
    void setStage(PlayAttempt::Stage stage);
    void prepareRetryAttempt(qint64 positionTicks);
    void rejoinGroup();
    void noteFirstPicture();
    // Before a request for what is to play; its answer counts while the token
    // is current and attemptGoesOn().
    RequestGeneration::Token lookUp(const QString& busyText);
    // Ends a start whose destination changed while it was being looked up.
    bool attemptGoesOn();
    // The start has reached `itemId`; before that, what plays is still the
    // title before it.
    bool attemptPlays(const QString& itemId) const;
    // Something else is being looked up, so what still plays is on its way out.
    bool replacing() const
    {
        return playbackStarting() && m_attempt->lookingUp();
    }
    // The same up to the moment the player gets it, which may be the title that
    // plays, asked for again: its end is not a reason to go on in the queue.
    bool beforeOpening() const
    {
        return playbackStarting() && m_attempt->stage != PlayAttempt::Stage::Opening;
    }
    void fetchPlayItem(const QString& historyAccount = {});
    void playRow(MovieGridModel *model, int index);
    struct ListPages {
        BrowseDescriptor descriptor;
        std::optional<QString> cursor;
        int offset = 0;
        QString track;
    };
    ListPages listPages(MovieGridModel *model) const;
    // Without `shuffled` the list that plays stays as it is, and another starts in order.
    void playList(const std::vector<MovieItem>& items, int start, std::optional<bool> shuffled, ListPages pages);
    // Without a `batch` the list plays already, and the rest joins it page by page.
    void loadRestOfList(ListPages pages, std::vector<MovieItem> batch, int start, std::optional<bool> shuffled);
    QCoro::Task<void> loadListPages(ListPages pages, RequestGeneration::Token generation, std::vector<MovieItem> batch,
        int start, std::optional<bool> shuffled);
    void cancelListPages();
    void appendShuffledPages();
    void playEpisodeWithContext(const MovieItem& episode, int direction);
    void playQueuedItem(const MovieItem& item);
    void playQueuedItems(const std::vector<MovieItem>& items, int startIndex, std::optional<bool> shuffled = false)
    {
        playQueuedItems(items, startIndex, shuffled, ListPages {});
    }
    // `more`: only the list's first page is in `items`.
    void playQueuedItems(
        const std::vector<MovieItem>& items, int startIndex, std::optional<bool> shuffled, ListPages more);
    struct Addition {
        std::vector<MovieItem> rows;
        bool next;
        std::optional<QString> title;
        bool group;
    };
    struct Steps {
        PlayAttempt::Asker asker;
        bool local;
        int count; // negative for Previous, zero for automatic advance
        QString from = {}; // the queue entry once we are waiting for its pages
        bool told = false;
        bool advanceAtEnd = false; // the title ended and would have gone on by itself
    };
    // Either a new list or a step by reporting ID. Until handoff the player
    // still owns the visible queue, and a pick can belong to either list.
    struct PendingPlay {
        PlayQueueController::List list;
        ListPages more;
        QString entry;
        QString remove;
        std::vector<Addition> additions;
        std::optional<Steps> steps;
        bool changesQueue() const
        {
            return list.at >= 0 || !entry.isEmpty();
        }
    };
    PendingPlay m_pending;
    bool decideQueue(bool accept);
    bool queueUndecided() const;
    void returnToPlaying();
    void queueTitles(Addition addition);
    void addTitles(Addition addition, bool replacingFiles = false);
    void startQueuedPlayback();
    QString playbackCopy(const QString& id) const;
    bool retryWithoutDownload(const QString& id);
    QCoro::Task<MovieItem> itemForPlay(QString id, QString copy);
    void playQueueCurrent();
    MovieItem startingQueueItem() const;
    // The same item, resuming where it was asked to.
    MovieItem queueItemToPlay();
    int rowAskedFor() const;
    void playQueueRow(const QString& id, const QString& remove = {});
    void playQueueStep(int row, bool fromStart = false, bool autoAdvance = false,
        PlayAttempt::Asker asker = PlayAttempt::Asker::Queue, const QString& remove = {});
    void playListStep(int at, bool fromStart, bool autoAdvance, PlayAttempt::Asker asker);
    void playNextAfterEnd(bool repeated);

    // Every start that fails is answered here, by who asked for it.
    void startFailed(const std::exception_ptr& error);
    void streamFailed(const QString& detail);
    // True when it needs no toast: it is now a problem with a dialog, or the
    // viewer called it off.
    bool explain(const PlayAttempt& failed, const std::exception_ptr& error);
    // The stream that plays could not be opened in another way; it plays on.
    void restartFailed(const std::exception_ptr& error);
    void showPlaybackFailure(const QString& message);
    void clearPlaybackWait();

    void cancelSleepTimer();
    bool stopIfSleepTimerExpired();
    bool autoAdvanceEpisodes() const;
    bool upNextEligible() const;
    void scheduleUpNextUpdate();
    void updateUpNext();
    bool readingUpNext();
    void chooseUpNext(UpNextPolicy::Choice choice);
    QString containerOf(const MovieGridModel *model) const;
    bool modelIsOrderedList(MovieGridModel *model) const;
    bool inGroup() const;
    void groupOrLocalTogglePause();
    void setPlaybackTransition(bool transition);
    void keepScreenForChannel();
    bool restorePreviousQuality();
    void advanceBeyondQueue();
    // Whether the end of the playing item may move the queue on, and whether
    // it will, to an item already in the queue.
    bool mayAdvanceAtEnd(bool autoAdvanceAllowed) const;
    bool advancesAfterEnd(const QString& itemId, bool autoAdvanceAllowed) const;
    QString queueEntryId(int index) const;
    // `load` gets how many rows it need not go beyond.
    void queueList(const QString& id, const QString& title, bool next,
        const std::function<QCoro::Task<std::vector<MovieItem>>(int)>& load);
    void queueContainer(const MovieItem& item, bool next);
    void confirmQueued(int row, const QString& title);
    int queueRoom(bool group) const;
    // Queue at the destination chosen when the viewer pressed Add. With a
    // title, which may be empty, the viewer hears how it went.
    int enqueueItems(Addition addition);
    // A uniformly random playable row, or -1 when there is none.
    static int randomPlayableIndex(const std::vector<MovieItem>& items);
    void playAdjacentEpisode(const MovieItem& current, int direction, bool local, PlayAttempt::Asker asker);
    void stepPlaybackQueue(int direction, bool local, PlayAttempt::Asker asker = PlayAttempt::Asker::Queue);
    bool takeSteps(bool page = false);
    int rowBeside(int direction, int from) const;
    bool moreToCome(int direction) const;
    // Whether Next and Previous lead anywhere from there.
    void updateSteps();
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
    bool noteBrokenCopy(const QString& itemId, qint64 positionTicks, bool paused);
    void observeBuffering();
    bool lowerQualityAfterBuffering();
    void offerBetterSource(const QString& itemId);
    void setBufferingPrompt(const QVariantMap& prompt);

    // AppControllerPlayProblem.cpp.
    std::optional<PlayAttempt::Position> knownPosition(MovieItem item) const;
    // `item` is about to be asked for, with the position it will resume at.
    void noteAttemptItem(const MovieItem& item);
    // `itemId`, played as `asked` was.
    void playCopy(const QString& itemId, PlayAttempt asked);
    void offerOtherSource();
    void connectPlayProblems();
    void forgetPlayProblems(
        const std::function<bool(const QString& accountId, const QVariantList& issues)>& stale, bool leaving = false);

    DatabaseManager *m_database = nullptr;
    SourceHub *m_provider = nullptr;
    Catalog *m_catalog = nullptr;
    ItemStateLedger *m_ledger = nullptr;
    PlaybackSource *m_playback = nullptr;
    // Null when the provider lacks the matching capability.
    StreamQualityControl *m_quality = nullptr;
    GroupPlaybackController *m_group = nullptr;
    RemoteTargetsController *m_remoteTargets = nullptr;
    ArtworkService *m_artwork = nullptr;
    PlayerController *m_player = nullptr;
    PlayQueueController *m_playQueue = nullptr;
    ContentModelController *m_content = nullptr;
    BrowseSessionController *m_browse = nullptr;
    HomeModelController *m_home = nullptr;
    LiveTvController *m_liveTv = nullptr;
    LiveSessionOpener *m_liveSessions = nullptr;
    SettingsController *m_settings = nullptr;
    SettingsSyncController *m_settingsSync = nullptr;
    LibraryPrefetchController *m_prefetch = nullptr;
    UserItemStateController *m_itemState = nullptr;
    PlayOutbox *m_outbox = nullptr;
    DownloadManager *m_downloads = nullptr;
    SearchController *m_search = nullptr;
    LibraryListModel m_libraries;
    bool m_librariesLoading = false;
    // A listing that missed an account is retried, backing off to a minute,
    // until every browsed account has answered.
    QTimer m_libraryRetry;
    int m_libraryRetries = 0;
    QSet<QString> m_unconfirmedEmptyAccounts;
    // Whom the last library listing went without; none before the first.
    std::optional<QSet<QString>> m_unansweredAccounts;
    WatchHistoryModel m_watchHistory;
    // A new lookup may own m_activePlaybackItem before the old session
    // sends its last checkpoint. Only handoff replaces this identity.
    struct Playing {
        MovieItem item;
        QString account;
        QString origin; // source ID while a downloaded copy plays
    } m_playing;
    MovieItem m_activePlaybackItem;
    // The active stream is live, and how many times in a row it dropped
    // before playing for long enough to count as recovered.
    bool m_activePlaybackLive = false;
    int m_liveReconnects = 0;
    // A step replaces what was on its way without giving the screen back.
    bool m_channelTakesOver = false;
    QString m_activeMediaSourceId;
    QList<int> m_remainingVersions;
    qint64 m_activeSourceBitrate = 0;
    int m_activeSourceHeight = 0;
    int m_activeSourceWidth = 0;
    QString m_activePlayMethod;
    bool m_retryQueueWhenStopped = false;
    bool m_loweredForBuffering = false;
    RebufferMonitor m_rebuffer;
    QElapsedTimer m_rebufferClock;
    QTimer m_rebufferTick;
    QString m_rebufferItemId;
    QVariantMap m_bufferingPrompt;
    QTimer m_bufferingPromptExpiry;
    QSet<QString> m_offeredSourcePrompts; // by the title's first copy
    void checkForWake(ClockSample now);
    void refreshAfterAway();
    // Hands the attempt to the group and waits for it to start the title.
    void waitForGroup(const QString& busyText);
    // A row of the queue panel, or a step to it, while in a group.
    void playGroupRow(int index, bool autoAdvance = false, PlayAttempt::Asker asker = PlayAttempt::Asker::Queue);
    std::optional<PlayAttempt> m_attempt;
    // The player still opens a title that was not the last one asked for. It
    // may play until that one does, but has nothing to say if it cannot.
    bool m_openingReplaced = false;
    std::function<void()> m_waitingRemotePlay; // for a device still busy
    // The last press that began or ended a play. The next item starting by
    // itself is none, and does not outdo a Play on its way to another device.
    RequestGeneration m_press;
    void sendWaitingRemotePlay();
    // The tracks each title last played with, for its other copies.
    QHash<QString, SeriesTrackPreferences> m_playedTracks;
    struct RememberedProblem {
        QVariantMap problem;
        // When it failed, or when the dialog last saw them change.
        QVariantList accountIssues;
        PlayAttempt attempt;
        bool outdated = false; // no longer holds; goes when its dialog does
    };
    QHash<QString, RememberedProblem> m_playProblems; // by item ID
    QString m_playProblemItem; // the one the dialog shows
    bool m_busy = false;
    bool m_playbackTransition = false;
    // Part of the transition, and over with it.
    bool m_changingChannel = false;
    bool m_playerMinimized = false;
    QString m_playbackRetryMessage;
    std::optional<PlayAttempt> m_refusedPlay;
    bool m_playbackRetrying = false;
    qint64 m_retryPositionTicks = 0;
    // Fresh until the title reaches the player: no tracks to go back to yet.
    PlayStart m_retryStart = PlayStart::Fresh;
    QList<QUrl> m_lastLocalFiles;
    bool m_lastLocalMuted = false;
    QTimer m_playbackTransitionTimer;
    PlaybackStopPolicy m_playbackStopPolicy;
    UpNextPolicy m_upNextPolicy;
    QSet<QString> m_checkedEpisodes;
    bool m_readingUpNext = false;
    UpNextPolicy::Countdown m_upNextCountdown;
    MovieItem m_upNextItem;
    QString m_offeredEpisodeId;
    bool m_upNextUpdatePending = false;
    QElapsedTimer m_sleepTimerClock;
    ClockSample m_lastTick;
    // Wall-clock time the app left the foreground; a monotonic clock stops
    // while the device sleeps.
    qint64 m_awaySinceMs = 0;
    // The same clock, for when the libraries and rows of Home were last asked for.
    qint64 m_homeReadAtMs = 0;
    qint64 m_pageReadAtMs = 0;
    QTimer m_homeOutdated;
    bool m_homeWaitsForPlayer = false;
    bool homeIsOld() const;
    bool homeIsDue() const;
    bool homeCovered() const;
    void noteHomeRead();
    QTimer m_sleepTimer;
    // Playback saves nothing until it pauses or stops, so the disk is looked at.
    QTimer m_storageCheck;
    enum class StorageNotice { None, Shown, Withdrawn } m_storageNotice = StorageNotice::None;
    bool m_initialized = false;
    QString m_busyText;
    QString m_errorText;
    QString m_startupError;
    ToastCooldown m_problemCooldown;
    RequestGeneration m_libraryLoadGeneration;
    // The first page of the grid, while it is on its way.
    std::optional<RequestGeneration::Token> m_firstPageLoad;
    bool m_refreshBrowseAgain = false;
    RequestGeneration m_libraryFilterOptionsGeneration;
    LibraryQueryPlan m_libraryQueryPlan;
    int m_librarySourceOffset = 0;
    RequestGeneration m_libraryListGeneration;
    RequestGeneration m_listGeneration;
    // Empty when no list is loading. A list still being gathered for the
    // group can finish locally if the viewer leaves before it is sent.
    std::optional<bool> m_listInGroup;
    // The song that plays has yet to find its place in the album.
    bool m_songsBefore = false;
    // The list that is loading has yet to start.
    bool m_listStarts = false;
    std::vector<MovieItem> m_shuffledPages;
    // Lists still loading for the queue, by ID and place.
    QSet<QString> m_queueingLists;
    RequestGeneration m_playbackLoadGeneration;
    RequestGeneration::Token m_seekGeneration = 0;
    // Accounts with a request out whose failure gets, or no longer needs, an
    // answer of its own. An entry lasts as long as what asking() returned.
    std::shared_ptr<void> asking(const QString& accountId);
    QStringList m_askedAccounts;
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
    std::unique_ptr<InstanceLock> m_instanceLock;
};

} // namespace Spool
