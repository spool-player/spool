#include "LocalProvider.h"

#include "../../app/BrowseIndex.h"
#include "../../common/AsyncTask.h"
#include "../../common/DriveTask.h"
#include "../../common/MediaPath.h"
#include "../../common/NetworkDrive.h"
#include "../../common/SavedChanges.h"
#include "../../common/StateFile.h"
#include "../../common/StorageSpace.h"
#include "../../common/VariantUtils.h"
#include "../../platform/PlatformPaths.h"
#include <QCoroSignal>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonObject>
#include <QMutex>
#include <QSet>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif
#include <QStandardPaths>
#include <QTimeZone>
#include <QUrl>
#ifdef Q_OS_WIN
#include <QWinEventNotifier>
#include <qt_windows.h>

#include <array>
#endif

#include <algorithm>
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#include <filesystem>
#endif
#include <stdexcept>

namespace Spool {

namespace {

    constexpr qint64 pollDelay(qint64 walkMs)
    {
        return std::max<qint64>(30000, 10 * walkMs);
    }
    static_assert(pollDelay(100) == 30000 && pollDelay(6000) == 60000);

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

    // One word as typed or in a title, without accents or case. "Spider-Man"
    // is found as "spider man" and as "spiderman", "S.W.A.T." only as "swat".
    struct SearchWord {
        QStringList parts;
        QString whole;
    };

    std::vector<SearchWord> searchWords(const QString& text)
    {
        std::vector<SearchWord> words;
        const QStringList typed = BrowseIndex::sortKey(text).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString& token : typed) {
            SearchWord word;
            QString part;
            for (const QChar character : token) {
                if (character.isLetterOrNumber() || character.isMark() || character.isSurrogate()) {
                    part += character;
                } else if (character != u'\'' && character != u'\u2019' && !part.isEmpty()) {
                    word.parts.push_back(std::exchange(part, {}));
                }
            }
            if (!part.isEmpty())
                word.parts.push_back(part);
            word.whole = word.parts.join(QString());
            if (!word.parts.isEmpty())
                words.push_back(std::move(word));
        }
        return words;
    }

    bool matchesWord(const QString& text, const SearchWord& word)
    {
        const auto found = [&text](const QString& part) { return text.contains(part); };
        return found(word.whole) || (std::ranges::all_of(word.parts, [](const QString& part) {
            return part.size() > 1;
        }) && std::ranges::all_of(word.parts, found));
    }

