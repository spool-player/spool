#include "platform/UpdateController.h"

#include "TestMain.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTemporaryDir>
#include <QVersionNumber>

#include <cstring>
#include <limits>

using namespace Spool;

namespace {
using SpoolTests::require;
using SpoolTests::waitUntil;

// Every request terminates here, including the hardcoded HTTPS metadata and
// package URLs. No socket or real internet transport is ever created.
class Reply final : public QNetworkReply {
public:
    Reply(const QNetworkRequest& request, QByteArray bytes, int status, NetworkError error, QObject *parent)
        : QNetworkReply(parent)
        , m_bytes(std::move(bytes))
        , m_error(error)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(QNetworkAccessManager::GetOperation);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        setHeader(QNetworkRequest::ContentLengthHeader, m_bytes.size());
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }
    void abort() override
    {
        if (isFinished())
            return;
        setError(OperationCanceledError, QStringLiteral("fixture cancellation"));
        setFinished(true);
        emit finished();
    }
    void deliver()
    {
        if (isFinished())
            return;
        if (m_error != NoError)
            setError(m_error, QStringLiteral("fixture network failure"));
        m_readable = true;
        emit readyRead();
        if (!isFinished()) {
            setFinished(true);
            emit finished();
        }
    }
    qint64 bytesAvailable() const override
    {
        return (m_readable ? m_bytes.size() - m_offset : 0) + QNetworkReply::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 maximum) override
    {
        const qint64 count = qMin(maximum, m_readable ? m_bytes.size() - m_offset : 0);
        if (!count)
            return -1;
        std::memcpy(data, m_bytes.constData() + m_offset, size_t(count));
        m_offset += count;
        return count;
    }

private:
    QByteArray m_bytes;
    NetworkError m_error;
    qint64 m_offset = 0;
    bool m_readable = false;
};

class Network final : public QNetworkAccessManager {
public:
    QByteArray metadata;
    QByteArray package = QByteArrayLiteral("deterministic update package");
    int metadataStatus = 200;
    int packageStatus = 200;
    QNetworkReply::NetworkError metadataError = QNetworkReply::NoError;
    QNetworkReply::NetworkError packageError = QNetworkReply::NoError;
    std::vector<QNetworkRequest> requests;
    std::vector<QPointer<Reply>> replies;
    void deliverLast()
    {
        require(!replies.empty() && replies.back(), "a controlled network request is pending");
        replies.back()->deliver();
    }
    void deliverWithRetries(int retries)
    {
        deliverLast();
        for (int retry = 0; retry < retries; ++retry) {
            const auto requestsBeforeRetry = requests.size();
            waitUntil([&] { return requests.size() > requestsBeforeRetry; }, "a transient failure is retried");
            deliverLast();
        }
    }

protected:
    QNetworkReply *createRequest(Operation operation, const QNetworkRequest& request, QIODevice *) override
    {
        require(operation == GetOperation, "update uses GET only");
        const bool manifest = request.rawHeader("Accept") == QByteArrayLiteral("application/json");
        auto *reply = new Reply(request, manifest ? metadata : package, manifest ? metadataStatus : packageStatus,
            manifest ? metadataError : packageError, this);
        requests.push_back(request);
        replies.emplace_back(reply);
        return reply;
    }
};

int currentCode()
{
    const auto version = QVersionNumber::fromString(QStringLiteral(SPOOL_VERSION));
    return version.majorVersion() * 100000000 + version.minorVersion() * 100000 + version.microVersion() * 100 + 99;
}

QJsonObject release(int code, const QByteArray& package, QString label = QStringLiteral("1.0.0"))
{
    QJsonObject assets;
    for (const QString& key : { QStringLiteral("arm"), QStringLiteral("arm64-v8a"), QStringLiteral("armeabi-v7a"),
             QStringLiteral("x86_64") }) {
        assets.insert(key,
            QJsonObject {
                { QStringLiteral("url"),
                    QStringLiteral("https://github.com/spool-player/spool/releases/download/v1/pkg-") + key },
                { QStringLiteral("sha256"),
                    QString::fromLatin1(
                        QCryptographicHash::hash(package, QCryptographicHash::Sha256).toHex().toUpper()) },
                { QStringLiteral("size"), package.size() },
            });
    }
    return {
        { QStringLiteral("channel"), QStringLiteral("release") },
        { QStringLiteral("version"), label },
        { QStringLiteral("versionCode"), code },
        { QStringLiteral("notes"), QStringLiteral("fixture release notes") },
        { QStringLiteral("releaseUrl"), QStringLiteral("https://github.com/spool-player/spool/releases/tag/v1") },
        { QStringLiteral("assets"), assets },
    };
}

QByteArray manifest(const QJsonArray& releases)
{
    return QJsonDocument(
        QJsonObject { { QStringLiteral("schemaVersion"), 1 }, { QStringLiteral("releases"), releases } })
        .toJson(QJsonDocument::Compact);
}

