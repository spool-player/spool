#include "common/TlsTrust.h"
#include "TestWait.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QSettings>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>

#include <cstdlib>
#include <iostream>

using Spool::TlsTrustController;

namespace Spool {
struct TlsTrustTestAccess {
    static void endSession(TlsTrustController& trust)
    {
        trust.m_sessionCertificates.clear();
    }

    static void enqueue(
        TlsTrustController& trust, const QUrl& url, const QSslCertificate& certificate, const QString& source)
    {
        trust.enqueueDecision(TlsTrustController::Decision {
            url, certificate, { QSslError(QSslError::SelfSignedCertificate, certificate) }, nullptr, nullptr, source });
    }
};
} // namespace Spool

namespace {

using SpoolTests::require;

QByteArray fixture(const char *name)
{
    QFile file(SpoolTests::fixturePath("tests/fixtures/") + QString::fromLatin1(name));
    require(file.open(QIODevice::ReadOnly), "TLS fixture could not be opened");
    return file.readAll();
}

class LocalTlsServer final : public QTcpServer {
public:
    LocalTlsServer(QSslCertificate certificate, QSslKey key)
        : m_certificate(std::move(certificate))
        , m_key(std::move(key))
    {
    }

    int requests = 0;

protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto *socket = new QSslSocket(this);
        if (!socket->setSocketDescriptor(descriptor)) {
            socket->deleteLater();
            return;
        }
        socket->setLocalCertificate(m_certificate);
        socket->setPrivateKey(m_key);
        connect(socket, &QSslSocket::readyRead, socket, [this, socket]() {
            ++requests;
            socket->readAll();
            socket->write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
            socket->flush();
            socket->disconnectFromHost();
        });
        connect(socket, &QSslSocket::disconnected, socket, &QObject::deleteLater);
        socket->startServerEncryption();
    }

private:
    QSslCertificate m_certificate;
    QSslKey m_key;
};

struct RequestResult {
    QNetworkReply::NetworkError error = QNetworkReply::UnknownNetworkError;
    QByteArray body;
};

RequestResult request(QNetworkAccessManager& manager, const QUrl& url, const char *step)
{
    QNetworkReply *reply = manager.get(QNetworkRequest(url));
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    // Every request here talks to a loopback fixture and settles in
    // milliseconds, so this ceiling only bounds a hang. Keep it well clear of
    // the seconds a cold TLS backend can cost on a loaded CI runner: a tight
    // budget turns runner load into a spurious failure.
    timeout.setInterval(30'000);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timeout.start();
    loop.exec();
    if (!timeout.isActive()) {
        reply->abort();
        std::cerr << "TLS fixture request timed out: " << step << '\n';
        std::exit(EXIT_FAILURE);
    }
    const RequestResult result { reply->error(), reply->readAll() };
    manager.clearConnectionCache();
    reply->deleteLater();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return result;
}

} // namespace

