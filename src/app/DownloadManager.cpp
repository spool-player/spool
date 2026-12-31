#include "DownloadManager.h"
#include "../common/AsyncTask.h"
#include "../common/ByteSize.h"
#include "../common/DriveTask.h"
#include "../common/HomeNetwork.h"
#include "../common/HttpRequest.h"
#include "../common/MediaPath.h"
#include "../common/SavedChanges.h"
#include "../common/StorageSpace.h"
#include "../common/TlsTrust.h"
#include "../common/UserErrorFormatter.h"
#include "../media/MediaLength.h"
#include "../platform/AndroidDownloadStorage.h"
#include "../platform/PlatformCapabilities.h"
#include "../platform/PlatformPaths.h"
#include "../provider/ScriptRuntime.h"
#include "../provider/SourceHub.h"
#include "ArtworkScheduling.h"
#include "DownloadName.h"
#include <QBuffer>
#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#ifdef Q_OS_LINUX
#include <dirent.h>
#endif
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtCore/private/qfsfileengine_p.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <utility>
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
#include "platform/linux/LinuxFilePermissions.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(Q_OS_ANDROID)
#include <QCoreApplication>
#include <QJniObject>
#include <QtCore/qnativeinterface.h>
#endif

namespace Spool {
struct DownloadManager::Job {
    QString id;
    QString itemId;
    QString title;
    QString destination;
    bool pendingFolder = false;
    QString tree;
    QStringList createdFolders;
    QVariantMap option;
    QVariantMap metadata;
    QString pictureId() const
    {
        return metadata.value(QStringLiteral("pictureId"), id).toString();
    }
    QString path;
    // The canonical form LocalProvider keys this file by, and the `path` it
    // was resolved from. It lives in memory only: a junction, symlink or
    // case-only rename can change it between launches, so every launch
    // resolves it again off the GUI thread.
    QString canonicalPath;
    QString canonicalSource;
    QString temporary;
    qint64 lastProgressMs = -1;
    DownloadVolume volume;
    QString state = QStringLiteral("queued");
    QString error;
    qint64 received = 0;
    qint64 total = -1;
    // Downloads asked for together end with one message.
    QString batch;
    // What the viewer answered when the source asked which file to take, if it
    // still means the same file another time.
    QVariantMap answer;
    // The source no longer knows that answer.
    bool answerGone = false;
    // What the source was last told to take, whether or not that lasts.
    QVariantMap chosen;
    // The choice its part came from. Another one starts at the beginning, also
    // if Spool ended between saving that choice and removing the part.
    QString partOf;
    // The mount its part is on.
    QString drive;
    // How long the chosen file is by its source, or -1 if that is not known.
    qint64 wantedMs = -1;
    // How far the last try got that ended too early, for a file without a size.
    qint64 shortMs = -1;
    // Its part is a whole file, only shorter than the library says.
    bool whole = false;
    bool mayKeep() const
    {
        return whole && state == QStringLiteral("failed") && !temporary.isEmpty();
    }
    // Its source has a question, which waits until another one is closed.
    bool wouldAsk = false;
#ifdef SPOOL_WEBOS
    bool locate(const QStringList& folders)
    {
        if (path.isEmpty())
            return true;
        const QDir old(destination);
        // The part has a unique job ID and can have grown since the last checkpoint.
        QString root;
        if (!temporary.isEmpty())
            root = DownloadVolume::locate(old.relativeFilePath(temporary), -1, folders);
        if (root.isEmpty() && (temporary.isEmpty() || readyToPublish))
            root = DownloadVolume::locate(old.relativeFilePath(path), received, folders);
        if (root.isEmpty())
            return false;
        if (root != destination) {
            const auto move = [&](QString& file) {
                if (!file.isEmpty())
                    file = QDir(root).filePath(old.relativeFilePath(file));
            };
            move(path);
            move(temporary);
            for (auto& dir : createdFolders)
                move(dir);
            destination = root;
        }
        return true;
    }
#endif
    // Its part is from an earlier run, which may have ended after publishing it.
    bool restored = false;
    // Its folder is being read, and may turn out to hold the finished file.
    bool looking = false;
    std::function<void(bool)> checkFile;
    bool removing = false;
    bool restoredRemoval = false;
    bool restoring = false;
    QDateTime modified;
    // The saved list names a version for its part.
    bool versioned = false;
    // A validated, closed file needs only its final name, even after a restart.
    bool readyToPublish = false;
    bool publishing() const
    {
        return readyToPublish && state == QStringLiteral("downloading");
    }
    // A provider can return a success page or a segment under the negotiated extension.
    bool wrongContainer() const
    {
        if (option.value(QStringLiteral("mode")) != QStringLiteral("transcoded"))
            return false;
        const bool mp4 = metadata.value(QStringLiteral("container")) == QStringLiteral("mp4");
        return mp4 ? prefix.mid(4, 4) != "ftyp" : !prefix.startsWith("\x1a\x45\xdf\xa3");
    }
    bool unavailable = false;
    // Unavailable although its folder is there: deleted, not unplugged.
    bool gone = false;
    bool stopped = false;
    bool checked = false;
    bool headersChecked = false;
    int generation = 0;
    qint64 resumeOffset = 0;
    qint64 responseEnd = -1;
    qint64 checkpoint = 0;
    // Nothing more is read until its drive has said how much room is left.
    bool measuring = false;
    QByteArray etag;
    QByteArray lastModified;
    QByteArray prefix;
    DownloadPlan plan;
    // The source that gave the plan. Another one knows another address or sign-in.
    QPointer<Provider> planner;
    QFile file;
    QPointer<QNetworkReply> reply;
    QPointer<QTimer> retryTimer;
    // The viewer asked for this one whatever the network, until it ends or pauses.
    bool anyNetwork = false;
    int attempts = 0;
    int drops = 0;
    // Its file's server wanted a sign-in, so a fresh address was asked for.
    bool refused = false;
    // Its server had trouble with this one alone. It comes after all others.
    bool behind = false;
    // How far any try got: getting further means the transfer is alive.
    qint64 farthest = 0;
};

bool DownloadManager::askDestination() const
{
    return mobile() && !m_television && !m_answered && m_jobs.isEmpty();
}

QString DownloadManager::folderLabel() const
{
#if defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
    if (m_destination == QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
        return QStringLiteral("Spool");
#endif
    if (m_destination == defaultDestination())
        return tr("In Spool");
    if (AndroidDownloadStorage::isTree(QUrl(m_destination)))
        return QUrl(m_destination).path().section(QLatin1Char('/'), -1).section(QLatin1Char(':'), -1);
    return QFileInfo(m_destination).fileName();
}

void DownloadManager::answerDestination(bool useFolder)
{
    if (useFolder) {
#ifdef Q_OS_ANDROID
        m_firstPicker = true;
        chooseFolder();
        return;
#else
        chooseFolder();
        if (!m_answered || !m_problem.isEmpty())
            return;
#endif
    } else {
        resetDestination();
        if (!m_problem.isEmpty())
            return;
        emit toastRequested(tr("You can change this in Settings → Downloads."), false);
    }
    emit destinationChosen();
}

namespace {
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    // Keep the private process umask. Only the folders we create and the
    // published movie inherit sharing bits from the viewer's destination.
    void shareDownload(const QString& destination, const QString& path, bool directory)
    {
        struct stat root {};
        if (stat(QFile::encodeName(destination).constData(), &root) != 0)
            return;
        const int fd = open(QFile::encodeName(path).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            return;
        struct stat entry {};
        if (fstat(fd, &entry) == 0
            && (directory ? S_ISDIR(entry.st_mode) : S_ISREG(entry.st_mode) && entry.st_nlink == 1)) {
            const mode_t mode = directory ? (root.st_mode & 0777) | (entry.st_mode & S_ISGID) : root.st_mode & 0666;
            if (fchmod(fd, mode & ~LinuxFilePermissions::sessionMask) != 0)
                qWarning("downloads: could not inherit directory permissions");
        }
        close(fd);
    }
#endif

    bool makeDownloadPath(const QString& path)
    {
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
        QStringList missing;
        QString parent = QDir::cleanPath(path);
        while (!QFileInfo(parent).isDir()) {
            missing.prepend(parent);
            parent = QFileInfo(parent).absolutePath();
            if (parent == missing.first())
                return false;
        }
        for (const auto& folder : missing) {
            if (QDir().mkdir(folder))
                shareDownload(parent, folder, true);
            else if (!QFileInfo(folder).isDir())
                return false;
            parent = folder;
        }
        return true;
#else
        return QDir().mkpath(path);
#endif
    }

    QStringList televisionFolders()
    {
        QStringList paths;
#if defined(SPOOL_WEBOS)
        const auto drives = QStorageInfo::mountedVolumes();
        for (const auto& drive : drives) {
            const auto root = drive.rootPath();
            if (drive.isReady() && !drive.isReadOnly() && DownloadVolume::usbMounted(root, root)
                && QFileInfo(root).isWritable())
                paths.append(QDir(root).filePath(QStringLiteral("Spool")));
        }
#elif defined(Q_OS_ANDROID)
        const auto context = QNativeInterface::QAndroidApplication::context();
        const auto folders = QJniObject::callStaticObjectMethod("com/sachk/spool/SpoolActivity", "removableDownloads",
            "(Landroid/content/Context;)Ljava/lang/String;", context.object<jobject>());
        paths = folders.toString().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
#endif
        return paths;
    }
}

bool DownloadManager::supported() const
{
    return !m_television || !televisionFolders().isEmpty();
}
bool DownloadManager::mobile()
{
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS) || defined(Q_OS_TVOS)
    return true;
#else
    return false;
#endif
}
DownloadManager::Storage DownloadManager::localStorage()
{
#if defined(Q_OS_TVOS)
    return Storage::Purgeable;
#elif defined(Q_OS_IOS)
    return Storage::Private;
#else
    return Storage::Selectable;
#endif
}
QString DownloadManager::defaultDestination() const
{
    if (m_television)
        return televisionFolders().value(0);
    const QString configured = qEnvironmentVariable("SPOOL_DATA_HOME");
    if (!configured.isEmpty())
        return QDir(configured).filePath(QStringLiteral("downloads"));
    // Mobile application storage requires neither a shared-storage permission
    // nor an expiring document-provider grant. iOS AppData is backup-excluded.
#ifdef SPOOL_WEBOS
    QString root = persistentDataRoot();
#else
    const auto location = mobile() ? QStandardPaths::AppDataLocation : QStandardPaths::MoviesLocation;
    QString root = appStorageLocation(location);
#endif
    if (root.isEmpty())
        root = appStorageLocation(QStandardPaths::AppDataLocation);
    return QDir(root).filePath(mobile() ? QStringLiteral("downloads") : QStringLiteral("Spool"));
}
QVariantList DownloadManager::destinationChoices() const
{
    QVariantList choices;
    if (m_television)
        return choices;
#if defined(Q_OS_ANDROID)
    choices.push_back(QVariantMap { { QStringLiteral("label"), tr("Internal app storage") },
        { QStringLiteral("url"), QUrl::fromLocalFile(defaultDestination()) } });
    const QJniObject context = QNativeInterface::QAndroidApplication::context();
    const auto external
        = context.callObjectMethod("getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;", nullptr);
    if (external.isValid()) {
        const QString path = external.callObjectMethod("getAbsolutePath", "()Ljava/lang/String;").toString();
        if (!path.isEmpty())
            choices.push_back(QVariantMap { { QStringLiteral("label"), tr("External app storage") },
                { QStringLiteral("url"), QUrl::fromLocalFile(QDir(path).filePath(QStringLiteral("downloads"))) } });
    }
#endif
    return choices;
}
namespace {
    QString driveNotice()
    {
#ifdef SPOOL_WEBOS
        return DownloadManager::tr(
            "Spool can’t see a USB drive at this folder. Some TVs don’t let apps use USB drives.");
#else
        return DownloadManager::tr("Plug in the drive to continue.");
#endif
    }

    bool usbDriveAway(const QString& path)
    {
#ifdef SPOOL_WEBOS
        if (path == QStringLiteral("/tmp/usb") || path.startsWith(QStringLiteral("/tmp/usb/"))) {
            // The requested subfolder need not exist yet. The partition must.
            const QStorageInfo drive(path.section(QLatin1Char('/'), 0, 4));
            return !drive.isReady() || !DownloadVolume::usbMounted(path, drive.rootPath());
        }
#else
        Q_UNUSED(path)
#endif
        return false;
    }
}

namespace {
    QString mountedAt(QString folder)
    {
        // Opening the directory crosses an automount, even when the folder
        // itself is the trigger. Only then ask Qt for the resolved mount.
#ifdef Q_OS_LINUX
        if (auto *dir = opendir(QFile::encodeName(folder).constData()))
            closedir(dir);
#endif
        for (;;) {
            if (Async::driveStopping())
                return {};
            const QFileInfo info(folder);
            if (const auto resolved = info.canonicalFilePath(); !resolved.isEmpty()) {
                const QStorageInfo storage(resolved);
                return storage.isReady() ? storage.rootPath() : QString();
            }
            const auto parent = info.absolutePath();
            if (info.isSymLink() || parent == folder)
                return {};
            folder = parent;
        }
    }
}

bool DownloadManager::needsProbe(const QString& folder) const
{
    const auto mount = m_mounts.value(folder).toString();
    return !mount.isEmpty() && mount != QStringLiteral("/");
}

QCoro::Task<DownloadManager::Mount> DownloadManager::lookAtDrive(QString folder)
{
    const QPointer<DownloadManager> guard(this);
    auto drive = co_await Async::deferred(inspectMount(folder, Probe::Refresh, false));
    // Only a drive that is not as remembered has to be known by its files.
    if (guard && drive.undecided)
        drive = co_await Async::deferred(inspectMount(folder));
    co_return drive;
}
QFuture<DownloadManager::Mount> DownloadManager::inspectMount(const QString& folder, Probe probe, bool withFiles) const
{
    const auto remembered = m_mounts.value(folder).toString();
    QList<QPair<QString, qint64>> files;
    for (const auto& job : std::as_const(m_jobs)) {
        if (!withFiles)
            break;
        if (job->destination != folder)
            continue;
        if (!job->temporary.isEmpty() && job->temporary.contains(job->id))
            files.append({ job->temporary, -1 });
        if ((job->readyToPublish || job->state == QStringLiteral("complete")) && job->received > 0)
            files.append({ job->path, job->received });
    }
    return Async::driveTask(
        [folder, remembered, files, probe, withFiles, volume = m_volume, returning = m_away.contains(folder)] {
            Mount drive;
            if (Async::driveStopping())
                return drive;
            if (volume) {
                const auto info = volume(folder);
                drive.mountPoint = info.mountPoint;
                drive.connected = info.connected;
            } else {
                drive.mountPoint = mountedAt(folder);
                drive.connected = !drive.mountPoint.isEmpty();
            }
            if (!drive.connected || Async::driveStopping())
                return drive;
            // A restart is not permission to recreate a vanished share on its parent disk.
            if (probe == Probe::Restore && !QFileInfo(folder).isDir()) {
                drive.connected = false;
                return drive;
            }
            const bool choose = probe != Probe::Refresh;
            // Explicitly choosing an existing directory establishes a new boundary.
            const auto expected = probe == Probe::Choose && QFileInfo(folder).isDir() ? QString() : remembered;
            // A more specific mount under the chosen one (e.g. a new home
            // partition) is fine. Keep the original mount as the boundary.
            const auto prefix = expected.endsWith(QLatin1Char('/')) ? expected : expected + QLatin1Char('/');
            if (!expected.isEmpty() && (drive.mountPoint == expected || drive.mountPoint.startsWith(prefix))) {
                drive.mountPoint = expected;
            } else if (!withFiles) {
                drive.undecided = true;
                return drive;
            } else if (!choose || !expected.isEmpty()) {
                // A UUID part or a finished file at its recorded size identifies
                // the library after a move, including choices made before tracking.
                const bool found = std::ranges::any_of(files, [](const auto& entry) {
                    if (Async::driveStopping())
                        return true;
                    const QFileInfo file(entry.first);
                    return file.isFile() && (entry.second < 0 || file.size() == entry.second);
                });
                if (!found && !expected.isEmpty())
                    drive.connected = false;
                if (!found && expected.isEmpty() && !choose)
                    drive.mountPoint.clear();
            }
            if (returning && drive.connected) {
                drive.undecided = !withFiles;
                for (const auto& [path, bytes] : files) {
                    if (Async::driveStopping())
                        return drive;
                    if (bytes < 0 && QFileInfo(path).isFile())
                        drive.partSizes.insert(path, QFileInfo(path).size());
                }
            }
            if (choose && drive.connected && !Async::driveStopping() && !makeDownloadPath(folder))
                drive.writable = false;
#ifdef Q_OS_WIN
            if (choose && drive.connected && drive.writable)
                drive.resolved = mediaPath(QFileInfo(folder)).path;
#endif
            return drive;
        });
}

QCoro::Task<void> DownloadManager::refreshDrive(QString folder)
{
    if (m_checkingDrives.contains(folder))
        co_return;
    m_checkingDrives.insert(folder);
    const auto revision = m_folderRevision.value(folder);
    const QPointer<DownloadManager> guard(this);
    const auto drive = co_await lookAtDrive(folder);
    if (!guard || revision != m_folderRevision.value(folder))
        co_return;
    m_checkingDrives.remove(folder);
    applyDrive(folder, drive);
}

void DownloadManager::applyDrive(const QString& folder, const Mount& drive)
{
    const QPointer<DownloadManager> guard(this);
    // Every download is preceded by such a look, and nearly always all is as it was.
    if (!m_pendingRemovals.contains(folder) && drive.connected && drive.partSizes.isEmpty() && !m_away.contains(folder)
        && !m_missingDrives.contains(folder)
        && (drive.mountPoint.isEmpty() || m_mounts.value(folder).toString() == drive.mountPoint)
        && std::ranges::none_of(m_jobs,
            [&](const auto& job) { return (job->unavailable || job->restoring) && job->destination == folder; })) {
        // Only the open dialog was waiting to read the free space.
        if (m_opened && folder == m_destination)
            announceChange();
        if (guard)
            startQueued(folder);
        return;
    }
    if (drive.connected) {
        m_away.remove(folder);
        if (auto *timer = m_missingDrives.take(folder)) {
            timer->stop();
            timer->deleteLater();
        }
        if (!drive.mountPoint.isEmpty() && m_mounts.value(folder).toString() != drive.mountPoint) {
            m_mounts.insert(folder, drive.mountPoint);
            if (m_owner)
                persist();
        }
    } else {
        m_away.insert(folder);
        if (std::ranges::any_of(m_queue, [&](const auto& id) {
                const auto job = m_jobs.value(id);
                return job && job->destination == folder;
            }))
            waitForDrive(folder);
    }
    DocumentFolders checks;
    bool removed = false;
    for (const auto& job : std::as_const(m_jobs)) {
        if (job->destination != folder)
            continue;
        if (!job->file.isOpen() && !job->readyToPublish && drive.partSizes.contains(job->temporary))
            job->received = drive.partSizes.value(job->temporary);
        if (job->state != QStringLiteral("complete") && !job->unavailable && !job->restoring)
            continue;
        if (!drive.connected) {
            removed |= !job->unavailable && job->state == QStringLiteral("complete");
            if (job->state == QStringLiteral("queued"))
                continue;
            job->gone = false;
            job->unavailable = true;
        } else if (job->unavailable || job->restoring) {
            checks[folder].append(job);
        }
    }
    checkFiles(checks);
    if (!m_checkingDrives.contains(folder) && m_pendingRemovals.contains(folder))
        startRemovals({ { folder, m_pendingRemovals.take(folder) } });
    if (!guard)
        return;
    notifyChanged();
    if (guard && removed)
        emit libraryChanged();
    if (guard)
        startQueued(folder);
}

bool DownloadManager::driveConnected(const QString& folder)
{
    if (m_television) {
#ifdef SPOOL_WEBOS
        // Existing jobs may point at a subfolder chosen on the USB drive.
        return folder.startsWith(QStringLiteral("/tmp/usb/")) && !usbDriveAway(folder);
#else
        return televisionFolders().contains(folder);
#endif
    }
    if (m_mounts.contains(folder))
        return !m_away.contains(folder);
    return m_volume ? m_volume(folder).connected : !usbDriveAway(folder);
}

DownloadManager::DownloadManager(SourceHub *sources, QString dataRoot, TlsTrustController *trust, QObject *parent,
    Storage storage, DocumentLookup lookup, VolumeLookup volume, int lookupTimeoutMs)
    : QObject(parent)
    , m_sources(sources)
    , m_trust(trust)
    , m_dataRoot(std::move(dataRoot))
    , m_storage(storage == Storage::Platform ? localStorage() : storage)
    , m_transfers(QDir(m_dataRoot).filePath(QStringLiteral("transfers.lock")))
    , m_network(new QNetworkAccessManager(this))
    , m_androidStorage(new AndroidDownloadStorage(this))
    , m_findDocuments(lookup)
    , m_volume(volume)
    , m_lookupTimeoutMs(lookupTimeoutMs)
{
    Http::ConnectionCaches::instance().watch(m_network);
    if (trust) {
        trust->attachNetworkAccessManager(m_network, QStringLiteral("Download"));
        connect(trust, &TlsTrustController::endpointResolved, this, &DownloadManager::certificateDecided);
    }
    m_libraryTimer = new QTimer(this);
    m_libraryTimer->setSingleShot(true);
    connect(m_libraryTimer, &QTimer::timeout, this, &DownloadManager::libraryChanged);
    m_progressTimer = new QTimer(this);
    m_progressTimer->setSingleShot(true);
    m_progressTimer->setInterval(progressIntervalMs);
    connect(m_progressTimer, &QTimer::timeout, this, &DownloadManager::announceChange);
    m_television = storage == Storage::Platform && platformCapabilities().isTV;
    m_destination = defaultDestination();
#if defined(SPOOL_WEBOS) || defined(Q_OS_ANDROID)
    if (m_television) {
        auto *drives = new QTimer(this);
        connect(drives, &QTimer::timeout, this, [this] {
            const auto folders = televisionFolders();
            if (folders.contains(m_destination) || (folders.isEmpty() && m_destination.isEmpty()))
                return;
            m_destination = folders.value(0);
            emit drivesChanged();
            notifyChanged();
        });
        drives->start(3000);
    }
#endif
    QDir().mkpath(m_dataRoot);
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    connect(m_saveTimer, &QTimer::timeout, this, &DownloadManager::flush);
    m_roomTimer = new QTimer(this);
    m_roomTimer->setObjectName(QStringLiteral("room"));
    m_roomTimer->setSingleShot(true);
    connect(m_roomTimer, &QTimer::timeout, this, &DownloadManager::lookForRoom);
    m_tryAgain = new QTimer(this);
    m_tryAgain->setSingleShot(true);
    connect(m_tryAgain, &QTimer::timeout, this, [this] {
        if (m_tryAgain->interval() == 3000) {
            for (auto& part : m_finishedParts)
                if (part.savesLeft > 0)
                    --part.savesLeft;
        }
        const QPointer<DownloadManager> guard(this);
        flush();
        if (guard)
            ownsTransfers();
    });
    if (!ownsTransfers())
        restore();
    connect(m_androidStorage, &AndroidDownloadStorage::folderSelected, this, [this](const QUrl& tree) {
        setDestination(tree);
        if (std::exchange(m_firstPicker, false) && m_destination == tree.toString(QUrl::FullyEncoded)
            && m_problem.isEmpty())
            emit destinationChosen();
    });
    connect(m_androidStorage, &AndroidDownloadStorage::cancelled, this, [this] { m_firstPicker = false; });
    connect(m_androidStorage, &AndroidDownloadStorage::problem, this, [this](const QString& problem) {
        m_firstPicker = false;
        m_problem = problem;
        notifyChanged();
    });
    const auto checkAccounts = [this] {
        const QPointer<DownloadManager> guard(this);
        const auto order = m_order;
        for (const auto& id : order) {
            if (!guard)
                return;
            const auto job = m_jobs.value(id);
            if (m_sources && job && !job->stopped && !job->restoring && accountFor(*job) == Account::Gone)
                finish(job, tr("Account unavailable. Sign in and try again."), true);
        }
        if (guard && !m_queue.isEmpty())
            notifyChanged();
        if (guard)
            startQueued();
    };
    connect(sources, &SourceHub::browseSourcesChanged, this, checkAccounts);
    connect(sources, &SourceHub::startupSourcesReady, this, checkAccounts);
    connect(sources, &SourceHub::accountChanged, this, checkAccounts);
}
DownloadManager::~DownloadManager()
{
    if (m_sources)
        disconnect(m_sources, nullptr, this, nullptr);
    stopAll();
    if (list() != m_saved && (!persist(FileLock::Closing) || m_busy))
        qWarning() << "downloads: the last changes to the list are lost";
    // An observer of changed() may destroy this manager from inside a reply's
    // own readyRead/finished emission. ~QNetworkAccessManager deletes its
    // replies outright, which would free the reply whose signal is still on
    // the stack; Qt then reads it after the emit returns. The aborted replies
    // are already queued for deletion, so let the manager follow them.
    m_network->setParent(nullptr);
    m_network->deleteLater();
}
namespace {
    // What a file is called wherever the row stands alone, without artwork.
    // Under its series' name an episode does without it.
    QString labelOf(const QString& title, const QVariantMap& about, bool alone = true)
    {
        const auto text = [&about](const char *key) { return about.value(QLatin1String(key)).toString(); };
        const auto number = [&about](const char *key) { return about.value(QLatin1String(key)).toInt(); };
        MovieItem item;
        item.itemType = text("type");
        item.seasonNumber = number("seasonNumber");
        item.episodeNumber = number("episodeNumber");
        item.episodeNumberEnd = number("episodeNumberEnd");
        QStringList parts;
        if (item.itemType == QStringLiteral("Episode"))
            parts = { alone ? text("seriesName") : QString(), itemEpisodeCode(item), title };
        else if (item.itemType == QStringLiteral("Audio") || item.itemType == QStringLiteral("AudioBook"))
            parts = { text("artist"), title };
        else if (item.itemType == QStringLiteral("Movie") && number("year") > 0)
            parts = { QStringLiteral("%1 (%2)").arg(title).arg(number("year")) };
        else
            parts = { title };
        parts.removeAll(QString());
        return parts.join(QStringLiteral(" \u00B7 "));
    }

    QString picturePath(const QString& root, const QString& id, const QString& slot)
    {
        // Asked for every file each time one ends, so no hash. The ID may come from the saved list.
        return QDir(root).filePath(
            QStringLiteral("download-art/") + QUuid(id).toString(QUuid::WithoutBraces) + slot + QStringLiteral(".jpg"));
    }

    void removePictures(const QString& root, const QString& id)
    {
        QFile::remove(picturePath(root, id, QStringLiteral("poster")));
        QFile::remove(picturePath(root, id, QStringLiteral("backdrop")));
    }

    // Absolute image tags can point to originals that ignore the requested dimensions.
    QByteArray offlinePicture(QByteArray bytes, int width)
    {
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        reader.setDecideFormatFromContent(true);
        const QSize size = reader.size();
        if (size.isEmpty())
            return {};
        if (size.width() > width || size.height() > 1280)
            reader.setScaledSize(size.scaled(width, 1280, Qt::KeepAspectRatio));
        QBuffer output;
        output.open(QIODevice::WriteOnly);
        if (!reader.read().save(&output, "JPEG", 85))
            return {};
        return output.data();
    }

    QVariantMap metadataOf(const MovieItem& item)
    {
        return { { QStringLiteral("title"), item.title }, { QStringLiteral("type"), item.itemType },
            { QStringLiteral("overview"), item.overview }, { QStringLiteral("year"), item.year },
            { QStringLiteral("runtimeTicks"), QString::number(item.runtimeTicks) },
            { QStringLiteral("seriesId"), item.seriesId },
            { QStringLiteral("account"), item.id.section(QLatin1Char(':'), 0, 0) },
            { QStringLiteral("album"), item.album }, { QStringLiteral("albumId"), item.albumId },
            { QStringLiteral("seriesName"), item.seriesName }, { QStringLiteral("seasonNumber"), item.seasonNumber },
            { QStringLiteral("episodeNumber"), item.episodeNumber },
            { QStringLiteral("episodeNumberEnd"), item.episodeNumberEnd },
            { QStringLiteral("artist"), item.albumArtist }, { QStringLiteral("mediaFileId"), item.mediaFileId },
            { QStringLiteral("coveredItemIds"), itemCoveredIds(item) }, { QStringLiteral("played"), item.played },
            { QStringLiteral("resumeTicks"), QString::number(item.resumeTicks) } };
    }

    // Names an item's account even while its source is stopped.
    // The source does not know the version that was chosen.
    bool choiceGone(const QString& code)
    {
        return code == QStringLiteral("selected_variant_unavailable")
            || code == QStringLiteral("selected_part_unavailable");
    }
    // Asking the source for the same version again can only fail again.
    bool choiceRefused(const QString& code)
    {
        return choiceGone(code) || code == QStringLiteral("download_not_finite")
            || code == QStringLiteral("media_head_unsupported") || code == QStringLiteral("quality_unavailable")
            || code == QStringLiteral("download_quality_unavailable");
    }
    // The account lacks the right, whatever the title. A plain 403 and
    // download_not_permitted can also be about one title.
    bool mayNotDownload(const QString& code)
    {
        static const QSet<QString> codes { QStringLiteral("download_forbidden"),
            QStringLiteral("download_permission_denied"), QStringLiteral("download_transcode_forbidden") };
        return codes.contains(code);
    }
    // The length of the file that is downloaded. Versions of one film differ,
    // and a part of one is shorter than the film, so an answer that names no
    // version leaves it open.
    qint64 lengthOf(const MovieItem& item, const QVariantMap& answer)
    {
        const auto milliseconds = [](qint64 ticks) { return ticks > 0 ? ticks / 10'000 : -1; };
        const auto& versions = item.mediaSources;
        if (versions.isEmpty())
            return answer.isEmpty() ? milliseconds(item.runtimeTicks) : -1;
        const QString chosen = answer.value(QStringLiteral("variantId")).toString();
        // What else was chosen may be one part of that version.
        for (auto it = answer.cbegin(); it != answer.cend(); ++it) {
            if (it.key() != QStringLiteral("variantId") && !it.value().isNull())
                return -1;
        }
        if (!answer.isEmpty()) {
            const auto version = std::ranges::find(versions, chosen, &MediaSourceInfo::id);
            if (chosen.isEmpty() || version == versions.cend())
                return -1;
            return version->runtimeTicks > 0 || versions.size() > 1 ? milliseconds(version->runtimeTicks)
                                                                    : milliseconds(item.runtimeTicks);
        }
        // The source took one without a word.
        qint64 shortest = std::ranges::min(versions, {}, &MediaSourceInfo::runtimeTicks).runtimeTicks;
        if (shortest <= 0 && versions.size() == 1)
            shortest = item.runtimeTicks;
        return milliseconds(shortest);
    }
    QString driveOf(const QString& folder, const DownloadVolume& volume)
    {
        return volume.mountPoint.isEmpty() ? QStorageInfo(folder).rootPath() : volume.mountPoint;
    }
    qint64 freeOn(const QString& folder, const DownloadVolume& volume)
    {
        return volume.available >= 0 ? volume.available : StorageSpace::availableBytes(folder);
    }
    // The server answered without saying anything about the title: it is
    // starting, overloaded, or something else answers in its place.
    bool serverBusy(const QString& code)
    {
        static const QRegularExpression status(QStringLiteral("^http_(?:408|429|[35][0-9]{2})$"));
        return status.match(code).hasMatch();
    }
    // Links expire, and one can hold a key. Only plain values go into the list.
    bool mayBeSaved(const QVariantMap& answer)
    {
        static const QRegularExpression link(QStringLiteral("^[A-Za-z][A-Za-z0-9+.-]*:|://|\\?"));
        const auto plain = [](const QString& text) { return text.size() <= 512 && !text.contains(link); };
        for (auto it = answer.cbegin(); it != answer.cend(); ++it) {
            const auto value = QJsonValue::fromVariant(it.value());
            if (!plain(it.key()) || value.isArray() || value.isObject()
                || (value.isString() && !plain(value.toString())))
                return false;
        }
        return !answer.isEmpty();
    }
    // Tells two files apart in the list without writing down what was chosen.
    // The other fields of an answer may change while it still means that file.
    QString choiceMark(const QVariantMap& choice)
    {
        QVariantMap file;
        for (const auto& name : { QStringLiteral("variantId"), QStringLiteral("partId"), QStringLiteral("stream"),
                 QStringLiteral("file") }) {
            if (const auto value = choice.value(name); !value.isNull())
                file.insert(name, value);
        }
        const auto text
            = QJsonDocument(QJsonObject::fromVariantMap(file.isEmpty() ? choice : file)).toJson(QJsonDocument::Compact);
        return QString::fromLatin1(QCryptographicHash::hash(text, QCryptographicHash::Sha256).first(16).toHex());
    }
    QString choiceGoneNotice()
    {
        return DownloadManager::tr("The version you chose is no longer there. Choose another.");
    }
    QCoro::Task<MediaLength> lengthOf(QString part)
    {
        return Async::deferred(Async::driveTask([part = std::move(part)] {
            QFile file(part);
            const bool open = part.startsWith(QStringLiteral("content://"))
                ? AndroidDownloadStorage::openFile(QUrl(part), file, QIODevice::ReadOnly)
                : file.open(QIODevice::ReadOnly);
            return open && !file.isSequential() ? mediaLength(file) : MediaLength {};
        }));
    }
    QString untrustedNotice()
    {
        return UserErrorFormatter::format(QStringLiteral("tls_error"), UserErrorFormatter::Context::Download);
    }
    QString accountKey(const QString& itemId)
    {
        return itemId.section(QLatin1Char(':'), 0, 0);
    }

    // Only known local-playable file containers can be committed to the library.
    static const QSet<QString> containers { QStringLiteral("mkv"), QStringLiteral("mp4"), QStringLiteral("webm"),
        QStringLiteral("mov"), QStringLiteral("avi"), QStringLiteral("m4v"), QStringLiteral("ts"),
        QStringLiteral("mpg"), QStringLiteral("mpeg"), QStringLiteral("wmv"), QStringLiteral("mp3"),
        QStringLiteral("flac"), QStringLiteral("ogg"), QStringLiteral("opus"), QStringLiteral("m4a"),
        QStringLiteral("m4b"), QStringLiteral("wav"), QStringLiteral("aac") };

    // Only a disposable, private cache can lose its list independently of
    // its files. Keep anything we cannot attribute to an absent job.
    void removeOrphans(const QDir& data, const StateFile& list)
    {
        const QDir folder(data.filePath(QStringLiteral("downloads")));
        const auto jobs = list.root.value(QStringLiteral("jobs"));
        if (list.busy
            || (list.status != StateFile::Status::Missing
                && (list.status != StateFile::Status::Ready || !jobs.isArray()))
            || QFileInfo(folder.path()).isSymLink()
            || !data.entryList({ QStringLiteral("downloads.json.unreadable-*") }, QDir::Files).isEmpty())
            return;
        QSet<QString> listed;
        for (const auto& row : jobs.toArray())
            listed.insert(row.toObject().value(QStringLiteral("id")).toString());
        static const QRegularExpression jobName(QStringLiteral(
            R"(^.+-([a-f0-9]{8}-[a-f0-9]{4}-4[a-f0-9]{3}-[89ab][a-f0-9]{3}-[a-f0-9]{12})\.([a-z0-9]+)(?:\.part)?$)"));
        for (const auto& name : folder.entryList(QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDir::Unsorted)) {
            const auto match = jobName.match(name);
            if (match.hasMatch() && containers.contains(match.captured(2)) && !listed.contains(match.captured(1)))
                QFile::remove(folder.filePath(name));
        }
    }

    // A removable drive may come back. A purged cache needs a fresh download.
    bool fileIsGone(const QString& path, const QString& folder, DownloadManager::Storage storage)
    {
        if (path.startsWith(QStringLiteral("content://")))
            return AndroidDownloadStorage::isMissing(QUrl(folder), QUrl(path));
        const QFileInfo file(path);
        if (usbDriveAway(path) || file.exists())
            return false;
        if (storage == DownloadManager::Storage::Purgeable || file.dir().exists())
            return true;
        // The viewer may delete a film with its folder. An empty download
        // folder, or a link in it that leads nowhere, can be a disk that is away.
        const QDir root(folder);
        return !root.isEmpty()
            && !QFileInfo(root.filePath(root.relativeFilePath(path).section(QLatin1Char('/'), 0, 0))).isSymLink();
    }

    bool removeDownloadFile(
        const QString& path, const QString& folder, DownloadManager::Storage storage, const QStringList& created = {})
    {
        // A failed document operation cannot tell a missing file from a
        // revoked grant or an unplugged drive. Only forget a confirmed removal.
        if (usbDriveAway(path))
            return false;
        const bool removed = path.startsWith(QStringLiteral("content://"))
            ? AndroidDownloadStorage::removeFile(QUrl(path))
            : QFile::remove(path);
        if (removed || fileIsGone(path, folder, storage))
            return true;
        if (created.isEmpty() || path.startsWith(QStringLiteral("content://")))
            return false;
        // A crash during an earlier removal can leave the download root empty.
        const auto parent = QFileInfo(path).absolutePath();
        return created.contains(parent) && !QDir(parent).exists() && QDir(folder).isReadable()
            && QDir(folder).isEmpty();
    }
}

void DownloadManager::checkAvailability(const std::shared_ptr<Job>& job)
{
    if (m_away.contains(job->destination)) {
        job->gone = false;
        job->unavailable = true;
        return;
    }
    if (job->state != QStringLiteral("complete") && job->temporary.isEmpty()) {
        job->gone = job->unavailable = false;
        return;
    }
    checkFiles({ { job->destination, { job } } });
}

void DownloadManager::checkFiles(const DocumentFolders& folders)
{
    // A drive can outlive both the row and the manager. Nothing on its
    // thread refers to either, even when a system call never returns.
    struct File {
        QString path, part;
        qint64 expected;
        bool complete, recover, publish, keyed;
        bool inaccessible = false, missing = false;
        qint64 size = -1, published = -1;
        QString canonical = {};
        QDateTime modified = {};
    };
    for (auto it = folders.cbegin(); it != folders.cend(); ++it) {
        // Inaccessible Android documents need one directory listing together.
        struct Listing {
            int remaining = 0;
            DocumentFolders folders;
        };
        const auto listing = std::make_shared<Listing>();
        QList<std::function<void(bool)>> checks;
        for (const auto& job : it.value()) {
            if (job->checkFile || job->looking || job->removing || (job->publishing() && !job->restoring))
                continue;
            const auto expected = job->total > 0 ? job->total : job->received;
            const bool recover = job->restoring && m_owner
                && (!job->temporary.isEmpty()
                    || (job->state == QStringLiteral("failed") && expected > 0 && job->path.contains(job->id)));
            File inputFile { job->path, job->temporary, expected, job->state == QStringLiteral("complete"), recover,
                job->readyToPublish, keyedByPath(*job) };
            const auto answer = std::make_shared<QPromise<File>>();
            answer->start();
            auto inspect = [file = std::move(inputFile), answer, folder = it.key(), storage = m_storage]() mutable {
                const auto& path = file.complete ? file.path : file.part;
                const bool document = path.startsWith(QStringLiteral("content://"));
                if (!(file.publish && file.recover) && !path.isEmpty()) {
                    QFile input(path);
                    file.inaccessible = usbDriveAway(path) || !input.open(QIODevice::ReadOnly);
                    if (!file.inaccessible)
                        file.size = input.size();
                    else if (!document)
                        file.missing = fileIsGone(path, folder, storage);
                }
                // A crash between renaming the part and saving the list.
                if (file.recover && !document && (file.part.isEmpty() || !QFile::exists(file.part))) {
                    const QFileInfo done(file.path);
                    if (done.isAbsolute() && !usbDriveAway(file.path) && done.isFile()
                        && (file.expected <= 0 || done.size() == file.expected))
                        file.published = done.size();
                }
                if ((file.complete && !file.inaccessible) || file.published >= 0) {
                    if (file.keyed)
                        file.canonical = document ? file.path : mediaPath(QFileInfo(file.path)).key;
                    if (!document)
                        file.modified = QFileInfo(file.path).lastModified();
                }
                answer->addResult(std::move(file));
                answer->finish();
            };
            // Play can take its own check out of the folder's queue, even
            // when an earlier open never returns. Only one thread runs it.
            job->checkFile = [inspect, claimed = std::make_shared<std::atomic_bool>(false)](bool priority) mutable {
                if (claimed->exchange(true))
                    return;
                if (priority)
                    Async::startDriveThread(QThread::create(inspect));
                else
                    inspect();
            };
            checks.append(job->checkFile);
            ++listing->remaining;
            Async::deferred(answer->future()).then([guard = QPointer(this), this, job, listing](const File& file) {
                const auto list = qScopeGuard([&] {
                    if (guard && !--listing->remaining && !listing->folders.isEmpty())
                        findDocuments(listing->folders);
                });
                if (!guard || m_jobs.value(job->id) != job)
                    return;
                bool library = false, save = false;
                job->checkFile = {};
                const bool restoring = std::exchange(job->restoring, false);
                if (job->removing || (job->publishing() && !restoring) || file.path != job->path
                    || file.part != job->temporary || m_away.contains(job->destination)
                    || file.complete != (job->state == QStringLiteral("complete"))) {
                    // Retry can queue the job while the old file check still blocks it.
                    if (job->state == QStringLiteral("queued"))
                        startSoon();
                    return;
                }
                const bool document = (file.complete ? file.path : file.part).startsWith(QStringLiteral("content://"));
                if (file.published >= 0 && m_owner) {
                    job->state = QStringLiteral("complete");
                    job->unavailable = false;
                    job->error.clear();
                    job->temporary.clear();
                    job->readyToPublish = false;
                    job->stopped = true;
                    job->received = job->total = file.published;
                    m_queue.removeAll(job->id);
                    save = library = true;
                } else if (file.publish && restoring && m_owner) {
                    m_queue.removeAll(job->id);
                    job->stopped = true;
                    publish(job);
                    return;
                } else {
                    // A queued part needs its folder lookup before its transfer
                    // can say why it failed. Keep that error visible on the row.
                    const bool ended
                        = job->state == QStringLiteral("failed") || job->state == QStringLiteral("cancelled");
                    const bool unavailable = file.inaccessible && (file.complete || (ended && !file.missing));
                    library |= file.complete && job->unavailable != unavailable;
                    if (!document || !file.inaccessible)
                        job->gone = file.complete && file.missing;
                    job->unavailable = unavailable;
                    if (restoring && !file.complete && !file.publish && (file.size >= 0 || file.missing))
                        job->received = std::max<qint64>(0, file.size);
                    if (document && (file.inaccessible || (restoring && !file.complete && m_owner))) {
                        job->looking = true;
                        listing->folders[job->destination].append(job);
                    }
                }
                if (file.complete || file.published >= 0) {
                    library |= job->canonicalPath != file.canonical;
                    if (file.modified.isValid() && job->modified != file.modified) {
                        job->modified = file.modified;
                        library = true;
                        if (m_owner && !m_saveTimer->isActive())
                            m_saveTimer->start(gatheredSaveMs);
                    }
                    job->canonicalSource = file.path;
                    job->canonicalPath = file.canonical;
                }
                if (save)
                    persist();
                notifyChanged({ job });
                if (guard && library)
                    m_libraryTimer->start(100);
                if (guard && !file.complete)
                    startQueued();
            });
        }
        if (!checks.isEmpty())
            Async::startDriveThread(QThread::create([checks] {
                for (const auto& check : checks) {
                    if (Async::driveStopping())
                        return;
                    check(false);
                }
            }));
    }
}

void DownloadManager::findDocuments(const DocumentFolders& folders)
{
    for (auto folder = folders.cbegin(); folder != folders.cend(); ++folder) {
        for (const auto& job : folder.value())
            job->looking = true;
        m_pendingFolders[folder.key()].append(folder.value());
    }
    if (m_listing || m_pendingFolders.isEmpty())
        return;
    m_listing = true;
    auto folder = m_pendingFolders.begin();
    // The same listing checks opaque document IDs and finds films by
    // their final display names after an interrupted rename.
    QStringList keys;
    for (const auto& job : folder.value()) {
        keys.append(job->path);
        if ((job->unavailable || !job->tree.isEmpty()) && !job->temporary.isEmpty())
            keys.append(job->temporary);
    }
    // The timer owns this generation's answer. A provider can ignore cancellation,
    // so keep its thread out of the global pool, which waits at shutdown.
    auto *deadline = new QTimer(this);
    deadline->setSingleShot(true);
    std::shared_ptr<QJniObject> cancel;
#ifdef Q_OS_ANDROID
    cancel = std::make_shared<QJniObject>("android/os/CancellationSignal");
    connect(deadline, &QObject::destroyed, [cancel] { cancel->callMethod<void>("cancel", "()V"); });
#endif
    auto files = std::make_shared<QHash<QString, QUrl>>();
    auto sizes = std::make_shared<QHash<QString, qint64>>();
    const bool recheck = std::ranges::any_of(folder.value(), [](const auto& job) { return !job->stopped; });
    auto *thread = QThread::create(
        [find = m_findDocuments, tree = QUrl(folder.key()), keys, cancel, files, sizes, recheck] {
            const auto read
                = [&] { return find ? find(tree, keys) : AndroidDownloadStorage::findFiles(tree, keys, cancel.get()); };
            if (!Async::driveStopping())
                *files = read();
            if (recheck && files->isEmpty() && !Async::driveStopping())
                *files = read();
            for (auto it = files->cbegin(); it != files->cend() && !Async::driveStopping(); ++it) {
                // Only a final display name can recover an interrupted rename.
                if (it.key().startsWith(QStringLiteral("content://")) || it.value().isEmpty())
                    continue;
                QFile file(it.value().toString(QUrl::FullyEncoded));
                if (file.open(QIODevice::ReadOnly))
                    sizes->insert(it.key(), file.size());
            }
        });
    connect(thread, &QThread::finished, deadline, [this, deadline, jobs = folder.value(), files, sizes] {
        if (!deadline->isActive())
            return;
        deadline->stop();
        deadline->deleteLater();
        documentsFound(jobs, *files, *sizes);
    });
    connect(deadline, &QTimer::timeout, this, [this, deadline, jobs = folder.value()] {
        deadline->deleteLater();
        documentsFound(jobs, {});
    });
    deadline->start(m_lookupTimeoutMs);
    m_pendingFolders.erase(folder);
    Async::startDriveThread(thread);
}

void DownloadManager::documentsFound(
    const QList<std::shared_ptr<Job>>& jobs, const QHash<QString, QUrl>& files, const QHash<QString, qint64>& sizes)
{
    m_listing = false;
    findDocuments({});
    bool failed = false;
    QList<std::shared_ptr<Job>> recovered;
    for (const auto& job : jobs) {
        // The list may have been read again in the meantime.
        if (m_jobs.value(job->id) != job)
            continue;
        job->looking = false;
        const bool complete = job->state == QStringLiteral("complete");
        if (m_owner && !complete) {
            const auto size = sizes.value(job->path);
            const auto result = recoverDocument(*job, files);
            job->restored &= result == Publication::Unreadable;
            if (job->restored && !job->stopped) {
                stop(job);
                job->state = QStringLiteral("failed");
                job->error = tr("Cannot read the download folder. Reconnect it or restore access and try again.");
                failed = true;
            } else if (result == Publication::Found) {
                if (size > 0)
                    job->received = job->total = size;
                m_queue.removeAll(job->id);
                job->stopped = true;
                recovered.append(job);
            }
        }
        if (!job->unavailable)
            continue;
        const auto entry = files.constFind(complete ? job->path : job->temporary);
        const bool missing = entry != files.cend() && entry->isEmpty();
        job->gone = complete && missing;
        job->unavailable = complete || !missing;
    }
    const QPointer<DownloadManager> guard(this);
    if (failed || !recovered.isEmpty())
        persist();
    resolveCanonicalPathsAsync(recovered);
    notifyChanged();
    if (guard && !recovered.isEmpty())
        emit libraryChanged();
    if (guard)
        startQueued();
}

qint64 DownloadManager::freeBytes()
{
    if (checkingDestination() || m_checkingDrives.contains(m_destination) || m_away.contains(m_destination)
        || m_destination.isEmpty() || AndroidDownloadStorage::isTree(QUrl(m_destination)))
        return -1;
    const auto folder = m_destination;
    if (!m_measuring.contains(folder)
        && (folder != m_measuredFolder || QDateTime::currentMSecsSinceEpoch() - m_measuredAt > 2000)) {
        m_measuring.insert(folder);
        auto check
            = Async::driveTask([folder] { return usbDriveAway(folder) ? -1LL : StorageSpace::availableBytes(folder); });
        Async::deferred(std::move(check)).then([guard = QPointer(this), this, folder](qint64 available) {
            if (!guard)
                return;
            m_measuring.remove(folder);
            if (m_destination != folder)
                return;
            m_measuredFolder = folder;
            m_measuredAt = QDateTime::currentMSecsSinceEpoch();
            m_available = available < 0 ? -1 : std::max<qint64>(0, available - StorageSpace::LowThresholdBytes);
            emit changed();
        });
    }
    return m_measuredFolder == folder ? m_available : -1;
}

QVariantList DownloadManager::jobs() const
{
    if (m_jobsSnapshotValid)
        return m_jobsSnapshot;
    QVariantList rows;
    rows.reserve(m_order.size());
    for (const auto& id : m_order) {
        const auto job = m_jobs.value(id);
        const auto waiting = waitingFor(*job);
        rows.push_back(QVariantMap { { QStringLiteral("id"), id }, { QStringLiteral("itemId"), job->itemId },
            { QStringLiteral("accountId"),
                waiting == QStringLiteral("signIn") ? m_sources->ownerOf(job->itemId) : QString() },
            { QStringLiteral("title"), labelOf(job->title, job->metadata) },
            { QStringLiteral("titleInSeries"), labelOf(job->title, job->metadata, false) },
            { QStringLiteral("series"), job->metadata.value(QStringLiteral("seriesName")).toString() },
            { QStringLiteral("state"), job->removing ? QStringLiteral("removing") : job->state },
            { QStringLiteral("waiting"), waiting },
            { QStringLiteral("missing"),
                job->gone              ? QStringLiteral("file")
                    : job->unavailable ? QStringLiteral("drive")
                                       : QString() },
            { QStringLiteral("elsewhere"), elsewhere(*job) },
            { QStringLiteral("restarts"), startsOver(*job) && converted(*job) },
            { QStringLiteral("keep"), job->mayKeep() },
            { QStringLiteral("error"),
                waiting == QStringLiteral("drive") ? driveNotice()
                    : job->gone                    ? tr("The file is no longer on this device.")
                    : job->unavailable             ? tr("Drive not connected or file unavailable.")
                                                   : job->error },
            { QStringLiteral("received"), job->received }, { QStringLiteral("total"), job->total },
            { QStringLiteral("estimated"),
                converted(*job) && job->total <= 0 ? job->metadata.value(QStringLiteral("runtimeTicks")).toDouble()
                        / 10000000 * job->option.value(QStringLiteral("maxBitrate")).toDouble() / 8
                                                   : 0 },
            { QStringLiteral("quality"), job->option.value(QStringLiteral("label")) } });
    }
    m_jobsSnapshot = rows;
    m_jobsSnapshotValid = true;
    return rows;
}

// Files are named by title, so another film can get the same name later. Only
// an older name, which holds the job's own ID, can be the key to its progress.
bool DownloadManager::keyedByPath(const Job& job) const
{
    return m_storage == Storage::Selectable
        && (job.path.startsWith(QStringLiteral("content://")) ? job.tree.isEmpty() : job.path.contains(job.id));
}

QVariantList DownloadManager::libraryFiles() const
{
    if (m_libraryFilesSnapshotValid)
        return m_libraryFilesSnapshot;
    QVariantList files;
    for (const auto& id : m_order) {
        const auto job = m_jobs.value(id);
        // Keep the identity for reports from an existing play until deletion finishes.
        if (!job || job->removing)
            continue;
        const auto offlineId = offlineItemId(id);
        if (!offlineId.isEmpty()) {
            const auto picture = [&](const QString& slot) {
                const auto path = picturePath(m_dataRoot, job->pictureId(), slot);
                return QFileInfo::exists(path) ? path : QString();
            };
            files.push_back(QVariantMap { { QStringLiteral("poster"), picture(QStringLiteral("poster")) },
                { QStringLiteral("backdrop"), picture(QStringLiteral("backdrop")) },
                { QStringLiteral("path"), job->path }, { QStringLiteral("downloadId"), SourceHub::rawId(offlineId) },
                { QStringLiteral("modified"), job->modified }, { QStringLiteral("metadata"), job->metadata },
                { QStringLiteral("size"), job->received } });
        }
    }
    m_libraryFilesSnapshot = files;
    m_libraryFilesSnapshotValid = true;
    return files;
}
void DownloadManager::setEnabled(bool enabled)
{
    if (m_enabled == enabled)
        return;
    const QPointer<DownloadManager> guard(this);
    m_enabled = enabled;
    if (!enabled)
        pauseAll();
    else
        m_problem.clear();
    if (guard)
        emit enabledChanged();
    if (guard)
        notifyChanged();
}

void DownloadManager::open(const QString& itemId, const QVariantMap& about)
{
    if (!m_enabled && !itemId.isEmpty()
        && statusFor(itemId, about.value(QStringLiteral("coveredItemIds")).toStringList()).isEmpty()) {
        m_problem = tr("Enable Allow downloads in Settings → Downloads first.");
        const QPointer<DownloadManager> guard(this);
        notifyChanged();
        if (guard)
            emit toastRequested(m_problem, true);
        return;
    }
    const QPointer<DownloadManager> guard(this);
    refreshFiles();
    if (!guard)
        return;
    m_selectionItemId = itemId;
    m_selectionAbout = itemId.isEmpty() ? QVariantMap {} : about;
    m_opened = true;
    emit openedChanged();
    loadSelectionEpisodes();
}

void DownloadManager::refreshFiles()
{
#ifdef SPOOL_WEBOS
    const auto mounted = televisionFolders();
#endif
    QList<std::shared_ptr<Job>> returned;
    DocumentFolders checks;
    for (const auto& job : m_jobs) {
        if (job->looking || job->checkFile)
            continue;
        if (job->restored && !job->temporary.isEmpty() && !job->readyToPublish) {
            checks[job->destination].append(job);
            continue;
        }
#ifdef SPOOL_WEBOS
        const auto previous = job->destination;
        if (job->state == QStringLiteral("complete") || job->unavailable) {
            const bool found = job->locate(mounted);
            m_indexed = false;
            if (!job->unavailable && (!found || previous != job->destination))
                returned.append(job);
            if (!found)
                job->unavailable = true;
            if (!found)
                continue;
        }
#endif
        if (!job->unavailable)
            continue;
        if (needsProbe(job->destination)) {
            if (!m_missingDrives.contains(job->destination))
                refreshDrive(job->destination);
            continue;
        }
        checks[job->destination].append(job);
    }
    checkFiles(checks);
    m_jobsSnapshotValid = false;
    if (!returned.isEmpty()) {
        resolveCanonicalPathsAsync(returned);
        const QPointer<DownloadManager> guard(this);
        notifyChanged();
        if (!guard)
            return;
        emit libraryChanged();
    }
}
void DownloadManager::close()
{
    m_opened = false;
    m_selectionItemId.clear();
    m_selectionAbout.clear();
    const bool dismiss = !m_removalProblem.isEmpty();
    m_removalProblem.clear();
    emit openedChanged();
    loadSelectionEpisodes();
    if (dismiss)
        emit changed();
}
namespace {

    bool isLiveState(const QString& state)
    {
        return state == QStringLiteral("preparing") || state == QStringLiteral("downloading")
            || state == QStringLiteral("queued") || state == QStringLiteral("paused")
            || state == QStringLiteral("complete");
    }

    QStringList withItem(const QString& itemId, const QStringList& coveredItemIds)
    {
        QStringList ids { itemId };
        for (const QString& id : coveredItemIds) {
            if (!id.isEmpty() && !ids.contains(id))
                ids.append(id);
        }
        return ids;
    }

    // A job holds an item's file when it names the file, or the item or any
    // other item of that file. Downloads made before file IDs existed match
    // by item.
    bool jobHolds(
        const QString& jobItemId, const QVariantMap& metadata, const QStringList& itemIds, const QString& mediaFileId)
    {
        if (!mediaFileId.isEmpty() && metadata.value(QStringLiteral("mediaFileId")).toString() == mediaFileId)
            return true;
        const QStringList covered = metadata.value(QStringLiteral("coveredItemIds")).toStringList();
        return std::any_of(itemIds.cbegin(), itemIds.cend(),
            [&](const QString& id) { return !id.isEmpty() && (id == jobItemId || covered.contains(id)); });
    }

} // namespace

QVariantMap DownloadManager::statusFor(const QString& itemId, const QStringList& coveredItemIds) const
{
    const QStringList ids = withItem(itemId, coveredItemIds);
    const auto rows = jobs();
    for (auto row = rows.crbegin(); row != rows.crend(); ++row) {
        const QVariantMap status = row->toMap();
        const auto job = m_jobs.value(status.value(QStringLiteral("id")).toString());
        if (job && jobHolds(job->itemId, job->metadata, ids, {}))
            return status;
    }
    return {};
}

void DownloadManager::index(const Job& job)
{
    if (!m_indexed)
        return;
    const auto add = [&](Key kind, const QString& value) {
        if (!value.isEmpty())
            m_index.insert({ kind, value }, job.id);
    };
    for (const auto& id : withItem(job.itemId, job.metadata.value(QStringLiteral("coveredItemIds")).toStringList()))
        add(Key::Item, id);
    add(Key::File, job.metadata.value(QStringLiteral("mediaFileId")).toString());
    add(Key::Path, job.path.toCaseFolded());
    for (const auto& folder : job.createdFolders)
        add(Key::Folder, folder);
    if (job.metadata.contains(QStringLiteral("pictureId"))) {
        for (const auto& group : { QStringLiteral("seriesId"), QStringLiteral("albumId") })
            add(Key::Group, job.metadata.value(group).toString());
    }
    if (job.metadata.contains(QStringLiteral("folderYear")))
        add(Key::Year, job.metadata.value(QStringLiteral("seriesId")).toString());
}
template <typename Matches>
std::shared_ptr<DownloadManager::Job> DownloadManager::indexed(
    Key kind, const QString& value, const QString& except, Matches matches) const
{
    if (!m_indexed) {
        m_index.clear();
        m_indexed = true;
        for (const auto& job : std::as_const(m_jobs))
            const_cast<DownloadManager *>(this)->index(*job);
    }
    const auto [first, last] = m_index.equal_range({ kind, value });
    for (auto it = first; it != last; ++it) {
        const auto job = m_jobs.value(*it);
        if (job && job->id != except && matches(*job))
            return job;
    }
    return {};
}
std::shared_ptr<DownloadManager::Job> DownloadManager::liveJobFor(
    const QStringList& itemIds, const QString& mediaFileId, const QString& except) const
{
    const auto holds = [&](const Job& job) {
        return !job.removing && (isLiveState(job.state) || job.readyToPublish)
            && jobHolds(job.itemId, job.metadata, itemIds, mediaFileId);
    };
    if (!mediaFileId.isEmpty()) {
        if (const auto job = indexed(Key::File, mediaFileId, except, holds))
            return job;
    }
    for (const auto& id : itemIds) {
        if (id.isEmpty())
            continue;
        if (const auto job = indexed(Key::Item, id, except, holds))
            return job;
    }
    return {};
}

void DownloadManager::LiveFiles::add(const QStringList& itemIds, const QString& mediaFileId)
{
    for (const QString& id : itemIds)
        items.insert(id);
    if (!mediaFileId.isEmpty())
        files.insert(mediaFileId);
}

bool DownloadManager::LiveFiles::hold(const MovieItem& item) const
{
    return (!item.mediaFileId.isEmpty() && files.contains(item.mediaFileId))
        || std::ranges::any_of(withItem(item.id, itemCoveredIds(item)),
            [this](const QString& id) { return !id.isEmpty() && items.contains(id); });
}

DownloadManager::LiveFiles DownloadManager::liveFiles() const
{
    LiveFiles live;
    for (const auto& job : m_jobs) {
        if (!job->removing && (isLiveState(job->state) || job->readyToPublish))
            live.add(withItem(job->itemId, job->metadata.value(QStringLiteral("coveredItemIds")).toStringList()),
                job->metadata.value(QStringLiteral("mediaFileId")).toString());
    }
    return live;
}

void DownloadManager::mergeFile(Job& job, const QStringList& itemIds, const QString& mediaFileId)
{
    QStringList covered = withItem(job.itemId, job.metadata.value(QStringLiteral("coveredItemIds")).toStringList());
    for (const QString& id : itemIds) {
        if (!id.isEmpty() && !covered.contains(id))
            covered.append(id);
    }
    job.metadata.insert(QStringLiteral("coveredItemIds"), covered);
    if (job.metadata.value(QStringLiteral("mediaFileId")).toString().isEmpty() && !mediaFileId.isEmpty())
        job.metadata.insert(QStringLiteral("mediaFileId"), mediaFileId);
    index(job);
}
bool DownloadManager::refuseStart()
{
    const QPointer<DownloadManager> guard(this);
    if (!m_enabled) {
        m_problem = tr("Enable Allow downloads in Settings → Downloads first.");
        notifyChanged();
        if (guard)
            emit toastRequested(m_problem, true);
        return true;
    }
    QString notice = lockedNotice();
    if (notice.isEmpty() && !ownsTransfers())
        notice = tr("Downloads run in your other Spool window. Start it there, or close that window.");
    if (!guard)
        return true;
    if (!notice.isEmpty()) {
        m_problem = notice;
        notifyChanged();
        if (guard)
            emit toastRequested(notice, true);
        return true;
    }
    return false;
}
std::shared_ptr<DownloadManager::Job> DownloadManager::addJob(
    const QString& itemId, const QVariantMap& option, const QVariantMap& about)
{
    auto job = std::make_shared<Job>();
    job->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    job->itemId = itemId;
    job->title = about.value(QStringLiteral("title"), tr("Preparing download…")).toString();
    job->destination = destination();
    job->pendingFolder = checkingDestination();
    job->option = option;
    job->metadata = about;
    m_jobs.insert(job->id, job);
    m_order.push_back(job->id);
    index(*job);
    return job;
}
void DownloadManager::start(const QString& itemId, const QVariantMap& option, const QVariantMap& about)
{
    if (!available() || !supported() || itemId.isEmpty() || refuseStart())
        return;
    const QPointer<DownloadManager> guard(this);
    const QVariantMap known = itemId == m_selectionItemId ? m_selectionAbout : about;
    const QStringList itemIds = withItem(itemId, known.value(QStringLiteral("coveredItemIds")).toStringList());
    const QString mediaFileId = known.value(QStringLiteral("mediaFileId")).toString();
    if (const auto existing = liveJobFor(itemIds, mediaFileId, {})) {
        mergeFile(*existing, itemIds, mediaFileId);
        persist();
        notifyChanged();
        return;
    }
    const auto options = m_sources ? m_sources->downloadOptions(itemId) : QVariantList {};
    const bool valid = std::any_of(
        options.cbegin(), options.cend(), [&option](const QVariant& value) { return value.toMap() == option; });
    if (!valid) {
        m_problem = tr("Downloads are unavailable for this account.");
        notifyChanged();
        return;
    }
    const auto job = addJob(itemId, option, known);
    m_selectionItemId.clear();
    const int generation = job->generation;
    emit openedChanged();
    if (!guard || job->stopped || job->generation != generation)
        return;
    if (!persist()) {
        finish(job, m_problem);
        return;
    }
    m_queue.push_back(job->id);
    notifyChanged();
    if (guard)
        emit announced(
            (waitsForWifi(*job) ? tr("%1 will download on Wi-Fi without a data limit") : tr("Downloading %1"))
                .arg(labelOf(job->title, job->metadata)));
    if (guard)
        startQueued();
}
void DownloadManager::startEpisodes(const QVariantMap& option)
{
    if (!available() || !supported() || refuseStart() || !m_sources
        || !m_sources->downloadOptions(m_selectionItemId).contains(QVariant(option)))
        return;
    const QString type = m_selectionAbout.value(QStringLiteral("type")).toString();
    const bool list = type == u"MusicAlbum" || type == u"Playlist";
    const QString title = m_selectionAbout.value(QStringLiteral("title")).toString();
    const QString batch
        = (list ? QStringLiteral("list/") : QString()) + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QString series;
    int added = 0;
    auto live = liveFiles();
    for (const auto& item : m_episodes) {
        if (live.hold(item))
            continue;
        live.add(withItem(item.id, itemCoveredIds(item)), item.mediaFileId);
        const auto job = addJob(item.id, option, metadataOf(item));
        job->batch = batch;
        m_queue.push_back(job->id);
        series = item.seriesName;
        ++added;
    }
    const QPointer<DownloadManager> guard(this);
    close();
    if (!guard || added == 0)
        return;
    persist();
    notifyChanged();
    const QString label = list ? title
        : added == 1           ? tr("1 episode of %1").arg(series)
                               : tr("%1 episodes of %2").arg(added).arg(series);
    if (guard)
        emit announced((m_metered && !m_allowMobileData ? tr("%1 will download on Wi-Fi without a data limit")
                                                        : tr("Downloading %1"))
                .arg(label));
    if (guard)
        startQueued();
}
void DownloadManager::loadSelectionEpisodes()
{
    m_episodes.clear();
    m_selectionEpisodes.clear();
    const int request = ++m_episodesRequest;
    const QString type = m_selectionAbout.value(QStringLiteral("type")).toString();
    const bool season = type == QStringLiteral("Season");
    const bool list = type == u"MusicAlbum" || type == u"Playlist";
    if (m_sources && !m_selectionItemId.isEmpty() && (list || season || type == QStringLiteral("Series"))) {
        m_selectionEpisodes = { { QStringLiteral("loading"), true } };
        const QString series
            = season ? m_selectionAbout.value(QStringLiteral("seriesId")).toString() : m_selectionItemId;
        Async::runScoped(
            this,
            list ? m_sources->fetchPlayableList(m_selectionItemId, type, QStringLiteral("download-list"))
                 : m_sources->fetchEpisodes(
                       series, season ? m_selectionItemId : QString(), QStringLiteral("download-episodes")),
            [this, request, list](std::vector<MovieItem> items) {
                if (request != m_episodesRequest)
                    return;
                if (list) {
                    // Repeated entries need only one file.
                    QSet<QString> seen;
                    std::erase_if(items, [&seen](const MovieItem& item) {
                        if (seen.contains(item.id))
                            return true;
                        seen.insert(item.id);
                        return false;
                    });
                } else {
                    // Not aired yet, or a source that can only describe it.
                    std::erase_if(items, [](const MovieItem& item) {
                        return item.isVirtualItem || !item.playable || !item.isPlayable();
                    });
                    // Specials come after the seasons they stand beside.
                    std::stable_partition(
                        items.begin(), items.end(), [](const MovieItem& item) { return item.seasonNumber != 0; });
                }
                m_episodes = std::move(items);
                countSelectionEpisodes();
            },
            [this, request](const std::exception_ptr&) {
                if (request != m_episodesRequest)
                    return;
                m_selectionEpisodes = { { QStringLiteral("failed"), true } };
                emit selectionEpisodesChanged();
            },
            "download list");
    }
    emit selectionEpisodesChanged();
}
void DownloadManager::countSelectionEpisodes()
{
    int present = 0;
    qint64 bytes = 0;
    bool sized = true;
    const auto live = liveFiles();
    for (const auto& item : m_episodes) {
        if (live.hold(item)) {
            ++present;
            continue;
        }
        const qint64 size = item.mediaSources.isEmpty() ? 0 : item.mediaSources.front().size;
        sized = sized && size > 0;
        bytes += size;
    }
    m_selectionEpisodes = { { QStringLiteral("total"), int(m_episodes.size()) }, { QStringLiteral("present"), present },
        { QStringLiteral("bytes"), sized ? bytes : 0 } };
    emit selectionEpisodesChanged();
}
void DownloadManager::announceBatch(const Job& ended)
{
    int done = 0;
    int failed = 0;
    // They all failed for this one reason.
    bool alike = !ended.error.isEmpty();
    for (const auto& job : m_jobs) {
        if (job->batch != ended.batch)
            continue;
        // A paused one can still arrive; the reason for the pause was said.
        if (!job->stopped || job->publishing() || job->state == QStringLiteral("paused"))
            return;
        done += job->state == QStringLiteral("complete");
        failed += job->state == QStringLiteral("failed");
        alike = alike && job->error == ended.error;
    }
    if (alike && failed > 1) {
        const QString series = ended.batch.startsWith(QStringLiteral("list/"))
            ? QString()
            : ended.metadata.value(QStringLiteral("seriesName")).toString();
        emit toastRequested(
            series.isEmpty() ? tr("Download failed: %1").arg(ended.error) : tr("%1: %2").arg(series, ended.error),
            true);
        return;
    }
    if (ended.batch.startsWith(QStringLiteral("list/"))) {
        emit announced(
            failed ? tr("%1 downloaded, %2 failed").arg(done).arg(failed) : tr("%n items downloaded", nullptr, done));
        return;
    }
    const QString series = ended.metadata.value(QStringLiteral("seriesName")).toString();
    if (failed > 0)
        emit announced(tr("%1: %2 downloaded, %3 failed").arg(series).arg(done).arg(failed));
    else
        emit announced(done == 1 ? tr("%1: 1 episode downloaded").arg(series)
                                 : tr("%1: %2 episodes downloaded").arg(series).arg(done));
}
DownloadManager::Account DownloadManager::accountFor(const Job& job) const
{
    if (!m_sources)
        return Account::Gone;
    const auto phase = m_sources->accountPhase(job.itemId);
    if (phase == AccountPhase::Removing)
        return Account::Starting; // The account can still come back if the save fails.
    const QString account = m_sources->ownerOf(job.itemId);
    // A source that still runs is only refused, until a new sign-in replaces it.
    if (phase == AccountPhase::NeedsSignIn || m_sources->signInExpired(account))
        return m_sources->accountEnabled(account) ? Account::Starting : Account::Gone;
    if (m_sources->source(m_sources->accountOf(job.itemId)))
        return m_sources->downloadOptions(job.itemId).isEmpty() ? Account::Gone : Account::Ready;
    return phase == AccountPhase::Starting || phase == AccountPhase::Choosing || phase == AccountPhase::Locked
            || (phase == AccountPhase::Failed && m_sources->accountEnabled(account))
        ? Account::Starting
        : Account::Gone;
}
QString DownloadManager::waitingFor(const Job& job) const
{
    if (m_asking.contains(job.id))
        return QStringLiteral("choice");
    if (job.state != QStringLiteral("queued"))
        return {};
    if (m_missingDrives.contains(job.destination))
        return QStringLiteral("drive");
    if (waitsForWifi(job))
        return QStringLiteral("wifi");
    if (job.checkFile || job.looking || (job.restoring && m_checkingDrives.contains(job.destination)))
        return QStringLiteral("checking");
    // Until the saved accounts arrive, there is no known account to wait for.
    if (const QString account = accountFor(job) == Account::Starting ? m_sources->ownerOf(job.itemId) : QString();
        !account.isEmpty()) {
        if (m_sources->accountPhase(job.itemId) == AccountPhase::NeedsSignIn)
            return QStringLiteral("signIn");
        return m_sources->credentialsUnavailable(account) ? QStringLiteral("credentials") : QStringLiteral("account");
    }
    if (m_untrusted.contains(accountKey(job.itemId)))
        return QStringLiteral("certificate");
    if (m_pauses.contains(accountKey(job.itemId)))
        return QStringLiteral("server");
    if (const auto hold = m_holds.constFind(accountKey(job.itemId)); hold != m_holds.cend())
        return hold->answered ? QStringLiteral("server") : QStringLiteral("network");
    return job.wouldAsk ? QStringLiteral("choice") : QString();
}
bool DownloadManager::otherQuestions(const Job& job) const
{
    return m_asking.size() >= maximumQuestions || std::ranges::any_of(m_asking, [&](const QString& id) {
        const auto other = m_jobs.value(id);
        return other && !job.batch.isEmpty() && other->batch == job.batch;
    });
}
bool DownloadManager::mayAsk(const std::shared_ptr<Job>& job, bool followed)
{
    const QPointer<DownloadManager> guard(this);
    connected(*job); // The source is there to ask.
    const bool wait = otherQuestions(*job);
    // The first answer of its batch may have come while its source was asked.
    if (wait || (!followed && m_batchAnswers.contains(job->batch) && m_askedBatches.value(job->batch) != job->id)) {
        requeue(job);
        job->wouldAsk = wait;
        startSoon();
        return false;
    }
    if (!job->batch.isEmpty()) {
        const QString first = m_askedBatches.value(job->batch, job->id);
        if (first != job->id) {
            questionClosed(job);
            return false;
        }
        m_askedBatches.insert(job->batch, first);
    }
    m_asking.insert(job->id);
    if (job->answerGone) {
        job->error = choiceGoneNotice();
        emit toastRequested(tr("%1: %2").arg(labelOf(job->title, job->metadata), job->error), true);
    }
    if (guard)
        startSoon();
    return guard;
}
void DownloadManager::answered(const std::shared_ptr<Job>& job, const QVariantMap& answer, bool lasting)
{
    const bool viewer = m_asking.remove(job->id);
    job->answer = lasting ? answer : QVariantMap {};
    job->answerGone = false;
    job->error.clear();
    if (viewer && lasting && !job->batch.isEmpty())
        m_batchAnswers.insert(job->batch, answer);
    if (!gather(*job))
        persist();
    // Others may have taken the place while the question was open.
    if (lasting && m_running.size() - m_asking.size() > maximumActiveDownloads)
        requeue(job);
    startSoon();
}
void DownloadManager::questionClosed(const std::shared_ptr<Job>& job)
{
    if (job->batch.isEmpty() && job->temporary.isEmpty() && job->answer.isEmpty()) {
        cancel(job->id);
        return;
    }
    const QString reason = job->answerGone ? choiceGoneNotice() : tr("Resume to choose a version.");
    if (!pauseJob(job))
        return;
    job->error = reason;
    settle();
}
void DownloadManager::startSoon()
{
    QTimer::singleShot(0, this, [this] {
        const QPointer<DownloadManager> guard(this);
        notifyChanged();
        if (guard)
            startQueued();
    });
}
bool DownloadManager::waitsForWifi(const Job& job) const
{
    return m_metered && !m_allowMobileData && !job.anyNetwork;
}
void DownloadManager::setMetered(bool metered)
{
    if (std::exchange(m_metered, metered) != metered)
        meteredChanged();
}
void DownloadManager::setAllowMobileData(bool allowed)
{
    if (std::exchange(m_allowMobileData, allowed) != allowed)
        meteredChanged();
}
void DownloadManager::meteredChanged()
{
    const QPointer<DownloadManager> guard(this);
    for (const QString& id : QStringList(m_order)) {
        const auto job = m_jobs.value(id);
        if (job && !job->stopped && job->state != QStringLiteral("queued") && waitsForWifi(*job))
            requeue(job);
        if (!guard)
            return;
    }
    notifyChanged();
    if (guard)
        retryWaiting();
}
void DownloadManager::retryWaiting()
{
    for (auto& hold : m_holds)
        hold.delayMs = 0;
    startQueued();
}
void DownloadManager::setBackground(bool background)
{
    if (std::exchange(m_background, background) == background)
        return;
    if (background)
        m_roomTimer->stop();
    else
        lookForRoom();
}
void DownloadManager::downloadNow(const QString& id)
{
    const auto job = m_jobs.value(id);
    if (!job || job->stopped)
        return;
    job->anyNetwork = true;
    settle();
}
void DownloadManager::requeue(const std::shared_ptr<Job>& job)
{
    const QPointer<DownloadManager> guard(this);
    stop(job);
    if (!guard)
        return;
    job->file.close();
    release(m_sources, std::move(job->plan)).then([] { });
    if (!guard)
        return;
    job->stopped = false;
    job->state = QStringLiteral("queued");
    if (job->behind) {
        m_queue.append(job->id);
        return;
    }
    const auto place = m_order.indexOf(job->id);
    m_queue.insert(
        std::find_if(m_queue.begin(), m_queue.end(), [&](const QString& id) { return m_order.indexOf(id) > place; }),
        job->id);
}
void DownloadManager::holdAccount(const std::shared_ptr<Job>& job, int milliseconds, bool answered)
{
    const QPointer<DownloadManager> guard(this);
    const QString account = accountKey(job->itemId);
    Hold& hold = m_holds[account];
    // Two titles can fail together. Both go to the back, but only one starts the pause.
    hold.tries(job->id);
    if (!hold.delayMs) {
        ++hold.misses;
        hold.delayMs = milliseconds;
        hold.answered = answered;
        hold.round = ++m_holdRound;
        QTimer::singleShot(milliseconds, this, [this, account, round = hold.round] {
            const auto held = m_holds.find(account);
            if (held == m_holds.end() || held->round != round)
                return;
            held->delayMs = 0;
            startQueued();
        });
    }
    requeue(job);
    if (guard)
        notifyChanged();
    if (guard)
        startQueued();
}
void DownloadManager::waitForConnection(const std::shared_ptr<Job>& job, bool answered, qint64 pauseMs)
{
    if (pauseMs > 0)
        pauseAccount(accountKey(job->itemId), pauseMs);
    const auto held = m_holds.constFind(accountKey(job->itemId));
    // A title that cannot be had while the rest can is not waiting for a network.
    // Nor are the last ones left, which all failed while the server was there for others.
    const auto ownTrouble = [this](const QString& id) {
        const auto other = m_jobs.value(id);
        return !other || other->behind;
    };
    const bool alone = held == m_holds.cend() || (!answered && std::ranges::all_of(held->tried, ownTrouble));
    if (alone && ++job->drops >= maximumDrops) {
        finish(job, tr("Connection lost. Try again to carry on."), true);
        return;
    }
    constexpr std::array delays { 1000, 5000, 10000, 20000, 40000, 60000 };
    const int misses = std::max(job->drops - 1, held == m_holds.cend() ? 0 : held->misses);
    const int delay = delays[std::min(size_t(std::max(0, misses)), delays.size() - 1)];
    holdAccount(job, delay, answered);
}
void DownloadManager::pauseAccount(const QString& account, qint64 milliseconds)
{
    // Nobody is there at night to correct a server that asks for days.
    const int named = int(std::min<qint64>(milliseconds, 60 * 60 * 1000));
    QTimer *& pause = m_pauses[account];
    if (!pause) {
        pause = new QTimer(this);
        pause->setObjectName(QStringLiteral("pause"));
        pause->setSingleShot(true);
        pause->setTimerType(Qt::PreciseTimer);
        connect(pause, &QTimer::timeout, this, [this, account] {
            endPause(account);
            startSoon();
        });
    }
    if (named > pause->remainingTime())
        pause->start(named);
}
void DownloadManager::endPause(const QString& account)
{
    if (auto *pause = m_pauses.take(account))
        pause->deleteLater();
}
bool DownloadManager::waitForCertificate(const std::shared_ptr<Job>& job, const QUrl& server)
{
    if (!m_trust)
        return false;
    // Its source does not say which server it could not trust.
    for (const QUrl& asked : m_trust->undecided()) {
        const QString authority = TlsTrustController::authority(asked);
        if (server.isEmpty() ? !m_sources || !m_sources->originAllowed(m_sources->ownerOf(job->itemId), asked)
                             : authority != TlsTrustController::authority(server))
            continue;
        m_untrusted.insert(accountKey(job->itemId), authority);
        requeue(job);
        startSoon();
        return true;
    }
    return false;
}
void DownloadManager::certificateDecided(const QString& authority, bool trusted)
{
    const QPointer<DownloadManager> guard(this);
    for (const QString& id : QStringList(m_queue)) {
        const auto job = m_jobs.value(id);
        if (!trusted && job && m_untrusted.value(accountKey(job->itemId)) == authority)
            finish(job, untrustedNotice(), true);
        if (!guard)
            return;
    }
    if (m_untrusted.removeIf([&](const auto& waiting) { return waiting.value() == authority; }) > 0)
        retryWaiting();
}
void DownloadManager::connectionBroke(const std::shared_ptr<Job>& job)
{
    if (job->received > job->farthest) {
        job->farthest = job->received;
        job->drops = 0;
    }
    if (++job->drops >= maximumDrops)
        finish(job, tr("Connection lost. Try again to carry on."), job->received > 0);
    else
        holdAccount(job, 1000);
}
void DownloadManager::connected(const Job& job)
{
    if (endHold(job))
        startSoon();
}
bool DownloadManager::endHold(const Job& job)
{
    const auto account = accountKey(job.itemId);
    const auto held = m_holds.constFind(account);
    if (held == m_holds.cend())
        return false;
    // The server was there for this one, so the others have trouble of their own.
    for (const QString& id : held->tried) {
        const auto other = m_jobs.value(id);
        if (other && id != job.id && m_queue.removeAll(id) > 0) {
            other->behind = true;
            m_queue.append(id);
        }
    }
    m_holds.erase(held);
    return true;
}
std::shared_ptr<DownloadManager::Job> DownloadManager::nextQueued() const
{
    std::shared_ptr<Job> again;
    qsizetype longestAgo = 0;
    for (const QString& id : m_queue) {
        const auto job = m_jobs.value(id);
        if (!job || job->looking || job->checkFile || m_checkingDrives.contains(job->destination)
            || m_folderChecks.contains(job->destination) || m_missingDrives.contains(job->destination)
            || waitsForWifi(*job) || accountFor(*job) == Account::Starting
            || m_untrusted.contains(accountKey(job->itemId)) || m_pauses.contains(accountKey(job->itemId))
            || (job->wouldAsk && otherQuestions(*job))
            || (m_refusedBatches.contains(job->batch) && undecided(job->batch)))
            continue;
        const auto hold = m_holds.constFind(accountKey(job->itemId));
        if (hold == m_holds.cend())
            return job;
        const auto tried = m_jobs.value(hold->tried.isEmpty() ? QString() : hold->tried.last());
        if (hold->delayMs || (tried && !tried->stopped && tried->state != QStringLiteral("queued")))
            continue;
        const auto turn = hold->tried.indexOf(id);
        if (turn < 0)
            return job;
        if (!again || turn < longestAgo) {
            again = job;
            longestAgo = turn;
        }
    }
    return again;
}
void DownloadManager::waitForDrive(const QString& folder)
{
    if (m_missingDrives.contains(folder))
        return;
    // A selected mount can return at any time. Keep checking as long as
    // something waits. Only the TV USB fallback gives up after a minute.
    auto *timer = new QTimer(this);
    m_missingDrives.insert(folder, timer);
    connect(timer, &QTimer::timeout, this, [this, folder, timer, checks = 20]() mutable {
        const auto waiting = [this, &folder](const QString& id) {
            const auto job = m_jobs.value(id);
            return job && job->destination == folder;
        };
        const bool pending = std::any_of(m_queue.cbegin(), m_queue.cend(), waiting);
        if (pending && needsProbe(folder)) {
            refreshDrive(folder);
            return;
        }
        const bool away = pending && !driveConnected(folder);
        if (away && --checks > 0)
            return;
        timer->stop();
        timer->deleteLater();
        m_missingDrives.remove(folder);
        if (!away) {
            startQueued();
            return;
        }
        const QPointer<DownloadManager> guard(this);
        for (const auto& id : QStringList(m_queue)) {
            const auto job = m_jobs.value(id);
            if (job && job->destination == folder && pauseJob(job))
                job->error = driveNotice();
            if (!guard)
                return;
        }
        settle();
    });
    timer->start(3000);
}

void DownloadManager::startQueued(const QString& checkedFolder)
{
    if (m_startingQueued || !m_enabled)
        return;
    const QPointer<DownloadManager> guard(this);
    m_startingQueued = true;
    while (m_enabled) {
        // A question can stay open all night. It keeps no other download waiting.
        if (m_running.size() - m_asking.size() >= maximumActiveDownloads)
            break;
        const auto job = nextQueued();
        if (!job)
            break;
        if (needsProbe(job->destination) && checkedFolder != job->destination) {
            refreshDrive(job->destination);
            continue;
        }
        if (!driveConnected(job->destination)) {
            waitForDrive(job->destination);
            notifyChanged();
            if (!guard)
                return;
            continue;
        }
        m_queue.removeAll(job->id);
        if (job->readyToPublish) {
            job->stopped = true;
            publish(job, true);
            if (!guard)
                return;
            continue;
        }
        if (accountFor(*job) == Account::Gone) {
            finish(job, tr("Account unavailable. Sign in and try again."), true);
            if (!guard)
                return;
            continue;
        }
        if (const auto hold = m_holds.find(accountKey(job->itemId)); hold != m_holds.end())
            hold->tries(job->id);
        job->state = QStringLiteral("preparing");
        m_running.insert(job->id);
        job->wouldAsk = job->answerGone = false;
        const int generation = ++job->generation;
        job->attempts = 0;
        notifyChanged({ job });
        if (!guard)
            return;
        if (job->stopped || job->generation != generation)
            continue;
        prepare(job, generation)
            .then([] {},
                [guard, job, generation](const std::exception& error) {
                    if (!guard || job->stopped || job->generation != generation)
                        return;
                    const QString detail = QString::fromUtf8(error.what());
                    const auto family = UserErrorFormatter::classify(detail);
                    if (detail == QStringLiteral("download_cancelled")) {
                        guard->questionClosed(job);
                    } else if (guard->accountFor(*job) == Account::Starting
                        || detail == QStringLiteral("source_changed") || detail == QStringLiteral("source_removed")) {
                        // Its source restarted under it, as for an update or after signing in.
                        guard->requeue(job);
                        if (guard)
                            guard->startSoon();
                    } else if ((family == UserErrorFormatter::Family::Certificate
                                   || family == UserErrorFormatter::Family::Unreachable)
                        && guard->waitForCertificate(job, {})) {
                        return;
                    } else if (const auto *failure = dynamic_cast<const ProviderFailure *>(&error); serverBusy(detail)
                        || (failure && failure->webPage
                            && (detail == QStringLiteral("provider_error")
                                || detail.startsWith(QStringLiteral("invalid_"))))) {
                        guard->waitForConnection(job, true, failure ? failure->retryAfterMs : 0);
                    } else if (family == UserErrorFormatter::Family::Unreachable
                        || family == UserErrorFormatter::Family::Timeout) {
                        guard->waitForConnection(job);
                    } else {
                        if (choiceRefused(detail))
                            job->answer.clear(); // Try again asks again.
                        const QString sentence
                            = UserErrorFormatter::format(detail, UserErrorFormatter::Context::Download);
                        if (mayNotDownload(detail))
                            guard->refuse(job, sentence);
                        else
                            guard->finish(job, sentence, true);
                    }
                });
        if (!guard)
            return;
    }
    m_startingQueued = false;
}
void DownloadManager::savePictures(const std::shared_ptr<Job>& job, const MovieItem& item, const MovieItem& show)
{
    const auto owner = job->pictureId();
    const auto fetch = [&](QString id, QString tag, QString type, bool backdrop) {
        const auto path
            = picturePath(m_dataRoot, owner, backdrop ? QStringLiteral("backdrop") : QStringLiteral("poster"));
        if (id.isEmpty() || tag.isEmpty() || m_fetchingPictures.contains(path) || QFileInfo::exists(path))
            return;
        ArtworkSource::ImageRequest image { id, tag, type, backdrop ? 1280 : 480, 0, 0, QStringLiteral("jpeg"), 85 };
        const auto resource = m_sources->resolveImage(QUrl(m_sources->imageUrl(image)));
        if (!Http::validUrl(resource.url))
            return;
        m_fetchingPictures.insert(path);
        HomeNetwork::mayFetch(
            resource.url, this, [this, owner, path, backdrop, resource, width = image.maxWidth](bool may) {
                if (may)
                    savePicture(owner, path, backdrop, resource, width);
                else
                    m_fetchingPictures.remove(path);
            });
    };
    if (!show.posterTag.isEmpty() || !item.seriesPrimaryImageTag.isEmpty())
        fetch(item.seriesId, show.posterTag.isEmpty() ? item.seriesPrimaryImageTag : show.posterTag,
            QStringLiteral("Primary"), false);
    else if (!item.albumPrimaryImageTag.isEmpty())
        fetch(item.albumId, item.albumPrimaryImageTag, QStringLiteral("Primary"), false);
    else if (!item.posterTag.isEmpty())
        fetch(item.id, item.posterTag, QStringLiteral("Primary"), false);
    else
        fetch(item.id, item.thumbTag, QStringLiteral("Thumb"), false);
    const auto& background = show.backdropTag.isEmpty() ? item : show;
    fetch(background.backdropItemId.isEmpty() ? background.id : background.backdropItemId, background.backdropTag,
        QStringLiteral("Backdrop"), true);
}

void DownloadManager::savePicture(
    const QString& owner, const QString& path, bool backdrop, const ArtworkSource::ImageResource& resource, int width)
{
    auto *reply = m_network->get(artworkNetworkRequest(resource.url, resource.headers));
    Http::verifyRedirects(reply,
        resource.headers.isEmpty() && !resource.url.hasQuery() ? Http::Redirects::Public : Http::Redirects::SameOrigin);
    Http::abortAfter(reply, 15000);
    connect(reply, &QNetworkReply::readyRead, reply, [reply] {
        if (reply->bytesAvailable() > 8 * 1024 * 1024)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, owner, reply, path, backdrop, width] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            m_fetchingPictures.remove(path);
            return;
        }
        Async::runScoped(
            this, Async::deferred(Async::background([bytes = reply->readAll(), width] {
                return offlinePicture(bytes, width);
            })),
            [this, owner, path, backdrop](const QByteArray& bytes) {
                m_fetchingPictures.remove(path);
                if (bytes.isEmpty()
                    || !std::ranges::any_of(m_jobs, [&](const auto& row) { return row->pictureId() == owner; })
                    || !QDir().mkpath(QFileInfo(path).absolutePath()))
                    return;
                QSaveFile file(path);
                if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit()) {
                    m_libraryFilesSnapshotValid = false;
                    emit pictureReady(owner, path, backdrop);
                }
            },
            [this, path](const std::exception_ptr&) { m_fetchingPictures.remove(path); }, "save download picture");
    });
}

