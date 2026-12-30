#include "UpdateController.h"

#include "../diagnostics/Diagnostics.h"

#include "common/AsyncTask.h"
#include "common/HttpRequest.h"
#include "common/RangedDownload.h"

#if defined(SPOOL_ANDROID)
#include "android/AndroidUpdateInstaller.h"
#elif defined(SPOOL_WEBOS)
#include "webos/WebOSUpdateInstaller.h"
#include <QTemporaryDir>
#endif

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QVersionNumber>

namespace Spool {

namespace {

#if defined(SPOOL_ANDROID)
    constexpr auto kManifestUrl = "https://spool-player.github.io/spool/updates/android.json";
    constexpr auto kAssetKey = SPOOL_ANDROID_ABI;
#else
    constexpr auto kManifestUrl = "https://spool-player.github.io/spool/updates/webos.json";
    constexpr auto kAssetKey = "arm";
#endif
    constexpr qsizetype kMaximumManifestBytes = 512 * 1024;
    constexpr qint64 kReadBufferBytes = 64 * 1024;

    int currentVersionCode()
    {
#if defined(SPOOL_ANDROID)
        return SPOOL_ANDROID_VERSION_CODE;
#else
        const QVersionNumber version = QVersionNumber::fromString(QStringLiteral(SPOOL_VERSION));
        return version.majorVersion() * 100000000 + version.minorVersion() * 100000 + version.microVersion() * 100 + 99;
#endif
    }

    bool trustedRedirect(const QUrl& url)
    {
        if (!url.isValid() || url.scheme() != QStringLiteral("https") || !url.userInfo().isEmpty()
            || (url.port() != -1 && url.port() != 443) || url.hasFragment())
            return false;
        const QString host = url.host().toLower();
        // GitHub redirects repository assets to these signed HTTPS storage URLs.
        if (host == QStringLiteral("release-assets.githubusercontent.com")
            || host == QStringLiteral("objects.githubusercontent.com"))
            return true;
        if (host == QStringLiteral("github.com"))
            return url.path().startsWith(QStringLiteral("/spool-player/spool/releases/download/"));
        return url == QUrl(QString::fromLatin1(kManifestUrl));
    }

    void configureRequest(QNetworkRequest& request, int timeout)
    {
#if defined(SPOOL_ANDROID)
        request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Spool-Android/%1").arg(SPOOL_VERSION));
#else
        request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Spool-webOS/%1").arg(SPOOL_VERSION));
#endif
        Http::configure(request, timeout, QNetworkRequest::UserVerifiedRedirectPolicy);
    }

}

UpdateController::UpdateController(QNetworkAccessManager *network, QString cacheRoot, QObject *parent)
    : QObject(parent)
    , m_network(network)
    , m_cacheRoot(std::move(cacheRoot))
{
    m_manifestRetry.setSingleShot(true);
    connect(
        &m_manifestRetry, &QTimer::timeout, this, [this] { requestMetadata(QUrl(QString::fromLatin1(kManifestUrl))); });
    m_speedTimer.setInterval(500);
    connect(&m_speedTimer, &QTimer::timeout, this, [this] {
        const qint64 elapsedMs = m_speedClock.elapsed();
        const qint64 intervalMs = elapsedMs - m_lastSpeedMs;
        if (intervalMs <= 0)
            return;
        m_bytesPerSecond = (m_receivedBytes - m_lastSpeedBytes) * 1000 / intervalMs;
        m_lastSpeedBytes = m_receivedBytes;
        m_lastSpeedMs = elapsedMs;
        emit progressChanged();
    });
#if defined(SPOOL_ANDROID)
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
        if (state != Qt::ApplicationActive || !m_waitingForPermission)
            return;
        m_waitingForPermission = false;
        setStage(AndroidUpdateInstaller::canRequestPackageInstalls() ? Stage::Ready : Stage::PermissionRequired);
    });
#elif defined(SPOOL_WEBOS)
    m_installer = new WebOSUpdateInstaller(this);
    connect(m_installer, &WebOSUpdateInstaller::statusChanged, this,
        [this](const QString& message) { qInfo() << "update: webOS installer:" << message; });
    connect(m_installer, &WebOSUpdateInstaller::finished, this, [this] {
        if (m_stage != Stage::Installing)
            return;
        qInfo() << "update: webOS confirmed installation";
        if (m_packageDirectory)
            m_packageDirectory->setAutoRemove(true);
        setStage(Stage::Installed);
    });
    connect(m_installer, &WebOSUpdateInstaller::failed, this, [this](const QString& message) {
        if (m_stage != Stage::Installing)
            return;
        if (m_packageDirectory)
            m_packageDirectory->setAutoRemove(true);
        fail(message);
    });
