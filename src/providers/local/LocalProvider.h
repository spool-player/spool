#pragma once

#include "../../provider/ArtworkSource.h"
#include "../../provider/Catalog.h"
#include "../../provider/PlaybackSource.h"
#include "../../provider/Provider.h"
#include "../../provider/SearchSource.h"
#include "../../provider/UserItemStateSink.h"

#include <QCoroTask>

#include <QDateTime>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QFuture>
#include <QFutureWatcher>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <functional>
#include <memory>
#include <vector>

#ifdef Q_OS_WIN
#include <map>
#else
#include <QFileSystemWatcher>
#endif

// Native providers live here, one directory each. Every other provider is
// JavaScript and QML loaded at run time.

namespace Spool {

// Explicitly selected folders form one library. Scanning stays off the GUI
// thread; overlapping roots produce one record per canonical file.
class LocalProvider final : public Provider,
                            public Catalog,
                            public SearchSource,
                            public UserItemStateSink,
                            public ArtworkSource {
    Q_OBJECT
    Q_PROPERTY(QString folderNotice READ folderNotice NOTIFY folderNoticeChanged)

public:
    LocalProvider(QString accountId, QStringList libraryRoots, QObject *parent = nullptr,
        QVariantList downloadedFiles = {}, QString stateRoot = {},
        std::function<bool(const QString&)> networkDrive = {});
    ~LocalProvider() override;

    QString id() const override;
    QString displayName() const override;
    Capabilities capabilities() const override;
    void shutdown() override;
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
    bool ready() const override
    {
        return m_roots.isEmpty() || m_pendingRoots.isEmpty();
    }

    // Blocking convenience for noninteractive callers; disk work still runs on a worker.
    void scan();
    QString folderNotice() const
    {
        return m_folderNotice;
    }
    Q_SIGNAL void folderNoticeChanged();
    Q_INVOKABLE void rescan();
    void setWindowVisible(bool visible);
    void setDownloadedFiles(QVariantList files);
    void setDownloadState(const QString& id, bool played, qint64 resumeTicks);
    void setDownloadPicture(const QString& id, const QString& path, bool backdrop);

    // Catalog, SearchSource, UserItemStateSink
    bool signedIn() const override
    {
        return true;
    }
    QString libraryScopeKey() const override;
    QCoro::Task<PagedMovieItems> fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
        QVariantMap queryOptions, std::optional<QString> cursor, QString scope = {}) override;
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
    QCoro::Task<std::vector<MovieItem>> searchItems(QString searchTerm, int limit = 80) override;
    QCoro::Task<std::vector<MovieItem>> searchItemsInScope(
        QString searchTerm, int limit, QString scope, SearchTypes types = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int limit = 20) override;
    QCoro::Task<void> setItemFavorite(QString itemId, bool favorite) override;
    QCoro::Task<void> setItemPlayed(QString itemId, bool played, qint64 deviceAtMs = 0) override;
    QCoro::Task<void> setItemPlaybackPosition(QString itemId, qint64 positionTicks) override;
    QString imageUrl(const ImageRequest& request) const override;
    bool allowsLocalArtwork(const QUrl& url) const override;
    static bool isLocalArtworkAllowedForRoots(
        const QUrl& url, const QStringList& roots, const QStringList& downloadedFiles = {});

    // What the player asks for. Sessions come from the scan; reports persist
    // position without undoing played state. Watched uses the item-state sink.
    PlaybackSession playbackSession(const QString& itemId, qint64 positionTicks) const;

private:
    struct Record {
        MovieItem item;
        QString path;
        QDateTime modified;
        std::vector<MediaSegment> segments;
        QString pictureId;
        QString poster;
        QString backdrop;
        QString parentId;
        // The title as search compares it, made while scanning.
        QString searchText;
    };
    class Playback;

    struct ScanResult {
        std::vector<Record> records;
        QJsonObject states;
        QStringList missing;
        QSet<QByteArray> skipped;
        QString resolvedRoot;
        QByteArray device;
        bool network = false;
        bool unchanged = false;
#ifndef Q_OS_WIN
        QStringList watchPaths;
        bool watchOverflow = false;
#endif
    };
    struct FolderScan {
        QFutureWatcher<ScanResult> *watcher = nullptr;
        ScanResult snapshot;
        QElapsedTimer walking;
        QDeadlineTimer nextWalk;
        bool pending = false;
        bool announce = false;
    };
    static ScanResult scanFolders(
        const QStringList& folders, const QVariantList& downloads, const QString& stateRoot, bool network);
    struct StateWrites;
    static void restoreState(MovieItem& item, const QJsonObject& state);
    // Watch and poll scans announce only real changes; explicit rescans always do.
    QCoro::Task<bool> ensureScanned(bool allRoots = false);
    const std::vector<const Record *>& folderSongs(const QString& id) const;
    std::vector<const Record *> children(
        const QString& id, bool allEpisodes = false, const QString& openedFrom = {}) const;
    void startScan(bool announce, bool poll = false);
    void scanRoot(const QString& root, bool poll);
    void finishScan(const QString& root);
    ScanResult combinedScan() const;
    // True when the visible library differs from the previous scan.
    bool setRecords(ScanResult result);
    void persistState(const Record& record);
    // A series, season or album is watched when all in it is.
    void updateGroups();
    void savePendingStates();

    const Record *record(const QString& itemId) const;
    Record *record(const QString& itemId);
    std::vector<const Record *> browseRecords(const QVariantMap& queryOptions) const;

    QString m_accountId;
    QStringList m_roots;
    QVariantList m_downloadedFiles;
    QHash<QString, QPair<QString, QString>> m_latePictures;
    QString m_stateRoot;
    QString m_libraryName;
    QString m_folderNotice;
    std::vector<Record> m_records;
    bool m_initialScanApplied = false;
    QHash<QString, size_t> m_index;
    // The songs of a folder in their order, one file of each. Until the next scan.
    mutable QHash<QString, std::vector<const Record *>> m_folderSongs;
    QJsonObject m_states;
    std::shared_ptr<StateWrites> m_writes;
    bool m_saveFailed = false;
#ifdef Q_OS_WIN
    struct WindowsWatch;
    void syncWindowsWatches();
    std::map<QString, std::unique_ptr<WindowsWatch>> m_windowsWatches;
    std::map<QString, std::unique_ptr<WindowsWatch>> m_windowsParentWatches;
#else
    QFileSystemWatcher m_filesystem;
#endif
    QTimer m_rescanTimer;
    QTimer m_pollTimer;
    QTimer m_initialDeadline;
    QSet<QString> m_pendingRoots;
    QTimer m_saveTimer;
    std::function<bool(const QString&)> m_networkDrive;
    QHash<QString, FolderScan> m_scans;
    bool m_windowVisible = true;
    bool m_watchMissed = false;
    QFutureWatcher<bool> m_saveWatcher;
    bool m_scanStarted = false;
    bool m_shutdown = false;
    Playback *m_playback = nullptr;
};

} // namespace Spool