QCoro::Task<void> DownloadManager::prepare(std::shared_ptr<Job> job, int generation)
{
    const QPointer<DownloadManager> guard(this);
    const QPointer<SourceHub> sources(m_sources);
    if (!sources) {
        finish(job, tr("Account unavailable. Sign in and try again."), true);
        co_return;
    }
    const MovieItem item = co_await sources->fetchItemDetails(job->itemId, job->id);
    if (!guard || job->stopped || job->generation != generation)
        co_return;
    job->title = item.title;
    const auto previousContainer = job->metadata.value(QStringLiteral("container"));
    // Covered IDs known when the download started, or merged in while this
    // one prepared, outlive the details lookup: it names only this item.
    const QStringList coveredIds = withItem(
        job->itemId, job->metadata.value(QStringLiteral("coveredItemIds")).toStringList() + itemCoveredIds(item));
    const QString mediaFileId
        = item.mediaFileId.isEmpty() ? job->metadata.value(QStringLiteral("mediaFileId")).toString() : item.mediaFileId;
    const auto pictureId = job->pictureId();
    const auto previousYear = job->metadata.value(QStringLiteral("folderYear"));
    job->metadata = metadataOf(item);
    if (previousYear.isValid())
        job->metadata.insert(QStringLiteral("folderYear"), previousYear);
    job->metadata.insert(QStringLiteral("pictureId"), pictureId);
    const auto group = !item.seriesId.isEmpty() ? QStringLiteral("seriesId") : QStringLiteral("albumId");
    if (const auto shown = job->metadata.value(group); !shown.toString().isEmpty()) {
        const auto alike = [&](const Job& other) {
            return other.metadata.value(group) == shown && other.metadata.contains(QStringLiteral("pictureId"));
        };
        if (const auto other = indexed(Key::Group, shown.toString(), job->id, alike))
            job->metadata.insert(QStringLiteral("pictureId"), other->pictureId());
    }
    job->metadata.insert(QStringLiteral("mediaFileId"), mediaFileId);
    job->metadata.insert(QStringLiteral("coveredItemIds"), coveredIds);
    job->metadata.insert(QStringLiteral("container"), previousContainer);
    index(*job);
    // Only the details name the file when the item arrived alone, as from
    // search. Fold this job into one already holding that file.
    if (const auto existingJob = liveJobFor(coveredIds, mediaFileId, job->id)) {
        if (!discardPartial(job)) {
            finish(job, tr("Could not remove the unfinished download."), true);
            co_return;
        }
        mergeFile(*existingJob, coveredIds, mediaFileId);
        job->stopped = true;
        m_running.remove(job->id);
        ++job->generation;
        m_queue.removeAll(job->id);
        m_jobs.remove(job->id);
        m_indexed = false;
        if (!std::ranges::any_of(m_jobs, [&](const auto& row) { return row->pictureId() == job->pictureId(); }))
            removePictures(m_dataRoot, job->pictureId());
        m_order.removeAll(job->id);
        persist();
        notifyChanged();
        if (guard && !job->batch.isEmpty())
            announceBatch(*job);
        else if (guard)
            emit toastRequested(tr("This file is already in Downloads."), false);
        if (guard)
            startQueued();
        co_return;
    }
    notifyChanged({ job });
    if (!guard || job->stopped || job->generation != generation)
        co_return;
    if (!sources) {
        finish(job, tr("Account unavailable. Sign in and try again."), true);
        co_return;
    }
    const auto *source = sources->source(sources->accountOf(item.id));
    if (source && source->capabilities().testFlag(Provider::Segments)) {
        QVariantList markers;
        try {
            QTimer deadline;
            deadline.setSingleShot(true);
            connect(&deadline, &QTimer::timeout, &deadline, [guard, sources, job, generation] {
                if (guard && sources && !job->stopped && job->generation == generation)
                    sources->cancelDownloadNegotiation(job->itemId, job->id);
            });
            deadline.start(3000);
            const auto segments = co_await sources->playback()->fetchMediaSegments(item.id, job->id);
            for (const auto& segment : segments)
                markers.append(
                    QVariantMap { { QStringLiteral("id"), segment.id }, { QStringLiteral("type"), segment.type },
                        { QStringLiteral("startTicks"), QString::number(segment.startTicks) },
                        { QStringLiteral("endTicks"), QString::number(segment.endTicks) } });
        } catch (const std::exception&) {
            // Missing skip markers must not cost the viewer the file.
        }
        if (!guard || job->stopped || job->generation != generation)
            co_return;
        if (!sources) {
            finish(job, tr("Account unavailable. Sign in and try again."), true);
            co_return;
        }
        if (!markers.isEmpty())
            job->metadata.insert(QStringLiteral("segments"), markers);
    }
    // The episode year can be decades later than the show's premiere.
    if (item.itemType == QStringLiteral("Episode") && !item.seriesId.isEmpty() && !m_shows.contains(item.seriesId)) {
        MovieItem show;
        try {
            show = co_await sources->fetchItemDetails(item.seriesId, job->id);
        } catch (const std::exception&) {
            // A missing series record need not block the episode.
        }
        if (!guard || job->stopped || job->generation != generation)
            co_return;
        if (!sources) {
            finish(job, tr("Account unavailable. Sign in and try again."), true);
            co_return;
        }
        if (!show.id.isEmpty())
            m_shows.insert(item.seriesId, show);
    }
    const auto show = m_shows.value(item.seriesId);
    job->metadata.insert(QStringLiteral("seriesYear"), show.year);
    job->metadata.insert(QStringLiteral("seriesOverview"), show.overview);
    savePictures(job, item, show);
    const QString destination = job->destination;
    DownloadRequest request { job->itemId,
        job->option.value(QStringLiteral("mode")).toString() == QStringLiteral("transcoded"),
        job->option.value(QStringLiteral("maxBitrate")).toLongLong(),
        job->option.value(QStringLiteral("maxHeight")).toInt(), {}, false, false, {}, {}, {}, {} };
    if (item.mediaSources.size() == 1)
        request.variantId = item.mediaSources.front().id;
    request.firstVariant = !job->batch.isEmpty();
    request.answer = job->answer;
    if (request.answer.isEmpty())
        request.follow = m_batchAnswers.value(job->batch);
    request.ask = [guard, job, generation, followed = !(request.follow.isEmpty() && job->answer.isEmpty())] {
        return guard && !job->stopped && job->generation == generation && guard->mayAsk(job, followed);
    };
    QVariantMap only;
    if (!request.variantId.isEmpty())
        only.insert(QStringLiteral("variantId"), request.variantId);
    const auto choose = [job, only](const QVariantMap& answer) {
        job->chosen = only;
        job->chosen.insert(answer);
    };
    choose(job->answer);
    // What a part came from has to be known before another answer takes its place.
    if (!job->temporary.isEmpty() && job->partOf.isEmpty())
        job->partOf = choiceMark(job->chosen);
    request.answered = [guard, job, generation, choose](const QVariantMap& answer, bool lasting) {
        if (!guard || job->stopped || job->generation != generation)
            return;
        choose(answer);
        guard->answered(job, answer, lasting);
    };
    DownloadPlan plan;
    for (bool negotiated = false; !negotiated;) {
        try {
            job->planner = sources->source(sources->accountOf(job->itemId));
            plan = co_await sources->negotiateDownload(request, job->id);
            negotiated = true;
        } catch (const std::exception& error) {
            if (request.answer.isEmpty() || !choiceGone(QString::fromUtf8(error.what())))
                throw;
            request.answer.clear();
        }
        if (negotiated)
            break;
        if (!guard || job->stopped || job->generation != generation)
            co_return;
        if (!sources) {
            finish(job, tr("Account unavailable. Sign in and try again."), true);
            co_return;
        }
        job->answerGone = true;
        choose({});
    }
    if (!guard || job->stopped || job->generation != generation) {
        co_await release(sources, std::move(plan));
        co_return;
    }
    if (!sources) {
        finish(job, tr("Account unavailable. Sign in and try again."), true);
        co_return;
    }
    const QString suffix = QFileInfo(plan.url.path()).suffix().toLower();
    const bool conversion = plan.container == QStringLiteral("mp4") || plan.container == QStringLiteral("mkv");
    if ((request.transcode && !conversion) || !containers.contains(plan.container) || suffix == QStringLiteral("m3u8")
        || suffix == QStringLiteral("mpd") || !m_sources->downloadOriginAllowed(job->itemId, plan.url)
        || !plan.url.userInfo().isEmpty() || !plan.url.fragment().isEmpty()) {
        job->plan = std::move(plan);
        finish(job, tr("The provider did not offer an approved complete media file."), true);
        co_return;
    }
    while (needsProbe(destination)) {
        const auto revision = m_folderRevision.value(destination);
        const auto drive = co_await lookAtDrive(destination);
        if (!guard || job->stopped || job->generation != generation) {
            co_await release(sources, std::move(plan));
            co_return;
        }
        if (revision != m_folderRevision.value(destination))
            continue;
        if (drive.connected)
            break;
        m_away.insert(destination);
        job->plan = std::move(plan);
        waitForDrive(destination);
        requeue(job);
        if (guard)
            settle();
        co_return;
    }
    // Only one version was left, so there was nothing to ask.
    if (std::exchange(job->answerGone, false))
        job->answer.clear();
    job->wantedMs = plan.runtimeTicks > 0 ? plan.runtimeTicks / 10'000 : lengthOf(item, job->chosen);
    const QString choice = choiceMark(job->chosen);
    const bool otherChoice = !job->partOf.isEmpty() && job->partOf != choice;
    if (!job->temporary.isEmpty()) {
        if (job->path.isEmpty() || otherChoice
            || job->metadata.value(QStringLiteral("container")).toString() != plan.container) {
            job->plan = std::move(plan);
            if (!discardPartial(job)) {
                finish(job, tr("Could not remove the unfinished download."), true);
                co_return;
            }
            plan = std::move(job->plan);
        }
    }
    if (otherChoice)
        job->shortMs = -1;
    job->partOf = choice;
    job->metadata.insert(QStringLiteral("container"), plan.container);
    if (!job->temporary.isEmpty()) {
        transfer(job, std::move(plan));
        co_return;
    }
    int folderYear = show.year;
    if (!item.seriesId.isEmpty()) {
        const auto sameFolder = [&](const Job& other) {
            return other.metadata.value(QStringLiteral("seriesId")) == item.seriesId
                && other.metadata.contains(QStringLiteral("folderYear"))
                && (other.tree.isEmpty() ? other.destination : other.tree)
                == (job->tree.isEmpty() ? destination : job->tree);
        };
        if (const auto other = indexed(Key::Year, item.seriesId, {}, sameFolder))
            folderYear = other->metadata.value(QStringLiteral("folderYear")).toInt();
        job->metadata.insert(QStringLiteral("folderYear"), folderYear);
    }

    const bool android = AndroidDownloadStorage::isTree(QUrl(destination));
    if (android && job->tree.isEmpty())
        job->tree = destination;
    QString folder = android ? job->tree : destination;
    const auto failed = [&] {
        job->plan = std::move(plan);
        finish(job, tr("Spool can no longer write to the download folder. Choose it again."));
    };
    qsizetype windowsRootLength = -1;
#ifdef Q_OS_WIN
    windowsRootLength = destination.size();
#endif
    auto names = DownloadName::parts(item, request, folderYear, windowsRootLength);
    if (names.isEmpty()) {
        failed();
        co_return;
    }
    const QString stem = names.takeLast();
    // The previous removal can still be deleting the very folders we are about to reuse.
    while (m_cleaningFolders.contains(destination)) {
        co_await Async::deferred(m_cleaningFolders.value(destination));
        if (!guard || job->stopped || job->generation != generation) {
            co_await release(sources, std::move(plan));
            co_return;
        }
    }
    if (!driveConnected(destination)) {
        job->plan = std::move(plan);
        waitForDrive(destination);
        requeue(job);
        if (guard)
            settle();
        co_return;
    }
    if (!android && !makeDownloadPath(folder)) {
        failed();
        co_return;
    }
    for (const auto& name : names) {
        bool created = false;
        if (android) {
            const auto key = name + QLatin1Char('/');
            auto lookup = Async::background([tree = QUrl(folder), key] {
                // Two episodes can prepare the same season at once.
                static QMutex mutex;
                QMutexLocker lock(&mutex);
                const auto files = AndroidDownloadStorage::findFiles(tree, { key });
                const bool create = files.contains(key) && files.value(key).isEmpty();
                return std::pair { create ? AndroidDownloadStorage::createFile(tree, key) : files.value(key), create };
            });
            const auto result = co_await Async::deferred(std::move(lookup));
            if (!guard || job->stopped || job->generation != generation) {
                co_await release(sources, std::move(plan));
                co_return;
            }
            created = result.second;
            folder = result.first.toString(QUrl::FullyEncoded);
            if (folder.isEmpty()) {
                failed();
                co_return;
            }
        } else {
            folder = QDir(folder).filePath(name);
            if (!QFileInfo(folder).isDir() && !(created = QDir().mkdir(folder))) {
                failed();
                co_return;
            }
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
            if (created)
                shareDownload(QFileInfo(folder).absolutePath(), folder, true);
#endif
#if defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
            if (folder == QDir(destination).filePath(names.first()))
                excludeFromBackup(folder);
#endif
        }
        if (!job->createdFolders.contains(folder)
            && (created || indexed(Key::Folder, folder, {}, [&](const Job& other) {
                   return other.createdFolders.contains(folder);
               })))
            job->createdFolders.append(folder);
    }
    if (android)
        job->destination = folder;
    const qsizetype windowsFolderLength = windowsRootLength < 0 ? -1 : folder.size();
    const auto partialName = DownloadName::partial(job->id, windowsFolderLength);
    QString filename = stem + QLatin1Char('.') + plan.container;
    for (int attempt = 0;; ++attempt) {
        const auto path = android ? filename : QDir(folder).filePath(filename);
        const auto part = filename + QStringLiteral(".part");
        bool taken = false;
        if (android) {
            auto lookup = Async::background([tree = QUrl(folder), filename, part] {
                return AndroidDownloadStorage::findFiles(tree, { filename, part });
            });
            const auto files = co_await Async::deferred(std::move(lookup));
            if (!guard || job->stopped || job->generation != generation) {
                co_await release(sources, std::move(plan));
                co_return;
            }
            if (!files.contains(filename) || !files.contains(part)) {
                failed();
                co_return;
            }
            taken |= !files.value(filename).isEmpty() || !files.value(part).isEmpty();
        } else {
            // The part has this download's own name: one that is here was left by a crash.
            const QFileInfo finalFile(path);
            taken |= finalFile.exists() || finalFile.isSymLink()
                || QFileInfo(QDir(folder).filePath(partialName)).isSymLink();
        }
        taken |= bool(indexed(Key::Path, path.toCaseFolded(), job->id, [&](const Job& other) {
            return other.destination == job->destination && other.path.compare(path, Qt::CaseInsensitive) == 0;
        }));
        if (!taken)
            break;
        if (attempt) {
            failed();
            co_return;
        }
        filename = DownloadName::collision(stem, job->id, plan.container, windowsFolderLength);
    }
    if (android) {
        const QUrl document = AndroidDownloadStorage::createFile(QUrl(folder), filename + QStringLiteral(".part"));
        if (document.isEmpty()) {
            job->plan = std::move(plan);
            finish(job, tr("Could not create a file in the selected folder. Choose it again to restore access."));
            co_return;
        }
        // Another job may already have listed this folder. Reserve the name
        // before yielding to the rename check so it sees the collision.
        job->path = filename;
        job->temporary = document.toString(QUrl::FullyEncoded);
        index(*job);
        auto capability = Async::background([document] { return AndroidDownloadStorage::canRename(document); });
        const bool canRename = co_await Async::deferred(std::move(capability));
        if (!guard || job->stopped || job->generation != generation) {
            co_await release(sources, std::move(plan));
            co_return;
        }
        if (!canRename) {
            job->plan = std::move(plan);
            finish(job, tr("This folder can’t rename finished downloads. Choose another folder."));
            co_return;
        }
    } else {
        job->path = QDir(folder).filePath(filename);
        job->temporary = QDir(folder).filePath(partialName);
        index(*job);
    }
    const bool othersWaited = m_refusedBatches.remove(job->batch);
    transfer(job, std::move(plan));
    if (guard && othersWaited)
        startQueued();
}
QCoro::Task<void> DownloadManager::release(SourceHub *sources, DownloadPlan plan)
{
    try {
        if (sources && !plan.cleanup.isEmpty())
            co_await sources->releaseDownload(std::move(plan.cleanup));
    } catch (const std::exception&) {
        // Cleanup cannot change an already committed file or expose provider errors.
    }
}
void DownloadManager::transfer(const std::shared_ptr<Job>& job, DownloadPlan plan)
{
    job->plan = std::move(plan);
    if (job->plan.size >= 0)
        job->total = job->plan.size;
    job->headersChecked = false;
    job->responseEnd = -1;
    // Negotiation may have taken long enough for the viewer to unplug the drive.
    if (!driveConnected(job->destination) || usbDriveAway(job->path)) {
        const QPointer<DownloadManager> guard(this);
        waitForDrive(job->destination);
        requeue(job);
        if (guard)
            settle();
        return;
    }
    if (!job->temporary.startsWith(QStringLiteral("content://"))
        && !makeDownloadPath(QFileInfo(job->path).absolutePath())) {
        // A removable folder may only be unmounted: keep the part for a later resume.
        finish(job, tr("Spool can no longer write to the download folder. Choose it again."), true);
        return;
    }
    job->whole = false; // It is loaded again.
    // Check a known size before creating a part or truncating one on resume.
    const qint64 savedBytes = job->received;
    if (!checkSpace(job))
        return;
    const bool document = job->temporary.startsWith(QStringLiteral("content://"));
    if (!document)
        job->file.setFileName(job->temporary);
    if (!(document ? AndroidDownloadStorage::openFile(QUrl(job->temporary), job->file, QIODevice::ReadWrite)
                   : job->file.open(QIODevice::ReadWrite))) {
        finish(job, tr("Spool can no longer write to the download folder. Choose it again."), true);
        return;
    }
    if (document && (job->file.isSequential() || !job->file.seek(0))) {
        finish(job, tr("This folder couldn’t resume the download. Try again to restart it."));
        return;
    }
    // A card absent at startup may hold a different prefix from our last checkpoint.
    job->received = job->file.size();
    // All of it is here: Spool ended before the list said so.
    if (job->received > 0 && job->received == job->total) {
        job->prefix = job->file.read(256);
        checkWhole(job);
        return;
    }
    // Appending without a usable validator risks mixing different representations.
    if (job->received > 0 && job->etag.isEmpty() && job->lastModified.isEmpty()) {
        if (!job->file.resize(0)) {
            finish(job, tr("Could not restart the partial download."));
            return;
        }
        job->received = 0;
    }
    if (job->received == 0) {
        job->etag.clear();
        job->lastModified.clear();
    }
    job->resumeOffset = job->received;
    job->checkpoint = job->received;
    job->checked = false;
    job->prefix.clear();
    if (job->received > 0) {
        job->prefix = job->file.read(256);
        job->checked = job->prefix.size() >= 256;
    }
    if (!job->file.seek(job->received)) {
        finish(job, tr("Could not resume the partial download."), true);
        return;
    }
    if (job->received != savedBytes && !checkSpace(job))
        return;
    QNetworkRequest request(job->plan.url);
    if (!Http::validUrl(request.url())) {
        finish(job, tr("The provider returned an invalid download URL."));
        return;
    }
    Http::configure(request, 61000);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    for (auto it = job->plan.headers.cbegin(); it != job->plan.headers.cend(); ++it) {
        const auto name = it.key().toLatin1().toLower();
        const auto value = it.value().toString().toUtf8();
        if (!Http::validHeader(name, value) || name == "host" || name == "content-length"
            || name == "transfer-encoding") {
            finish(job, tr("The provider returned invalid request headers."));
            return;
        }
        request.setRawHeader(name, value);
    }
    // These headers are owned by the downloader, not the provider plan.
    request.setRawHeader("Accept-Encoding", "identity");
    request.setRawHeader("Range", {});
    request.setRawHeader("If-Range", {});
    if (job->resumeOffset > 0) {
        request.setRawHeader("Range", "bytes=" + QByteArray::number(job->resumeOffset) + '-');
        request.setRawHeader("If-Range", job->etag.isEmpty() ? job->lastModified : job->etag);
    }
    job->state = QStringLiteral("downloading");
    const QPointer<DownloadManager> guard(this);
    const int generation = job->generation;
    notifyChanged({ job });
    if (!guard || job->stopped || job->generation != generation)
        return;
    requestTransfer(job, request);
}
void DownloadManager::requestTransfer(const std::shared_ptr<Job>& job, const QNetworkRequest& request)
{
    const QPointer<DownloadManager> guard(this);
    // This may be a later try, and its account may have changed meanwhile.
    if (!job->planner || !m_sources || job->planner != m_sources->source(m_sources->accountOf(job->itemId))) {
        requeue(job);
        if (guard)
            startSoon();
        return;
    }
    const int generation = job->generation;
    // Until the list on disk names the part, and no version of the file unless
    // the part is of that one, Spool could end and lose or mix what arrives.
    // A list that names neither starts this part again, which may wait.
    const bool safe = job->resumeOffset > 0 || !job->versioned;
    if (!(safe && gather(*job)) && !persist()) {
        finish(job, m_problem, true);
        return;
    }
    if (m_busy) {
        QTimer::singleShot(200, this, [this, job, generation, request] {
            if (!job->stopped && job->generation == generation)
                requestTransfer(job, request);
        });
        return;
    }
    const QPointer<QNetworkReply> reply = m_network->get(request);
    if (!guard || job->stopped || job->generation != generation) {
        if (reply) {
            if (!reply->isFinished())
                reply->abort();
            reply->deleteLater();
        }
        return;
    }
    job->lastProgressMs = -1;
    job->reply = reply;
    reply->setReadBufferSize(64 * 1024);
    Http::watchDownloadStall(reply, 60000);
    if (m_sources)
        m_sources->holdSpeedTests(reply);
    // Downloads may be throttled by the server or storage. They can prove
    // the link is faster than a probe, never that it is slower.
    connect(reply, &QNetworkReply::downloadProgress, this,
        [this, job, reply, timer = QElapsedTimer(), start = qint64(0)](qint64 bytes, qint64) mutable {
            if (!timer.isValid()) {
                timer.start();
                start = bytes;
            } else if (m_sources && reply && job->reply == reply && timer.elapsed() >= 3000
                && bytes - start >= 512 * 1024) {
                m_sources->noteDownloadSpeed(job->itemId, reply->url(), (bytes - start) * 8000 / timer.elapsed());
                timer.restart();
                start = bytes;
            }
        });
    connect(reply, &QNetworkReply::readyRead, this, [this, job, reply, discarded = qint64(0)]() mutable {
        const int status = Http::status(reply);
        if (status == 200 || status == 206)
            consume(job);
        else
            Http::discardErrorBody(reply, discarded);
    });
    connect(reply, &QNetworkReply::finished, this, [this, job, generation, reply] {
        if (!job->stopped && job->generation == generation && reply && job->reply == reply)
            transferEnded(job);
    });
}
void DownloadManager::transferEnded(const std::shared_ptr<Job>& job)
{
    const QPointer<DownloadManager> guard(this);
    const QPointer<QNetworkReply> reply = job->reply;
    const int generation = job->generation;
    const int status = Http::status(reply);
    if (status == 416 && job->resumeOffset > 0) {
        // An unsatisfied range may be stale, even for a complete-looking part.
        // Retry from zero before publishing any bytes.
        startOver(job);
        return;
    }
    if ((status == 200 || status == 206) && reply->isOpen() && reply->bytesAvailable() > 0)
        consume(job);
    // While the drive is looked at, some of it still waits to be written.
    if (!guard || !reply || job->reply != reply || job->stopped || job->generation != generation || job->measuring)
        return;
    // Only replay requests with no stored payload. Resumes renegotiate and validate the range.
    if (const auto retry = job->received == 0 ? Http::retryDelay(reply, job->attempts) : std::nullopt) {
        ++job->attempts;
        const QNetworkRequest request = reply->request();
        job->reply.clear();
        reply->deleteLater();
        job->total = job->plan.size;
        auto *timer = new QTimer(this);
        timer->setObjectName(QStringLiteral("retry"));
        job->retryTimer = timer;
        timer->setSingleShot(true);
        connect(timer, &QTimer::timeout, this, [this, job, generation, request, timer] {
            job->retryTimer.clear();
            timer->deleteLater();
            if (!job->stopped && job->generation == generation)
                requestTransfer(job, request);
        });
        timer->start(*retry);
        return;
    }
    // Its address may only be old. If not, its source is refused as well.
    if (status == 401 && (accountFor(*job) == Account::Starting || !std::exchange(job->refused, true))) {
        requeue(job);
        if (guard)
            startSoon();
    } else if (status == 401 || status == 403)
        finish(job,
            UserErrorFormatter::format(QStringLiteral("http_%1").arg(status), UserErrorFormatter::Context::Download),
            job->received > 0);
    else if (reply->error() == QNetworkReply::SslHandshakeFailedError) {
        if (!waitForCertificate(job, reply->url()))
            finish(job, untrustedNotice(), job->received > 0);
    } else if (status == 408 || status == 429 || status == 502 || status == 503 || status == 504)
        waitForConnection(job, true, Http::retryAfter(reply).value_or(0));
    else if (status == 0 && reply->error() != QNetworkReply::NoError)
        waitForConnection(job);
    else if (status != 0 && status != 200 && status != 206)
        finish(job, tr("The server did not return a complete media file."), job->received > 0);
    // Qt can report a clean close even when the promised bytes have not all arrived.
    else if (reply->error() != QNetworkReply::NoError || (job->headersChecked && job->received < job->total))
        connectionBroke(job);
    else if (!job->headersChecked || job->received <= 0 || (job->total >= 0 && job->received != job->total)
        || (job->plan.size > 0 && job->received != job->plan.size)
        || (job->responseEnd >= 0 && job->received != job->responseEnd + 1))
        finish(job, tr("The server returned an incomplete file. Resume to try again."), job->received > 0);
    // The last buffered bytes can be the first write to hit ENOSPC.
    else if (!job->file.flush())
        writeFailed(job);
    else if (job->total < 0)
        checkLength(job);
    else
        finish(job);
}
void DownloadManager::checkWhole(const std::shared_ptr<Job>& job)
{
    const QPointer<DownloadManager> guard(this);
    lengthOf(job->temporary).then([guard, job, generation = job->generation](const MediaLength& length) {
        if (!guard || job->stopped || job->generation != generation)
            return;
        if (!length.broken && !job->wrongContainer()) {
            guard->finish(job);
            return;
        }
        const bool emptied = job->file.resize(0);
        job->file.close();
        if (!emptied) {
            guard->finish(job, tr("Could not restart the partial download."));
            return;
        }
        auto plan = std::move(job->plan);
        guard->transfer(job, std::move(plan));
    });
}
void DownloadManager::checkLength(const std::shared_ptr<Job>& job)
{
    const QPointer<DownloadManager> guard(this);
    lengthOf(job->temporary).then([guard, job, generation = job->generation](const MediaLength& length) {
        if (!guard || job->stopped || job->generation != generation)
            return;
        // A file that ends where either its own header or the library says is
        // whole. A header alone may promise too much.
        qint64 wanted = job->wantedMs;
        if (length.promisedMs > 0 && (wanted > 0 || length.broken))
            wanted = wanted > 0 ? std::min(wanted, length.promisedMs) : length.promisedMs;
        const bool isShort = clearlyShorter(length.reachedMs, wanted);
        // Twice the same end is the end: then the library is wrong, or there is
        // no more to be had. A file with a piece missing stays broken.
        const bool again = job->shortMs >= 0 && std::abs(job->shortMs - length.reachedMs) <= 2000;
        if (!length.broken && (again || !isShort)) {
            job->shortMs = -1;
            guard->finish(job);
            return;
        }
        if (!length.broken)
            job->shortMs = length.reachedMs;
        job->whole = !length.broken;
        guard->finish(job,
            isShort && length.reachedMs >= 60'000 ? tr("Incomplete: the server sent only %1 of %2 minutes. Try again.")
                                                        .arg(length.reachedMs / 60'000)
                                                        .arg((wanted + 30'000) / 60'000)
                                                  : tr("The server did not return a complete media file."),
            job->whole);
    });
}
void DownloadManager::startOver(const std::shared_ptr<Job>& job)
{
    if (const auto reply = job->reply) {
        job->reply.clear();
        disconnect(reply, nullptr, this, nullptr);
        if (!reply->isFinished())
            reply->abort();
        reply->deleteLater();
    }
    if (!job->file.resize(0)) {
        finish(job, tr("Could not restart the partial download."));
        return;
    }
    job->file.close();
    job->received = 0;
    transfer(job, std::move(job->plan));
}
void DownloadManager::consume(const std::shared_ptr<Job>& job)
{
    if (job->stopped || !job->reply || job->measuring)
        return;
    if (!job->headersChecked) {
        const int status = Http::status(job->reply);
        bool otherVersion = false;
        const auto mime = job->reply->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
        const auto encoding = job->reply->rawHeader("Content-Encoding").toLower();
        if ((!encoding.isEmpty() && encoding != "identity") || mime.contains(QStringLiteral("mpegurl"))
            || mime.contains(QStringLiteral("dash+xml")) || mime.startsWith(QStringLiteral("text/"))
            || mime.contains(QStringLiteral("json"))) {
            finish(job, tr("The server did not return a complete media file."), job->received > 0);
            return;
        }
        const QByteArray etag = job->reply->rawHeader("ETag");
        const QByteArray modified = job->reply->rawHeader("Last-Modified");
        const auto length = job->reply->header(QNetworkRequest::ContentLengthHeader);
        if (status == 206) {
            static const QRegularExpression pattern(QStringLiteral("^bytes ([0-9]+)-([0-9]+)/([0-9]+)$"));
            const auto range = pattern.match(QString::fromLatin1(job->reply->rawHeader("Content-Range")));
            bool startOk = false, endOk = false, totalOk = false;
            const qint64 start = range.captured(1).toLongLong(&startOk);
            const qint64 end = range.captured(2).toLongLong(&endOk);
            const qint64 total = range.captured(3).toLongLong(&totalOk);
            if (!range.hasMatch() || !startOk || !endOk || !totalOk || start != job->resumeOffset || end < start
                || end >= total || (length.isValid() && length.toLongLong() != end - start + 1)
                || (!job->etag.isEmpty() && !etag.isEmpty() && job->etag != etag)
                || (job->etag.isEmpty() && !job->lastModified.isEmpty() && !modified.isEmpty()
                    && job->lastModified != modified)) {
                finish(job, tr("The server returned an invalid resume range. Try again."), true);
                return;
            }
            job->total = total;
            job->responseEnd = end;
        } else {
            otherVersion = job->resumeOffset > 0;
            // If-Range mismatch or ignored Range: discard the old representation
            // before consuming a single byte of the new response.
            if (job->received > 0 && (!job->file.resize(0) || !job->file.seek(0))) {
                finish(job, tr("Could not restart the partial download."));
                return;
            }
            job->received = 0;
            job->resumeOffset = 0;
            job->checkpoint = 0;
            job->checked = false;
            job->prefix.clear();
            job->total = length.isValid() ? length.toLongLong() : job->plan.size;
        }
        // Weak ETags cannot be used in If-Range.
        // A 206 may omit validators; If-Range still validated the stored one.
        if (status == 200 || !etag.isEmpty())
            job->etag = etag.startsWith("W/") ? QByteArray {} : etag;
        if (status == 200 || !modified.isEmpty())
            job->lastModified = modified;
        job->headersChecked = true;
        job->refused = job->behind = false;
        connected(*job);
        if (!checkSpace(job))
            return;
        if (!(!otherVersion && gather(*job)) && !persist()) {
            finish(job, m_problem, true);
            return;
        }
        // The list on disk still names the version that was dropped.
        if (m_busy && otherVersion) {
            startOver(job);
            return;
        }
    }
    char buffer[64 * 1024];
    while (job->reply->bytesAvailable() > 0) {
        const qint64 count = job->reply->read(buffer, sizeof(buffer));
        if (count <= 0)
            break;
        // Detect disguised playlists before publishing any file as offline media.
        if (!job->checked) {
            job->prefix.append(buffer, static_cast<int>(std::min<qint64>(count, 256 - job->prefix.size())));
            const auto prefix = job->prefix.trimmed();
            if (prefix.startsWith("#EXTM3U") || prefix.startsWith("<?xml") || prefix.startsWith("<MPD")
                || prefix.startsWith("<!DOCTYPE") || prefix.startsWith("<html")) {
                finish(job, tr("Playlists cannot be saved as complete media files."));
                return;
            }
            if (job->prefix.size() >= 8 && job->wrongContainer()) {
                finish(job, tr("The provider did not offer an approved complete media file."));
                return;
            }
            job->checked = job->prefix.size() >= 256;
        }
        // A conversion may have no Content-Length. Stop before FAT rejects
        // the first write across its limit, while the reason is unambiguous.
        if (job->volume.tooLarge(job->received + count)) {
            finish(job, tr("FAT32 can only store files smaller than 4 GB. Choose another drive."));
            return;
        }
        // A full volume may accept a short write before reporting ENOSPC.
        qint64 written = 0;
        while (written < count) {
            const auto bytes = job->file.write(buffer + written, count - written);
            if (bytes <= 0) {
                writeFailed(job);
                return;
            }
            written += bytes;
            job->received += bytes;
            job->lastProgressMs = QDeadlineTimer::current().deadline();
        }
        if ((job->total >= 0 && job->received > job->total)
            || (job->responseEnd >= 0 && job->received > job->responseEnd + 1)) {
            finish(job, tr("The server returned more data than expected."));
            return;
        }
    }
    // Hand buffered bytes to the OS periodically. The ledger already holds the
    // validators and restore takes the offset from the part's length, so it is
    // not rewritten (and fsynced on the GUI thread) for progress.
    if (job->received - job->checkpoint >= 4 * 1024 * 1024) {
        if (!job->file.flush()) {
            writeFailed(job);
            return;
        }
        job->checkpoint = job->received;
        measureRoom(job);
    }
    reportProgress();
}
std::optional<DownloadManager::Transfer> DownloadManager::activeTransfer(int *waiting) const
{
    if (waiting)
        *waiting = 0;
    // Keep the last progress visible across the handoff to the next file,
    // including the move into its final folder and a short, scheduled retry.
    const auto progress = [&](const Job& job) {
        return Transfer { labelOf(job.title, job.metadata), job.received, job.total, m_queue.size() };
    };
    for (const auto& id : m_running) {
        const auto job = m_jobs.value(id);
        if (job && !m_asking.contains(id))
            return m_lastTransfer = progress(*job);
    }
    const auto keep = [&](const Job& job) {
        if (!m_lastTransfer)
            m_lastTransfer = progress(job);
        m_lastTransfer->waiting = m_queue.size();
        return m_lastTransfer;
    };
    for (const auto& job : m_jobs) {
        if (job->publishing())
            return keep(*job);
    }
    for (const auto& id : m_queue) {
        const auto job = m_jobs.value(id);
        if (!job || job->wouldAsk || accountFor(*job) != Account::Ready
            || (m_refusedBatches.contains(job->batch) && undecided(job->batch)))
            continue;
        const auto wait = waitingFor(*job);
        if (wait.isEmpty())
            return keep(*job);
        if (waiting)
            ++*waiting;
        if (wait != QStringLiteral("server") && wait != QStringLiteral("network"))
            continue;
        const auto account = accountKey(job->itemId);
        const auto pause = m_pauses.value(account);
        const auto hold = m_holds.constFind(account);
        if ((!pause || pause->interval() < 60000) && (hold == m_holds.cend() || hold->delayMs < 60000))
            return keep(*job);
    }
    m_lastTransfer.reset();
    return std::nullopt;
}
qint64 DownloadManager::lastTransferProgressMs() const
{
    qint64 last = -1;
    for (const auto& job : m_jobs) {
        if (!job->stopped && job->reply && !job->reply->isFinished())
            last = std::max(last, job->lastProgressMs);
    }
    return last;
}

void DownloadManager::notifyChanged()
{
    // QML bindings run before any connection to changed(), so what they read
    // has to be new before the signal is sent.
    const QPointer<DownloadManager> guard(this);
    updateMarks();
    if (guard)
        announceChange();
}
void DownloadManager::notifyChanged(const QList<std::shared_ptr<Job>>& jobs)
{
    const QPointer<DownloadManager> guard(this);
    updateMarks(jobs);
    if (guard)
        announceChange();
}
void DownloadManager::announceChange()
{
    m_progressTimer->stop();
    m_jobsSnapshotValid = false;
    m_libraryFilesSnapshotValid = false;
    emit changed();
}
void DownloadManager::reportProgress()
{
    m_jobsSnapshotValid = false;
    if (!m_progressTimer->isActive())
        m_progressTimer->start();
}
QString DownloadManager::markFor(const QString& itemId) const
{
    const auto mark = m_marks.constFind(itemId);
    return mark == m_marks.cend() ? QString() : *mark ? QStringLiteral("done") : QStringLiteral("busy");
}
void DownloadManager::updateMarks(const QList<std::shared_ptr<Job>>& jobs)
{
    bool changed = false;
    for (const auto& job : jobs) {
        const auto ids = withItem(job->itemId, job->metadata.value(QStringLiteral("coveredItemIds")).toStringList());
        if (job->removing || job->unavailable || !isLiveState(job->state)) {
            // Another download may still hold one of its items.
            if (std::ranges::any_of(ids, [&](const auto& id) { return m_marks.contains(id); }))
                return updateMarks();
            continue;
        }
        const bool done = job->state == QStringLiteral("complete");
        for (const auto& id : ids) {
            const auto mark = m_marks.constFind(id);
            if (mark != m_marks.cend() && *mark == done)
                continue;
            m_marks.insert(id, done);
            changed = true;
        }
    }
    if (!changed)
        return;
    ++m_marksRevision;
    emit marksChanged();
}
void DownloadManager::updateMarks()
{
    QHash<QString, bool> marks;
    for (const auto& job : std::as_const(m_jobs)) {
        const bool done = job->state == QStringLiteral("complete");
        if (job->removing || job->unavailable || !isLiveState(job->state))
            continue;
        marks.insert(job->itemId, done);
        for (const QString& id : job->metadata.value(QStringLiteral("coveredItemIds")).toStringList())
            marks.insert(id, done);
    }
    if (marks == m_marks)
        return;
    m_marks = std::move(marks);
    ++m_marksRevision;
    emit marksChanged();
}
DownloadVolume DownloadManager::volumeOf(const QString& folder, VolumeLookup lookup)
{
    if (lookup)
        return lookup(folder);
    const QStorageInfo drive(folder);
    DownloadVolume volume { true, drive.fileSystemType() };
    volume.mountPoint = drive.rootPath();
    volume.available = drive.isValid() && drive.isReady() ? drive.bytesAvailable() : -1;
    return volume;
}
void DownloadManager::measureRoom(const std::shared_ptr<Job>& job)
{
    if (job->temporary.startsWith(QStringLiteral("content://")))
        return;
    job->measuring = true;
    auto measured = Async::driveTask(
        [folder = QFileInfo(job->temporary).absolutePath(), lookup = m_volume] { return volumeOf(folder, lookup); });
    const QPointer<DownloadManager> guard(this);
    Async::deferred(std::move(measured)).then([guard, job, generation = job->generation](const DownloadVolume& volume) {
        if (!guard || job->stopped || job->generation != generation)
            return;
        job->measuring = false;
        if (!guard->hasRoom(job, volume, true))
            return;
        if (job->reply && job->reply->isFinished())
            guard->transferEnded(job);
        else
            guard->consume(job);
    });
}
bool DownloadManager::checkSpace(const std::shared_ptr<Job>& job)
{
    return job->temporary.startsWith(QStringLiteral("content://"))
        || hasRoom(job, volumeOf(QFileInfo(job->temporary).absolutePath(), m_volume));
}
bool DownloadManager::hasRoom(const std::shared_ptr<Job>& job, const DownloadVolume& volume, bool underWay)
{
    const auto folder = QFileInfo(job->temporary).absolutePath();
    job->volume = volume;
    if (job->total > 0 && job->volume.tooLarge(job->total)) {
        finish(job, tr("FAT32 can only store files smaller than 4 GB. Choose another drive."),
            !job->file.isOpen() || job->received > 0);
        return false;
    }
    // Leave the low-storage reserve free: on webOS and Android the download
    // folder shares a volume with accounts and settings.
    const qint64 needed = std::max<qint64>(0, job->total - job->received);
    const qint64 available = freeOn(folder, job->volume);
    if (available < 0)
        return true;
    // What runs beside it on this drive is still going to take its part.
    job->drive = driveOf(folder, job->volume);
    const qint64 promised = promisedOn(job->drive, *job);
    const qint64 left = std::max<qint64>(0, available - StorageSpace::LowThresholdBytes - promised);
    // Without a size only a drive that is full already is known not to do.
    if (job->total > 0 ? left >= needed : available - promised >= StorageSpace::LowThresholdBytes)
        return true;
    // What has no size grew into the room that this one was given.
    if (underWay && job->total > 0) {
        for (const auto& id : std::as_const(m_running)) {
            const auto other = m_jobs.value(id);
            if (!other || other->total > 0 || other->received <= 0 || other->drive != job->drive)
                continue;
            const QPointer<DownloadManager> guard(this);
            const int generation = job->generation;
            stopForSpace(other, tr("Not enough space in the download folder."));
            // Its part may be gone, so there is another answer now.
            if (guard && !job->stopped && job->generation == generation)
                measureRoom(job);
            return false;
        }
    }
    stopForSpace(job,
        job->total <= 0    ? tr("Not enough space in the download folder.")
            : promised > 0 ? tr("Not enough space: needs %1, %2 left beside the other downloads.")
                                 .arg(byteSizeLabel(needed), byteSizeLabel(left))
                           : tr("Not enough space: needs %1, %2 free.").arg(byteSizeLabel(needed), byteSizeLabel(left)),
        job->total > 0);
    return false;
}
qint64 DownloadManager::promisedOn(const QString& drive, const Job& except) const
{
    qint64 bytes = 0;
    for (const auto& id : m_running) {
        const auto job = m_jobs.value(id);
        if (job && id != except.id && job->drive == drive && job->total > 0)
            bytes += std::max<qint64>(0, job->total - job->received);
    }
    return bytes;
}
void DownloadManager::stopForSpace(const std::shared_ptr<Job>& job, const QString& reason, bool sized)
{
    const QPointer<DownloadManager> guard(this);
    const auto pauseForSpace = [&](const std::shared_ptr<Job>& waiting) {
        if (!pauseJob(waiting))
            return;
        waiting->error = reason;
        if (sized)
            m_noSpace.insert(waiting->id);
        // It starts at the beginning anyway, and another download can use the room.
        if (startsOver(*waiting))
            discardPartial(waiting);
    };
    endHold(*job);
    pauseForSpace(job);
    // Nobody knows how large a conversion gets or how much room an Android
    // folder has. Such downloads would fail there one after the other.
    if (!sized) {
        const auto folderOf = [](const Job& other) { return other.tree.isEmpty() ? other.destination : other.tree; };
        const QString folder = folderOf(*job);
        const bool document = AndroidDownloadStorage::isTree(QUrl(folder));
        for (const QString& id : QStringList(m_queue)) {
            if (!guard)
                return;
            const auto other = m_jobs.value(id);
            if (other && folderOf(*other) == folder && (document || (other->total <= 0 && converted(*other))))
                pauseForSpace(other);
        }
    }
    if (!guard)
        return;
    // A long queue would say the same for every title.
    if (!m_fullFolders.contains(job->destination)) {
        m_fullFolders.insert(job->destination);
        emit toastRequested(tr("Not enough space for %1. It is paused.").arg(labelOf(job->title, job->metadata)), true);
    }
    if (guard)
        settle();
}
void DownloadManager::lookForRoom()
{
    m_roomTimer->stop();
    QHash<QString, QString> folders;
    for (const auto& id : std::as_const(m_noSpace)) {
        const auto job = m_jobs.value(id);
        if (job && !elsewhere(*job))
            folders.insert(job->destination,
                job->temporary.isEmpty() ? job->destination : QFileInfo(job->temporary).absolutePath());
    }
    // What was just freed may be too late for the look that is under way.
    m_lookForRoomAgain = m_lookingForRoom;
    if (folders.isEmpty() || m_lookingForRoom)
        return;
    m_lookingForRoom = true;
    struct Room {
        QString drive;
        qint64 available = -1;
    };
    auto looking = Async::driveTask([folders, lookup = m_volume] {
        QHash<QString, Room> rooms;
        for (auto it = folders.cbegin(); it != folders.cend(); ++it) {
            const auto volume = lookup ? lookup(it.value()) : DownloadVolume {};
            if (volume.connected && QFileInfo(it.value()).isDir())
                rooms.insert(it.key(), { driveOf(it.value(), volume), freeOn(it.value(), volume) });
        }
        return rooms;
    });
    const QPointer<DownloadManager> guard(this);
    Async::deferred(std::move(looking)).then([guard](const QHash<QString, Room>& rooms) {
        if (!guard)
            return;
        guard->m_lookingForRoom = false;
        if (guard->m_lookForRoomAgain) {
            guard->lookForRoom();
            return;
        }
        QHash<QString, qint64> claimed;
        QList<std::shared_ptr<Job>> fitting;
        bool waiting = false;
        for (const auto& id : std::as_const(guard->m_order)) {
            const auto job = guard->m_jobs.value(id);
            if (!guard->m_noSpace.contains(id))
                continue;
            const Room room = rooms.value(job->destination);
            const qint64 needed = std::max<qint64>(0, job->total - job->received);
            qint64& taken = claimed[room.drive];
            if (room.available - StorageSpace::LowThresholdBytes - guard->promisedOn(room.drive, *job) - taken
                >= needed) {
                taken += needed;
                fitting.append(job);
            } else {
                waiting = true;
            }
        }
        // Room can also be made outside Spool.
        if (waiting && !guard->m_background)
            guard->m_roomTimer->start(roomIntervalMs);
        if (!fitting.isEmpty())
            guard->resumeJobs(fitting);
    });
}
void DownloadManager::writeFailed(const std::shared_ptr<Job>& job)
{
    const auto folder = QFileInfo(job->temporary).absolutePath();
    const bool document = job->temporary.startsWith(QStringLiteral("content://"));
    const auto volume = document ? DownloadVolume {} : volumeOf(folder, m_volume);
    const qint64 available = document ? -1 : freeOn(folder, volume);
    // It goes on by itself only if the drive says when there is room again.
    const bool sized = job->total > 0 && available >= 0
        && available - StorageSpace::LowThresholdBytes - promisedOn(driveOf(folder, volume), *job)
            < job->total - job->received;
    // Qt reports ENOSPC on the open descriptor even if the document
    // provider does not publish a free space estimate.
    if (job->file.error() == QFileDevice::ResourceError || sized
        || (available >= 0 && available < StorageSpace::LowThresholdBytes))
        stopForSpace(job, tr("Not enough space in the download folder."), sized);
    else
        finish(job, tr("Spool can no longer write to the download folder. Choose it again."), true);
}
void DownloadManager::stop(const std::shared_ptr<Job>& job)
{
    job->stopped = true;
    job->measuring = false;
    ++job->generation;
    m_running.remove(job->id);
    m_asking.remove(job->id);
    m_queue.removeAll(job->id);
    if (auto *timer = job->retryTimer.data()) {
        job->retryTimer.clear();
        timer->stop();
        timer->deleteLater();
    }
    const QPointer<DownloadManager> guard(this);
    if (const auto reply = job->reply) {
        job->reply.clear();
        disconnect(reply, nullptr, this, nullptr);
        if (!reply->isFinished())
            reply->abort();
        if (reply)
            reply->deleteLater();
    }
    if (guard && m_sources && job->state == QStringLiteral("preparing"))
        m_sources->cancelDownloadNegotiation(job->itemId, job->id);
}
bool DownloadManager::discardPartial(const std::shared_ptr<Job>& job)
{
    job->file.close();
    if (!job->temporary.isEmpty()
        && ((m_mounts.contains(job->destination) && !driveConnected(job->destination))
            || !removeDownloadFile(job->temporary, job->destination, m_storage)))
        return false;
    job->temporary.clear();
    job->restored = false;
    job->whole = false;
    job->readyToPublish = false;
    job->received = 0;
    job->etag.clear();
    job->lastModified.clear();
    return true;
}
void DownloadManager::finish(const std::shared_ptr<Job>& job, const QString& error, bool keepPartial)
{
    if (job->stopped)
        return;
    const QPointer<DownloadManager> guard(this);
    // However it ended, its server was there to say so.
    endHold(*job);
    job->anyNetwork = false;
    job->error = error;
    stop(job);
    if (!guard)
        return;
    if (job->error.isEmpty() && !job->temporary.isEmpty()) {
        if (job->wrongContainer())
            job->error = tr("The provider did not offer an approved complete media file.");
        job->file.close();
        if (job->file.error() != QFileDevice::NoError && job->error.isEmpty())
            job->error = tr("Could not close the downloaded media file safely.");
        if (job->error.isEmpty()) {
            job->readyToPublish = true;
            publish(job);
            startQueued();
            return;
        }
    } else {
        job->file.close();
    }
    if (!keepPartial && !job->temporary.isEmpty() && !discardPartial(job)) {
        // If deletion was denied, never append to data we meant to discard.
        job->etag.clear();
        job->lastModified.clear();
    }
    reportFinished(job);
}

bool DownloadManager::undecided(const QString& batch, const QString& except) const
{
    return std::ranges::any_of(m_running, [&](const auto& id) {
        const auto job = m_jobs.value(id);
        return job && id != except && job->batch == batch && job->temporary.isEmpty() && !m_asking.contains(id);
    });
}
void DownloadManager::refuse(const std::shared_ptr<Job>& job, const QString& error)
{
    const auto beside = [&](const auto& other) { return other != job && other->batch == job->batch; };
    // Something on its way or here was allowed, and so was what only lacks a choice.
    const bool allowed = std::ranges::any_of(m_jobs, [&](const auto& other) {
        return beside(other)
            && (other->state == QStringLiteral("complete") || !other->temporary.isEmpty()
                || m_asking.contains(other->id));
    });
    // One that asked at the same time may still be allowed. The rest waits for its answer.
    if (!job->batch.isEmpty() && !allowed && undecided(job->batch, job->id)) {
        m_refusedBatches.insert(job->batch);
    } else if (!job->batch.isEmpty() && !allowed) {
        m_refusedBatches.remove(job->batch);
        const QPointer<DownloadManager> guard(this);
        for (const QString& id : QStringList(m_queue)) {
            const auto other = m_jobs.value(id);
            if (!other || !beside(other))
                continue;
            stop(other);
            if (!guard)
                return;
            other->anyNetwork = false;
            other->state = QStringLiteral("failed");
            other->error = error;
        }
    }
    finish(job, error, true);
}

bool DownloadManager::gather(const Job& job, bool untilPublished)
{
    if (job.batch.isEmpty() || !m_problem.isEmpty()
        || (m_queue.isEmpty() && std::ranges::none_of(m_jobs, [&](const auto& other) {
               return other->id != job.id && (!other->stopped || (untilPublished && other->publishing()));
           })))
        return false;
    if (!m_saveTimer->isActive())
        m_saveTimer->start(gatheredSaveMs);
    return true;
}

void DownloadManager::flush()
{
    m_saveTimer->stop();
    if (m_finishedParts.isEmpty() && list() == m_saved)
        return;
    // A failed read is just as much a barrier to a rename as a failed write.
    if (!persist()) {
        const bool locked = !lockedNotice().isEmpty();
        for (const auto& part : std::as_const(m_finishedParts)) {
            const auto& job = part.job;
            if (!job->publishing() || (!locked && part.savesLeft > 0))
                continue;
            job->state = QStringLiteral("failed");
            job->error = m_problem;
            release(m_sources, std::move(job->plan)).then([] { });
        }
        if (!m_finishedParts.isEmpty())
            notifyChanged();
        return;
    }
    if (m_busy)
        return;
    for (const auto& part : std::exchange(m_finishedParts, {})) {
        // Saving recovered, possibly after the song already offered Retry.
        part.job->state = QStringLiteral("downloading");
        part.job->error.clear();
        moveIntoPlace(part.job, part.attempt, part.retry);
    }
}

void DownloadManager::publish(const std::shared_ptr<Job>& job, bool retry)
{
    if (!m_owner || m_jobs.value(job->id) != job)
        return;
    job->state = QStringLiteral("downloading");
    job->error.clear();
    // Only a list that names both the part and the file finds it again after a crash.
    m_finishedParts.append({ job, 0, retry });
    if (retry || !gather(*job))
        flush();
}

void DownloadManager::moveIntoPlace(const std::shared_ptr<Job>& job, int attempt, bool retry)
{
    if (!m_owner || m_jobs.value(job->id) != job)
        return;
    // QFile::rename can fall back to copying the entire movie. Ask the file
    // engine for the native, non-overwriting move only. A scanner may still
    // have the part open immediately after we close it.
    struct Result {
        QString published;
        bool restart = false;
        bool collision = false;
        QDateTime modified = {};
    };
    auto move = Async::driveTask(
        [part = job->temporary, path = job->path, bytes = job->received, folder = job->destination, storage = m_storage,
            lookup = m_findDocuments, check = job->restored || retry || attempt > 0]() -> Result {
            if (part.startsWith(QStringLiteral("content://"))) {
                // A provider may have renamed it and lost the answer, or returned a new URI.
                if (check || !lookup) {
                    const auto files = lookup ? lookup(QUrl(folder), { path })
                                              : AndroidDownloadStorage::findFiles(QUrl(folder), { path, part });
                    if (!files.value(path).isEmpty()) {
                        if (!files.value(part).isEmpty() && files.value(part) != files.value(path))
                            return { {}, false, true };
                        return { files.value(path).toString(QUrl::FullyEncoded) };
                    }
                    if (!files.contains(path))
                        return {};
                }
                // A document's metadata can omit its length. Check the actual
                // descriptor, as on resume, before trusting the finished marker.
                QFile file;
                if (!AndroidDownloadStorage::openFile(QUrl(part), file, QIODevice::ReadOnly))
                    return { {}, fileIsGone(part, folder, storage) };
                if (!file.isSequential() && file.size() != bytes)
                    return { {}, true };
                const auto modified = file.fileTime(QFileDevice::FileModificationTime);
                file.close();
                return { AndroidDownloadStorage::renameFile(QUrl(part), path).toString(QUrl::FullyEncoded), false,
                    false, modified };
            }
            if (usbDriveAway(part))
                return {};
            // The rename may have succeeded even if its reply or our next
            // list save was lost. A still-present part means a name collision.
            const QFileInfo done(path);
            if (bytes > 0 && !QFile::exists(part) && done.isFile() && done.size() == bytes) {
                return { path, false, false, done.lastModified() };
            }
            const QFileInfo file(part);
            if (!file.isFile())
                return { {}, fileIsGone(part, folder, storage) };
            if (file.size() != bytes || bytes <= 0)
                return { {}, true };
            if (done.isFile())
                return { {}, false, true };
            if (!QFSFileEngine(part).rename(path))
                return {};
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
            shareDownload(folder, path, false);
#endif
            return { path, false, false, QFileInfo(path).lastModified() };
        });
    const QPointer<DownloadManager> guard(this);
    Async::deferred(std::move(move)).then([this, guard, job, attempt, retry](const Result& result) {
        if (!guard || !m_owner || m_jobs.value(job->id) != job)
            return;
        constexpr std::array delays { 100, 400, 1000 };
        if (result.collision && attempt < int(delays.size())) {
            // Save the new name before moving, so restart can recognise a successful rename.
            const QFileInfo target(job->path);
            const auto folder = target.absolutePath();
            qsizetype windowsLength = -1;
#ifdef Q_OS_WIN
            windowsLength = folder.size();
#endif
            job->path = QDir(folder).filePath(DownloadName::collision(
                target.completeBaseName(), job->id.mid(12 * attempt, 12), target.suffix(), windowsLength));
            index(*job);
            m_finishedParts.append({ job, attempt + 1, retry });
            flush();
            return;
        }
        if (result.restart) {
            // An empty folder may be a share that has not mounted yet.
            // Only the viewer's retry can give up the finished part.
            if (retry) {
                job->readyToPublish = false;
                job->restored = false;
                job->etag.clear();
                job->lastModified.clear();
                discardPartial(job);
                job->state = QStringLiteral("failed");
                resume(job->id);
                return;
            }
            job->error = tr("The downloaded file is missing or incomplete. Try again to download it.");
        } else if (!result.published.isEmpty()) {
            job->path = result.published;
            job->modified = result.modified.isValid() ? result.modified : QDateTime::currentDateTimeUtc();
            index(*job);
            job->temporary.clear();
            job->readyToPublish = false;
        } else if (attempt < int(delays.size())) {
            QTimer::singleShot(
                delays[attempt], this, [this, job, attempt, retry] { moveIntoPlace(job, attempt + 1, retry); });
            return;
        } else {
            job->error = tr("Could not publish the downloaded file.");
        }
        reportFinished(job);
    });
}

void DownloadManager::reportFinished(const std::shared_ptr<Job>& job)
{
    const QPointer<DownloadManager> guard(this);
    job->state = job->error.isEmpty() ? QStringLiteral("complete") : QStringLiteral("failed");
    if (!job->error.isEmpty())
        checkAvailability(job);
    // A finished file stays even when the list cannot be saved: the next save
    // may work, and the viewer has the file either way.
    const bool gathered = gather(*job, true);
    const bool listed = gathered || persist();
    release(m_sources, std::move(job->plan)).then([] { });
    if (!guard)
        return;
    const QString state = job->state;
    // Songs that were saved together also arrive together.
    const bool together = gathered && state == QStringLiteral("complete");
    if (together) {
        m_jobsSnapshotValid = false;
        m_libraryFilesSnapshotValid = false;
        m_arrived.append(job);
        if (m_arrived.size() == 1) {
            QTimer::singleShot(100, this, [this, guard] {
                notifyChanged(std::exchange(m_arrived, {}));
                if (guard)
                    emit libraryChanged();
            });
        }
    } else {
        notifyChanged();
    }
    if (!guard)
        return;
    const QString label = labelOf(job->title, job->metadata);
    if (state == QStringLiteral("complete")) {
        resolveCanonicalPathsAsync({ job });
        if (!together)
            emit libraryChanged();
        if (guard && (job->batch.isEmpty() || !listed))
            emit toastRequested(listed ? tr("%1 downloaded. Available in Downloads offline.").arg(label)
                                       : tr("%1 downloaded, but the download list could not be saved.").arg(label),
                !listed);
    } else if (state == QStringLiteral("failed") && job->batch.isEmpty()) {
        emit toastRequested(tr("Download failed: %1").arg(label), true);
    }
    if (guard && !job->batch.isEmpty())
        announceBatch(*job);
    // What it did not need after all may do for another one.
    if (guard)
        lookForRoom();
    if (guard)
        startQueued();
}
bool DownloadManager::startsOver(const Job& job)
{
    return job.received > 0 && !job.readyToPublish && job.etag.isEmpty() && job.lastModified.isEmpty();
}
bool DownloadManager::converted(const Job& job)
{
    return job.option.value(QStringLiteral("mode")) == QStringLiteral("transcoded");
}
bool DownloadManager::pauseJob(const std::shared_ptr<Job>& job)
{
    if (!job || job->stopped)
        return false;
    const QPointer<DownloadManager> guard(this);
    stop(job);
    if (!guard)
        return false;
    job->file.close();
    job->anyNetwork = false;
    job->state = QStringLiteral("paused");
    job->error.clear();
    m_noSpace.remove(job->id);
    release(m_sources, std::move(job->plan)).then([] { });
    return guard;
}
void DownloadManager::settle()
{
    const QPointer<DownloadManager> guard(this);
    persist();
    lookForRoom();
    notifyChanged();
    if (guard)
        startQueued();
}
void DownloadManager::pauseAll()
{
    const QPointer<DownloadManager> guard(this);
    // A viewer's pause also stops the automatic retry when space returns.
    bool paused = m_enabled && !m_noSpace.isEmpty();
    if (paused) {
        m_noSpace.clear();
        m_roomTimer->stop();
    }
    for (const auto& id : QStringList(m_order)) {
        paused = pauseJob(m_jobs.value(id)) || paused;
        if (!guard)
            return;
    }
    if (paused) {
        persist();
        if (guard && m_enabled)
            notifyChanged();
    }
}
void DownloadManager::pause(const QString& id)
{
    if (pauseJob(m_jobs.value(id)))
        settle();
}
bool DownloadManager::resumeJob(const std::shared_ptr<Job>& job)
{
    if (!m_enabled || !job || job->removing || !job->stopped || elsewhere(*job)
        || (job->state != QStringLiteral("paused") && job->state != QStringLiteral("failed")))
        return false;
    job->unavailable = false;
    m_noSpace.remove(job->id);
    m_fullFolders.remove(job->destination);
    m_finishedParts.removeIf([&](const auto& part) { return part.job == job; });
    if (job->readyToPublish && !job->restoring && !needsProbe(job->destination) && driveConnected(job->destination)) {
        publish(job, true);
        return true;
    }
    job->stopped = false;
    job->state = QStringLiteral("queued");
    job->error.clear();
    job->drops = 0;
    job->refused = job->behind = false;
    // The viewer may know that the server is back, and is here to answer.
    m_holds.remove(accountKey(job->itemId));
    endPause(accountKey(job->itemId));
    m_askedBatches.remove(job->batch);
    m_queue.push_back(job->id);
    return true;
}
void DownloadManager::resumeJobs(const QList<std::shared_ptr<Job>>& jobs)
{
    const QPointer<DownloadManager> guard(this);
    QList<std::shared_ptr<Job>> resumed;
    for (const auto& job : jobs) {
        if (resumeJob(job))
            resumed.append(job);
        if (!guard)
            return;
    }
    if (resumed.isEmpty())
        return;
    const bool saved = persist();
    const QString problem = m_problem;
    DocumentFolders folders;
    QSet<QString> choices;
    for (const auto& job : std::as_const(resumed)) {
        if (job->state != QStringLiteral("queued"))
            continue;
        if (!saved)
            finish(job, problem, true);
        else if (job->pendingFolder)
            choices.insert(job->destination);
        else if (job->restored && !job->looking)
            folders[job->destination].append(job);
        if (!guard)
            return;
    }
    if (!folders.isEmpty())
        findDocuments(folders);
    for (const auto& folder : std::as_const(choices)) {
        selectFolder(folder, Probe::Restore);
        if (!guard)
            return;
    }
    notifyChanged();
    if (guard)
        startQueued();
}
void DownloadManager::resume(const QString& id)
{
    resumeJobs({ m_jobs.value(id) });
}
bool DownloadManager::cancelJob(const std::shared_ptr<Job>& job)
{
    if (!job || job->removing || job->looking || job->publishing() || job->state == QStringLiteral("complete")
        || job->state == QStringLiteral("cancelled") || elsewhere(*job))
        return false;
    const QPointer<DownloadManager> guard(this);
    stop(job);
    if (!guard)
        return false;
    m_noSpace.remove(job->id);
    m_finishedParts.removeIf([&](const auto& part) { return part.job == job; });
    const bool removed = discardPartial(job);
    job->anyNetwork = false;
    job->state = removed ? QStringLiteral("cancelled") : QStringLiteral("failed");
    job->error = removed ? QString() : tr("Could not remove the unfinished download.");
    if (!removed)
        checkAvailability(job);
    release(m_sources, std::move(job->plan)).then([] { });
    return guard;
}
void DownloadManager::cancel(const QString& id)
{
    if (cancelJob(m_jobs.value(id)))
        settle();
}
void DownloadManager::retryJobs(const QList<std::shared_ptr<Job>>& jobs)
{
    QList<std::shared_ptr<Job>> failed;
    for (const auto& job : jobs) {
        if (mayRetry(job))
            failed.append(job);
    }
    resumeJobs(failed);
}
void DownloadManager::keep(const QString& id)
{
    const auto job = m_jobs.value(id);
    if (!m_enabled || !job || job->removing || !job->mayKeep() || elsewhere(*job))
        return;
    job->shortMs = -1;
    job->whole = false;
    job->readyToPublish = true;
    resume(id);
}
void DownloadManager::unlock(const QString& id)
{
    if (const auto job = m_jobs.value(id); job && m_sources)
        m_sources->retryAccount(m_sources->ownerOf(job->itemId));
}
void DownloadManager::retry(const QString& id)
{
    retryJobs({ m_jobs.value(id) });
}
bool DownloadManager::mayRetry(const std::shared_ptr<Job>& job)
{
    if (!m_enabled || !job || job->removing || !job->stopped || elsewhere(*job)
        || (job->state == QStringLiteral("complete") && !job->gone))
        return false;
    if (job->gone) {
        job->unavailable = job->gone = false;
        job->state = QStringLiteral("failed");
        job->path.clear();
        job->received = 0;
    }
    if (job->state == QStringLiteral("cancelled"))
        job->state = QStringLiteral("failed");
    return true;
}
QList<std::shared_ptr<DownloadManager::Job>> DownloadManager::jobsIn(const QString& state) const
{
    QList<std::shared_ptr<Job>> found;
    for (const auto& id : m_order) {
        if (const auto job = m_jobs.value(id); job->state == state)
            found.append(job);
    }
    return found;
}
void DownloadManager::retryAll()
{
    retryJobs(jobsIn(QStringLiteral("failed")));
}
void DownloadManager::resumeAll()
{
    resumeJobs(jobsIn(QStringLiteral("paused")));
}
void DownloadManager::removeJobs(const QList<std::shared_ptr<Job>>& jobs, const QStringList& listOnly)
{
    DocumentFolders folders;
    bool forgotten = false, library = false;
    for (const auto& job : jobs) {
        if (!job || job->removing || !job->stopped || job->publishing() || elsewhere(*job)
            || (job->looking && job->state != QStringLiteral("complete")))
            continue;
#ifdef SPOOL_WEBOS
        if (!listOnly.contains(job->id)) {
            m_indexed = false;
            if (!job->locate(televisionFolders()))
                continue;
        }
#endif
        if (listOnly.contains(job->id) || (job->path.isEmpty() && job->temporary.isEmpty())) {
            forgotten = true;
            forgetJob(job);
            continue;
        }
        library |= !offlineItemId(job->id).isEmpty();
        job->removing = true;
        folders[job->destination].append(job);
    }
    if (folders.isEmpty() && !forgotten)
        return;
    m_removalProblem.clear();
    const QPointer<DownloadManager> guard(this);
    if (library || forgotten) {
        m_libraryTimer->stop();
        m_libraryFilesSnapshotValid = false;
        emit libraryChanged();
    }
    if (guard)
        startRemovals(folders);
    if (guard)
        notifyChanged();
}

void DownloadManager::startRemovals(const DocumentFolders& folders)
{
    struct Removal {
        QString id, path, part;
        QStringList created;
        bool document, complete, unavailable;
    };
    QJsonArray savedRows;
    if (!persist(0, &savedRows) || m_busy) {
        if (m_busy)
            QTimer::singleShot(200, this, [this, folders] { startRemovals(folders); });
        else {
            bool library = false;
            for (const auto& rows : folders)
                for (const auto& job : rows) {
                    job->removing = false;
                    library |= !offlineItemId(job->id).isEmpty();
                }
            const QPointer<DownloadManager> guard(this);
            notifyChanged();
            if (guard && library)
                emit libraryChanged();
        }
        return;
    }
    // Another window may already have reused a name this window still shows.
    QSet<QString> owners;
    for (const auto& value : savedRows) {
        const auto row = value.toObject();
        if (!row.value(QStringLiteral("removing")).toBool()) {
            for (const auto& field : { QStringLiteral("path"), QStringLiteral("temporary") }) {
                const auto path = row.value(field).toString();
                if (!path.isEmpty())
                    owners.insert(path);
            }
        }
    }
    const QPointer<DownloadManager> guard(this);
    for (auto it = folders.cbegin(); it != folders.cend(); ++it) {
        // Restore treats a remembered mount as away until the first answer.
        if (m_away.contains(it.key()) && m_checkingDrives.contains(it.key())) {
            m_pendingRemovals[it.key()].append(it.value());
            continue;
        }
        QList<Removal> files;
        for (const auto& job : it.value()) {
            // A new download can have taken the same name since a crash.
            if (m_jobs.value(job->id) != job
                || owners.contains(job->state == QStringLiteral("complete") ? job->path : job->temporary))
                continue;
            files.append({ job->id, job->path, job->temporary, job->createdFolders, !job->tree.isEmpty(),
                job->state == QStringLiteral("complete"), job->restoredRemoval && job->unavailable });
        }
        const auto finish = [this, guard, rows = it.value(), files, folder = it.key()](const QSet<QString>& failed) {
            if (!guard)
                return;
            bool removed = false, library = false;
            DocumentFolders checks;
            for (const auto& job : rows) {
                if (m_jobs.value(job->id) != job)
                    continue;
                job->removing = job->restoredRemoval = false;
                if (failed.contains(job->id)) {
                    library |= !offlineItemId(job->id).isEmpty();
                    if (!job->unavailable && !m_away.contains(job->destination))
                        checks[job->destination].append(job);
                    continue;
                }
                forgetJob(job);
                removed = true;
            }
            for (const auto& file : files) {
                if (failed.contains(file.id))
                    continue;
                for (auto dir = file.created.crbegin(); dir != file.created.crend(); ++dir) {
                    if (file.document ? dir->startsWith(QStringLiteral("content://"))
                                      : dir->startsWith(folder + QLatin1Char('/')) && QDir::cleanPath(*dir) == *dir)
                        m_emptyFolders[folder].append(*dir);
                }
            }
            if (removed)
                settle();
            else if (!failed.isEmpty())
                persist();
            if (guard && !failed.isEmpty()) {
                checkFiles(checks);
                m_removalProblem = tr("Could not remove the downloaded file. Check the folder and try again.");
                notifyChanged();
            }
            if (guard && library)
                emit libraryChanged();
        };
        if (files.isEmpty()) {
            finish({});
            if (!guard)
                return;
            continue;
        }
        auto deletion
            = Async::driveTask([folder = it.key(), away = m_away.contains(it.key()), storage = m_storage, files] {
                  QSet<QString> failed;
                  for (const auto& file : files) {
                      if (Async::driveStopping() || away || file.unavailable
                          || (file.complete && !removeDownloadFile(file.path, folder, storage, file.created))
                          || (!file.part.isEmpty() && !removeDownloadFile(file.part, folder, storage))) {
                          failed.insert(file.id);
                          continue;
                      }
                      if (QFileInfo(file.path).isAbsolute() && !file.path.startsWith(QStringLiteral("content://")))
                          QFile::remove(file.path + QStringLiteral(".spool.json"));
                  }
                  return failed;
              });
        Async::deferred(std::move(deletion)).then(finish);
    }
}

void DownloadManager::forgetJob(const std::shared_ptr<Job>& job)
{
    m_finishedParts.removeIf([&](const auto& part) { return part.job == job; });
    m_jobs.remove(job->id);
    m_indexed = false;
    m_noSpace.remove(job->id);
    m_fullFolders.remove(job->destination);
    if (!std::ranges::any_of(m_jobs, [&](const auto& row) { return row->pictureId() == job->pictureId(); }))
        removePictures(m_dataRoot, job->pictureId());
    m_order.removeAll(job->id);
}
void DownloadManager::remove(const QString& id, bool listOnly)
{
    const auto job = m_jobs.value(id);
    const QPointer<DownloadManager> guard(this);
    if (job && job->state == QStringLiteral("preparing") && (!cancelJob(job) || !guard))
        return;
    removeJobs({ job }, listOnly ? QStringList { id } : QStringList {});
}
void DownloadManager::cancelAll()
{
    const QPointer<DownloadManager> guard(this);
    bool cancelled = false;
    for (const auto& id : QStringList(m_order)) {
        const auto job = m_jobs.value(id);
        // A failed download has ended; "Remove failed" is for those.
        if (job && job->state != QStringLiteral("failed"))
            cancelled = cancelJob(job) || cancelled;
        if (!guard)
            return;
    }
    if (cancelled)
        settle();
}
void DownloadManager::clearFinished(const QStringList& listOnly)
{
    auto jobs = jobsIn(QStringLiteral("failed")) + jobsIn(QStringLiteral("cancelled"));
    jobs.removeIf([&](const auto& job) { return job->unavailable && !listOnly.contains(job->id); });
    removeJobs(jobs, listOnly);
}
void DownloadManager::resolveCanonicalPathsAsync(const QList<std::shared_ptr<Job>>& jobs)
{
    QList<std::weak_ptr<Job>> targets;
    QStringList paths;
    for (const auto& job : jobs) {
        if (!job || job->path.isEmpty() || !keyedByPath(*job))
            continue;
        if (job->path.startsWith(QStringLiteral("content://"))) {
            job->canonicalSource = job->canonicalPath = job->path;
            continue;
        }
        targets.push_back(job);
        paths.push_back(job->path);
    }
    if (paths.isEmpty())
        return;
    Async::runScoped(
        this, Async::deferred(Async::driveTask([paths]() {
            QStringList resolved;
            resolved.reserve(paths.size());
            for (const QString& path : paths)
                resolved.push_back(mediaPath(QFileInfo(path)).key);
            return resolved;
        })),
        [this, targets, paths](const QStringList& resolved) {
            for (qsizetype index = 0; index < targets.size() && index < resolved.size(); ++index) {
                const auto job = targets[index].lock();
                // A job moved to another path since belongs to a newer resolve.
                if (!job || job->path != paths[index] || resolved[index].isEmpty())
                    continue;
                job->canonicalSource = paths[index];
                job->canonicalPath = resolved[index];
            }
            m_libraryFilesSnapshotValid = false;
            emit libraryChanged();
        },
        [](const std::exception_ptr&) {}, "resolve offline canonical paths");
}

QString DownloadManager::offlineItemId(const QString& id) const
{
    const auto job = m_jobs.value(id);
    if (!job || job->state != QStringLiteral("complete") || job->unavailable)
        return {};
    if (!keyedByPath(*job))
        return SourceHub::scoped(QStringLiteral("spool-downloads"), job->id);
    if (job->canonicalSource != job->path || job->canonicalPath.isEmpty())
        return {};
    const QString& canonical = job->canonicalPath;
    return SourceHub::scoped(QStringLiteral("spool-downloads"),
        QString::fromLatin1(QCryptographicHash::hash(canonical.toUtf8(), QCryptographicHash::Sha256).toHex()));
}

std::optional<bool> DownloadManager::fileAvailable(const QString& offlineId) const
{
    auto job = m_jobs.value(SourceHub::rawId(offlineId));
    if (!job) {
        for (const auto& candidate : m_jobs) {
            if (keyedByPath(*candidate) && offlineItemId(candidate->id) == offlineId) {
                job = candidate;
                break;
            }
        }
    }
    if (!job || job->removing)
        return false;
    if (job->checkFile)
        job->checkFile(true);
    if (job->checkFile || job->looking || (job->restoring && m_checkingDrives.contains(job->destination)))
        return std::nullopt;
    return !job->unavailable && job->state == QStringLiteral("complete");
}

QString DownloadManager::originalSeries(const QString& itemId) const
{
    const auto job = liveJobFor({ itemId }, {}, {});
    return job ? job->metadata.value(QStringLiteral("seriesId")).toString() : QString();
}

QString DownloadManager::playbackCopy(const QString& itemId) const
{
    const auto job = liveJobFor({ itemId }, {}, {});
    if (!job || job->removing || job->state != QStringLiteral("complete") || job->unavailable || !m_sources)
        return {};
    MovieItem item;
    item.id = itemId;
    item.seriesId = job->metadata.value(QStringLiteral("seriesId")).toString();
    if (m_sources->hasVersionChoice(item))
        return {};
    if (converted(*job) && !m_metered && !m_sources->offline()
        && m_sources->accountReachable(m_sources->accountOf(itemId)))
        return {};
    return offlineItemId(job->id);
}

QString DownloadManager::finishedCopy(const QString& itemId) const
{
    const auto job = indexed(Key::Item, itemId, {}, [&](const Job& row) {
        return row.itemId == itemId && !row.removing && row.state == QStringLiteral("complete") && !row.unavailable;
    });
    return job ? offlineItemId(job->id) : QString();
}

QStringList DownloadManager::originItemIds(const QString& offlineItemId) const
{
    if (!SourceHub::belongsTo(offlineItemId, QStringLiteral("spool-downloads")))
        return {};
    for (const auto& id : m_order) {
        if (this->offlineItemId(id) == offlineItemId) {
            const auto job = m_jobs.value(id);
            return withItem(job->itemId, job->metadata.value(QStringLiteral("coveredItemIds")).toStringList());
        }
    }
    return {};
}

void DownloadManager::setDestination(const QUrl& folder)
{
    if (!canChooseFolder() || !supported() || (!folder.isLocalFile() && !AndroidDownloadStorage::isTree(folder)))
        return;
    if (m_storage != Storage::Selectable)
        return;
    if (AndroidDownloadStorage::isTree(folder)) {
        saveDestination(folder.toString(QUrl::FullyEncoded));
        notifyChanged();
        return;
    }
    const QString path = QDir::cleanPath(folder.toLocalFile());
    if (mobile()) {
        const auto choices = destinationChoices();
        if (!std::any_of(choices.cbegin(), choices.cend(),
                [&folder](const QVariant& row) { return row.toMap().value(QStringLiteral("url")).toUrl() == folder; }))
            return;
    }
    if (!QFileInfo(path).isAbsolute()) {
        const QPointer<DownloadManager> guard(this);
        m_problem = tr("The download folder is unavailable.");
        emit toastRequested(m_problem, true);
        if (!guard)
            return;
        notifyChanged();
        return;
    }
    selectFolder(path);
}

QCoro::Task<void> DownloadManager::selectFolder(QString path, Probe probe)
{
    const QPointer<DownloadManager> guard(this);
    // Show the selection immediately. Even a path under / can cross a
    // symlink or trigger an automount, so validate it off the UI thread.
    if (probe == Probe::Choose) {
        m_selecting = path;
        if (!mobile())
            persist();
    }
    if (m_folderChecks.contains(path)) {
        notifyChanged();
        co_return;
    }
    m_folderChecks.insert(path);
    Mount drive;
    if (mobile()) {
        const auto check = Async::driveTask([path] { return makeDownloadPath(path); });
        drive.writable = co_await Async::deferred(check);
    } else {
        auto check = inspectMount(path, probe);
        notifyChanged();
        drive = co_await Async::deferred(check);
    }
    if (!guard)
        co_return;
    const bool current = m_selecting == path;
    if (current)
        m_selecting.clear();
    // Reset or a later choice affects only future downloads. Jobs already
    // queued for this path still need the result of their own check.
    QList<std::shared_ptr<Job>> waiting;
    for (const auto& job : std::as_const(m_jobs)) {
        if (job->pendingFolder && job->destination == path)
            waiting.append(job);
    }
    if (!current && waiting.isEmpty()) {
        m_folderChecks.remove(path);
        startQueued();
        co_return;
    }
    QString error;
    if (!drive.connected) {
        error = driveNotice();
    } else if (!drive.writable) {
        error = tr("The download folder is unavailable.");
    } else {
        const QString folder = drive.resolved.isEmpty() ? path : drive.resolved;
        const auto previousMounts = m_mounts;
        if (!mobile() && !drive.mountPoint.isEmpty())
            m_mounts.insert(folder, drive.mountPoint);
        for (const auto& job : waiting) {
            job->destination = folder;
            job->pendingFolder = false;
        }
        if (current ? saveDestination(folder) : persist()) {
            // An old probe may still be blocked on the previous drive.
            ++m_folderRevision[path];
            m_checkingDrives.remove(path);
            if (folder != path) {
                ++m_folderRevision[folder];
                m_checkingDrives.remove(folder);
            }
            m_folderChecks.remove(path);
            applyDrive(folder, drive);
            co_return;
        }
        error = m_problem;
        m_mounts = previousMounts;
        for (const auto& job : waiting) {
            job->destination = path;
            job->pendingFolder = true;
        }
    }
    for (const auto& job : waiting) {
        finish(job, error, true);
        if (!guard)
            co_return;
    }
    persist();
    if (current)
        m_problem = error;
    m_folderChecks.remove(path);
    emit toastRequested(error, true);
    if (!guard)
        co_return;
    startQueued();
    if (guard)
        notifyChanged();
}

bool DownloadManager::saveDestination(const QString& path)
{
    const auto previous = std::exchange(m_destination, path);
    const bool answered = std::exchange(m_answered, true);
    if (persist())
        return true;
    m_answered = answered;
    m_destination = previous;
    return false;
}

void DownloadManager::resetDestination()
{
    m_selecting.clear();
    saveDestination(defaultDestination());
    notifyChanged();
}
void DownloadManager::chooseFolder()
{
    if (!canChooseFolder())
        return;
#if defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        emit toastRequested(tr("The download folder is unavailable."), true);
        return;
    }
    if (saveDestination(directory))
        emit toastRequested(tr("Downloads go to the Spool folder in Files."), false);
    notifyChanged();
#else
    m_androidStorage->chooseFolder();
#endif
}
StateFile DownloadManager::openList(int waitMs)
{
    StateFile file
        = StateFile::open(QDir(m_dataRoot).filePath(QStringLiteral("downloads.json")), listVersion, 0, waitMs);
    if (!file.busy)
        m_listStatus = file.status;
    return file;
}
QString DownloadManager::lockedNotice() const
{
    switch (m_listStatus) {
    case StateFile::Status::Newer:
        return tr("The download list is from a newer version of Spool and was left unchanged.");
    case StateFile::Status::Unavailable:
        return tr("The download list could not be read and was left unchanged.");
    default:
        return {};
    }
}
QString DownloadManager::lostNotice() const
{
    const bool lost = !lockedNotice().isEmpty()
        || (m_listStatus == StateFile::Status::Missing
            && !QDir(m_dataRoot).entryList({ QStringLiteral("downloads.json.unreadable-*") }, QDir::Files).isEmpty());
    if (!m_order.isEmpty() || !lost)
        return {};
    return tr("Spool could not read its download list. The files are still on this device, usually in %1.")
        .arg(m_destination);
}
QJsonObject DownloadManager::list() const
{
    QJsonArray rows;
    for (const auto& id : m_order) {
        const auto job = m_jobs.value(id);
        auto row = QJsonObject::fromVariantMap({ { QStringLiteral("id"), id },
            { QStringLiteral("itemId"), job->itemId }, { QStringLiteral("title"), job->title },
            { QStringLiteral("option"), job->option }, { QStringLiteral("destination"), job->destination },
            { QStringLiteral("pendingFolder"), job->pendingFolder }, { QStringLiteral("tree"), job->tree },
            { QStringLiteral("createdFolders"), job->createdFolders },
            { QStringLiteral("etag"), QString::fromLatin1(job->etag) },
            { QStringLiteral("lastModified"), QString::fromLatin1(job->lastModified) },
            { QStringLiteral("path"), job->path }, { QStringLiteral("temporary"), job->temporary },
            { QStringLiteral("readyToPublish"), job->readyToPublish }, { QStringLiteral("metadata"), job->metadata },
            { QStringLiteral("batch"), job->batch }, { QStringLiteral("anyNetwork"), job->anyNetwork },
            { QStringLiteral("state"), job->state }, { QStringLiteral("error"), job->error },
            { QStringLiteral("received"), QString::number(job->received) },
            { QStringLiteral("total"), QString::number(job->total) } });
        if (job->modified.isValid())
            row.insert(QStringLiteral("modified"), job->modified.toUTC().toString(Qt::ISODateWithMs));
        if (job->removing)
            row.insert(QStringLiteral("removing"), true);
        if (m_noSpace.contains(id))
            row.insert(QStringLiteral("noSpace"), true);
        if (job->whole)
            row.insert(QStringLiteral("whole"), true);
        if (job->shortMs >= 0)
            row.insert(QStringLiteral("shortMs"), job->shortMs);
        if (!job->partOf.isEmpty())
            row.insert(QStringLiteral("partOf"), job->partOf);
        if (mayBeSaved(job->answer))
            row.insert(QStringLiteral("answer"), QJsonObject::fromVariantMap(job->answer));
        rows.push_back(row);
    }
    return { { QStringLiteral("version"), listVersion }, { QStringLiteral("destination"), m_destination },
        { QStringLiteral("selecting"), m_selecting }, { QStringLiteral("mounts"), m_mounts },
        { QStringLiteral("answered"), m_answered }, { QStringLiteral("jobs"), rows } };
}
bool DownloadManager::persist(int waitMs, QJsonArray *savedRows)
{
    const auto keep = [this] {
        m_problem = tr("Could not save the download list.");
        m_tryAgain->start(3000);
        return false;
    };
    StateFile saved;
    if (lockedNotice().isEmpty())
        saved = openList(waitMs);
    // Another window saves at this moment. That is no failure: this comes next.
    m_busy = saved.busy;
    if (m_busy) {
        m_tryAgain->start(200);
        return true;
    }
    if (saved.status == StateFile::Status::Unavailable) {
        // For a moment, not locked: the next save tries again.
        m_listStatus = StateFile::Status::Ready;
        return keep();
    }
    if (const QString notice = lockedNotice(); !notice.isEmpty()) {
        m_problem = notice;
        return false;
    }
    const auto now = list();
    if (now == m_saved && m_finishedParts.isEmpty()) {
        if (savedRows)
            *savedRows = saved.root.value(QStringLiteral("jobs")).toArray();
        m_problem.clear();
        return true;
    }
    auto root = now;
    if (saved.status == StateFile::Status::Ready) {
        const auto jobs = QStringLiteral("jobs");
        root = SavedChanges::apply(saved.root, m_saved, now);
        root.insert(jobs,
            SavedChanges::apply(
                saved.root.value(jobs).toArray(), m_saved.value(jobs).toArray(), now.value(jobs).toArray()));
        root.insert(QStringLiteral("version"), listVersion);
    }
    if (savedRows)
        *savedRows = root.value(QStringLiteral("jobs")).toArray();
    if (!saved.save(root))
        return keep();
    m_saved = now;
    // Until the list forgets a removal, the parent folder proves the drive is still there.
    const auto empty = std::exchange(m_emptyFolders, {});
    for (auto [destination, folders] : empty.asKeyValueRange()) {
        auto cleanup = Async::driveTask([folders] {
            for (const auto& dir : folders) {
                if (Async::driveStopping())
                    return false;
                if (dir.startsWith(QStringLiteral("content://")))
                    AndroidDownloadStorage::removeEmptyFolder(QUrl(dir));
                else
                    QDir().rmdir(dir);
            }
            return true;
        });
        m_cleaningFolders.insert(destination, cleanup);
        Async::deferred(cleanup).then([guard = QPointer(this)](bool) {
            if (guard)
                guard->m_cleaningFolders.removeIf([](auto it) { return it.value().isFinished(); });
        });
    }
    for (const auto& job : std::as_const(m_jobs))
        job->versioned = !job->etag.isEmpty() || !job->lastModified.isEmpty();
    m_listStatus = StateFile::Status::Ready;
    m_problem.clear();
    return true;
}
bool DownloadManager::elsewhere(const Job& job) const
{
    return !m_owner && (job.state != QStringLiteral("complete") || job.gone);
}
bool DownloadManager::ownsTransfers()
{
    // A takeover reloads the list and would detach a pending deletion from its row.
    if (!m_owner
        && std::ranges::any_of(m_jobs, [](const auto& job) { return job->removing && !job->restoredRemoval; })) {
        m_tryAgain->start(200);
        return false;
    }
    const auto lock = m_transfers.take();
    if (lock != FileLock::State::Mine && !m_tryAgain->isActive())
        m_tryAgain->start(3000);
    const bool owner = lock != FileLock::State::Busy;
    if (owner == m_owner)
        return owner;
    const QPointer<DownloadManager> guard(this);
    if (!owner) {
        // There was no lock to have before, and another window came first.
        m_owner = false;
        stopAll();
        persist();
        notifyChanged();
        return false;
    }
    // What this window changed goes into the list before it is read again.
    if (!m_saved.isEmpty() && (!persist() || list() != m_saved))
        return false;
    m_owner = true;
    restore();
    notifyChanged();
    if (guard)
        emit libraryChanged();
    // What was left unfinished goes on as soon as its account runs.
    if (guard)
        QTimer::singleShot(0, this, [this] {
            lookForRoom();
            startQueued();
        });
    return guard;
}
void DownloadManager::stopAll()
{
    const auto jobs = m_jobs;
    for (const auto& job : jobs) {
        if (!job->stopped) {
            stop(job);
            job->file.close();
            // Only what the viewer paused stays paused.
            job->state = QStringLiteral("queued");
            job->error.clear();
        }
        release(m_sources, std::move(job->plan)).then([] { });
    }
}
DownloadManager::Publication DownloadManager::recoverDocument(Job& job, const QHash<QString, QUrl>& files)
{
    const auto document = files.constFind(job.path);
    if (document == files.cend())
        return Publication::Unreadable;
    if (document->isEmpty())
        return Publication::Missing;
    if (!job.tree.isEmpty() && !files.value(job.temporary).isEmpty() && files.value(job.temporary) != *document)
        return Publication::Unreadable;
    job.path = document->toString(QUrl::FullyEncoded);
    job.modified = QDateTime::currentDateTimeUtc();
    m_indexed = false;
    job.temporary.clear();
    job.unavailable = false;
    job.state = QStringLiteral("complete");
    job.error.clear();
    job.received = job.total = job.total > 0 ? job.total : job.received;
    return Publication::Found;
}

void DownloadManager::restore()
{
    m_finishedParts.clear();
    m_jobs.clear();
    m_indexed = false;
    m_order.clear();
    m_noSpace.clear();
    QJsonObject root;
    {
        const auto list = openList();
        if (m_owner && m_storage == Storage::Purgeable
            && m_destination == QDir(m_dataRoot).filePath(QStringLiteral("downloads")))
            removeOrphans(QDir(m_dataRoot), list);
        root = list.root;
    } // Release the list before opening files on a potentially slow drive.
    m_mounts = root.value(QStringLiteral("mounts")).toObject();
    const QString savedDestination = root.value(QStringLiteral("destination")).toString();
    m_answered
        = root.value(QStringLiteral("answered")).toBool() || !root.value(QStringLiteral("jobs")).toArray().isEmpty();
    if (!m_television && m_storage == Storage::Selectable && !savedDestination.isEmpty()
        && (QFileInfo(savedDestination).isAbsolute() || AndroidDownloadStorage::isTree(QUrl(savedDestination))))
        m_destination = savedDestination;
    const bool checkFolders = m_storage == Storage::Selectable && !m_television && !mobile();
    const auto selecting = root.value(QStringLiteral("selecting")).toString();
    m_selecting = m_owner && checkFolders && QFileInfo(selecting).isAbsolute() ? selecting : QString();
    // The sandbox can move between launches. Each job keeps its own choice.
    const auto relocated = [this](const QString& old) {
#if defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
        if (old.endsWith(QStringLiteral("/Documents")))
            return QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
#else
        Q_UNUSED(old)
#endif
        return defaultDestination();
    };
    if (m_storage != Storage::Selectable && !m_television)
        m_destination = relocated(savedDestination);
    if (m_television && m_storage == Storage::Purgeable) {
        // tvOS has no download destination. Leave its saved inventory alone.
        m_saved = list();
        return;
    }
    const auto filePath = [this, &relocated](const QString& path, const QString& original) {
        if (m_storage == Storage::Selectable)
            return path;
        if (!original.isEmpty() && path.startsWith(original + QLatin1Char('/')) && QDir::cleanPath(path) == path)
            return QDir(relocated(original)).filePath(path.mid(original.size() + 1));
        const QString name = QFileInfo(path).fileName();
        if (name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral(".."))
            return QString();
        return QDir(relocated(original)).filePath(name);
    };
    DocumentFolders checks;
#ifdef SPOOL_WEBOS
    const auto mounted = televisionFolders();
#endif
    for (const auto& value : root.value(QStringLiteral("jobs")).toArray()) {
        const auto row = value.toObject();
        auto job = std::make_shared<Job>();
        job->id = row.value(QStringLiteral("id")).toString();
        job->itemId = row.value(QStringLiteral("itemId")).toString();
        job->title = row.value(QStringLiteral("title")).toString();
        job->destination = row.value(QStringLiteral("destination")).toString();
        if (m_storage != Storage::Selectable)
            job->destination = relocated(job->destination);
        if (job->destination.isEmpty())
            job->destination = m_destination;
        job->pendingFolder = checkFolders && row.value(QStringLiteral("pendingFolder")).toBool()
            && QFileInfo(job->destination).isAbsolute();
        job->etag = row.value(QStringLiteral("etag")).toString().toLatin1();
        job->modified = QDateTime::fromString(row.value(QStringLiteral("modified")).toString(), Qt::ISODateWithMs);
        job->lastModified = row.value(QStringLiteral("lastModified")).toString().toLatin1();
        job->versioned = !job->etag.isEmpty() || !job->lastModified.isEmpty();
        job->option = row.value(QStringLiteral("option")).toObject().toVariantMap();
        const auto original = row.value(QStringLiteral("destination")).toString();
        job->tree = row.value(QStringLiteral("tree")).toString();
        for (const auto& dir : row.value(QStringLiteral("createdFolders")).toArray())
            job->createdFolders.append(filePath(dir.toString(), original));
        job->path = filePath(row.value(QStringLiteral("path")).toString(), original);
        job->temporary = filePath(row.value(QStringLiteral("temporary")).toString(), original);
        job->metadata = row.value(QStringLiteral("metadata")).toObject().toVariantMap();
        job->batch = row.value(QStringLiteral("batch")).toString();
        job->answer = row.value(QStringLiteral("answer")).toObject().toVariantMap();
        job->whole = row.value(QStringLiteral("whole")).toBool();
        job->partOf = row.value(QStringLiteral("partOf")).toString();
        job->shortMs = row.value(QStringLiteral("shortMs")).toInteger(-1);
        if (!job->answer.isEmpty() && !job->batch.isEmpty() && !m_batchAnswers.contains(job->batch))
            m_batchAnswers.insert(job->batch, job->answer);
        job->anyNetwork = row.value(QStringLiteral("anyNetwork")).toBool();
        job->state = row.value(QStringLiteral("state")).toString();
        job->restoredRemoval = job->removing = row.value(QStringLiteral("removing")).toBool();
        job->error = row.value(QStringLiteral("error")).toString();
        job->received = row.value(QStringLiteral("received")).toString().toLongLong();
        job->total = row.value(QStringLiteral("total")).toString().toLongLong();
        job->stopped = true;
        if (QUuid(job->id).isNull() || job->itemId.isEmpty() || m_jobs.contains(job->id))
            continue;
        job->readyToPublish = !job->temporary.isEmpty() && row.value(QStringLiteral("readyToPublish")).toBool();
        m_jobs.insert(job->id, job);
        m_order.push_back(job->id);
        if (row.value(QStringLiteral("noSpace")).toBool() && job->state == QStringLiteral("paused") && job->total > 0)
            m_noSpace.insert(job->id);
    }
    // Inspect the whole folder's inventory before deciding any file is gone.
    QSet<QString> probes, choices;
    DocumentFolders removals;
    if (checkingDestination())
        choices.insert(m_selecting);
    for (const auto& id : std::as_const(m_order)) {
        const auto job = m_jobs.value(id);
        const bool document = job->temporary.startsWith(QStringLiteral("content://"));
        job->restored = document;
        if (job->pendingFolder && (job->state == QStringLiteral("queued") || job->state == QStringLiteral("paused")))
            choices.insert(job->destination);
        const bool away = needsProbe(job->destination);
        if (away)
            m_away.insert(job->destination);
        if (away
            || (!m_mounts.contains(job->destination) && m_storage == Storage::Selectable && !mobile() && !m_television
                && !document && !job->path.isEmpty()))
            probes.insert(job->destination);
        job->restoring = !job->temporary.isEmpty() || job->state == QStringLiteral("complete")
            || (job->state == QStringLiteral("failed") && job->path.contains(job->id));
#ifdef SPOOL_WEBOS
        if (!job->locate(mounted) && (job->removing || job->state == QStringLiteral("complete"))) {
            job->unavailable = true;
            // Fail a saved removal normally so the list drops its mark.
            if (!job->removing)
                continue;
        }
#endif
        if (job->removing) {
            if (m_owner)
                removals[job->destination].append(job);
            continue;
        }
        if (job->restoring && !away)
            checks[job->destination].append(job);
        if (job->readyToPublish && !away)
            continue;
        if (job->state == QStringLiteral("preparing") || job->state == QStringLiteral("downloading")
            || job->state == QStringLiteral("queued")) {
            job->state = QStringLiteral("queued");
            job->error.clear();
            job->stopped = !m_owner;
            if (m_owner)
                m_queue.push_back(job->id);
        }
    }
    m_saved = list();
    if (m_owner) {
        for (const auto& folder : choices)
            selectFolder(folder, Probe::Restore);
    }
    for (const auto& folder : probes)
        refreshDrive(folder);
    checkFiles(checks);
    updateMarks();
    if (!removals.isEmpty())
        startRemovals(removals);
}
} // namespace Spool