    // Qt's POSIX collator has no numeric mode. Compare runs of digits by
    // magnitude so that both "2 Intro" and "Track 2" precede track 10.
    bool trackNameLess(QStringView a, QStringView b)
    {
        const auto number = [](QStringView& name) {
            qsizetype length = 0;
            while (length < name.size() && name[length].isDigit())
                ++length;
            auto digits = name.first(length);
            name = name.sliced(length);
            while (digits.startsWith(u'0'))
                digits = digits.sliced(1);
            return digits;
        };
        while (!a.isEmpty() && !b.isEmpty()) {
            if (a.front().isDigit() && b.front().isDigit()) {
                const auto left = number(a);
                const auto right = number(b);
                if (left.size() != right.size())
                    return left.size() < right.size();
                if (left != right)
                    return left < right;
                continue;
            }
            if (a.front().toCaseFolded() != b.front().toCaseFolded())
                return a.front().toCaseFolded() < b.front().toCaseFolded();
            a = a.sliced(1);
            b = b.sliced(1);
        }
        return a.size() < b.size();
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
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString id, QString) override
    {
        if (const auto *entry = m_provider->record(id))
            co_return entry->segments;
        co_return {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString id) override
    {
        return m_provider->fetchEpisodes(id);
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

// A replacement source shares its predecessor's writes until they finish.
// Only the provider thread looks up a store or reads its future. The worker
// owns no provider and drains new edits even after the event loop has ended.
struct LocalProvider::StateWrites {
    QMutex lock;
    QJsonObject pending;
    QJsonObject failed;
    bool running = false;
    QFuture<bool> result;

    static std::shared_ptr<StateWrites> forStore(const QString& root)
    {
        static QHash<QString, std::weak_ptr<StateWrites>> stores;
        stores.removeIf([](auto it) { return it.value().expired(); });
        if (auto writes = stores.value(root).lock())
            return writes;
        auto writes = std::make_shared<StateWrites>();
        stores.insert(root, writes);
        return writes;
    }

    bool save(const QString& root);
};

LocalProvider::LocalProvider(QString accountId, QStringList libraryRoots, QObject *parent, QVariantList downloadedFiles,
    QString stateRoot, std::function<bool(const QString&)> networkDrive)
    : Provider(parent)
    , m_accountId(std::move(accountId))
    , m_downloadedFiles(std::move(downloadedFiles))
    , m_stateRoot(std::move(stateRoot))
    , m_rescanTimer(this)
    , m_pollTimer(this)
    , m_initialDeadline(this)
    , m_networkDrive(networkDrive ? std::move(networkDrive) : isNetworkDrive)
    , m_playback(new Playback(this))
{
    if (libraryRoots.isEmpty() && m_downloadedFiles.isEmpty() && m_stateRoot.isEmpty())
        throw std::runtime_error("Choose at least one media folder.");
    // Keep the chosen spelling. Canonicalization, stat and mount probes can
    // all block on a share and belong on the individual folder's worker.
    for (const auto& folder : libraryRoots) {
        const QUrl url(folder);
        const auto path = url.isLocalFile() ? url.toLocalFile() : folder;
        if (!path.isEmpty())
            m_roots.append(QFileInfo(path).absoluteFilePath());
    }
    m_roots.removeDuplicates();
    const bool downloads = m_roots.isEmpty();
    if (downloads && !libraryRoots.isEmpty())
        throw std::runtime_error("A selected media folder is unavailable.");
    for (const auto& root : m_roots)
        m_scans.insert(root, FolderScan {});
    if (downloads)
        m_scans.insert(QString(), FolderScan {});
    if (m_stateRoot.isEmpty()) {
        const QString key
            = QString::fromLatin1(QCryptographicHash::hash(m_accountId.toUtf8(), QCryptographicHash::Sha256).toHex());
        m_stateRoot = QDir(appStorageLocation(QStandardPaths::AppLocalDataLocation))
                          .filePath(QStringLiteral("local-state/") + key);
    }
    m_libraryName = downloads ? QStringLiteral("Downloads")
        : m_roots.size() == 1 ? QDir(m_roots.front()).dirName()
                              : tr("Local files");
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
    m_pendingRoots = QSet<QString>(m_roots.begin(), m_roots.end());
    m_initialDeadline.setObjectName(QStringLiteral("initialFolderDeadline"));
    m_initialDeadline.setSingleShot(true);
    m_initialDeadline.setTimerType(Qt::PreciseTimer);
    m_initialDeadline.setInterval(30000);
    connect(&m_initialDeadline, &QTimer::timeout, this, [this] {
        for (const auto& root : std::as_const(m_pendingRoots))
            m_scans[root].snapshot.missing = { root };
        m_pendingRoots.clear();
        setRecords(combinedScan());
        emit sessionStarted();
        emit contentChanged({});
    });
    m_pollTimer.setObjectName(QStringLiteral("folderPoll"));
    m_pollTimer.setInterval(30000);
    connect(&m_pollTimer, &QTimer::timeout, this, [this] { startScan(false, true); });
    if (!downloads) {
        m_pollTimer.setTimerType(Qt::PreciseTimer);
        m_pollTimer.start();
    }
    m_writes = StateWrites::forStore(m_stateRoot);
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(500);
    connect(&m_saveTimer, &QTimer::timeout, this, &LocalProvider::savePendingStates);
    connect(&m_saveWatcher, &QFutureWatcher<bool>::finished, this, [this] {
        if (m_shutdown)
            return;
        const bool failed = !m_saveWatcher.result();
        if (failed)
            m_saveTimer.start();
        if (std::exchange(m_saveFailed, failed) || !failed)
            return;
        if (StorageSpace::isFull(m_stateRoot))
            emit toastRequested(StorageSpace::FullNotice, true);
        else
            emit errorOccurred(tr("Could not save local playback progress."));
    });
    // The registry prepares replacements before retiring their old source.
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
    if (std::exchange(m_shutdown, true))
        return;
    m_rescanTimer.stop();
    m_pollTimer.stop();
    m_initialDeadline.stop();
    m_saveTimer.stop();
#ifdef Q_OS_WIN
    m_windowsWatches.clear();
    m_windowsParentWatches.clear();
#endif
    // Give refused changes one last try, still on the worker.
    savePendingStates();
}

QString LocalProvider::id() const
{
    return m_accountId;
}

QString LocalProvider::displayName() const
{
    return tr("Local files");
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
    if (std::ranges::none_of(m_scans, [](const auto& scan) { return scan.watcher; }))
        rescan();
    for (const auto& root : m_scans.keys()) {
        while (auto *watcher = m_scans[root].watcher) {
            watcher->waitForFinished();
            finishScan(root);
        }
    }
}

void LocalProvider::rescan()
{
    startScan(true);
}

void LocalProvider::setDownloadedFiles(QVariantList files)
{
    m_latePictures.clear();
    m_downloadedFiles = std::move(files);
    rescan();
}

void LocalProvider::setDownloadState(const QString& id, bool played, qint64 resumeTicks)
{
    Record *entry = record(id);
    if (!entry || (entry->item.played == played && entry->item.resumeTicks == resumeTicks))
        return;
    entry->item.played = played;
    entry->item.resumeTicks = resumeTicks;
    persistState(*entry);
    updateGroups();
}

void LocalProvider::setDownloadPicture(const QString& id, const QString& path, bool backdrop)
{
    auto& pair = m_latePictures[id];
    (backdrop ? pair.second : pair.first) = path;
    QStringList changed;
    for (auto& record : m_records) {
        if (record.pictureId != id)
            continue;
        (backdrop ? record.backdrop : record.poster) = path;
        (backdrop ? record.item.backdropTag : record.item.posterTag) = QFileInfo(path).fileName();
        changed.append(record.item.id);
    }
    for (const auto& item : changed)
        emit contentChanged(item);
}

void LocalProvider::setWindowVisible(bool visible)
{
    if (std::exchange(m_windowVisible, visible) == visible || !visible || m_shutdown)
        return;
    for (const auto& root : m_scans.keys()) {
        const auto& scan = m_scans[root];
        if (scan.snapshot.network && !scan.watcher)
            scanRoot(root, true);
    }
}

void LocalProvider::startScan(bool announce, bool poll)
{
    if (m_shutdown)
        return;
    if (!m_scanStarted && !m_pendingRoots.isEmpty())
        m_initialDeadline.start();
    m_scanStarted = true;
    if (!poll)
        m_rescanTimer.stop();
    for (const auto& root : m_scans.keys()) {
        auto& scan = m_scans[root];
        // Watch notifications on another root must never walk a share.
        if (!announce && scan.snapshot.network && (!poll || !m_windowVisible || !scan.nextWalk.hasExpired()))
            continue;
        scan.announce |= announce;
        if (scan.watcher) {
            scan.pending |= !poll;
            continue;
        }
        scanRoot(root, poll);
    }
}

void LocalProvider::scanRoot(const QString& root, bool poll)
{
    auto& scan = m_scans[root];
    scan.walking.start();
    auto *watcher = scan.watcher = new QFutureWatcher<ScanResult>(this);
    connect(watcher, &QFutureWatcher<ScanResult>::finished, this, [this, root, watcher] {
        if (m_scans[root].watcher == watcher)
            finishScan(root);
    });
    // Healthy watches only need a mount check. A changed device means
    // a mount over a watched directory, which does not notify the watch.
    const auto previous = poll && !m_watchMissed && !scan.snapshot.network ? scan.snapshot.device : QByteArray();
    watcher->setFuture(Async::driveTask([root, previous, networkDrive = m_networkDrive, downloads = m_downloadedFiles,
                                            stateRoot = m_stateRoot, writes = m_writes->result,
                                            opening = !m_initialScanApplied]() mutable {
        if (Async::driveStopping())
            return ScanResult {};
        if (opening)
            QDir().mkpath(stateRoot);
        if (opening && writes.isValid())
            writes.waitForFinished();
        if (Async::driveStopping())
            return ScanResult {};
        if (root.isEmpty())
            return scanFolders({}, downloads, stateRoot, false);
        const bool network = networkDrive(root);
        if (Async::driveStopping())
            return ScanResult {};
        QByteArray device;
#ifdef Q_OS_UNIX
        struct stat info {};
        if (stat(QFile::encodeName(root).constData(), &info) == 0)
            device = QByteArray::number(qulonglong(info.st_dev)) + ':' + QByteArray::number(qulonglong(info.st_ino));
#else
        device = QStorageInfo(root).device();
#endif
        ScanResult result;
        if (!network && !device.isEmpty() && device == previous)
            result.unchanged = true;
        else
            result = scanFolders({ root }, {}, stateRoot, network);
        result.device = device;
        return result;
    }));
}

void LocalProvider::finishScan(const QString& root)
{
    auto& scan = m_scans[root];
    auto *watcher = std::exchange(scan.watcher, nullptr);
    watcher->deleteLater();
    if (m_shutdown)
        return;
    auto result = watcher->result();
    if (result.network)
        scan.nextWalk = QDeadlineTimer(pollDelay(scan.walking.elapsed()), Qt::PreciseTimer);
    const bool announce = std::exchange(scan.announce, false);
    const bool readyNow = m_pendingRoots.remove(root) && m_pendingRoots.isEmpty();
    if (readyNow)
        m_initialDeadline.stop();
    bool changed = false;
    if (!result.unchanged) {
        if (m_scans.size() == 1) {
            scan.snapshot.resolvedRoot = result.resolvedRoot;
            scan.snapshot.device = result.device;
            scan.snapshot.network = result.network;
            changed = setRecords(std::move(result));
        } else {
            scan.snapshot = std::move(result);
            changed = setRecords(combinedScan());
        }
    }
    if (std::exchange(scan.pending, false) && (!scan.snapshot.network || announce))
        scanRoot(root, false);
    if (readyNow)
        emit sessionStarted();
    if (changed || announce || readyNow)
        emit contentChanged({});
}

LocalProvider::ScanResult LocalProvider::combinedScan() const
{
    ScanResult result;
    QSet<QString> seen;
    for (const auto& scan : m_scans) {
        const auto& part = scan.snapshot;
        result.missing += part.missing;
        result.skipped.unite(part.skipped);
#ifndef Q_OS_WIN
        result.watchOverflow |= part.watchOverflow;
        result.watchPaths += part.watchPaths;
#endif
        const auto before = result.records.size();
        for (const auto& record : part.records) {
            if (seen.contains(record.item.id))
                continue;
            seen.insert(record.item.id);
            result.records.push_back(record);
            if (part.states.contains(record.item.id))
                result.states.insert(record.item.id, part.states.value(record.item.id));
        }
        // Each worker has already sorted its own folder.
        std::inplace_merge(result.records.begin(), result.records.begin() + before, result.records.end(),
            [](const Record& left, const Record& right) { return titleLess(left.item, right.item); });
    }
#ifndef Q_OS_WIN
    result.watchPaths.removeDuplicates();
    if (result.watchPaths.size() > 512) {
        result.watchPaths.resize(512);
        result.watchOverflow = true;
    }
#endif
    return result;
}

bool LocalProvider::setRecords(ScanResult result)
{
    for (auto& record : result.records) {
        const auto it = m_latePictures.constFind(record.pictureId);
        if (it == m_latePictures.cend())
            continue;
        if (!it->first.isEmpty())
            record.item.posterTag = QFileInfo(record.poster = it->first).fileName();
        if (!it->second.isEmpty())
            record.item.backdropTag = QFileInfo(record.backdrop = it->second).fileName();
    }
    const bool changed = !m_initialScanApplied
        || !std::equal(m_records.cbegin(), m_records.cend(), result.records.cbegin(), result.records.cend(),
            [](const Record& left, const Record& right) {
                return left.path == right.path && left.modified == right.modified && left.item.title == right.item.title
                    && left.item.id == right.item.id && left.poster == right.poster && left.backdrop == right.backdrop
                    && left.item.mediaSources.value(0).size == right.item.mediaSources.value(0).size;
            });
    QString notice;
    if (!result.missing.isEmpty())
        notice = result.missing.size() == m_roots.size()
            ? tr("A selected media folder is unavailable.")
            : tr("Unavailable folders: %1").arg(result.missing.join(QStringLiteral(", ")));
    if (!result.skipped.isEmpty()) {
        if (!notice.isEmpty())
            notice += QLatin1Char('\n');
        notice += tr("Files skipped because their names aren’t UTF-8: %1").arg(result.skipped.size());
    }
    if (m_folderNotice != notice) {
        m_folderNotice = notice;
        emit folderNoticeChanged();
        if (!result.missing.isEmpty() && result.missing.size() == m_roots.size())
            emit errorOccurred(notice);
    }
    m_initialScanApplied = true;
    // Mutations made while the worker scanned win over its disk snapshot.
    for (auto it = result.states.constBegin(); it != result.states.constEnd(); ++it) {
        if (!m_states.contains(it.key()))
            m_states.insert(it.key(), it.value());
    }
    m_folderSongs.clear();
    m_records = std::move(result.records);
    m_index.clear();
    for (size_t index = 0; index < m_records.size(); ++index) {
        auto& item = m_records[index].item;
        if (m_states.contains(item.id))
            restoreState(item, m_states.value(item.id).toObject());
        m_index.insert(item.id, index);
    }
    updateGroups();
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
    m_watchMissed = result.watchOverflow || missed;
#else
    syncWindowsWatches();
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
        // Cover changes between the walk and arming this watch.
        if (!m_rescanTimer.isActive())
            m_rescanTimer.start();
    };
    for (const QString& root : m_roots) {
        const auto& scan = m_scans[root];
        if (scan.snapshot.network || scan.snapshot.device.isEmpty())
            continue;
        const QString parent = QFileInfo(root).absolutePath();
        if (parent != root)
            ensureWatch(m_windowsParentWatches, parent, false);
        ensureWatch(m_windowsWatches, root, true);
    }
    m_watchMissed = missed;
}
#endif

void LocalProvider::updateGroups()
{
    QSet<QString> unwatched;
    for (const Record& entry : m_records) {
        if (!entry.path.isEmpty() && !entry.item.played)
            unwatched << entry.parentId << entry.item.seriesId;
    }
    for (Record& entry : m_records) {
        if (entry.path.isEmpty())
            entry.item.played = !unwatched.contains(entry.item.id);
    }
}

void LocalProvider::restoreState(MovieItem& item, const QJsonObject& state)
{
    item.resumeTicks = state.value(QStringLiteral("resumeTicks")).toString().toLongLong();
    if (!keepsPlace(item.itemType, item.runtimeTicks, item.resumeTicks))
        item.resumeTicks = 0;
    item.datePlayed = state.value(QStringLiteral("datePlayed")).toString();
    item.played = state.value(QStringLiteral("played")).toBool();
    item.favorite = state.value(QStringLiteral("favorite")).toBool();
    item.playCount = state.value(QStringLiteral("playCount")).toInt();
}

void LocalProvider::persistState(const Record& record)
{
    if (m_shutdown)
        return;
    const auto stateOf = [](const MovieItem& item) {
        return QJsonObject { { QStringLiteral("resumeTicks"), QString::number(item.resumeTicks) },
            { QStringLiteral("datePlayed"), item.datePlayed }, { QStringLiteral("played"), item.played },
            { QStringLiteral("favorite"), item.favorite }, { QStringLiteral("playCount"), item.playCount } };
    };
    const auto& item = record.item;
    MovieItem before;
    restoreState(before, m_states.value(item.id).toObject());
    const auto now = stateOf(item);
    // A paused film reports the same position every few seconds.
    if (now == stateOf(before))
        return;
    m_states.insert(item.id, now);
    // Only what changed: the rest may be newer in the file, from another window.
    {
        QMutexLocker locker(&m_writes->lock);
        auto& pending = m_writes->pending;
        pending.insert(item.id, SavedChanges::apply(pending.value(item.id).toObject(), stateOf(before), now));
    }
    savePendingStates();
}

void LocalProvider::savePendingStates()
{
    QMutexLocker locker(&m_writes->lock);
    if (m_writes->running || (m_writes->pending.isEmpty() && m_writes->failed.isEmpty()))
        return;
    m_writes->running = true;
    m_writes->result = Async::background([writes = m_writes, root = m_stateRoot] { return writes->save(root); });
    m_saveWatcher.setFuture(m_writes->result);
}

bool LocalProvider::StateWrites::save(const QString& stateRoot)
{
    QMutexLocker locker(&lock);
    do {
        // An edit to a refused item supersedes just the fields it changed.
        auto states = std::exchange(pending, {});
        auto retry = std::exchange(failed, {});
        locker.unlock();
        if (!retry.isEmpty())
            states = SavedChanges::apply(retry, {}, states, true);
        QJsonObject refused;
        for (auto it = states.constBegin(); it != states.constEnd(); ++it) {
            StateFile saved = StateFile::open(
                QDir(stateRoot).filePath(it.key() + QStringLiteral(".json")), stateVersion, 1, 2000, false);
            if (saved.status == StateFile::Status::Newer)
                continue; // Left for the Spool that wrote it.
            // What this build does not know stays in the file.
            const QJsonObject state = it.value().toObject();
            for (auto value = state.constBegin(); value != state.constEnd(); ++value)
                saved.root.insert(value.key(), value.value());
            saved.root.insert(QStringLiteral("version"), stateVersion);
            if (saved.status == StateFile::Status::Unavailable || !saved.save(saved.root))
                refused.insert(it.key(), state);
        }
        locker.relock();
        failed = std::move(refused);
    } while (!pending.isEmpty());
    running = false;
    return failed.isEmpty();
}

LocalProvider::ScanResult LocalProvider::scanFolders(
    const QStringList& folders, const QVariantList& downloads, const QString& stateRoot, bool network)
{
    const auto groupId = [](const QString& key) {
        return QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex());
    };
    ScanResult result;
    result.network = network;
    QSet<QString> seen;
#ifndef Q_OS_WIN
    // Bound native watch handles. A periodic scan covers paths beyond the cap
    // and platforms that refuse more handles; explicit refresh is always available.
    constexpr qsizetype maxWatches = 512;
    QSet<QString> watched;
    const auto watch = [&](const QString& path) {
        if (network || watched.contains(path))
            return;
        if (result.watchPaths.size() >= maxWatches) {
            result.watchOverflow = true;
            return;
        }
        watched.insert(path);
        result.watchPaths.push_back(path);
    };
    for (const QString& folder : folders) {
        if (Async::driveStopping())
            return {};
        // Renaming a directory may leave its native watch attached to the old
        // inode without reporting removal. Its parent observes both moves.
        watch(QFileInfo(folder).absolutePath());
        watch(folder);
    }
    for (const QString& folder : folders) {
        if (Async::driveStopping())
            return {};
        if (network)
            continue;
        QDirIterator directories(folder, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (!Async::driveStopping() && directories.hasNext())
            watch(directories.next());
    }
#endif
    for (const QString& folder : folders) {
        if (Async::driveStopping())
            return {};
        if (!QFileInfo(folder).isDir()) {
            result.missing.append(folder);
            continue;
        }
        result.resolvedRoot = mediaPath(QFileInfo(folder)).path;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
        // Qt silently drops entries it cannot decode. Keep the directory
        // bytes until we know the media path can make a round trip.
        namespace fs = std::filesystem;
        std::error_code error;
        std::vector<fs::path> pending { folder.toStdString() };
        while (!pending.empty() && !Async::driveStopping()) {
            const auto directory = std::move(pending.back());
            pending.pop_back();
            // Opening a vanished or unreadable child must not end its parent's walk.
            for (fs::directory_iterator it(directory, error), end; it != end; it.increment(error)) {
                if (Async::driveStopping())
                    return {};
                if (it->path().filename().native().front() == '.')
                    continue;
                if (fs::is_directory(it->symlink_status(error))) {
                    pending.push_back(it->path());
                    continue;
                }
                if (!it->is_regular_file(error))
                    continue;
                const auto& raw = it->path().native();
                const QFileInfo info(QString::fromUtf8(raw.data(), raw.size()));
#else
        QDirIterator files(folder, QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
        while (!Async::driveStopping() && files.hasNext()) {
            const QFileInfo info(files.next());
#endif
                const QString suffix = info.suffix().toLower();
                const bool video = videoSuffixes().contains(suffix);
                if (!video && !audioSuffixes().contains(suffix))
                    continue;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
                if (!QByteArrayView(raw).isValidUtf8()) {
                    const auto relative = it->path().lexically_relative(folder.toStdString());
                    const auto key = fs::path(result.resolvedRoot.toStdString()) / relative;
                    result.skipped.insert(QByteArray::fromStdString(key.native()));
                    continue;
                }
                if (!info.isReadable())
                    continue;
#endif
                Record record;
                const auto media = mediaPath(info);
                if (media.path.isEmpty() || seen.contains(media.key))
                    continue;
                seen.insert(media.key);
                record.path = media.path;
#ifndef Q_OS_WIN
                watch(record.path);
#endif
                record.modified = info.lastModified();
                MovieItem& item = record.item;
                item.id = groupId(media.key);
                // A folder supplies the queue for a song without adding a
                // container to the flat library.
                if (!video)
                    item.albumId = groupId(QStringLiteral("folder/") + info.absolutePath());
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
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
        }
#endif
    }
    QHash<QString, Record> parents;
    for (const QVariant& value : downloads) {
        if (Async::driveStopping())
            return {};
        const QVariantMap file = value.toMap();
        const auto sourcePath = file.value(QStringLiteral("path")).toString();
        const QUrl url(sourcePath);
        const bool content = url.scheme() == QStringLiteral("content");
        // The manager checks each drive independently. Never put all downloads
        // behind a second walk of a share that has not answered yet.
        const bool listed = file.contains(QStringLiteral("modified"));
        const auto media
            = (content || listed) ? MediaPath { sourcePath, sourcePath } : mediaPath(QFileInfo(sourcePath));
        const auto& path = media.path;
        if (path.isEmpty() || seen.contains(media.key))
            continue;
        const QVariantMap meta = file.value(QStringLiteral("metadata")).toMap();
        Record record;
        record.path = path;
        record.modified = listed ? file.value(QStringLiteral("modified")).toDateTime() : QFileInfo(path).lastModified();
        MovieItem& item = record.item;
        item.id = file.value(QStringLiteral("downloadId")).toString();
        if (item.id.isEmpty())
            item.id
                = QString::fromLatin1(QCryptographicHash::hash(media.key.toUtf8(), QCryptographicHash::Sha256).toHex());
        item.title = meta.value(QStringLiteral("title")).toString();
        item.itemType = meta.value(QStringLiteral("type"), QStringLiteral("Movie")).toString();
        item.overview = meta.value(QStringLiteral("overview")).toString();
        item.year = meta.value(QStringLiteral("year")).toInt();
        item.seriesName = meta.value(QStringLiteral("seriesName")).toString();
        item.seasonNumber = meta.value(QStringLiteral("seasonNumber"), -1).toInt();
        item.episodeNumber = meta.value(QStringLiteral("episodeNumber")).toInt();
        item.episodeNumberEnd = meta.value(QStringLiteral("episodeNumberEnd")).toInt();
        item.mediaFileId = meta.value(QStringLiteral("mediaFileId")).toString();
        item.runtimeTicks = meta.value(QStringLiteral("runtimeTicks")).toLongLong();
        item.played = meta.value(QStringLiteral("played")).toBool();
        item.resumeTicks = meta.value(QStringLiteral("resumeTicks")).toLongLong();
        if (!keepsPlace(item.itemType, item.runtimeTicks, item.resumeTicks))
            item.resumeTicks = 0;
        item.album = meta.value(QStringLiteral("album")).toString();
        item.albumArtist = meta.value(QStringLiteral("artist")).toString();
        const auto markers = meta.value(QStringLiteral("segments")).toList();
        for (const auto& marker : markers) {
            const auto row = marker.toMap();
            record.segments.push_back({ row.value(QStringLiteral("id")).toString(),
                row.value(QStringLiteral("type")).toString(), row.value(QStringLiteral("startTicks")).toLongLong(),
                row.value(QStringLiteral("endTicks")).toLongLong() });
        }
        record.segments = sanitizeMediaSegments(std::move(record.segments));
        record.pictureId = meta.value(QStringLiteral("pictureId")).toString();
        record.poster = file.value(QStringLiteral("poster")).toString();
        record.backdrop = file.value(QStringLiteral("backdrop")).toString();
        if (!record.poster.isEmpty())
            item.posterTag = QFileInfo(record.poster).fileName();
        if (!record.backdrop.isEmpty())
            item.backdropTag = QFileInfo(record.backdrop).fileName();
        const auto parent = [&](const QString& id, const QString& type, const QString& title) -> Record& {
            auto& group = parents[id];
            group.modified = std::max(group.modified, record.modified);
            group.pictureId = record.pictureId;
            group.item.id = id;
            group.item.title = title;
            group.item.itemType = type;
            if (group.poster.isEmpty()) {
                group.poster = record.poster;
                group.item.posterTag = item.posterTag;
            }
            if (group.backdrop.isEmpty()) {
                group.backdrop = record.backdrop;
                group.item.backdropTag = item.backdropTag;
            }
            return group;
        };
        auto series = meta.value(QStringLiteral("seriesId")).toString();
        if (series.isEmpty() && !item.seriesName.isEmpty() && meta.contains(QStringLiteral("account")))
            series = meta.value(QStringLiteral("account")).toString() + QChar::Null + item.seriesName;
        if (item.itemType == QStringLiteral("Episode") && !series.isEmpty()) {
            item.seriesId = groupId(QStringLiteral("series/") + series);
            item.seasonId = groupId(item.seriesId + QLatin1Char('/') + QString::number(item.seasonNumber));
            record.parentId = item.seasonId;
            auto& show = parent(item.seriesId, QStringLiteral("Series"), item.seriesName);
            if (!show.item.year)
                show.item.year = meta.value(QStringLiteral("seriesYear")).toInt();
            if (show.item.overview.isEmpty())
                show.item.overview = meta.value(QStringLiteral("seriesOverview")).toString();
            item.seriesPrimaryImageTag = show.item.posterTag;
            auto& season = parent(item.seasonId, QStringLiteral("Season"),
                item.seasonNumber < 0   ? tr("Episodes")
                    : item.seasonNumber ? tr("Season %1").arg(item.seasonNumber)
                                        : tr("Specials"));
            season.parentId = item.seriesId;
            season.item.seriesId = item.seriesId;
            season.item.seriesName = item.seriesName;
            season.item.seasonNumber = item.seasonNumber;
        } else if (item.itemType == QStringLiteral("Audio") && !item.album.isEmpty()) {
            QString album = meta.value(QStringLiteral("albumId")).toString();
            if (album.isEmpty())
                album = meta.value(QStringLiteral("account")).toString() + QChar::Null + item.albumArtist + QChar::Null
                    + item.album;
            record.parentId = item.albumId = groupId(QStringLiteral("album/") + album);
            auto& group = parent(item.albumId, QStringLiteral("MusicAlbum"), item.album);
            group.item.albumArtist = item.albumArtist;
            group.item.year = item.year;
            item.albumPrimaryImageTag = group.item.posterTag;
        }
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
        seen.insert(media.key);
    }
    if (Async::driveStopping())
        return {};
    for (auto& group : parents)
        result.records.push_back(std::move(group));
    std::sort(result.records.begin(), result.records.end(),
        [](const Record& left, const Record& right) { return titleLess(left.item, right.item); });
    for (Record& record : result.records) {
        if (Async::driveStopping())
            return {};
        QStringList words;
        for (const SearchWord& word : searchWords(record.item.title)) {
            words += word.parts;
            if (word.parts.size() > 1)
                words += word.whole;
        }
        record.searchText = words.join(QLatin1Char(' '));
        const StateFile file
            = StateFile::read(QDir(stateRoot).filePath(record.item.id + QStringLiteral(".json")), stateVersion, 1);
        auto state = file.status == StateFile::Status::Ready ? file.root : QJsonObject {};
        // An imported position is the baseline until a local edit (including zero) replaces it.
        if (record.item.played && !state.contains(QStringLiteral("played")))
            state.insert(QStringLiteral("played"), true);
        if (record.item.resumeTicks && !state.contains(QStringLiteral("resumeTicks")))
            state.insert(QStringLiteral("resumeTicks"), QString::number(record.item.resumeTicks));
        if (!state.isEmpty())
            result.states.insert(record.item.id, state);
    }
    return result;
}

QString LocalProvider::libraryScopeKey() const
{
    return QStringLiteral("local:7:") + m_roots.join(QLatin1Char('\n'));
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

std::vector<const LocalProvider::Record *> LocalProvider::browseRecords(const QVariantMap& options) const
{
    const QStringList filters = stringListFromVariantMap(options, QStringLiteral("filters"));
    const QStringList types = stringListFromVariantMap(options, QStringLiteral("includeItemTypes"));
    const QString alphabet = options.value(QStringLiteral("alphabet")).toString();
    std::vector<const Record *> selected;
    for (const Record& entry : m_records) {
        const MovieItem& item = entry.item;
        if (!entry.parentId.isEmpty() && !types.contains(item.itemType))
            continue;
        if ((!types.isEmpty() && !types.contains(item.itemType)
                && !(types.contains(QStringLiteral("Video")) && item.itemType != QStringLiteral("Audio")
                    && item.itemType != QStringLiteral("MusicAlbum")))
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
    if (sortBy == QLatin1String("Random")) {
        // The same for every page of a visit, and another for the next.
        const size_t seed = qHash(options.value(QStringLiteral("seed")).toString(), 0);
        std::sort(selected.begin(), selected.end(), [seed](const Record *left, const Record *right) {
            const size_t first = qHash(left->item.id, seed);
            const size_t second = qHash(right->item.id, seed);
            return first != second ? first < second : left->item.id < right->item.id;
        });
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
    if (!co_await ensureScanned())
        co_return {};
    const bool wholeLibrary = descriptor.kind == BrowseKind::Library && descriptor.id == QLatin1String(kLibraryId);
    if (wholeLibrary || descriptor.kind == BrowseKind::FolderChildren || descriptor.kind == BrowseKind::SeriesSeasons
        || descriptor.kind == BrowseKind::SeasonEpisodes) {
        const auto selected = wholeLibrary
                || (descriptor.kind == BrowseKind::FolderChildren && descriptor.id == QLatin1String(kLibraryId))
            ? browseRecords(queryOptions)
            : children(descriptor.id, descriptor.kind == BrowseKind::SeasonEpisodes && descriptor.seasonId.isEmpty(),
                  descriptor.openedFrom);
        page.totalRecordCount = static_cast<int>(selected.size());
        const int endIndex = startIndex + std::min(limit, std::max(0, page.totalRecordCount - startIndex));
        for (int index = startIndex; index < endIndex; ++index)
            page.items.push_back(selected[static_cast<size_t>(index)]->item);
        const int end = startIndex + static_cast<int>(page.items.size());
        page.exhausted = end >= page.totalRecordCount;
        if (!page.exhausted)
            page.nextCursor = QString::number(end);
        page.seekable = wholeLibrary;
        page.localTotal = true;
    }
    co_return page;
}

QCoro::Task<MovieItem> LocalProvider::fetchItemDetails(QString itemId, QString)
{
    if (!co_await ensureScanned(!record(itemId)))
        co_return {};
    if (const Record *found = record(itemId))
        co_return found->item;
    throw std::runtime_error("No such file in the library.");
}

const std::vector<const LocalProvider::Record *>& LocalProvider::folderSongs(const QString& id) const
{
    const auto known = m_folderSongs.constFind(id);
    if (known != m_folderSongs.cend())
        return *known;
    auto& rows = m_folderSongs[id];
    // One song can be here in two formats.
    QHash<QString, const Record *> chosen;
    const auto size = [](const Record *entry) { return entry->item.mediaSources.front().size; };
    for (const auto& entry : m_records) {
        if (entry.item.albumId != id)
            continue;
        rows.push_back(&entry);
        auto& best = chosen[entry.item.title];
        if (!best || size(&entry) > size(best))
            best = &entry;
    }
    std::erase_if(rows, [&](const Record *entry) { return chosen.value(entry->item.title) != entry; });
    std::stable_sort(rows.begin(), rows.end(),
        [](const Record *a, const Record *b) { return trackNameLess(a->item.title, b->item.title); });
    return rows;
}

std::vector<const LocalProvider::Record *> LocalProvider::children(
    const QString& id, bool allEpisodes, const QString& openedFrom) const
{
    std::vector<const Record *> rows;
    if (id.isEmpty())
        return rows;
    if (!m_roots.isEmpty() && !allEpisodes) {
        rows = folderSongs(id);
        // The file that was opened plays, whichever other format there is.
        if (const Record *opened = record(openedFrom); opened && opened->item.albumId == id)
            std::ranges::replace_if(
                rows, [opened](const Record *entry) { return entry->item.title == opened->item.title; }, opened);
        return rows;
    }
    for (const auto& entry : m_records) {
        if (allEpisodes ? entry.item.seriesId == id && entry.item.itemType == QStringLiteral("Episode")
                        : entry.parentId == id)
            rows.push_back(&entry);
    }
    // Specials come after the seasons. What has no number stays in order of title.
    std::stable_sort(rows.begin(), rows.end(), [](const Record *a, const Record *b) {
        const auto key
            = [](const MovieItem& item) { return std::pair(seasonOrder(item.seasonNumber), item.episodeNumber); };
        return key(a->item) < key(b->item);
    });
    return rows;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchSeasons(QString seriesId, QString)
{
    if (!co_await ensureScanned())
        co_return {};
    std::vector<MovieItem> rows;
    for (auto entry : children(seriesId))
        if (entry->item.itemType == QStringLiteral("Season"))
            rows.push_back(entry->item);
    co_return rows;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchEpisodes(QString seriesId, QString seasonId, QString)
{
    if (!co_await ensureScanned())
        co_return {};
    std::vector<MovieItem> rows;
    for (auto entry : children(seriesId, true))
        if (seasonId.isEmpty() || seasonId == entry->item.seasonId)
            rows.push_back(entry->item);
    co_return rows;
}

// Home waits for every account, so a slow folder answers with what it has and
// announces its first scan. Downloads are a list of known files.
QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchResumeItems(int limit)
{
    if (m_roots.isEmpty() && !co_await ensureScanned())
        co_return {};
    std::vector<MovieItem> resumable;
    for (const Record& entry : m_records) {
        if (entry.item.resumeTicks > 0 && !entry.item.played)
            resumable.push_back(entry.item);
        if (limit > 0 && static_cast<int>(resumable.size()) >= limit)
            break;
    }
    co_return resumable;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchNextUpEpisodes(int limit)
{
    if (m_roots.isEmpty() && !co_await ensureScanned())
        co_return {};
    std::vector<MovieItem> rows;
    for (const auto& group : m_records) {
        if (group.item.itemType != QStringLiteral("Series"))
            continue;
        const MovieItem *next = nullptr;
        for (const auto entry : children(group.item.id, true)) {
            if (entry->item.resumeTicks > 0 && !entry->item.played) {
                next = nullptr;
                break;
            }
            if (entry->item.played)
                next = nullptr;
            else if (!next)
                next = &entry->item;
        }
        if (next)
            rows.push_back(*next);
        if (limit > 0 && int(rows.size()) >= limit)
            break;
    }
    co_return rows;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchLatestItems(QString, int limit)
{
    if (m_roots.isEmpty() && !co_await ensureScanned())
        co_return {};
    std::vector<const Record *> byDate;
    byDate.reserve(m_records.size());
    for (const Record& entry : m_records)
        if (entry.parentId.isEmpty())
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
    if (!co_await ensureScanned())
        co_return {};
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
    if (!co_await ensureScanned() || libraryId != QLatin1String(kLibraryId))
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
            QVariantList { QVariantMap { { QStringLiteral("label"), tr("Video") },
                               { QStringLiteral("value"), QStringLiteral("Video") } },
                QVariantMap { { QStringLiteral("label"), tr("Audio") },
                    { QStringLiteral("value"), QStringLiteral("Audio") } } } } };
}

QCoro::Task<bool> LocalProvider::ensureScanned(bool allRoots)
{
    if (!m_scanStarted && !m_shutdown)
        startScan(false);
    // Browse partial results immediately, but never prune an unknown saved ID
    // until every root has answered or the initial deadline has expired.
    const QPointer<LocalProvider> guard(this);
    while (guard && !m_shutdown && (!m_initialScanApplied || (allRoots && !ready())))
        co_await qCoro(this, &Provider::contentChanged);
    co_return guard && !m_shutdown;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchItemsByIds(QStringList itemIds)
{
    if (!co_await ensureScanned(std::ranges::any_of(itemIds, [this](const auto& id) { return !record(id); })))
        co_return {};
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
    QString searchTerm, int limit, QString, SearchTypes types)
{
    if (!co_await ensureScanned())
        co_return {};
    const auto words = searchWords(searchTerm);
    // Signs alone are no name to look for.
    if (words.empty() && !searchTerm.trimmed().isEmpty())
        co_return {};
    std::vector<MovieItem> matches;
    for (const Record& entry : m_records) {
        if (limit > 0 && static_cast<int>(matches.size()) >= limit)
            break;
        // "Season 1" alone names nothing; its series and episodes are found.
        if (types.accepts(entry.item.itemType) && entry.item.itemType != QLatin1String("Season")
            && std::ranges::all_of(words, [&](const SearchWord& word) { return matchesWord(entry.searchText, word); }))
            matches.push_back(entry.item);
    }
    co_return matches;
}

QCoro::Task<std::vector<MovieItem>> LocalProvider::fetchSearchSuggestions(int limit)
{
    if (!co_await ensureScanned())
        co_return {};
    std::vector<MovieItem> suggestions;
    for (const Record& entry : m_records) {
        if (limit > 0 && static_cast<int>(suggestions.size()) >= limit)
            break;
        if (entry.parentId.isEmpty())
            suggestions.push_back(entry.item);
    }
    co_return suggestions;
}

QCoro::Task<void> LocalProvider::setItemFavorite(QString itemId, bool favorite)
{
    if (Record *entry = record(itemId)) {
        entry->item.favorite = favorite;
        persistState(*entry);
    }
    co_return;
}

QCoro::Task<void> LocalProvider::setItemPlayed(QString itemId, bool played, qint64 deviceAtMs)
{
    if (itemId.isEmpty())
        co_return;
    const auto viewed
        = deviceAtMs > 0 ? QDateTime::fromMSecsSinceEpoch(deviceAtMs, QTimeZone::UTC) : QDateTime::currentDateTimeUtc();
    // A series, season or album stands for what is in it.
    for (Record& entry : m_records) {
        if (entry.path.isEmpty()
            || (entry.item.id != itemId && entry.parentId != itemId && entry.item.seriesId != itemId))
            continue;
        entry.item.datePlayed = played ? viewed.toString(Qt::ISODateWithMs) : QString();
        entry.item.played = played;
        if (played) {
            entry.item.resumeTicks = 0;
            ++entry.item.playCount;
        }
        persistState(entry);
    }
    updateGroups();
    co_return;
}

QCoro::Task<void> LocalProvider::setItemPlaybackPosition(QString itemId, qint64 positionTicks)
{
    if (Record *entry = record(itemId)) {
        positionTicks = std::max<qint64>(0, positionTicks);
        if (!keepsPlace(entry->item.itemType, entry->item.runtimeTicks, positionTicks))
            positionTicks = 0;
        if (positionTicks != entry->item.resumeTicks && positionTicks > 0)
            entry->item.datePlayed = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        entry->item.resumeTicks = positionTicks;
        persistState(*entry);
    }
    co_return;
}

QString LocalProvider::imageUrl(const ImageRequest& request) const
{
    const Record *entry = record(request.itemId);
    if (!entry)
        return {};
    const auto& picture = request.imageType == QStringLiteral("Backdrop") ? entry->backdrop : entry->poster;
    if (!picture.isEmpty())
        return QUrl::fromLocalFile(picture).toString(QUrl::FullyEncoded);
    if (entry->path.isEmpty() || entry->item.posterTag.isEmpty())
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
            downloadedPaths << entry.poster << entry.backdrop;
            if (!entry.path.isEmpty() && !entry.path.startsWith(QLatin1String("content://")))
                downloadedPaths.push_back(entry.path);
        }
    }
    QStringList roots;
    for (const auto& scan : m_scans)
        if (!scan.snapshot.resolvedRoot.isEmpty())
            roots.append(scan.snapshot.resolvedRoot);
    return isLocalArtworkAllowedForRoots(url, roots, downloadedPaths);
}

PlaybackSession LocalProvider::playbackSession(const QString& itemId, qint64 positionTicks) const
{
    const Record *entry = record(itemId);
    if (!entry || entry->item.mediaSources.isEmpty())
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
