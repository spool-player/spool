#pragma once
#include "ProviderFixture.h"
#include "TestRequire.h"
#include "provider/PortableProvider.h"
#include "provider/ProviderRegistry.h"
#include <QEventLoop>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

namespace SubtitleFixture {
using namespace Spool;
using SpoolTests::require;
inline PortableProvider *addAccount(ProviderRegistry& registry, const QString& key, const QVariantMap& capabilities)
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
inline QString install(const QTemporaryDir& directory)
{
    auto package = ProviderFixture::package();
    QFile script(SpoolTests::fixturePath("tests/providers/fixtures/portable-provider.mjs"));
    require(script.open(QIODevice::ReadOnly), "adapter fixture opens");
    package.files["logic/provider.mjs"] = script.readAll();
    QJsonObject manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
    manifest["capabilities"] = QJsonArray { "originGrants", "subtitleSearch" };
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
    const QString installs = directory.filePath("providers");
    require(ProviderPackage::install(package, installs).has_value(), "adapter fixture installs");
    return installs;
}
}
