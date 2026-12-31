#pragma once

#include "AccountState.h"
#include "ArtworkSource.h"
#include "Catalog.h"
#include "DownloadSource.h"
#include "LiveTvSource.h"
#include "PlaybackSource.h"
#include "Provider.h"
#include "SearchSource.h"
#include "SourceRanking.h"
#include "StreamQualityControl.h"
#include "UserItemStateSink.h"

#include <QHash>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace Spool {
class DatabaseManager;

class ItemStateLedger;
class ItemStateRead;
class ProviderRegistry;
struct LinkEstimate;

// The one Provider the app sees: every enabled account behind it at once.
//
// IDs are scoped here and nowhere else. Every ID a source hands out leaves
// as "<8 hex of its account>:<the source's own id>", so routes, caches, the
// queue and QML keep treating IDs as opaque strings and a call carrying one
// finds its way back to the account it came from. Lists that have no single
// owner (libraries, home rows, search) are asked of every account in
// parallel and merged; one slow or failing account never empties the rest.
//
// Accounts set aside for another user of the same server still run for
// search (see searchPlan), but never show up in browsing.
class SourceHub final : public Provider,
                        public Catalog,
                        public SearchSource,
                        public UserItemStateSink,
                        public ArtworkSource,
                        public StreamQualityControl,
                        public DownloadSource,
                        public LiveTvSource {
    Q_OBJECT
    Q_PROPERTY(bool serversUnavailable READ serversUnavailable NOTIFY serversUnavailableChanged)
    Q_PROPERTY(bool multipleSources READ multipleSources NOTIFY browseSourcesChanged)

public:
    explicit SourceHub(
        ProviderRegistry *registry, QObject *parent = nullptr, std::function<bool(const QUrl&)> openBrowser = {});
    ~SourceHub() override;
    bool offline() const;
    void setInUse(std::function<QStringList()> accounts);
    bool serversUnavailable() const;
    Q_INVOKABLE void retryServers();

    // What this session did with items. They leave the hub with it applied.
    ItemStateLedger *itemStates() const
    {
        return m_ledger;
    }

    QString id() const override
    {
        return QStringLiteral("hub");
    }
    QString displayName() const override;
    Capabilities capabilities() const override
    {
        return m_capabilities;
    }
    PlaybackSource *playback() override;
    Catalog *catalog() override
    {
        return this;
    }
    ArtworkSource *artwork() override
    {
        return this;
    }
    SearchSource *search() override
    {
        return this;
    }
    UserItemStateSink *itemState() override
    {
        return this;
    }
    StreamQualityControl *streamQuality() override
    {
        return this;
    }
    DownloadSource *downloads() override
    {
        return this;
    }
    LiveTvSource *liveTv() override
    {
        return this;
    }
    // Accounts offering Live TV, in browsing order: {id, name, server}.
    Q_INVOKABLE QVariantList liveTvAccounts() const;
    QCoro::Task<PagedMovieItems> fetchChannels(
        QString accountId, int offset, int limit, LiveTvChannelQuery query, QString scope = {}) override;
    QCoro::Task<std::vector<LiveProgramme>> fetchGuide(
        QStringList channelIds, qint64 startMs, qint64 endMs, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchOnNow(int limit = 24) override;
    QCoro::Task<LiveGuideRange> fetchGuideRange(QString accountId) override;
    void cancelLiveTvRequests(const QString& scope) override;
    QCoro::Task<DownloadPlan> negotiateDownload(DownloadRequest request, QString scope) override;
    QCoro::Task<void> releaseDownload(QVariantMap cleanup) override;
    Q_INVOKABLE bool canDownloadInBrowser(const QString& itemId) const;
    Q_INVOKABLE void downloadInBrowser(const QString& itemId);
    Q_INVOKABLE void answerBrowserDownload(bool accepted);
    Q_INVOKABLE QVariantList downloadOptions(const QString& itemId, const QString& kind = {});
    bool downloadOriginAllowed(const QString& itemId, const QUrl& url) const;
    void cancelDownloadNegotiation(const QString& itemId, const QString& scope);
    bool ready() const override;
    void addSource(Provider *provider);
    void removeSource(const QString& accountId);
    void replaceSource(const QString& accountId, const std::function<Provider *()>& rebuild);

    // Where a scoped item comes from, for telling libraries on different
    // servers apart: provider name and icon, server name and address.
    Q_INVOKABLE QVariantMap originOf(const QString& scopedId) const;
    bool multipleSources() const;

    // Scoping. `accountOf` answers for any scoped ID, empty when unscoped.
    static QString scoped(const QString& accountId, const QString& rawId);
    // Unlike accountOf(), works even while the source is stopped.
    static bool belongsTo(const QString& id, const QString& accountId)
    {
        return !id.isEmpty() && id == scoped(accountId, rawId(id));
    }
    Q_INVOKABLE QString accountOf(const QString& scopedId) const;
    QString accountOf(const BrowseDescriptor& descriptor) const;
    // Whose remembered tracks an episode uses; invalid for anything else.
    SeriesTrackScope seriesTrackScope(const MovieItem& item) const;
    // accountOf(), and the saved account while its source is away. Empty when
    // two of those share the digits an ID starts with.
    QString ownerOf(const QString& scopedId) const;
    static QString rawId(const QString& scopedId);
    Provider *source(const QString& accountId) const;
    bool accountEnabled(const QString& accountId) const;
    bool signInExpired(const QString& accountId) const;
    qint64 serverClockOffset(const QString& accountId) const;
    // Before the saved accounts are read, any might still start.
    AccountPhase accountPhase(const QString& scopedId) const;
    bool credentialsUnavailable(const QString& accountId) const;
    void retryAccount(const QString& accountId);
    bool originAllowed(const QString& accountId, const QUrl& url) const;
    QStringList signedInSourceIds() const;
    // Selected browsing viewers, one per independent server.
    std::vector<Provider *> sources() const;
    QStringList accountsToPoll() const;
    // Calls an operation on the account behind a scoped or account ID.
    QCoro::Task<QVariantMap> call(QString accountId, QString operation, QVariantMap arguments = {});
    void loadVersionChoices(const QString& saved);
    void chooseVersion(const MovieItem& item, int index, DatabaseManager *database);
    qint64 resumeRuntime(const MovieItem& item) const;
    // Where the item starts in the file of this length that plays, once all its files are listed.
    qint64 startIn(const MovieItem& item, qint64 runtime) const;
    bool hasVersionChoice(const MovieItem& item) const;
    bool needsVersionDetails(const MovieItem& item) const;
    int pickedVersion(const MovieItem& item) const;
    bool accountReachable(const QString& accountId) const;
    // A built-in source with no saved account: the downloads on this device.
    bool onDevice(const QString& accountId) const;
    // `audio` is the track remembered for the series.
    QList<int> versions(const MovieItem& item, bool automatic = false,
        const std::optional<SeriesTrackPreference>& audio = std::nullopt) const;
    void setVideoCodecs(QStringList codecs, bool restrict);
    void setTrackPreferences(std::function<SubtitlePreferences()> preferences);
    // Home has its own query scope; it never changes enabled accounts or
    // the sources used by browsing, search, playback and remote control.
    struct HomeRow {
        std::vector<MovieItem> items;
        // Accounts that have not answered; the items they had are among these.
        QSet<QString> unanswered = {};
    };
    struct HomeQuery {
        QStringList hiddenModuleIds; // Empty means every currently authorized browsing source.
        std::vector<MovieItem> previous = {};
        // Told the row as it stands while an account is late with its part.
        std::function<void(HomeRow)> partial = {};
        // Accounts the last library listing went without.
        QSet<QString> unlisted = {};
    };
    QVariantList homeProviderChoices() const;
    QVariantMap homeProviderStatus(const QStringList& hiddenModuleIds) const;
    bool containsHomeItem(const HomeQuery& query, const QString& scopedId) const;
    // Whether an account that has nothing to show can be believed: it is
    // connected and has listed its libraries.
    bool homeAccountReady(const QString& accountId, const QSet<QString>& unlisted) const;
    // Whether that is true of every account behind homeScopeKey(). Accounts Home
    // does not ask (signed out, locked, source missing) have no part in that key.
    bool homeAccountsReady(const HomeQuery& query) const;
    // Names those accounts in full: a saved Home must never open for another
    // viewer whose scoped IDs start the same.
    QString homeScopeKey(const HomeQuery& query) const;
    QCoro::Task<HomeRow> fetchHomeResumeItems(HomeQuery query, int limit = 24);
    QCoro::Task<HomeRow> fetchHomeNextUpEpisodes(HomeQuery query, int limit = 24);
    void setVideoPreviewsEnabled(bool enabled);

    // Menu policy is fetched only on opening; results are tied to this request.
    Q_INVOKABLE int requestItemActions(
        const QString& itemId, const QString& itemType, const QString& containerId = {}, const QString& entryId = {});
    Q_INVOKABLE void cancelItemActions();
    Q_INVOKABLE void runItemAction(const QString& actionId, const QString& itemId, const QString& itemType,
        const QString& containerId = {}, const QString& entryId = {});
    Q_INVOKABLE bool userItemStateAvailable(const QString& itemId) const;
    Q_INVOKABLE bool collectionEditingAvailable(const QString& containerId) const;
    // `scope` groups requests that are cancelled together; cancelCollection ends the editor's.
    QCoro::Task<QVariantMap> collectionCall(QString containerId, QString operation, QVariantMap arguments = {},
        QString scope = QStringLiteral("collection-editor"));
    QCoro::Task<PagedMovieItems> collectionEntries(
        QString containerId, std::optional<QString> cursor, QString scope = QStringLiteral("collection-editor"));
    void cancelCollection(const QString& containerId);
    void collectionChanged(const QString& containerId);
    // Outbound remote IDs cross the provider boundary only through this facade.
    bool remoteAvailable(const QString& accountId) const;
    QCoro::Task<QVariantList> remoteTargets(QString accountId, QString scope);
    QCoro::Task<QVariantMap> remoteState(QString targetId, bool connect, QString scope);
    QCoro::Task<QVariantMap> remoteCommand(QString targetId, QVariantMap command, QVariantMap state, QString scope);
    QCoro::Task<PagedMovieItems> remoteQueue(QString targetId, std::optional<QString> cursor, QString scope);
    QVariantMap remoteQueueRow(const MovieItem& item) const;
    // The viewer's standing streaming limits from settings.
    void setPlaybackPreferences(qint64 manualMaxBitrate, bool unlimitedLocalNetwork, bool preferRemux, int maxHeight);
    void setPlaybackPreferenceResolver(std::function<QVariantMap(const QString&)> resolver);
    void refreshPlaybackPreferences();
    struct ReportingQueueEntry {
        QString itemId;
        QString entryId;
        bool audio = false;
        friend bool operator==(const ReportingQueueEntry&, const ReportingQueueEntry&) = default;
    };
    void setPlaybackQueue(std::vector<ReportingQueueEntry> items, int index);
    // A speed test runs alone: one server at a time, and not beside a film,
    // a download or, unless the viewer asked for it, loading lists and pictures.
    void setPlaybackActive(bool active);
    void setPicturesLoading(bool loading);
    // What films of this account are held to because of the line, or zero.
    qint64 linkCeiling(const QString& accountId) const;
    // What a film of this account that keeps stopping goes under, or zero.
    qint64 linkCarried(const QString& accountId) const;
    void setMetered(bool metered);
    void prepareMoviePlayback(const QString& itemId);
    void refreshSpeedTests();
    // Another kind of network is another line: its numbers are read from now
    // on, and a server without one there is measured when it is quiet.
    void networkKindChanged();
    // No speed test runs until this transfer is gone: both would come out slow.
    void holdSpeedTests(QObject *transfer);
    void noteDownloadSpeed(const QString& itemId, const QUrl& url, qint64 bitsPerSecond);
    QString speedTestDescription() const;
    // Automation-safe numeric observations only; never account names or origins.
    QVariantMap speedTestStatus() const;
    // Automation-safe: each account's module, state and whether it is browsed;
    // never names, addresses or configuration.
    QVariantList accountStatus() const;
    int inFlightRequests() const;

    // Keep an account's last libraries until it answers, and confirm a
    // transition to no libraries with a second successful reading. While an
    // account is late, `partial` is told what the others have.
    struct LibraryListing {
        std::vector<LibraryItem> libraries;
        QStringList unavailableAccounts;
        QSet<QString> unconfirmedEmptyAccounts;
        QSet<QString> unansweredAccounts() const
        {
            return unconfirmedEmptyAccounts + QSet<QString>(unavailableAccounts.cbegin(), unavailableAccounts.cend());
        }
        bool complete() const
        {
            return unavailableAccounts.isEmpty() && unconfirmedEmptyAccounts.isEmpty();
        }
    };
    QCoro::Task<LibraryListing> fetchLibraryListing(std::vector<LibraryItem> previous = {},
        QSet<QString> confirmEmpty = {}, std::function<void(const LibraryListing&)> partial = {});

    enum class ItemLookupFailure {
        Transient,
        Authoritative,
        AccountLevel,
    };

    // Resolved items across accounts, plus per-class failed account IDs so
    // callers can defer transient outages while pruning authoritative misses
    // and isolating account-level auth/lock failures.
    struct ItemLookup {
        std::vector<MovieItem> items;
        QStringList transientFailedAccounts;
        QStringList authoritativeFailedAccounts;
        QStringList accountFailedAccounts;
        bool hadTransientFailures = false;
        std::exception_ptr failure = {}; // the last account's own error
    };
    static ItemLookupFailure classifyItemLookupFailure(const QString& detail);
    QCoro::Task<ItemLookup> fetchItemLookup(QStringList itemIds);

    // Catalog
    bool signedIn() const override;
    QString libraryScopeKey() const override;
    QCoro::Task<std::vector<MovieItem>> fetchPlayableList(QString id, QString type, QString scope, int limit = 0);
    QCoro::Task<PagedMovieItems> fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
        QVariantMap queryOptions, std::optional<QString> cursor, QString scope = {}) override;
    void cancelBrowseJump(const BrowseDescriptor& descriptor, int startIndex) override;
    void cancelRequests(const QString& scope) override;
    QCoro::Task<MovieItem> fetchItemDetails(QString itemId, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchSeasons(QString seriesId, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchEpisodes(
        QString seriesId, QString seasonId = {}, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchResumeItems(int limit = 24) override;
    QCoro::Task<std::vector<MovieItem>> fetchNextUpEpisodes(int limit = 24) override;
    QCoro::Task<std::vector<MovieItem>> fetchLatestItems(QString parentId = {}, int limit = 24) override;
    QCoro::Task<std::vector<MovieItem>> fetchSimilarItems(QString itemId, int limit = 24, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchRelatedMedia(QString itemId, QString kind, QString scope = {}) override;
    QCoro::Task<PersonCredits> fetchItemsByPerson(
        QString personId, int maximumItems = 4000, QString scope = {}) override;
    QCoro::Task<std::vector<LibraryItem>> fetchLibraries() override;
    QCoro::Task<QVariantMap> fetchLibraryFilterOptions(QString libraryId, QString collectionType = {}) override;
    QCoro::Task<std::vector<BrowseIndexEntry>> fetchBrowseIndex(
        BrowseDescriptor descriptor, QVariantMap queryOptions, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchItemsByIds(QStringList itemIds) override;
    QCoro::Task<std::vector<MovieItem>> fetchSourceItems(QStringList itemIds) override;
    // The same with a single request, for a server that may well be away.
    QCoro::Task<std::vector<MovieItem>> glanceAtItems(QStringList itemIds, bool playback = false);

    // Every copy of a title search merged into one result, best-ranked first,
    // or empty when the item has no other copy. Keyed by any member's ID.
    Q_INVOKABLE QStringList alternatesOf(const QString& scopedId) const;
    // The copies of a title ranked for playing: quality from each copy's
    // details (fetched once), and a reason on those that probably won't play.
    QCoro::Task<std::vector<RankedSource>> sourceChoices(QString scopedId);
    static QVariantMap sourceChoiceRow(const RankedSource& source, const QVariantMap& origin);
    // The copies by name alone, in search order, before any details arrive.
    Q_INVOKABLE QVariantList sourceNames(const QString& scopedId) const;
    // Answers with sourceChoicesReady(requestId, itemId, rows) at once and
    // again as each copy's details arrive, so one slow server holds back
    // only its own row.
    Q_INVOKABLE int requestSourceChoices(const QString& scopedId);
    // After a switch to another copy failed to start, playback requests go
    // back to the account of the copy still playing.
    void returnPlaybackTo(const QString& scopedId);
    // Ranks a copy that stalled heavily this session below the others.
    void noteHeavyBuffering(const QString& scopedId);
    // When Play can't start: the copy's server by the name people gave it, else
    // its provider's, never an address; the first other copy ranked playable as
    // {itemId, name}, empty without one, never one of `refused`, from
    // `onlyAccount` when one is given, and `preferred` for as long as it can
    // play; and its account's health as Providers lists it, {issues,
    // hasSettings}.
    Q_INVOKABLE QString sourceNameOf(const QString& scopedId) const;
    Q_INVOKABLE QVariantMap otherPlayableSource(const QString& scopedId, const QStringList& refused = {},
        const QString& preferred = {}, const QString& onlyAccount = {}) const;
    QVariantMap accountHealth(const QString& accountId) const;

    // SearchSource: the selected viewer on every independent server, ranked
    // together as the answers arrive.
    QCoro::Task<std::vector<MovieItem>> searchItems(QString searchTerm, int limit = 80) override;
    QCoro::Task<std::vector<MovieItem>> searchForControl(QString searchTerm, int limit, QString kind, QString sourceId);
    QCoro::Task<void> searchProgressively(
        QString searchTerm, int limit, SearchUpdate update, bool retry = false, QString rowKind = {}) override;
    QString searchSourceName(const QString& accountId) const override;
    QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int limit = 20) override;

    struct SearchTarget {
        QString accountId;
        // Accounts on one server share item IDs; results dedupe within it.
        QString server;
        bool saved = true;
        bool operator==(const SearchTarget&) const = default;
    };
    // Selected browsing accounts only; never union alternate viewers' access.
    QCoro::Task<std::vector<SearchTarget>> searchPlan();

    // UserItemStateSink
    QCoro::Task<void> setItemFavorite(QString itemId, bool favorite) override;
    QCoro::Task<void> setItemPlayed(QString itemId, bool played, qint64 deviceAtMs = 0) override;
    QCoro::Task<void> setItemPlaybackPosition(QString itemId, qint64 positionTicks) override;

    QString imageUrl(const ImageRequest& request) const override;
    ImageResource resolveImage(const QUrl& url) const override;
    bool allowsLocalArtwork(const QUrl& url) const override;

    // StreamQualityControl
    qint64 bitrateOverride() const override
    {
        return m_bitrate;
    }
    int heightOverride() const override
    {
        return m_height;
    }
    void setOverride(qint64 bitrate, int height) override;
    QString autoDescription() const override;
    std::vector<Rung> ladder(qint64 sourceBitrate, int sourceHeight = 0) const override
    {
        return defaultLadder(sourceBitrate, sourceHeight);
    }

signals:
    void confirmBrowserDownload();
    void serversUnavailableChanged();
    void startupSourcesReady();
    void accountChanged(const Spool::AccountTransition& change);
    void accountRemoved(const QString& accountId);
    void sourceAvailable(const QString& accountId);
    void networkRestored();
    void catalogueRead(const QString& accountId);
    void sourceStopped(const QString& accountId);
    void browseSourcesChanged();
    void homeProvidersChanged();
    void downloadSupportReady(const QString& itemId);
    // An account answered again or stopped answering: which copies can play
    // may have changed.
    void sourceRanksChanged();
    // Every account a saved Home may still name.
    void homeOwnersChanged(const QSet<QString>& owners);
    void accountEvent(const QString& accountId, const QString& type, const QVariantMap& payload);
    void streamingQualityChanged();
    void itemActionsReady(int requestId, const QVariantList& actions, const QString& problem);
    void capabilitySupportChanged(const QString& accountId);
    void alternatesChanged(const QStringList& itemIds);
    void sourceChoicesReady(int requestId, const QString& itemId, const QVariantList& choices);

private:
    bool m_videoPreviewsEnabled = true;
    class Playback;
    struct Entry {
        QString accountId;
        QPointer<Provider> provider;
        bool browse = true;
        enum class SpeedState { Idle, Running, Failed };
        SpeedState speedState = SpeedState::Idle;
        // The viewer asked for a test: it does not wait for a quiet moment.
        bool speedRequested = false;
        // When a test of this server last started, by kind of network. By
        // itself Spool starts one an hour at most, whatever became of the
        // last: finished, cancelled, or stored where nothing reads it.
        QHash<int, qint64> speedTestStartedMs;
        struct RemotePreview {
            QString urlTemplate;
            QByteArray headers;
            QString revision;
        };
        // An original can be refused even by a source that offers video downloads.
        enum class Offer { Checking, Available, Refused, Retry };
        QHash<QString, Offer> downloadSupport;
        quint64 downloadRevision = 0;
        QHash<QString, RemotePreview> remotePreviews; // by raw target ID
        QHash<QString, RemotePreview> playbackPreviews; // by scoped resource token
    };
    struct SearchRun;

    void refresh();
    // Whether the account's last answer was a failure that may pass.
    bool setTransientlyUnavailable(const QString& accountId, bool unavailable);
    void pushPlaybackContext();
    void startNextSpeedTest();
    void cancelSpeedTest();
    bool wantsSpeedTest(const Entry& entry) const;
    // Whether lists or pictures load now: beside them a test would measure
    // what they left over.
    bool loadingBeside() const;
    void linkChanged(const QString& accountId, const LinkEstimate& before);
    QString speedDescription(const Entry& entry) const;
    void syncBrowse();
    void rememberAlternates(const SearchRun& run, const QHash<QString, QStringList>& alternates);
    // originOf, or the built-in source's own name.
    QVariantMap sourceOrigin(const QString& scopedId) const;
    QStringList choiceIds(const QString& scopedId) const;
    // Nothing when the copy's facts are known or its account can't be asked.
    std::optional<QCoro::Task<MovieItem>> sourceDetailsTask(const QString& scopedId);
    void storeSourceDetails(const QString& scopedId, const MovieItem *details);
    std::vector<RankedSource> rankChoices(const QStringList& ids) const;
    QVariantList choiceRows(const QStringList& ids) const;
    QCoro::Task<void> runSearch(std::shared_ptr<SearchRun> run, QString searchTerm);
    QCoro::Task<void> searchOne(std::shared_ptr<SearchRun> run, size_t slot, QString searchTerm, SearchTypes types);
    // The credits of one of `person` on another account, scoped: whoever has
    // exactly that name in one of `titles` there. Nothing when nobody has.
    QCoro::Task<PersonCredits> fetchCreditsElsewhere(
        QString accountId, QString person, std::vector<MovieItem> titles, QString scope);
    Provider *owner(const QString& scopedId) const;
    QVariantList baselineItemActions(const QString& itemId, const QString& itemType) const;
    QCoro::Task<QVariantList> fetchItemActions(
        QString itemId, QString itemType, QString containerId, QString entryId, QString scope);
    MovieItem scopedItem(MovieItem item, const QString& accountId) const;
    // The answer to `read`, with what is kept for its items and what has been
    // said of them since; scopedRows() also joins the episodes of a file.
    std::vector<MovieItem> scopedItems(
        std::vector<MovieItem> items, const QString& accountId, const ItemStateRead& read) const;
    std::vector<MovieItem> scopedRows(
        std::vector<MovieItem> items, const QString& accountId, const ItemStateRead& read) const;
    // "<module id>: <error code>" for a log line about one account's failure.
    static QString failureSource(const QPointer<SourceHub>& hub, const QString& accountId, const std::exception& error);
    template <typename Fetch>
    QCoro::Task<std::vector<MovieItem>> gather(Fetch fetch, int limit, bool searchOnly = false);

    std::vector<Provider *> homeSources(const HomeQuery& query) const;
    void updateHomeAccounts();
    template <typename Fetch> QCoro::Task<HomeRow> gatherHome(HomeQuery query, Fetch fetch, int limit);
    ProviderRegistry *m_registry;
    std::function<bool(const QUrl&)> m_openBrowser;
    std::function<void()> m_pendingBrowserDownload;
    QSet<QString> m_browserApproved;
    ItemStateLedger *m_ledger;
    // Whether pages browsed it.
    bool detachSource(const QString& accountId);
    QHash<QString, Entry> m_entries; // by prefix
    QHash<QString, QString> m_homeAccountModules; // every account's module ID, by account ID
    QSet<QString> m_homeUnavailableAccounts;
    quint64 m_listingGeneration = 0;
    bool m_hasDownloads = false;
    QStringList m_failedListings;
    QHash<QString, QString> m_accountConnectionStates;
    QSet<QString> m_transientlyUnavailableAccounts;
    Capabilities m_capabilities;
    Playback *m_playback = nullptr;
    QTimer m_settled;
    bool m_settlePending = false; // a change waiting for the registry to restore its accounts
    bool m_announced = false;
    qint64 m_bitrate = 0;
    int m_height = 0;
    QVariantMap m_versionChoices;
    QStringList m_videoCodecs;
    bool m_restrictVideoCodecs = false;
    std::function<SubtitlePreferences()> m_trackPreferences;
    QVariantMap m_preferences;
    std::function<QVariantMap(const QString&)> m_playbackPreferenceResolver;
    std::vector<ReportingQueueEntry> m_reportingQueue;
    QHash<QString, QVariantList> m_accountQueueRows;
    QHash<QString, QVariantMap> m_queueSnapshots;
    std::vector<std::pair<QString, int>> m_queueLocations;
    QHash<QString, int> m_queueWindowStarts;
    QHash<QString, int> m_queueIndexes;
    quint64 m_queueRevision = 0;
    QTimer m_speedTestTimer;
    QString m_speedTestAccount;
    QString m_playbackAccount;
    quint64 m_speedTestGeneration = 0;
    // After a film or a download, and between checks for a quiet moment.
    static constexpr int kSpeedTestPauseMs = 5000;
    static constexpr int kQuietChecks = 5;
    bool m_playbackActive = false;
    bool m_metered = false;
    bool m_picturesLoading = false;
    bool m_waitingForQuiet = false;
    // The running test was asked for by the viewer.
    bool m_speedTestByViewer = false;
    int m_quietChecks = 0;
    int m_transfers = 0;
    QHash<QString, QStringList> m_alternates; // by every member's scoped ID
    QHash<QString, SourceCandidate> m_sourceDetails; // file facts by scoped ID
    QSet<QString> m_sourceDetailsFailed;
    QSet<QString> m_lookupOnlyItems; // search results with nothing to play

    QSet<QString> m_bufferingItems;
    int m_sourceChoicesRequest = 0;
    // The grid can open while the preview is still receiving answers.
    quint64 m_searchSerial[2] {};
    std::shared_ptr<SearchRun> m_retrySearch[2];
    quint64 m_controlSearchSerial = 0;
    int m_itemActionsRequest = 0;
    QString m_itemActionsAccount;
};

} // namespace Spool