void offer(Network& network, UpdateController& controller)
{
    network.metadata = manifest({ release(currentCode() + 1, network.package) });
    controller.setAutomaticUpdatesEnabled(true);
    require(controller.stage() == QStringLiteral("checking") && network.requests.size() == 1,
        "enabling automatic updates begins one check");
    controller.setAutomaticUpdatesEnabled(true);
    require(network.requests.size() == 1, "enabling twice cannot duplicate the check");
    network.deliverLast();
    require(controller.stage() == QStringLiteral("available") && controller.version() == QStringLiteral("1.0.0")
            && controller.notes() == QStringLiteral("fixture release notes") && controller.errorText().isEmpty()
            && controller.totalBytes() == network.package.size() && controller.progress() == 0,
        "valid metadata offers the selected package with clean progress");
}

QString packagePath(const QTemporaryDir& directory)
{
    return directory.filePath(QStringLiteral("updates/spool-update.apk"));
}

void versionAndAssetEdges()
{
    const QByteArray bytes("package");
    // Human version labels are presentation only: numeric build ordering must
    // survive double-digit components, prerelease labels and INT_MAX builds.
    const auto older = release(currentCode() + 1, bytes, QStringLiteral("99.99.99"));
    const auto newer = release(std::numeric_limits<int>::max(), bytes, QStringLiteral(" 0.1.0-beta.10 "));
    for (const QString& key : { QStringLiteral("arm"), QStringLiteral("arm64-v8a"), QStringLiteral("armeabi-v7a"),
             QStringLiteral("x86_64") }) {
        const auto result = selectUpdate(manifest({ newer, older }), currentCode(), true, key);
        require(result.error.isEmpty() && result.release && result.release->version == QStringLiteral("0.1.0-beta.10")
                && result.release->versionCode == std::numeric_limits<int>::max()
                && result.release->packageUrl.path().endsWith(QStringLiteral("pkg-") + key)
                && result.release->packageSha256 == QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex(),
            "build-code edge, exact ABI selection and uppercase hash normalization");
        require(!selectUpdate(manifest({ newer }), std::numeric_limits<int>::max(), true, key).release,
            "maximum current build cannot wrap into a false upgrade");
    }
    Network network;
    QTemporaryDir directory;
    require(directory.isValid(), "update cache directory exists");
    UpdateController controller(&network, directory.path());
    network.metadata = manifest({ release(currentCode(), bytes), release(currentCode() - 1, bytes) });
    controller.setAutomaticUpdatesEnabled(true);
    network.deliverLast();
    require(
        controller.stage() == QStringLiteral("idle"), "controller maps its actual VERSION to the current build code");
}

void manualCheck()
{
    Network network;
    QTemporaryDir directory;
    UpdateController controller(&network, directory.path());
    network.metadata = manifest({});
    controller.checkNow();
    require(network.requests.size() == 1, "manual check requests the manifest");
    network.deliverLast();
    require(controller.checkResult() == QStringLiteral("Spool is up to date."),
        "the row shows a successful check even without a new release");
    network.metadata = QByteArrayLiteral("invalid");
    controller.checkNow();
    network.deliverLast();
    require(controller.stage() == QStringLiteral("idle")
            && controller.checkResult().contains("try again", Qt::CaseInsensitive),
        "manual failure stays in the row");
}

void checksOnReturn()
{
    Network network;
    QTemporaryDir directory;
    UpdateController controller(&network, directory.path());
    network.metadata = manifest({});
    controller.setAutomaticUpdatesEnabled(true);
    network.deliverLast();
    const auto tomorrow = QDateTime::currentDateTimeUtc().addDays(1);
    controller.checkOnReturn(tomorrow.addSecs(-3600));
    require(network.requests.size() == 1, "return before a day cannot repeat the startup check");
    controller.setChecksBlocked(true);
    controller.checkOnReturn(tomorrow);
    controller.checkNow();
    require(network.requests.size() == 1, "no checks during playback or offline");
    controller.setChecksBlocked(false);
    controller.checkOnReturn(tomorrow);
    require(network.requests.size() == 2, "the first eligible return checks for updates");
    network.deliverLast();
    controller.checkOnReturn(tomorrow.addSecs(3600));
    require(network.requests.size() == 2, "returning again the same day does not check twice");
    controller.checkNow();
    controller.setChecksBlocked(true);
    require(network.replies.back()->isFinished() && controller.stage() == "idle", "playback cancels a pending check");
    controller.setAutomaticUpdatesEnabled(false);
    controller.setChecksBlocked(false);
    controller.checkOnReturn(tomorrow.addDays(2));
    require(network.requests.size() == 3, "manual checks do not turn notifications back on");
}

void quietBackgroundFailures()
{
    for (int scenario = 0; scenario < 5; ++scenario) {
        Network network;
        QTemporaryDir directory;
        UpdateController controller(&network, directory.path());
        QStringList stages;
        QObject::connect(
            &controller, &UpdateController::changed, &controller, [&] { stages.append(controller.stage()); });
        if (scenario == 0)
            network.metadataError = QNetworkReply::TimeoutError;
        else if (scenario == 1)
            network.metadataStatus = 503;
        else if (scenario == 2)
            network.metadata = QByteArrayLiteral("not JSON");
        else if (scenario == 3)
            network.metadata = QByteArray(512 * 1024 + 1, 'x');
        else
            network.metadata = manifest({});
        const int retries = scenario < 2 ? 2 : 0;
        controller.setAutomaticUpdatesEnabled(true);
        network.deliverWithRetries(retries);
        require(stages == QStringList { QStringLiteral("checking"), QStringLiteral("idle") }
                && controller.errorText().isEmpty() && controller.version().isEmpty(),
            "background failures and empty checks remain quiet, never offering an error dialog");
        controller.download();
        controller.retry();
        require(network.requests.size() == static_cast<size_t>(1 + retries),
            "idle failure cannot accidentally start a download");
    }
}

