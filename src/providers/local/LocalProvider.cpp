#include "LocalProvider.h"

#include "../../app/BrowseIndex.h"
#include "../../common/AsyncTask.h"
#include "../../common/StateFile.h"
#include "../../common/VariantUtils.h"
#include <QCoroFuture>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#ifdef Q_OS_WIN
#include <QWinEventNotifier>
#include <qt_windows.h>

#include <array>
#endif

#include <algorithm>
#include <stdexcept>

namespace Spool {

namespace {

    constexpr auto kLibraryId = "local";
    // Of each item's saved file. One without a version is the same format.
    constexpr int stateVersion = 1;

    // What mpv opens without help. Playlists and subtitle sidecars are left
    // out: they are not items, and mpv finds the sidecars itself.
    const QSet<QString>& videoSuffixes()
    {
        static const QSet<QString> suffixes { QStringLiteral("mkv"), QStringLiteral("mp4"), QStringLiteral("webm"),
            QStringLiteral("mov"), QStringLiteral("avi"), QStringLiteral("m4v"), QStringLiteral("ts"),
            QStringLiteral("mpg"), QStringLiteral("mpeg"), QStringLiteral("wmv") };
        return suffixes;
    }

    const QSet<QString>& audioSuffixes()
    {
        static const QSet<QString> suffixes { QStringLiteral("mp3"), QStringLiteral("flac"), QStringLiteral("ogg"),
            QStringLiteral("opus"), QStringLiteral("m4a"), QStringLiteral("wav"), QStringLiteral("aac") };
        return suffixes;
    }

    bool titleLess(const MovieItem& left, const MovieItem& right)
    {
        const QString leftLabel = BrowseIndex::labelFor(left.title);
        const QString rightLabel = BrowseIndex::labelFor(right.title);
        if (leftLabel != rightLabel)
            return leftLabel < rightLabel;
        const QString leftKey = BrowseIndex::sortKey(left.title);
        const QString rightKey = BrowseIndex::sortKey(right.title);
        return leftKey == rightKey ? left.id < right.id : leftKey < rightKey;
    }

    // Purely syntactic containment check: never touches the filesystem or
    // resolves UNC shares before ArtworkService knows the viewer added them.
    QString cleanNormalizedArtworkPath(QString path)
    {
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        const bool unc = path.startsWith(QLatin1String("//"));
        QString cleaned = QDir::cleanPath(path);
        if (unc && !cleaned.startsWith(QLatin1String("//")) && cleaned.startsWith(QLatin1Char('/')))
            cleaned.prepend(QLatin1Char('/'));
        while (cleaned.size() > 1 && cleaned.endsWith(QLatin1Char('/')) && !(unc && cleaned == QLatin1String("//")))
            cleaned.chop(1);
        return cleaned;
    }

    bool isUncPathWithShare(const QString& path)
    {
        if (!path.startsWith(QLatin1String("//")))
            return false;
        const QString remainder = path.mid(2);
        const qsizetype slash = remainder.indexOf(QLatin1Char('/'));
        return slash > 0 && slash + 1 < remainder.size();
    }

}

#ifdef Q_OS_WIN
struct LocalProvider::WindowsWatch {
    explicit WindowsWatch(const QString& path)
        : directory(CreateFileW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()),
              FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr))
    {
        request.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~WindowsWatch()
    {
        notifier.setEnabled(false);
        if (pending) {
            CancelIoEx(directory, &request);
            DWORD bytes;
            GetOverlappedResult(directory, &request, &bytes, TRUE);
        }
        if (directory != INVALID_HANDLE_VALUE)
            CloseHandle(directory);
        if (request.hEvent)
            CloseHandle(request.hEvent);
    }

    bool arm(bool subtree)
    {
        if (directory == INVALID_HANDLE_VALUE || !request.hEvent)
            return false;
        const HANDLE event = request.hEvent;
        ResetEvent(event);
        request = {};
        request.hEvent = event;
        DWORD filter = FILE_NOTIFY_CHANGE_DIR_NAME;
        if (subtree)
            filter |= FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
        pending = ReadDirectoryChangesW(
            directory, buffer.data(), static_cast<DWORD>(sizeof(buffer)), subtree, filter, nullptr, &request, nullptr);
        return pending;
    }

    HANDLE directory;
    OVERLAPPED request {};
    std::array<DWORD, 4096> buffer;
    QWinEventNotifier notifier;
    bool pending = false;
    bool stale = false;
};
#endif

// The PlaybackSource half. Kept as a separate QObject because a provider is
// already one and moc allows a class one QObject base.
class LocalProvider::Playback final : public PlaybackSource {
public:
    explicit Playback(LocalProvider *provider)
        : PlaybackSource(provider)
        , m_provider(provider)
    {
    }

