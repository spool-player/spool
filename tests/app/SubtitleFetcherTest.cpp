#include "app/SubtitleFetcher.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"
#include "provider/PortableProvider.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"
#include "providers/ProviderFixture.h"
#include <QTcpServer>
#include <QTcpSocket>

#include <QCoreApplication>
#include <QEventLoop>
#include <QPointer>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>

using namespace Spool;

namespace {
using SpoolTests::require;

template <typename T> void rejects(QCoro::Task<T> task, const char *code)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        if (QByteArray(error.what()) == code)
            return;
        std::cerr << "expected " << code << ", got " << error.what() << '\n';
        std::exit(1);
    }
    require(false, "operation must reject");
}

PortableProvider *addAccount(ProviderRegistry& registry, const QString& key, const QVariantMap& capabilities)
{
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    PortableProvider *provider = nullptr;
    const auto connection
        = QObject::connect(&registry, &ProviderRegistry::sourceStarted, &loop, [&](Provider *started) {
              provider = qobject_cast<PortableProvider *>(started);
              loop.quit();
          });
    timeout.start(5000);
    const QString id = registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", key }, { "label", key },
            { "configuration", QVariantMap { { "capabilities", capabilities } } } });
    require(!id.isEmpty(), "fixture account admitted");
    if (!provider)
        loop.exec();
    QObject::disconnect(connection);
    require(provider && provider->id() == id, "fixture account starts through registry");
    return provider;
}

struct Server {
    QTcpServer server;
    QList<QByteArray> requests;
    QByteArray body = "WEBVTT\n";
    QByteArray status = "200 OK";
    QByteArray headers;
    bool stall = false;

    Server()
    {
        require(server.listen(QHostAddress::LocalHost), "loopback listener");
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, request = QByteArray {}]() mutable {
                request += socket->readAll();
                if (!request.contains("\r\n\r\n"))
                    return;
                requests.append(request);
                if (stall)
                    return;
                socket->write("HTTP/1.1 " + status + "\r\n" + headers
                    + "Connection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
    }
    QString url() const
    {
        return QString("http://127.0.0.1:%1/file").arg(server.serverPort());
    }
};
}

SPOOL_TEST_MAIN("subtitle-fetcher")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "isolated fixture directory");
    const QByteArray previousCredentials = qgetenv("SPOOL_CREDENTIAL_STORE_DIR");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
    const auto restoreCredentials = qScopeGuard([&] {
        if (previousCredentials.isNull())
            qunsetenv("SPOOL_CREDENTIAL_STORE_DIR");
        else
            qputenv("SPOOL_CREDENTIAL_STORE_DIR", previousCredentials);
    });
    auto package = ProviderFixture::package();
    QFile script(SpoolTests::fixturePath("tests/providers/fixtures/portable-provider.mjs"));
    require(script.open(QIODevice::ReadOnly), "adapter fixture opens");
    package.files["logic/provider.mjs"] = script.readAll();
    QJsonObject manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
    manifest["capabilities"] = QJsonArray { "originGrants" };
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
    const QString installs = directory.filePath("providers");
    require(ProviderPackage::install(package, installs).has_value(), "adapter fixture installs");
    DatabaseManager database;
    require(database.initialize(directory.filePath("cache.sqlite")), "isolated registry database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    auto *provider = addAccount(registry, "enabled", { { "originGrants", true } });
    Server first, second;
    SubtitleFetch request { provider->id(), "film", "version", "../../escape" };
    request.track.deliveryUrl = first.url() + "?test=1";
    request.track.subtitleFormat = "../../escape";
    request.track.subtitleHeaders = { { "Authorization", "fixture" } };
    auto fetch = [&] { return SubtitleFetcher::fetch(&registry, nullptr, request, "fetch", directory.path()); };
    rejects(fetch(), "origin_denied");
    require(
        first.requests.isEmpty() && registry.networkConsent().isEmpty(), "no local access from a remote-only account");
    int prompts = 0;
    bool approve = true;
    QObject::connect(&registry, &ProviderRegistry::networkConsentChanged, &app, [&] {
        const auto id = registry.networkConsent().value("id").toString();
        if (id.isEmpty())
            return;
        ++prompts;
        QTimer::singleShot(0, &registry, [&, id] { registry.resolveNetworkConsent(id, approve); });
    });
    QCoro::waitFor(registry.requestAccountOrigin(provider->id(), QUrl(first.url()), "setup"));
    first.status = "302 Found";
    first.headers = "Location: " + second.url().toUtf8() + "\r\n";
    approve = false;
    rejects(fetch(), "origin_denied");
    require(second.requests.isEmpty(), "no request before approval");
    approve = true;
    const auto path = QCoro::waitFor(fetch());
    require(QFileInfo(path).absolutePath() == directory.filePath("subtitles") && path.endsWith(".vtt"),
        "only hashed cache paths with safe extensions");
    require(first.requests.last().toLower().contains("authorization: fixture")
            && !second.requests.last().toLower().contains("authorization")
            && !second.requests.last().toLower().contains("referer"),
        "a redirect with a query drops private headers");
    require(prompts == 3 && QCoro::waitFor(fetch()) == path && prompts == 3
            && registry.accountOriginAllowed(provider->id(), QUrl(second.url())),
        "grant is persisted");
    request.track.deliveryUrl = second.url();
    for (auto name : { "Host", "COOKIE", "Transfer-Encoding", "content-length", "Referer", "Bad Name" }) {
        request.track.subtitleHeaders = { { name, "bad" } };
        rejects(fetch(), "header_denied");
    }
    request.track.subtitleHeaders.clear();
    second.body = "\xef\xbb\xbf  ; comment\n<HTML>";
    rejects(fetch(), "subtitle_invalid");
    for (auto hex : { "504b0304", "526172211a07", "000001ba" }) {
        second.body = QByteArray::fromHex(hex);
        rejects(fetch(), "subtitle_format_unsupported");
    }
    second.body = QByteArray::fromHex("504700ff00");
    QFile binary(QCoro::waitFor(fetch()));
    require(binary.fileName().endsWith(".sup") && binary.open(QIODevice::ReadOnly) && binary.readAll() == second.body,
        "bitmap untouched");
    second.body = QByteArray::fromHex("1f8b08000000000002ff0b77750a0b09e10200ed3f69bd07000000");
    second.headers = "Content-Encoding: gzip\r\n";
    QFile compressed(QCoro::waitFor(fetch()));
    require(compressed.open(QIODevice::ReadOnly) && compressed.readAll() == "WEBVTT\n", "inflate exactly once");
    second.body
        = QByteArray::fromHex("1f8b0800000000000003") + qCompress(QByteArray(16 * 1024 * 1024 + 1, 'a')).sliced(6);
    rejects(fetch(), "subtitle_too_large");
    second.headers.clear();
    second.status = "429 Too Many Requests";
    rejects(fetch(), "rate_limited");
    second.stall = true;
    QTimer::singleShot(100, &registry, [&] { registry.cancelSourceScope(provider->id(), "fetch"); });
    rejects(fetch(), "cancelled");
    rejects(fetch(), "subtitle_load_failed");
    return 0;
}