#endif
}

UpdateController::~UpdateController()
{
    resetDownload();
}

QString UpdateController::stage() const
{
    switch (m_stage) {
    case Stage::Idle:
        return QStringLiteral("idle");
    case Stage::Checking:
        return QStringLiteral("checking");
    case Stage::Available:
        return QStringLiteral("available");
    case Stage::Downloading:
        return QStringLiteral("downloading");
    case Stage::Ready:
        return QStringLiteral("ready");
    case Stage::PermissionRequired:
        return QStringLiteral("permission");
    case Stage::Installing:
        return QStringLiteral("installing");
    case Stage::Installed:
        return QStringLiteral("installed");
    case Stage::Error:
        return QStringLiteral("error");
    }
    return QStringLiteral("idle");
}

QString UpdateController::version() const
{
    return m_release.version;
}
QString UpdateController::notes() const
{
    return m_release.notes;
}
QUrl UpdateController::releaseUrl() const
{
    return m_release.releaseUrl;
}
qint64 UpdateController::receivedBytes() const
{
    return m_receivedBytes;
}
qint64 UpdateController::totalBytes() const
{
    return m_totalBytes;
}
qint64 UpdateController::bytesPerSecond() const
{
    return m_bytesPerSecond;
}
QString UpdateController::errorText() const
{
    return m_errorText;
}
bool UpdateController::allowPrerelease() const
{
    return m_allowPrerelease;
}

double UpdateController::progress() const
{
    return m_totalBytes > 0 ? qBound(0.0, static_cast<double>(m_receivedBytes) / m_totalBytes, 1.0) : 0.0;
}

void UpdateController::setAllowPrerelease(bool allow)
{
    if (m_allowPrerelease == allow)
        return;
    m_allowPrerelease = allow;
    emit allowPrereleaseChanged();
}

void UpdateController::setAutomaticUpdatesEnabled(bool enabled)
{
    if (m_automaticUpdates == enabled)
        return;
    m_automaticUpdates = enabled;
    qInfo() << "update: automatic updates" << (enabled ? "enabled" : "disabled");
    if (!enabled) {
        decline();
        return;
    }
    checkOnReturn();
}

void UpdateController::setChecksBlocked(bool blocked)
{
    if (m_checksBlocked == blocked)
        return;
    m_checksBlocked = blocked;
    if (blocked && m_stage == Stage::Checking)
        decline();
    if (!blocked)
        checkOnReturn();
}

void UpdateController::checkOnReturn(QDateTime now)
{
    if (m_automaticUpdates && m_stage == Stage::Idle && (!m_nextCheck.isValid() || now >= m_nextCheck))
        checkForUpdate(now);
}

QString UpdateController::checkResult() const
{
    return m_stage == Stage::Checking ? tr("Checking for updates…") : m_checkResult;
}

void UpdateController::checkNow()
{
    if (m_stage == Stage::Idle)
        checkForUpdate();
}

void UpdateController::checkForUpdate(QDateTime now)
{
    if (m_checksBlocked || !m_network || m_reply || m_download || m_verifying || m_stage == Stage::Checking
        || m_stage == Stage::Installing)
        return;
    m_nextCheck = now.addDays(1);
    m_checkResult.clear();
    m_manifestAttempts = 0;
    m_release = {};
    m_errorText.clear();
    setStage(Stage::Checking);
    requestMetadata(QUrl(QString::fromLatin1(kManifestUrl)));
}

void UpdateController::requestMetadata(const QUrl& url)
{
    if (m_stage != Stage::Checking || m_reply)
        return;
    m_manifestBytes.clear();
    QNetworkRequest request(url);
    configureRequest(request, 16000);
    request.setRawHeader("Accept", "application/json");
    m_reply = m_network->get(request);
    m_reply->setReadBufferSize(kReadBufferBytes);
    Http::verifyRedirects(m_reply, Http::Redirects::Public, trustedRedirect);
    Http::abortAfter(m_reply, 15000);
    connect(m_reply, &QNetworkReply::readyRead, this, &UpdateController::consumeMetadata);
    connect(m_reply, &QNetworkReply::finished, this, &UpdateController::finishManifestRequest);
}

void UpdateController::consumeMetadata()
{
    if (!m_reply)
        return;
    while (m_reply->bytesAvailable() > 0) {
        const QByteArray bytes
            = m_reply->read(qMin<qint64>(kReadBufferBytes, kMaximumManifestBytes - m_manifestBytes.size() + 1));
        if (bytes.isEmpty())
            break;
        m_manifestBytes += bytes;
        if (m_manifestBytes.size() > kMaximumManifestBytes) {
            resetDownload();
            m_manifestBytes.clear();
            qWarning() << "update: metadata exceeds the safe size limit";
            m_checkResult = tr("Couldn’t check for updates. Try again later.");
            setStage(Stage::Idle);
            return;
        }
    }
}