    QByteArray mediaRequestHeaders() const override
    {
        return {};
    }
    QUrl mediaOrigin() const override
    {
        return {};
    }
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem item, bool, bool, StreamChoice) override
    {
        co_return m_provider->playbackSession(item.id, item.resumeTicks);
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString) override
    {
        co_return {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(PlaybackSession, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 position, bool, double, int, bool) override
    {
        co_await m_provider->setItemPlaybackPosition(session.itemId, position);
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(PlaybackSession session, qint64 position, bool, double) override
    {
        // The player classifies watched versus natural end. Its item-state
        // mutation follows this report, so never infer completion here.
        co_await m_provider->setItemPlaybackPosition(session.itemId, position);
        co_return {};
    }

private:
    LocalProvider *m_provider;
};

LocalProvider::LocalProvider(
    QString accountId, QStringList libraryRoots, QObject *parent, QVariantList downloadedFiles, QString stateRoot)
    : Provider(parent)
    , m_accountId(std::move(accountId))
    , m_roots(std::move(libraryRoots))
    , m_downloadedFiles(std::move(downloadedFiles))
    , m_stateRoot(std::move(stateRoot))
    , m_playback(new Playback(this))
{
    if (m_roots.isEmpty() && m_downloadedFiles.isEmpty() && m_stateRoot.isEmpty())
        throw std::runtime_error("Choose at least one media folder.");
    for (QString& folder : m_roots) {
        const QUrl url(folder);
        folder = QFileInfo(url.isLocalFile() ? url.toLocalFile() : folder).canonicalFilePath();
        if (folder.isEmpty() || !QFileInfo(folder).isDir())
            throw std::runtime_error("A selected media folder is unavailable.");
    }
    m_roots.removeDuplicates();
    const bool downloads = m_roots.isEmpty();
    if (m_stateRoot.isEmpty()) {
        const QString key
            = QString::fromLatin1(QCryptographicHash::hash(m_accountId.toUtf8(), QCryptographicHash::Sha256).toHex());
        m_stateRoot = QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                          .filePath(QStringLiteral("local-state/") + key);
    }
    m_libraryName = downloads ? QStringLiteral("Downloads")
        : m_roots.size() == 1 ? QDir(m_roots.front()).dirName()
                              : QStringLiteral("Local files");
    m_rescanTimer.setSingleShot(true);
    m_rescanTimer.setInterval(200);
    connect(&m_rescanTimer, &QTimer::timeout, this, [this] { startScan(false); });
#ifdef Q_OS_WIN
    // The Windows dispatcher posts precise timer events directly to Qt. Keep a
    // short window to combine a file creation and its subsequent write events.
    m_rescanTimer.setTimerType(Qt::PreciseTimer);
#else
    connect(&m_filesystem, &QFileSystemWatcher::directoryChanged, this, [this] { m_rescanTimer.start(); });
    connect(&m_filesystem, &QFileSystemWatcher::fileChanged, this, [this] { m_rescanTimer.start(); });
#endif
    m_pollTimer.setInterval(30000);
    connect(&m_pollTimer, &QTimer::timeout, this, [this] { startScan(false); });
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(500);
    connect(&m_saveTimer, &QTimer::timeout, this, &LocalProvider::savePendingStates);
    connect(&m_saveWatcher, &QFutureWatcher<bool>::finished, this, [this] {
        if (!m_saveInFlight)
            return;
        m_saveInFlight = false;
        if (!m_saveWatcher.result()) {
            m_stateDirty = true;
            m_pendingStates = m_states;
            emit errorOccurred(QStringLiteral("Could not save local playback progress."));
        }
        if (m_stateDirty)
            m_saveTimer.start();
    });
    // The registry prepares replacements before shutting down the old source.
    // Wait one event turn so its shutdown flush precedes our first disk read.
    QTimer::singleShot(0, this, [this] {
        if (!m_scanStarted)
            startScan(false);
    });
}

LocalProvider::~LocalProvider()
{
    // Scan jobs own their inputs and may finish after this provider is gone.
    shutdown();
}

void LocalProvider::shutdown()
{
    m_shutdown = true;
    m_rescanTimer.stop();
    m_pollTimer.stop();
    m_saveTimer.stop();
#ifdef Q_OS_WIN
    m_windowsWatches.clear();
    m_windowsParentWatches.clear();
#endif
    // An older snapshot must finish before the final snapshot replaces it.
    if (m_saveWatcher.future().isValid())
        m_saveWatcher.waitForFinished();
    const bool failed = m_saveWatcher.future().isValid() && !m_saveWatcher.result();
    const bool needsFlush = m_stateDirty || (m_saveInFlight && failed);
    // Ignore a queued completion after this synchronous flush, including on
    // a retired source waiting for deleteLater(). Shutdown is idempotent.
    m_saveInFlight = false;
    if (needsFlush) {
        if (!saveStates(m_stateRoot, failed ? m_states : m_pendingStates)) {
            m_stateDirty = true;
            m_pendingStates = m_states;
            emit errorOccurred(QStringLiteral("Could not save local playback progress."));
        } else {
            m_stateDirty = false;
            m_pendingStates = {};
        }
    }
}

QString LocalProvider::id() const
{
    return m_accountId;
}

QString LocalProvider::displayName() const
{
    return QStringLiteral("Local files");
}

Provider::Capabilities LocalProvider::capabilities() const
{
    return Capabilities(Search | SearchItemTypes | UserItemState | PlaybackReporting);
}

PlaybackSource *LocalProvider::playback()
{
    return m_playback;
}

void LocalProvider::scan()
{
    if (!m_scanWatcher)
        rescan();
    while (m_scanWatcher) {
        m_scanWatcher->waitForFinished();
        finishScan();
    }
}

void LocalProvider::rescan()
{
    startScan(true);
}

void LocalProvider::startScan(bool announce)
{
    if (m_shutdown)
        return;
    m_announceScan |= announce;
    m_scanStarted = true;
    m_rescanTimer.stop();
    if (m_scanWatcher) {
        m_rescanPending = true;
        return;
    }
#ifdef Q_OS_WIN
    // Cover changes made during the scan, including in directories it has already traversed.
    syncWindowsWatches();
#endif
    m_scanWatcher = new QFutureWatcher<ScanResult>(this);
    auto *watcher = m_scanWatcher;
    connect(watcher, &QFutureWatcher<ScanResult>::finished, this, [this, watcher] {
        if (m_scanWatcher == watcher)
            finishScan();
    });
    watcher->setFuture(Async::background([roots = m_roots, downloads = m_downloadedFiles, stateRoot = m_stateRoot] {
        return scanFolders(roots, downloads, stateRoot);
    }));
}

void LocalProvider::finishScan()
{
    auto *watcher = m_scanWatcher;
    m_scanWatcher = nullptr;
    watcher->deleteLater();
    if (m_shutdown)
        return;
    const bool announce = std::exchange(m_announceScan, false);
    const bool changed = setRecords(watcher->result()) || announce;
    if (std::exchange(m_rescanPending, false))
        startScan(false);
    // An unchanged rescan (polling, unrelated sibling churn) must not make the
    // app reload every account's libraries and home rows.
    if (changed)
        emit contentChanged({});
}

bool LocalProvider::setRecords(ScanResult result)
{
    const bool changed = !m_initialScanApplied
        || !std::equal(m_records.cbegin(), m_records.cend(), result.records.cbegin(), result.records.cend(),
            [](const Record& left, const Record& right) {
                return left.path == right.path && left.modified == right.modified && left.item.title == right.item.title
                    && left.item.mediaSources.front().size == right.item.mediaSources.front().size;
            });
    m_initialScanApplied = true;
    // Mutations made while the worker scanned win over its disk snapshot.
    for (auto it = result.states.constBegin(); it != result.states.constEnd(); ++it) {
        if (!m_states.contains(it.key()))
            m_states.insert(it.key(), it.value());
    }
    m_records = std::move(result.records);
    m_index.clear();
    for (size_t index = 0; index < m_records.size(); ++index) {
        auto& item = m_records[index].item;
        if (m_states.contains(item.id))
            restoreState(item, m_states.value(item.id).toObject());
        m_index.insert(item.id, index);
    }
#ifndef Q_OS_WIN
    // Keep existing directory watches attached so platforms with asynchronous
    // watcher threads do not drop events during a rescan, while dropping stale
    // paths and re-arming any newly discovered or replaced paths.
    const QStringList previous = m_filesystem.directories() + m_filesystem.files();
    const QSet<QString> desired(result.watchPaths.cbegin(), result.watchPaths.cend());
    const QSet<QString> current(previous.cbegin(), previous.cend());
    QStringList toRemove;
    for (const QString& path : previous) {
        if (!desired.contains(path))
            toRemove.push_back(path);
    }
    if (!toRemove.isEmpty())
        m_filesystem.removePaths(toRemove);
    QStringList toAdd;
    for (const QString& path : result.watchPaths) {
        if (!current.contains(path))
            toAdd.push_back(path);
    }
    const bool missed = !toAdd.isEmpty() && !m_filesystem.addPaths(toAdd).isEmpty();
    if (result.watchOverflow || missed)
        m_pollTimer.start();
    else
        m_pollTimer.stop();
#endif
    return changed;
}

#ifdef Q_OS_WIN
void LocalProvider::syncWindowsWatches()
{
    bool missed = false;
    const auto ensureWatch = [this, &missed](auto& watches, const QString& path, bool subtree) {
        const auto existing = watches.find(path);
        if (existing != watches.end() && existing->second->pending && !existing->second->stale)
            return;
        if (existing != watches.end())
            watches.erase(existing);
        auto watch = std::make_unique<WindowsWatch>(path);
        if (!watch->arm(subtree)) {
            missed = true;
            return;
        }
        auto *active = watch.get();
        connect(&active->notifier, &QWinEventNotifier::activated, this, [this, path, subtree, active] {
            DWORD bytes = 0;
            const bool complete = GetOverlappedResult(active->directory, &active->request, &bytes, FALSE);
            const DWORD error = complete ? ERROR_SUCCESS : GetLastError();
            if (error == ERROR_IO_INCOMPLETE)
                return;
            active->pending = false;
            // Every root completion, including a zero-byte overflow, requires a fresh scan.
            bool changed = subtree || !complete || bytes == 0;
            if (!subtree) {
                const auto invalidateRoot = [&](const QString& name) {
                    for (const QString& root : m_roots) {
                        const QFileInfo info(root);
                        if (info.absolutePath() != path
                            || (!name.isEmpty() && info.fileName().compare(name, Qt::CaseInsensitive) != 0))
                            continue;
                        changed = true;
                        if (const auto existingRoot = m_windowsWatches.find(root);
                            existingRoot != m_windowsWatches.end())
                            existingRoot->second->stale = true;
                    }
                };
                // The parent watches directory names because an open handle follows a moved root.
                // If notification details were lost, reopen all roots under this parent.
                if (changed)
                    invalidateRoot({});
                const auto *begin = reinterpret_cast<const char *>(active->buffer.data());
                for (DWORD offset = 0; complete && offset < bytes;) {
                    const auto *event = reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(begin + offset);
                    invalidateRoot(QString::fromWCharArray(event->FileName, event->FileNameLength / sizeof(wchar_t)));
                    if (!event->NextEntryOffset)
                        break;
                    offset += event->NextEntryOffset;
                }
            }
            if (active->stale || (error != ERROR_SUCCESS && error != ERROR_NOTIFY_ENUM_DIR) || !active->arm(subtree)) {
                active->notifier.setEnabled(false);
                changed = true;
            }
            if (changed && !m_rescanTimer.isActive())
                m_rescanTimer.start();
        });
        active->notifier.setHandle(active->request.hEvent);
        active->notifier.setEnabled(true);
        watches.emplace(path, std::move(watch));
    };
    for (const QString& root : m_roots) {
        const QString parent = QFileInfo(root).absolutePath();
        if (parent != root)
            ensureWatch(m_windowsParentWatches, parent, false);
        ensureWatch(m_windowsWatches, root, true);
    }
    if (missed) {
        if (!m_pollTimer.isActive())
            m_pollTimer.start();
    } else
        m_pollTimer.stop();
}
#endif

void LocalProvider::restoreState(MovieItem& item, const QJsonObject& state)
{
    item.resumeTicks = state.value(QStringLiteral("resumeTicks")).toString().toLongLong();
    item.played = state.value(QStringLiteral("played")).toBool();
    item.favorite = state.value(QStringLiteral("favorite")).toBool();
    item.playCount = state.value(QStringLiteral("playCount")).toInt();
}

void LocalProvider::persistState(const Record& record)
{
    const auto& item = record.item;
    m_states.insert(item.id,
        QJsonObject { { QStringLiteral("resumeTicks"), QString::number(item.resumeTicks) },
            { QStringLiteral("played"), item.played }, { QStringLiteral("favorite"), item.favorite },
            { QStringLiteral("playCount"), item.playCount } });
    m_pendingStates.insert(item.id, m_states.value(item.id));
    m_stateDirty = true;
    // A fixed batch window also saves during uninterrupted progress reports.
    if (!m_saveTimer.isActive())
        m_saveTimer.start();
}

void LocalProvider::savePendingStates()
{
    if (!m_stateDirty || m_saveInFlight)
        return;
    m_stateDirty = false;
    m_saveInFlight = true;
    m_saveWatcher.setFuture(Async::background(
        [root = m_stateRoot, states = std::exchange(m_pendingStates, {})] { return saveStates(root, states); }));
}

bool LocalProvider::saveStates(const QString& stateRoot, const QJsonObject& states)
{
    if (!QDir().mkpath(stateRoot))
        return false;
    for (auto it = states.constBegin(); it != states.constEnd(); ++it) {
        const QString path = QDir(stateRoot).filePath(it.key() + QStringLiteral(".json"));
        StateFile saved = StateFile::open(path, stateVersion, 1);
        if (saved.status == StateFile::Status::Newer)
            continue; // Left for the Spool that wrote it.
        if (saved.status == StateFile::Status::Unavailable)
            return false;
        // What this build does not know stays in the file.
        const QJsonObject state = it.value().toObject();
        for (auto value = state.constBegin(); value != state.constEnd(); ++value)
            saved.root.insert(value.key(), value.value());
        saved.root.insert(QStringLiteral("version"), stateVersion);
        const QByteArray data = QJsonDocument(saved.root).toJson(QJsonDocument::Compact);
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
            return false;
    }
    return true;
}

LocalProvider::ScanResult LocalProvider::scanFolders(
    const QStringList& folders, const QVariantList& downloads, const QString& stateRoot)
{
    ScanResult result;
    QSet<QString> seen;
#ifndef Q_OS_WIN
    // Bound native watch handles. A periodic scan covers paths beyond the cap
    // and platforms that refuse more handles; explicit refresh is always available.
    constexpr qsizetype maxWatches = 512;
    QSet<QString> watched;
    const auto watch = [&](const QString& path) {
        if (watched.contains(path))
            return;
        if (result.watchPaths.size() >= maxWatches) {
            result.watchOverflow = true;
            return;
        }
        watched.insert(path);
        result.watchPaths.push_back(path);
    };
    for (const QString& folder : folders) {
        // Renaming a directory may leave its native watch attached to the old
        // inode without reporting removal. Its parent observes both moves.
        watch(QFileInfo(folder).absolutePath());
        watch(folder);
    }
    for (const QString& folder : folders) {
        QDirIterator directories(folder, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (directories.hasNext())
            watch(directories.next());
    }
#endif
    for (const QString& folder : folders) {
        QDirIterator files(folder, QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
        while (files.hasNext()) {
            const QFileInfo info(files.next());
            const QString suffix = info.suffix().toLower();
            const bool video = videoSuffixes().contains(suffix);
            if (!video && !audioSuffixes().contains(suffix))
                continue;
            Record record;
            record.path = info.canonicalFilePath();
            if (record.path.isEmpty() || seen.contains(record.path))
                continue;
            seen.insert(record.path);
#ifndef Q_OS_WIN
            watch(record.path);
#endif
            record.modified = info.lastModified();
            MovieItem& item = record.item;
            item.id = QString::fromLatin1(
                QCryptographicHash::hash(record.path.toUtf8(), QCryptographicHash::Sha256).toHex());
            item.title = info.completeBaseName();
            item.itemType = video ? QStringLiteral("Movie") : QStringLiteral("Audio");
            item.path = record.path;
            item.dateCreated = record.modified.toString(Qt::ISODate);
            if (video) {
                item.posterTag = QString::number(info.size()) + QLatin1Char('-')
                    + QString::number(record.modified.toMSecsSinceEpoch());
                item.thumbTag = item.posterTag;
            }
            MediaSourceInfo source;
            source.id = item.id;
            source.name = info.fileName();
            source.path = record.path;
            source.container = suffix;
            source.protocol = QStringLiteral("File");
            source.size = info.size();
            item.mediaSources.push_back(source);
            result.records.push_back(std::move(record));
        }
    }
    QSet<QString> existing;
    for (const Record& record : result.records)
        existing.insert(record.path);
    for (const QVariant& value : downloads) {
        const QVariantMap file = value.toMap();
        QString path = file.value(QStringLiteral("path")).toString();
        const QUrl url(path);
        const bool content = url.scheme() == QStringLiteral("content");
        if (!content)
            path = QFileInfo(path).canonicalFilePath();
        if (path.isEmpty() || existing.contains(path))
            continue;
        const QVariantMap meta = file.value(QStringLiteral("metadata")).toMap();
        Record record;
        record.path = path;
        record.modified = QFileInfo(path).lastModified();
        MovieItem& item = record.item;
        item.id = QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex());
        item.title = meta.value(QStringLiteral("title")).toString();
        item.itemType = meta.value(QStringLiteral("type"), QStringLiteral("Movie")).toString();
        item.overview = meta.value(QStringLiteral("overview")).toString();
        item.year = meta.value(QStringLiteral("year")).toInt();
        item.seriesName = meta.value(QStringLiteral("seriesName")).toString();
        item.seasonNumber = meta.value(QStringLiteral("seasonNumber")).toInt();
        item.episodeNumber = meta.value(QStringLiteral("episodeNumber")).toInt();
        item.episodeNumberEnd = meta.value(QStringLiteral("episodeNumberEnd")).toInt();
        item.mediaFileId = meta.value(QStringLiteral("mediaFileId")).toString();
        item.runtimeTicks = meta.value(QStringLiteral("runtimeTicks")).toLongLong();
        item.resumeTicks = meta.value(QStringLiteral("resumeTicks")).toLongLong();
        item.path = path;
        MediaSourceInfo source;
        source.id = item.id;
        source.path = path;
        source.name = item.title;
        source.protocol = content ? QStringLiteral("Content") : QStringLiteral("File");
        source.container = meta.value(QStringLiteral("container"), QFileInfo(path).suffix()).toString();
        source.size = file.value(QStringLiteral("size")).toLongLong();
        item.mediaSources.push_back(source);
        result.records.push_back(std::move(record));
        existing.insert(path);
    }
    std::sort(result.records.begin(), result.records.end(),
        [](const Record& left, const Record& right) { return titleLess(left.item, right.item); });
    // Both reads and batched writes stay on workers.
    for (const Record& record : result.records) {
        const StateFile file
            = StateFile::open(QDir(stateRoot).filePath(record.item.id + QStringLiteral(".json")), stateVersion, 1);
        if (file.status == StateFile::Status::Ready)
            result.states.insert(record.item.id, file.root);
    }
    return result;
}

QString LocalProvider::libraryScopeKey() const
{
    return QStringLiteral("local:5:") + m_roots.join(QLatin1Char('\n'));
}

const LocalProvider::Record *LocalProvider::record(const QString& itemId) const
{
    const auto found = m_index.constFind(itemId);
    return found == m_index.cend() ? nullptr : &m_records[*found];
}

LocalProvider::Record *LocalProvider::record(const QString& itemId)
{
    const auto found = m_index.constFind(itemId);
    return found == m_index.cend() ? nullptr : &m_records[*found];
}

std::vector<MovieItem> LocalProvider::items(int startIndex, int limit) const
{
    std::vector<MovieItem> page;
    const size_t begin = static_cast<size_t>(std::max(0, startIndex));
    const size_t end = limit > 0 ? std::min(m_records.size(), begin + static_cast<size_t>(limit)) : m_records.size();
    for (size_t index = begin; index < end; ++index)
        page.push_back(m_records[index].item);
    return page;
}

std::vector<const LocalProvider::Record *> LocalProvider::browseRecords(const QVariantMap& options) const
{
    const QStringList filters = stringListFromVariantMap(options, QStringLiteral("filters"));
    const QStringList types = stringListFromVariantMap(options, QStringLiteral("includeItemTypes"));
    const QString alphabet = options.value(QStringLiteral("alphabet")).toString();
    std::vector<const Record *> selected;
    for (const Record& entry : m_records) {
        const MovieItem& item = entry.item;
        if ((!types.isEmpty() && !types.contains(item.itemType)
                && !(types.contains(QStringLiteral("Video")) && item.itemType != QStringLiteral("Audio")))
            || (filters.contains(QStringLiteral("IsPlayed")) && !item.played)
            || (filters.contains(QStringLiteral("IsUnplayed")) && item.played)
            || (filters.contains(QStringLiteral("IsFavorite")) && !item.favorite)
            || (filters.contains(QStringLiteral("IsResumable")) && (item.resumeTicks <= 0 || item.played))
            || (!alphabet.isEmpty() && BrowseIndex::labelFor(item.title) != alphabet.toUpper()))
            continue;
        selected.push_back(&entry);
    }
    const QString sortBy = options.value(QStringLiteral("sortBy"), QStringLiteral("SortName")).toString();
    const bool descending = options.value(QStringLiteral("sortOrder")).toString() == QLatin1String("Descending");
    if (sortBy == QLatin1String("SortName") || sortBy.isEmpty()) {
        if (descending)
            std::reverse(selected.begin(), selected.end());
        return selected;
    }
    const auto compare = [](const auto& left, const auto& right) { return (left > right) - (left < right); };
    std::sort(selected.begin(), selected.end(), [&](const Record *left, const Record *right) {
        int compared = 0;
        if (sortBy == QLatin1String("DateCreated") || sortBy == QLatin1String("DateLastContentAdded"))
            compared = compare(left->modified, right->modified);
        else if (sortBy == QLatin1String("DatePlayed") || sortBy == QLatin1String("SeriesDatePlayed"))
            compared = compare(left->item.datePlayed, right->item.datePlayed);
        else if (sortBy == QLatin1String("PremiereDate"))
            compared = compare(left->item.year, right->item.year);
        else if (sortBy == QLatin1String("PlayCount"))
            compared = compare(left->item.playCount, right->item.playCount);
        else if (sortBy == QLatin1String("Runtime"))
            compared = compare(left->item.runtimeTicks, right->item.runtimeTicks);
        else if (sortBy == QLatin1String("CommunityRating"))
            compared = compare(left->item.communityRating, right->item.communityRating);
        else if (sortBy == QLatin1String("CriticRating"))
            compared = compare(left->item.criticRating, right->item.criticRating);
        else if (sortBy == QLatin1String("OfficialRating"))
            compared = compare(left->item.officialRating, right->item.officialRating);
        else if (sortBy == QLatin1String("Random"))
            // Stable across pages and refreshes; never reshuffle while paging.
            compared = QString::compare(left->item.id, right->item.id);
        if (compared != 0)
            return descending ? compared > 0 : compared < 0;
        return descending ? titleLess(right->item, left->item) : titleLess(left->item, right->item);
    });
    return selected;
}

QCoro::Task<PagedMovieItems> LocalProvider::fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
    QVariantMap queryOptions, std::optional<QString> cursor, QString)
{
    if (cursor) {
        bool valid = false;
        const int offset = cursor->toInt(&valid);
        if (valid)
            startIndex = offset;
    }
    startIndex = std::max(0, startIndex);
    limit = std::max(1, limit);
    PagedMovieItems page;
    page.startIndex = startIndex;
    page.limit = limit;
    // One flat library: the folder's own listing and anything that asks for
    // its children. Every other browse shape (people, seasons, genres) has
    // nothing behind it here.
    const bool wholeLibrary = descriptor.kind == BrowseKind::Library && descriptor.id == QLatin1String(kLibraryId);
    if (wholeLibrary || descriptor.kind == BrowseKind::FolderChildren) {
        const auto selected = browseRecords(queryOptions);
        page.totalRecordCount = static_cast<int>(selected.size());
        const int endIndex = startIndex + std::min(limit, std::max(0, page.totalRecordCount - startIndex));
        for (int index = startIndex; index < endIndex; ++index)
            page.items.push_back(selected[static_cast<size_t>(index)]->item);
        const int end = startIndex + static_cast<int>(page.items.size());
        page.exhausted = end >= page.totalRecordCount;
        if (!page.exhausted)
            page.nextCursor = QString::number(end);
        page.seekable = wholeLibrary;
    }
    co_return page;
}

QCoro::Task<MovieItem> LocalProvider::fetchItemDetails(QString itemId, QString)
{
    if (const Record *found = record(itemId))
        co_return found->item;
    throw std::runtime_error("No such file in the library.");
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchSeasons(QString, QString)
{
    co_return {};
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchEpisodes(QString, QString, QString)
{
    co_return {};
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchResumeItems(int limit)
{
    std::vector<MovieItem> resumable;
    for (const Record& entry : m_records) {
        if (entry.item.resumeTicks > 0 && !entry.item.played)
            resumable.push_back(entry.item);
        if (limit > 0 && static_cast<int>(resumable.size()) >= limit)
            break;
    }
    co_return resumable;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchNextUpEpisodes(int)
{
    co_return {};
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchLatestItems(QString, int limit)
{
    std::vector<const Record *> byDate;
    byDate.reserve(m_records.size());
    for (const Record& entry : m_records)
        byDate.push_back(&entry);
    std::sort(byDate.begin(), byDate.end(),
        [](const Record *left, const Record *right) { return left->modified > right->modified; });
    std::vector<MovieItem> latest;
    for (const Record *entry : byDate) {
        if (limit > 0 && static_cast<int>(latest.size()) >= limit)
            break;
        latest.push_back(entry->item);
    }
    co_return latest;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchSimilarItems(QString, int, QString)
{
    co_return {};
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchRelatedMedia(QString, QString, QString)
{
    co_return {};
}

QCoro::Task<PersonCredits> LocalProvider::fetchItemsByPerson(QString, int, QString)
{
    co_return {};
}

QCoro::Task<std::vector<LibraryItem>> LocalProvider::fetchLibraries()
{
    // The offline source is always registered so a download can appear the
    // moment it finishes, but with nothing downloaded there is no library to
    // offer. Local files are a library only once someone chooses a folder.
    if (m_roots.isEmpty() && m_downloadedFiles.isEmpty())
        co_return {};
    LibraryItem library;
    library.id = QLatin1String(kLibraryId);
    library.name = m_libraryName;
    library.collectionType = QStringLiteral("movies");
    co_return std::vector<LibraryItem> { library };
}

QCoro::Task<std::vector<BrowseIndexEntry>> LocalProvider::fetchBrowseIndex(
    BrowseDescriptor descriptor, QVariantMap options, QString)
{
    if (descriptor.kind != BrowseKind::Library || descriptor.id != QLatin1String(kLibraryId))
        co_return {};
    // The host derives row offsets from ascending letter counts, including
    // when browsing descending. Use exactly the same filtered population.
    options.insert(QStringLiteral("sortBy"), QStringLiteral("SortName"));
    options.insert(QStringLiteral("sortOrder"), QStringLiteral("Ascending"));
    std::vector<BrowseIndexEntry> entries;
    for (const Record *record : browseRecords(options)) {
        const QString label = BrowseIndex::labelFor(record->item.title);
        if (entries.empty() || entries.back().label != label)
            entries.push_back({ label, 0 });
        ++entries.back().count;
    }
    co_return entries;
}

QCoro::Task<QVariantMap> LocalProvider::fetchLibraryFilterOptions(QString libraryId, QString)
{
    if (libraryId != QLatin1String(kLibraryId))
        co_return {};
    QSet<int> years;
    for (const Record& record : m_records) {
        if (record.item.year > 0)
            years.insert(record.item.year);
    }
    QVariantList yearOptions;
    for (const int year : years)
        yearOptions.append(year);
    co_return QVariantMap { { QStringLiteral("supported"),
                                QStringList { QStringLiteral("includeItemTypes:Video"),
                                    QStringLiteral("includeItemTypes:Movie"), QStringLiteral("includeItemTypes:Audio"),
                                    QStringLiteral("alphabet"), QStringLiteral("filters:IsPlayed"),
                                    QStringLiteral("filters:IsUnplayed"), QStringLiteral("filters:IsFavorite"),
                                    QStringLiteral("filters:IsResumable") } },
        { QStringLiteral("years"), yearOptions },
        { QStringLiteral("itemTypes"),
            QVariantList { QVariantMap { { QStringLiteral("label"), QStringLiteral("Video") },
                               { QStringLiteral("value"), QStringLiteral("Video") } },
                QVariantMap { { QStringLiteral("label"), QStringLiteral("Audio") },
                    { QStringLiteral("value"), QStringLiteral("Audio") } } } } };
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchItemsByIds(QStringList itemIds)
{
    // Queue restoration can precede the first contentChanged notification.
    // Await the background scan before deciding that saved local IDs are gone.
    if (!m_initialScanApplied && !m_shutdown) {
        if (!m_scanWatcher)
            startScan(false);
        if (m_scanWatcher) {
            const QPointer<LocalProvider> guard(this);
            const QFuture<void> scan = m_scanWatcher->future();
            co_await scan;
            if (!guard || m_shutdown)
                co_return std::vector<MovieItem> {};
            if (!m_initialScanApplied && m_scanWatcher && m_scanWatcher->isFinished())
                finishScan();
        }
    }
    std::vector<MovieItem> found;
    for (const QString& itemId : itemIds) {
        if (const Record *entry = record(itemId))
            found.push_back(entry->item);
    }
    co_return found;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::searchItems(QString searchTerm, int limit)
{
    return searchItemsInScope(std::move(searchTerm), limit, {});
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::searchItemsInScope(
    QString searchTerm, int limit, QString, QStringList includeItemTypes)
{
    auto page = co_await searchPage(
        std::move(searchTerm), limit > 0 ? limit : 10000, std::nullopt, std::move(includeItemTypes), {});
    co_return std::move(page.items);
}

QCoro::Task<PagedMovieItems> LocalProvider::searchPage(
    QString searchTerm, int limit, std::optional<QString> cursor, QStringList includeItemTypes, QString)
{
    const QString term = searchTerm.trimmed();
    const int offset = cursor ? std::max(0, cursor->toInt()) : 0;
    const int pageLimit = limit > 0 ? limit : 80;
    std::vector<MovieItem> matched;
    for (const Record& entry : m_records) {
        if (!includeItemTypes.isEmpty() && !includeItemTypes.contains(entry.item.itemType))
            continue;
        if (term.isEmpty() || entry.item.title.contains(term, Qt::CaseInsensitive))
            matched.push_back(entry.item);
    }
    const int total = static_cast<int>(matched.size());
    const int begin = std::min(offset, total);
    const int end = std::min(begin + pageLimit, total);
    std::vector<MovieItem> slice(matched.begin() + begin, matched.begin() + end);
    const bool exhausted = end >= total;
    co_return PagedMovieItems { std::move(slice), total, begin, pageLimit,
        exhausted ? std::nullopt : std::optional(QString::number(end)), exhausted };
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchSearchSuggestions(int limit)
{
    co_return items(0, limit);
}

QCoro::Task<void> LocalProvider::setItemFavorite(QString itemId, bool favorite)
{
    if (Record *entry = record(itemId)) {
        entry->item.favorite = favorite;
        persistState(*entry);
    }
    co_return;
}

QCoro::Task<void> LocalProvider::setItemPlayed(QString itemId, bool played)
{
    if (Record *entry = record(itemId)) {
        entry->item.played = played;
        if (played) {
            entry->item.resumeTicks = 0;
            ++entry->item.playCount;
        }
        persistState(*entry);
    }
    co_return;
}

QCoro::Task<void> LocalProvider::setItemPlaybackPosition(QString itemId, qint64 positionTicks)
{
    if (Record *entry = record(itemId)) {
        entry->item.resumeTicks = std::max<qint64>(0, positionTicks);
        persistState(*entry);
    }
    co_return;
}

QString LocalProvider::imageUrl(const ImageRequest& request) const
{
    const Record *entry = record(request.itemId);
    if (!entry || entry->item.posterTag.isEmpty())
        return {};
    QUrl url = QUrl::fromLocalFile(entry->path);
    url.setScheme(QStringLiteral("spool-thumbnail"));
    url.setQuery(QStringLiteral("revision=") + entry->item.posterTag);
    return url.toString(QUrl::FullyEncoded);
}

bool LocalProvider::isLocalArtworkAllowedForRoots(
    const QUrl& url, const QStringList& roots, const QStringList& downloadedFiles)
{
    if (!url.isValid() || (!url.isLocalFile() && url.scheme() != QLatin1String("spool-thumbnail"))
        || !url.userInfo().isEmpty() || url.port() != -1 || !url.fragment().isEmpty())
        return false;
    const QString host = url.host();
    if (host.contains(QLatin1Char('/')) || host.contains(QLatin1Char('\\')) || host.contains(QLatin1Char(':')))
        return false;
    QString rawPath = url.path();
    if (rawPath.isEmpty() || !rawPath.startsWith(QLatin1Char('/')))
        return false;
    rawPath.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const QStringList segments = rawPath.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (segments.contains(QLatin1String("..")) || segments.contains(QLatin1String(".")))
        return false;

    QUrl fileUrl(url);
    fileUrl.setScheme(QStringLiteral("file"));
    fileUrl.setQuery({});
    fileUrl.setFragment({});
    const QString localFile = fileUrl.toLocalFile();
    if (localFile.isEmpty())
        return false;
    const QString candidate = cleanNormalizedArtworkPath(localFile);
    if (!host.isEmpty() && !isUncPathWithShare(candidate))
        return false;

#ifdef Q_OS_WIN
    constexpr Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
    constexpr Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
    for (const QString& rootEntry : roots) {
        const QString root = cleanNormalizedArtworkPath(rootEntry);
        if (root.isEmpty())
            continue;
        if (!host.isEmpty() && !isUncPathWithShare(root))
            continue;
        if (candidate.size() > root.size() && candidate.startsWith(root, sensitivity)
            && candidate.at(root.size()) == QLatin1Char('/'))
            return true;
    }
    for (const QString& fileEntry : downloadedFiles) {
        const QString downloaded = cleanNormalizedArtworkPath(fileEntry);
        if (downloaded.isEmpty())
            continue;
        if (!host.isEmpty() && !isUncPathWithShare(downloaded))
            continue;
        if (candidate.compare(downloaded, sensitivity) == 0)
            return true;
    }
    return false;
}

bool LocalProvider::allowsLocalArtwork(const QUrl& url) const
{
    QStringList downloadedPaths;
    downloadedPaths.reserve(m_downloadedFiles.size() + static_cast<qsizetype>(m_records.size()));
    for (const QVariant& value : m_downloadedFiles) {
        const QString path = value.toMap().value(QStringLiteral("path")).toString();
        if (!path.isEmpty() && !path.startsWith(QLatin1String("content://")))
            downloadedPaths.push_back(path);
    }
    if (m_roots.isEmpty()) {
        for (const Record& entry : m_records) {
            if (!entry.path.isEmpty() && !entry.path.startsWith(QLatin1String("content://")))
                downloadedPaths.push_back(entry.path);
        }
    }
    return isLocalArtworkAllowedForRoots(url, m_roots, downloadedPaths);
}

PlaybackSession LocalProvider::playbackSession(const QString& itemId, qint64 positionTicks) const
{
    const Record *entry = record(itemId);
    if (!entry)
        throw std::runtime_error("No such file in the library.");
    PlaybackSession session;
    session.itemId = entry->item.id;
    session.title = entry->item.title;
    session.itemType = entry->item.itemType;
    session.url = entry->path.startsWith(QStringLiteral("content://")) ? entry->path
                                                                       : QUrl::fromLocalFile(entry->path).toString();
    session.mediaSourceId = entry->item.id;
    session.container = entry->item.mediaSources.front().container;
    session.startTimeTicks = positionTicks;
    session.runtimeTicks = entry->item.runtimeTicks;
    // A local file is delivered as itself.
    session.sourceSizeBytes = session.deliverySizeBytes = std::max<qint64>(0, entry->item.mediaSources.front().size);
    session.sourceRuntimeTicks = session.deliveryRuntimeTicks = std::max<qint64>(0, entry->item.runtimeTicks);
    return session;
}

} // namespace Spool