void verifiedPackageAndDecline()
{
    Network network;
    QTemporaryDir directory;
    UpdateController controller(&network, directory.path());
    offer(network, controller);
    controller.download();
    require(controller.stage() == QStringLiteral("downloading")
            && network.requests.back().url().path().endsWith(QStringLiteral("pkg-arm")),
        "native test uses the webOS ARM metadata branch");
    network.deliverLast();
    waitUntil([&] { return controller.stage() != QStringLiteral("downloading"); },
        "background SHA-256 verification completes");
    require(controller.stage() == QStringLiteral("ready") && controller.progress() == 1
            && controller.receivedBytes() == network.package.size() && controller.bytesPerSecond() == 0,
        "matching SHA-256 reaches ready with complete progress");
    QFile file(packagePath(directory));
    require(file.open(QIODevice::ReadOnly) && file.readAll() == network.package, "verified package is retained intact");
    file.close();
    controller.decline();
    require(controller.stage() == QStringLiteral("idle") && !QFile::exists(file.fileName()),
        "decline removes verified package");
}

void failedDownloadsAndRetry()
{
    for (const bool badHash : { false, true }) {
        Network network;
        QTemporaryDir directory;
        UpdateController controller(&network, directory.path());
        offer(network, controller);
        const QByteArray correct = network.package;
        if (badHash)
            network.package[0] = 'X';
        else {
            network.packageStatus = 503;
            network.packageError = QNetworkReply::ServiceUnavailableError;
        }
        controller.download();
        network.deliverWithRetries(badHash ? 0 : 2);
        waitUntil([&] { return controller.stage() == QStringLiteral("error"); },
            "failed download or verification surfaces actionable error");
        require(!controller.errorText().isEmpty() && !QFile::exists(packagePath(directory))
                && controller.bytesPerSecond() == 0,
            "download and SHA-256 failures discard the partial package");
        if (badHash)
            require(controller.errorText().contains(QStringLiteral("checksum")), "hash mismatch is identified");
        network.package = correct;
        network.packageStatus = 200;
        network.packageError = QNetworkReply::NoError;
        controller.retry();
        require(controller.stage() == QStringLiteral("downloading") && controller.errorText().isEmpty(),
            "retry clears stale error");
        network.deliverLast();
        waitUntil([&] { return controller.stage() == QStringLiteral("ready"); }, "retry verifies successfully");
        controller.decline();
    }
}

void cancellationAndDestruction()
{
    Network network;
    QTemporaryDir directory;
    auto controller = std::make_unique<UpdateController>(&network, directory.path());
    offer(network, *controller);
    controller->download();
    const QPointer<Reply> cancelled = network.replies.back();
    require(QFile::exists(packagePath(directory)), "download creates its staging file");
    controller->cancelDownload();
    require(controller->stage() == QStringLiteral("available") && controller->receivedBytes() == 0
            && !QFile::exists(packagePath(directory)) && cancelled->isFinished(),
        "cancel aborts reply and removes staging file");
    cancelled->deliver();
    require(controller->stage() == QStringLiteral("available"), "late cancelled completion cannot reopen an offer");
    controller->download();
    controller.reset();
    require(!QFile::exists(packagePath(directory)) && network.replies.back()->isFinished(),
        "destruction aborts and cleans incomplete download");

    UpdateController disabled(&network, directory.path());
    disabled.setAutomaticUpdatesEnabled(true);
    const auto pending = network.replies.back();
    disabled.setAutomaticUpdatesEnabled(false);
    pending->deliver();
    require(
        disabled.stage() == QStringLiteral("idle") && disabled.version().isEmpty() && disabled.errorText().isEmpty(),
        "disabling during metadata fetch prevents a late dialog");
}

void unwritableCache()
{
    Network network;
    QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("file"));
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "create non-directory cache fixture");
    file.close();
    UpdateController controller(&network, path);
    offer(network, controller);
    controller.download();
    require(controller.stage() == QStringLiteral("error") && network.requests.size() == 1,
        "invalid staging directory fails before making a package request");
}
} // namespace

SPOOL_TEST_MAIN("update-controller")
{
    QCoreApplication app(argc, argv);
    manualCheck();
    checksOnReturn();
    versionAndAssetEdges();
    quietBackgroundFailures();
    verifiedPackageAndDecline();
    failedDownloadsAndRetry();
    cancellationAndDestruction();
    unwritableCache();
    std::cout << "update-controller: metadata, ABI, verification, failure and cleanup passed\n";
    return EXIT_SUCCESS;
}