void UpdateController::finishManifestRequest()
{
    consumeMetadata();
    if (!m_reply)
        return;
    QNetworkReply *reply = m_reply;
    m_reply = nullptr;
    const int status = Http::status(reply);
    const bool validResponse = reply->error() == QNetworkReply::NoError && status == 200;
    const auto retryDelay = Http::retryDelay(reply, m_manifestAttempts);
    const auto networkError = reply->error();
    reply->deleteLater();
    if (m_stage != Stage::Checking)
        return;
    if (!validResponse) {
        if (retryDelay) {
            ++m_manifestAttempts;
            m_manifestRetry.start(*retryDelay);
            return;
        }
        qWarning() << "update check failed:" << status << networkError;
        m_checkResult = tr("Couldn’t check for updates. Try again later.");
        setStage(Stage::Idle);
        return;
    }

    UpdateManifestResult result
        = selectUpdate(m_manifestBytes, currentVersionCode(), m_allowPrerelease, QString::fromLatin1(kAssetKey));
    m_manifestBytes.clear();
    if (!result.error.isEmpty()) {
        qWarning() << "update manifest rejected:" << result.error;
        m_checkResult = tr("Couldn’t check for updates. Try again later.");
        setStage(Stage::Idle);
        return;
    }
    if (!result.release) {
        m_checkResult = tr("Spool is up to date.");
        setStage(Stage::Idle);
        return;
    }
    m_release = std::move(*result.release);
    m_checkResult = tr("Spool %1 is available.").arg(m_release.version);
    offerRelease();
}

void UpdateController::offerRelease()
{
    m_totalBytes = m_release.packageSize;
    m_receivedBytes = 0;
    m_bytesPerSecond = 0;
    emit progressChanged();
    setStage(Stage::Available);
}

QString UpdateController::packagePath() const
{
#if defined(SPOOL_WEBOS)
    return m_packageDirectory ? m_packageDirectory->filePath(QStringLiteral("spool-update.ipk")) : QString();
#else
    return QDir(m_cacheRoot).filePath(QStringLiteral("updates/spool-update.apk"));
#endif
}

void UpdateController::decline()
{
    if (m_stage == Stage::Installing)
        return;
    // Disconnect before abort: a cancelled metadata request must never reopen the dialog.
    resetDownload();
    m_manifestBytes.clear();
    m_waitingForPermission = false;
    if (m_packageReady) {
        QFile::remove(packagePath());
        m_packageReady = false;
    }
#if defined(SPOOL_WEBOS)
    m_packageDirectory.reset();
#endif
    m_errorText.clear();
    setStage(Stage::Idle);
}