SPOOL_TEST_MAIN("tls-trust")
{
    QCoreApplication app(argc, argv);
    std::cout << "Qt TLS backend: " << QSslSocket::activeBackend().toStdString() << std::endl;
    QCoreApplication::setOrganizationName(QStringLiteral("SpoolTests"));
    QCoreApplication::setApplicationName(QStringLiteral("TlsTrustTest"));

    QTemporaryDir settingsDirectory;
    require(settingsDirectory.isValid(), "temporary settings directory was not created");
    qputenv("SPOOL_CACHE_HOME", settingsDirectory.path().toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory.path());
    QSettings().clear();

    const QSslCertificate certificate(fixture("tls-test-cert.pem"), QSsl::Pem);
    const QSslKey key(fixture("tls-test-key.pem"), QSsl::Rsa, QSsl::Pem, QSsl::PrivateKey);
    require(!certificate.isNull() && !key.isNull(), "TLS fixtures did not parse");

    require(TlsTrustController::endpointKey(QUrl(QStringLiteral("https://Server.Example")))
            == TlsTrustController::endpointKey(QUrl(QStringLiteral("wss://server.example:443/socket"))),
        "HTTPS API and secure WebSocket should share one exact endpoint trust decision");
    require(TlsTrustController::endpointKey(QUrl(QStringLiteral("https://server.example")))
            != TlsTrustController::endpointKey(QUrl(QStringLiteral("https://server.example:8443"))),
        "certificate trust must not spread to another port");
    require(TlsTrustController::endpointKey(QUrl(QStringLiteral("https://server.example")))
            != TlsTrustController::endpointKey(QUrl(QStringLiteral("https://other.example"))),
        "certificate trust must not spread to another host");
    require(TlsTrustController::displayFingerprint(certificate).count(QLatin1Char(':')) == 31,
        "SHA-256 fingerprint should be displayed as 32 colon-separated bytes");

    LocalTlsServer server(certificate, key);
    require(server.listen(QHostAddress::LocalHost), "local TLS fixture server did not listen");
    // The fixture certificate carries an IP SAN, so address the server the way
    // it listens. Resolving "localhost" makes Windows try ::1 first and wait
    // out the happy-eyeballs delay before reaching the IPv4 listener.
    const QUrl url(QStringLiteral("https://127.0.0.1:%1/test").arg(server.serverPort()));

    TlsTrustController trust;
    QNetworkAccessManager manager;
    // Nothing here leaves the loopback interface, and Windows proxy
    // auto-discovery blocks the first request for seconds while it probes for
    // a WPAD server that CI runners do not have.
    QNetworkProxyFactory::setUseSystemConfiguration(false);
    manager.setProxy(QNetworkProxy::NoProxy);
    trust.attachNetworkAccessManager(&manager, QStringLiteral("TLS fixture"));

    require(request(manager, url, "unknown certificate").error != QNetworkReply::NoError,
        "an unknown self-signed certificate should fail closed");
    require(trust.pending(), "an unknown certificate should create a blocking trust decision");
    require(trust.pendingAuthority() == TlsTrustController::authority(url),
        "trust decision should identify the exact authority");
    require(trust.pendingFingerprint() == TlsTrustController::displayFingerprint(certificate),
        "trust decision should expose the peer SHA-256 fingerprint");
    require(!trust.pendingErrors().isEmpty() && trust.pendingSource() == QStringLiteral("TLS fixture"),
        "trust decision should expose the verification error and request source");

    require(server.requests == 0, "no HTTP request leaves while the certificate is untrusted");
    trust.trustOnce();
    const RequestResult once = request(manager, url, "trust once");
    require(once.error == QNetworkReply::NoError && once.body == QByteArrayLiteral("ok"),
        "Trust Once should allow a matching request");
    require(request(manager, url, "after trust once").error == QNetworkReply::NoError && !trust.pending(),
        "Trust Once should last across connections in this session");
    require(server.requests == 2, "the server received both authorized requests");
    require(trust.trustedCertificate(url) == certificate, "playback can use this session's certificate");
    require(!TlsTrustController().isTrusted(url, certificate), "session trust ends when Spool closes");
    require(!trust.isTrusted(QUrl(QStringLiteral("https://localhost:%1").arg(server.serverPort())), certificate),
        "session trust must not spread to another host");
    require(!trust.isTrusted(QUrl(QStringLiteral("https://127.0.0.1:1")), certificate),
        "session trust must not spread to another port");
    Spool::TlsTrustTestAccess::endSession(trust);
    require(request(manager, url, "new session").error != QNetworkReply::NoError && trust.pending(),
        "the next session must ask again");

    trust.remember();
    const RequestResult remembered = request(manager, url, "remember");
    require(remembered.error == QNetworkReply::NoError && remembered.body == QByteArrayLiteral("ok"),
        "Remember should allow later requests with the same endpoint fingerprint");
    require(trust.isTrusted(url, certificate), "remembered certificate should be trusted for its exact endpoint");
    require(!trust.isTrusted(QUrl(QStringLiteral("https://127.0.0.1:8443")), certificate),
        "remembered certificate should not spread to another port");
    require(trust.rememberedCertificates().size() == 1,
        "remembered certificate management should list the stored endpoint");

    TlsTrustController restored;
    require(restored.isTrusted(url, certificate), "remembered certificate should survive controller reconstruction");
    const QString storedKey
        = restored.rememberedCertificates().constFirst().toMap().value(QStringLiteral("key")).toString();
    restored.removeRemembered(storedKey);
    require(!restored.isTrusted(url, certificate) && restored.rememberedCertificates().isEmpty(),
        "forgetting a certificate should remove both trust and management metadata");

    {
        QTemporaryDir directory;
        require(directory.isValid(), "a private playback bundle directory exists");
        restored.rememberCertificate(url, certificate);
        const auto saved = QSettings().allKeys();
        require(std::ranges::count_if(saved, [](const QString& key) { return key.endsWith("/version"); })
                == std::ranges::count_if(saved, [](const QString& key) { return key.endsWith("/fingerprint"); }),
            "every remembered certificate carries a version");
        const auto path = Spool::writeTrustBundle(directory.path(), restored.rememberedCertificatePems());
#if defined(Q_OS_LINUX) && !defined(SPOOL_ANDROID) && !defined(SPOOL_WEBOS)
        require(QDir(settingsDirectory.path()).mkpath("tls"), "temporary leaf cache");
        QFile leaf(settingsDirectory.filePath(
            "tls/" + QString::fromLatin1(TlsTrustController::fingerprint(certificate)) + ".pem"));
        require(leaf.open(QIODevice::WriteOnly) && leaf.write(certificate.toPem()) > 0, "playback cached a leaf");
        leaf.close();
#endif
        QUrl shared = url;
        shared.setScheme("wss");
        shared.setPath("/socket");
        restored.forgetUnusedOrigins({ url }, { shared }, directory.path());
        require(restored.isTrusted(url, certificate), "a kept account still needs this server's certificate");
#if defined(Q_OS_LINUX) && !defined(SPOOL_ANDROID) && !defined(SPOOL_WEBOS)
        require(leaf.exists(), "a shared server keeps the playback leaf");
#endif
        restored.forgetUnusedOrigins({ shared }, {}, directory.path());
#if defined(Q_OS_LINUX) && !defined(SPOOL_ANDROID) && !defined(SPOOL_WEBOS)
        require(!leaf.exists(), "forgetting the last endpoint erases the cached leaf");
#endif
        QFile bundle(path);
        require(restored.rememberedCertificates().isEmpty() && !TlsTrustController().isTrusted(url, certificate)
                && (!bundle.exists()
                    || (bundle.open(QIODevice::ReadOnly) && !bundle.readAll().contains(certificate.toPem()))),
            "the last removal forgets the endpoint on disk and in playback's bundle");
    }

#if defined(Q_OS_UNIX)
    {
        QTemporaryDir directory;
        restored.rememberCertificate(url, certificate);
        const auto path = Spool::writeTrustBundle(directory.path(), restored.rememberedCertificatePems());
        if (!QSslConfiguration::defaultConfiguration().caCertificates().isEmpty()) {
            require(QFile::setPermissions(path, QFileDevice::ReadOwner), "make the bundle read only");
            restored.forgetUnusedOrigins({ url }, {}, directory.path());
            require(QFile::exists(path), "a failed bundle rewrite does not delete the existing bundle");
        }
    }
#endif
    trust.removeRemembered(storedKey);
    require(request(manager, url, "after forgetting").error != QNetworkReply::NoError && trust.pending(),
        "a forgotten certificate should fail closed on the next request");
    trust.cancel();
    require(!trust.pending(), "Cancel should reject and clear the pending trust decision");

    // Concurrent requests matching the same endpoint and certificate fingerprint
    // must be drained together on Trust Once and Cancel, while preserving
    // distinct endpoints and without making Cancel a lasting refusal.
    {
        LocalTlsServer secondServer(certificate, key);
        require(secondServer.listen(QHostAddress::LocalHost), "second TLS fixture server did not listen");
        const QUrl secondUrl(QStringLiteral("https://127.0.0.1:%1/other").arg(secondServer.serverPort()));

        int resolvedCount = 0;
        const auto resolveSpy = QObject::connect(&trust, &TlsTrustController::decisionResolved,
            [&resolvedCount](const QString&, bool, bool) { ++resolvedCount; });

        const auto fireConcurrent = [&](const QUrl& target, int count) {
            QList<QNetworkReply *> replies;
            for (int i = 0; i < count; ++i)
                replies.append(manager.get(QNetworkRequest(target)));
            SpoolTests::waitForEvent(
                [&] {
                    for (QNetworkReply *reply : replies) {
                        if (!reply->isFinished())
                            return false;
                    }
                    return true;
                },
                30'000);
            for (QNetworkReply *reply : replies) {
                require(reply->isFinished() && reply->error() != QNetworkReply::NoError,
                    "concurrent unknown TLS request fails closed");
                reply->deleteLater();
            }
            manager.clearConnectionCache();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };

        resolvedCount = 0;
        fireConcurrent(url, 2);
        require(trust.pending() && trust.pendingAuthority() == TlsTrustController::authority(url),
            "concurrent TLS errors enter pending prompt");
        trust.trustOnce();
        require(!trust.pending() && resolvedCount == 2,
            "Trust Once drains queued concurrent requests for the same endpoint and certificate");
        const RequestResult afterConcurrentOnce = request(manager, url, "retry after concurrent trust once");
        require(
            afterConcurrentOnce.error == QNetworkReply::NoError && afterConcurrentOnce.body == QByteArrayLiteral("ok"),
            "Trust Once still permits the immediate retry request");

        // A queued request for the same endpoint with a different certificate
        // fingerprint must NOT be drained by Trust Once or Cancel.
        const QSslCertificate otherCertificate(fixture("tls-test-second-cert.pem"), QSsl::Pem);
        require(!otherCertificate.isNull() && otherCertificate != certificate, "second TLS fixture certificate parses");
        resolvedCount = 0;
        Spool::TlsTrustTestAccess::endSession(trust);
        fireConcurrent(url, 1);
        Spool::TlsTrustTestAccess::enqueue(trust, url, otherCertificate, QStringLiteral("rotated-cert"));
        require(trust.pending() && trust.pendingFingerprint() == TlsTrustController::displayFingerprint(certificate),
            "initial certificate leads the queue");
        trust.trustOnce();
        require(trust.pending()
                && trust.pendingFingerprint() == TlsTrustController::displayFingerprint(otherCertificate)
                && resolvedCount == 1,
            "Trust Once does not drain queued requests with another certificate fingerprint");
        trust.cancel();
        require(
            !trust.pending() && resolvedCount == 2, "Cancel settles the remaining queued different-certificate prompt");
        require(request(manager, url, "session trust after fingerprint split").error == QNetworkReply::NoError,
            "session trust for original certificate");

        resolvedCount = 0;
        Spool::TlsTrustTestAccess::endSession(trust);
        fireConcurrent(url, 1);
        Spool::TlsTrustTestAccess::enqueue(trust, url, otherCertificate, QStringLiteral("rotated-cert-cancel"));
        require(trust.pending() && trust.pendingFingerprint() == TlsTrustController::displayFingerprint(certificate),
            "initial certificate leads the queue before Cancel");
        trust.cancel();
        require(trust.pending()
                && trust.pendingFingerprint() == TlsTrustController::displayFingerprint(otherCertificate)
                && resolvedCount == 1,
            "Cancel does not drain queued requests with another certificate fingerprint");
        trust.cancel();
        require(
            !trust.pending() && resolvedCount == 2, "Cancel clears the remaining queued different-certificate prompt");

        // A queued request for a different endpoint must NOT be drained by Trust Once.
        resolvedCount = 0;
        fireConcurrent(url, 1);
        fireConcurrent(secondUrl, 1);
        require(trust.pending() && trust.pendingAuthority() == TlsTrustController::authority(url),
            "first endpoint leads the queue");
        trust.trustOnce();
        require(trust.pending() && trust.pendingAuthority() == TlsTrustController::authority(secondUrl)
                && resolvedCount == 1,
            "Trust Once does not drain queued requests for another endpoint");
        trust.cancel();
        require(!trust.pending(), "Cancel clears the remaining second endpoint");

        require(request(manager, url, "session trust").error == QNetworkReply::NoError, "session trust for url");

        Spool::TlsTrustTestAccess::endSession(trust);
        // Cancel drains matching queued concurrent requests, and is NOT a lasting refusal.
        resolvedCount = 0;
        fireConcurrent(url, 2);
        require(trust.pending(), "concurrent failures open prompt before Cancel");
        trust.cancel();
        require(!trust.pending() && resolvedCount == 2,
            "Cancel drains matching concurrent queued requests without re-prompting");
        require(request(manager, url, "fresh request after Cancel").error != QNetworkReply::NoError && trust.pending(),
            "Cancel must not become a lasting refusal for future requests");
        trust.cancel();
        require(!trust.pending(), "cleanup after Cancel refusal check");
        QObject::disconnect(resolveSpy);
    }

    QTemporaryDir bundleDirectory;
    require(bundleDirectory.isValid(), "trust bundle test directory opens");
    const QByteArray rememberedPem = certificate.toPem();
    const QString bundlePath = Spool::writeTrustBundle(bundleDirectory.path(), { rememberedPem });
    require(!bundlePath.isEmpty(), "trust bundle writes with remembered certificate");
    {
        QFile bundleFile(bundlePath);
        require(bundleFile.open(QIODevice::ReadOnly), "written trust bundle is readable");
        require(bundleFile.readAll().contains(rememberedPem), "trust bundle includes remembered certificate PEM");
    }
    const QDateTime sentinelMtime = QDateTime::fromSecsSinceEpoch(1'700'000'000);
    {
        QFile bundleFile(bundlePath);
        require(bundleFile.open(QIODevice::ReadWrite)
                && bundleFile.setFileTime(sentinelMtime, QFileDevice::FileModificationTime),
            "trust bundle sentinel mtime applies");
    }
    require(QFileInfo(bundlePath).lastModified() == sentinelMtime, "sentinel mtime sticks before rewrite check");
    require(Spool::writeTrustBundle(bundleDirectory.path(), { rememberedPem }) == bundlePath,
        "unchanged trust bundle call returns bundle path");
    require(QFileInfo(bundlePath).lastModified() == sentinelMtime,
        "unchanged system and remembered certificates skip rewriting the trust bundle");
    const QSslCertificate secondCertificate(fixture("tls-test-second-cert.pem"), QSsl::Pem);
    require(!secondCertificate.isNull() && secondCertificate != certificate,
        "second TLS fixture parses as a distinct certificate");
    Spool::TlsTrustTestAccess::enqueue(trust, url, certificate, "renewal");
    trust.trustOnce();
    trust.rememberCertificate(url, secondCertificate);
    require(trust.trustedCertificate(url) == secondCertificate && !trust.isTrusted(url, certificate),
        "remembering a renewal replaces session trust");
    Spool::TlsTrustTestAccess::enqueue(trust, url, certificate, "replacement");
    trust.trustOnce();
    trust.removeRemembered(storedKey);
    require(trust.trustedCertificate(url).isNull(), "forgetting an endpoint also clears session trust");
    const QByteArray secondPem = secondCertificate.toPem();
    require(Spool::writeTrustBundle(bundleDirectory.path(), { secondPem }) == bundlePath,
        "updated trust bundle call returns bundle path");
    {
        QFile bundleFile(bundlePath);
        require(bundleFile.open(QIODevice::ReadOnly), "updated trust bundle is readable");
        const QByteArray updated = bundleFile.readAll();
        require(updated.contains(secondPem) && !updated.contains(rememberedPem),
            "replacing the remembered certificate updates trust bundle");
    }
    require(QFileInfo(bundlePath).lastModified() != sentinelMtime, "changed certificates rewrite trust bundle");

    // With nothing remembered the bundle is the platform store alone. Qt's
    // SecureTransport backend (iOS and tvOS) exposes no CA certificates, so
    // there is nothing to write and playback takes its fallback trust.
    const QString unrememberedPath = Spool::writeTrustBundle(bundleDirectory.path(), {});
    if (QSslConfiguration::defaultConfiguration().caCertificates().isEmpty()) {
        require(unrememberedPath.isEmpty(), "an empty platform store with nothing remembered writes no trust bundle");
    } else {
        require(unrememberedPath == bundlePath, "the platform store alone writes the trust bundle");
        QFile bundleFile(bundlePath);
        require(bundleFile.open(QIODevice::ReadOnly), "platform-only trust bundle is readable");
        require(
            !bundleFile.readAll().contains(secondPem), "forgetting every remembered certificate updates trust bundle");
    }

    std::cout << "tls-trust: ok\n";
    return EXIT_SUCCESS;
}