void Spool::DownloadManager::listFolder(const QString& path)
{
    if (!canChooseFolder() || mobile())
        return;
    m_listedFolder = path;
    m_folderEntries.clear();
    emit folderEntriesChanged();
    if (!QFileInfo(path).isAbsolute())
        return;
    auto listing = Async::driveTask([path] {
        QVariantList rows;
        if (!QFileInfo(path).isDir())
            return rows;
        QDir directory(path);
        if (directory.cdUp())
            rows.push_back(QVariantMap { { QStringLiteral("id"), directory.absolutePath() },
                { QStringLiteral("label"), tr("Up a folder") }, { QStringLiteral("path"), directory.absolutePath() } });
        const auto entries = QDir(path).entryInfoList(QDir::Dirs | QDir::Readable | QDir::NoDotAndDotDot, QDir::Name);
        rows.reserve(rows.size() + entries.size());
        for (const auto& entry : entries)
            rows.push_back(QVariantMap { { QStringLiteral("id"), entry.absoluteFilePath() },
                { QStringLiteral("label"), entry.fileName() }, { QStringLiteral("path"), entry.absoluteFilePath() } });
        return rows;
    });
    Async::deferred(std::move(listing)).then([guard = QPointer(this), this, path](const QVariantList& rows) {
        if (guard && m_listedFolder == path) {
            m_folderEntries = rows;
            emit folderEntriesChanged();
        }
    });
}