void UpdateController::download()
{
    if (!m_network || (m_stage != Stage::Available && m_stage != Stage::Error) || m_release.packageUrl.isEmpty()
        || m_release.packageSha256.isEmpty())
        return;
    resetDownload();
    m_packageReady = false;
    m_errorText.clear();
#if defined(SPOOL_WEBOS)
    // Only this application's freshly created directory is made traversable.
    // /tmp avoids permissions on app-cache ancestors owned by another service.
    m_packageDirectory = std::make_unique<QTemporaryDir>(QStringLiteral("/tmp/spool-update-XXXXXX"));
    constexpr auto directoryPermissions = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
        | QFileDevice::ReadGroup | QFileDevice::ExeGroup | QFileDevice::ReadOther | QFileDevice::ExeOther;
    if (!m_packageDirectory->isValid() || !QFile::setPermissions(m_packageDirectory->path(), directoryPermissions)) {
#else
    if (!QDir().mkpath(QDir(m_cacheRoot).filePath(QStringLiteral("updates")))) {
#endif
        fail(tr("Could not create a safe location for the update."));
        return;
    }
    m_receivedBytes = 0;
    m_totalBytes = m_release.packageSize;
    m_bytesPerSecond = 0;
    m_lastSpeedBytes = 0;
    m_lastSpeedMs = 0;
    m_speedClock.start();
    m_speedTimer.start();
    emit progressChanged();
    setStage(Stage::Downloading);
    if (m_stage != Stage::Downloading)
        return;

    QNetworkRequest request(m_release.packageUrl);
    configureRequest(request, 30000);
    request.setRawHeader("Accept", "application/octet-stream");
    m_download = new RangedDownload(m_network, request, packagePath(), this);
    m_download->setLanes(2);
    m_download->setExpectedBytes(m_release.packageSize);
    m_download->setRedirectValidator(trustedRedirect);
    connect(m_download, &RangedDownload::progress, this, [this] {
        m_receivedBytes = m_download->receivedBytes();
        emit progressChanged();
    });
    connect(m_download, &RangedDownload::finished, this, &UpdateController::finishDownload);
    m_download->start();
}

void UpdateController::finishDownload(const QString& error)
{
    m_download->deleteLater();
    m_download = nullptr;
    m_speedTimer.stop();
    if (!error.isEmpty()) {
        QFile::remove(packagePath());
        fail(tr("The update download failed: %1").arg(error));
        return;
    }
    // The parts arrive out of order, so the package is hashed once it is
    // whole, and off the GUI thread: it is tens of megabytes on a television.
    m_verifying = true;
    const quint64 verification = ++m_verification;
    Async::background([path = packagePath()] {
        QFile file(path);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? hash.result().toHex() : QByteArray();
    }).then(this, [this, verification](const QByteArray& digest) { verifyPackage(verification, digest); });
}

void UpdateController::verifyPackage(quint64 verification, const QByteArray& digest)
{
    if (verification != m_verification || m_stage != Stage::Downloading)
        return;
    m_verifying = false;
    if (digest != m_release.packageSha256) {
        QFile::remove(packagePath());
        fail(digest.isEmpty() ? tr("The downloaded update could not be read back.")
                              : tr("The downloaded package did not match its checksum and was discarded."));
        return;
    }
#if defined(SPOOL_WEBOS)
    constexpr auto packagePermissions
        = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther;
    if (!QFile::setPermissions(packagePath(), packagePermissions)) {
        QFile::remove(packagePath());
        fail(tr("The verified IPK could not be made readable by the installer service."));
        return;
    }
#endif
    m_bytesPerSecond = 0;
    emit progressChanged();
    m_packageReady = true;
    setStage(Stage::Ready);
    // Choosing to download was choosing to update; a second press to install
    // asked the same question again.
    install();
}

void UpdateController::cancelDownload()
{
    if (m_stage != Stage::Downloading)
        return;
    resetDownload();
    m_receivedBytes = 0;
    m_bytesPerSecond = 0;
    emit progressChanged();
    setStage(Stage::Available);
}

void UpdateController::install()
{
    if (!m_packageReady || (m_stage != Stage::Ready && m_stage != Stage::PermissionRequired))
        return;
#if defined(SPOOL_ANDROID)
    if (!AndroidUpdateInstaller::canRequestPackageInstalls()) {
        setStage(Stage::PermissionRequired);
        return;
    }
    if (!AndroidUpdateInstaller::install(packagePath()))
        fail(tr("Android could not open the package installer."));
#elif defined(SPOOL_WEBOS)
    if (m_installer->isRunning())
        return;
    // The service may terminate this process to replace the application. Do not
    // remove the file during application teardown while the service still uses it.
    m_packageDirectory->setAutoRemove(false);
    setStage(Stage::Installing);
    m_installer->install(packagePath());
#endif
}

void UpdateController::openInstallSettings()
{
#if defined(SPOOL_ANDROID)
    if (m_stage != Stage::PermissionRequired)
        return;
    if (!AndroidUpdateInstaller::openInstallSettings()) {
        fail(tr("Android could not open the ‘Install unknown apps’ setting."));
        return;
    }
    m_waitingForPermission = true;
#endif
}

void UpdateController::retry()
{
    if (m_stage != Stage::Error)
        return;
    if (m_packageReady) {
        m_errorText.clear();
        setStage(Stage::Ready);
        install();
        return;
    }
    if (!m_release.packageUrl.isEmpty() && !m_release.packageSha256.isEmpty())
        download();
    else
        checkForUpdate();
}

void UpdateController::setStage(Stage stage)
{
    if (m_stage == stage)
        return;
    m_stage = stage;
    emit changed();
}

void UpdateController::fail(QString message)
{
    m_errorText = Diagnostics::userError(message, UserErrorFormatter::Context::Update);
    setStage(Stage::Error);
}

void UpdateController::resetDownload()
{
    m_manifestRetry.stop();
    m_speedTimer.stop();
    if (m_reply) {
        disconnect(m_reply, nullptr, this, nullptr);
        m_reply->abort();
        m_reply->deleteLater();
        m_reply = nullptr;
    }
    ++m_verification;
    if (m_download || m_verifying) {
        if (m_download) {
            disconnect(m_download, nullptr, this, nullptr);
            m_download->abort();
            m_download->deleteLater();
            m_download = nullptr;
        }
        m_verifying = false;
        QFile::remove(packagePath());
    }
}

} // namespace Spool
