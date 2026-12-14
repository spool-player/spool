#pragma once

// Shared by the live-jellyfin and live-emby selectors: find the server the
// harness started, and sign in to it the way the provider's login screen does.

#include "TestRequire.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QThread>

#include <QCoroNetworkReply>
#include <QCoroTask>

#include <functional>
#include <iostream>
#include <optional>

namespace LiveServer {

using namespace Spool;
using SpoolTests::require;

// A real Jellyfin or Emby server, from SPOOL_LIVE_JELLYFIN or SPOOL_LIVE_EMBY
// with SPOOL_LIVE_USER and SPOOL_LIVE_PASSWORD.
struct Server {
    QString provider;
    QString name;
    QString origin;
    QString user;
    QString password;

    bool emby() const
    {
        return provider == QLatin1String("spool.emby");
    }
    // Where another client sends its own API calls: Emby serves them under /emby.
    QString api(const QString& path) const
    {
        return origin + (emby() ? QStringLiteral("/emby") : QString()) + path;
    }
};

inline std::optional<Server> jellyfin()
{
    const Server server { QStringLiteral("spool.jellyfin"), QStringLiteral("Jellyfin"),
        qEnvironmentVariable("SPOOL_LIVE_JELLYFIN"), qEnvironmentVariable("SPOOL_LIVE_USER"),
        qEnvironmentVariable("SPOOL_LIVE_PASSWORD") };
    if (server.origin.isEmpty() || server.user.isEmpty() || !qEnvironmentVariableIsSet("SPOOL_LIVE_PASSWORD")) {
        std::cout << "SKIP: live Jellyfin requires SPOOL_LIVE_JELLYFIN, SPOOL_LIVE_USER and SPOOL_LIVE_PASSWORD\n";
        return std::nullopt;
    }
    return server;
}

inline std::optional<Server> emby()
{
    const Server server { QStringLiteral("spool.emby"), QStringLiteral("Emby"), qEnvironmentVariable("SPOOL_LIVE_EMBY"),
        qEnvironmentVariable("SPOOL_LIVE_USER"), qEnvironmentVariable("SPOOL_LIVE_PASSWORD") };
    if (server.origin.isEmpty() || server.user.isEmpty() || !qEnvironmentVariableIsSet("SPOOL_LIVE_PASSWORD")) {
        std::cout << "SKIP: live Emby requires SPOOL_LIVE_EMBY, SPOOL_LIVE_USER and SPOOL_LIVE_PASSWORD\n";
        return std::nullopt;
    }
    return server;
}

inline void waitUntil(const std::function<bool()>& condition, const char *message, int milliseconds = 10000)
{
    QElapsedTimer timeout;
    timeout.start();
    while (!condition() && timeout.elapsed() < milliseconds) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    require(condition(), message);
}

// Sign in the way ui/Login.qml does, and wait for the account to start.
inline QString signIn(ProviderRegistry& registry, SourceHub& hub, const Server& live)
{
    const QString& server = live.origin;
    auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(live.provider));
    require(login, "the provider needs a login screen");
    QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), QUrl(server)));
    const QVariantMap probe = QCoro::waitFor(
        registry.callSource(login->sourceId(), QStringLiteral("probe"), { { QStringLiteral("server"), server } }));
    require(!probe.value(QStringLiteral("id")).toString().isEmpty(), "probe identifies the server");
    std::cout << "server: " << probe.value(QStringLiteral("name")).toString().toStdString() << ' '
              << probe.value(QStringLiteral("version")).toString().toStdString() << '\n';
    bool rejected = false;
    try {
        QCoro::waitFor(registry.callSource(login->sourceId(), QStringLiteral("authenticate"),
            { { "server", server }, { "username", live.user }, { "password", live.password + "-wrong" } }));
    } catch (const std::exception& error) {
        rejected = true;
        std::cout << "wrong password: " << error.what() << '\n';
    }
    require(rejected, "a wrong password is refused");
    const QVariantMap account = QCoro::waitFor(registry.callSource(login->sourceId(), QStringLiteral("authenticate"),
        { { "server", server }, { "username", live.user }, { "password", live.password } }));
    require(
        account.value(QStringLiteral("account")).toString().contains(QLatin1Char('@')), "sign-in names the account");
    QString accountId;
    const auto added = QObject::connect(
        &registry, &ProviderRegistry::accountAdded, [&accountId](const QString& id) { accountId = id; });
    login->complete(account);
    waitUntil([&] { return !accountId.isEmpty(); }, "the authenticated account is committed");
    QObject::disconnect(added);
    waitUntil([&] { return hub.source(accountId) != nullptr; }, "the account starts");
    return accountId;
}

// Another client of the same server, signed in as the same user from its own
// device, for the things only a second client can do.
class Admin {
public:
    explicit Admin(const Server& live)
        : live(live)
    {
        const QJsonObject auth = QJsonDocument::fromJson(
            call("POST", QStringLiteral("/Users/AuthenticateByName"),
                QJsonDocument(QJsonObject { { "Username", live.user }, { "Pw", live.password } })
                    .toJson(QJsonDocument::Compact)))
                                     .object();
        token = auth.value(QStringLiteral("AccessToken")).toString();
        userId = auth.value(QStringLiteral("User")).toObject().value(QStringLiteral("Id")).toString();
        require(!token.isEmpty() && !userId.isEmpty(), "a second client signs in");
    }
    QByteArray call(const QByteArray& method, const QString& path, const QByteArray& body = {})
    {
        QNetworkRequest request { QUrl(live.api(path)) };
        QByteArray authorization
            = "MediaBrowser Client=\"live-test\", Device=\"admin\", DeviceId=\"live-admin\", Version=\"1\"";
        if (!token.isEmpty())
            authorization += ", Token=\"" + token.toUtf8() + '"';
        request.setRawHeader(live.emby() ? "X-Emby-Authorization" : "Authorization", authorization);
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        QNetworkReply *reply = network.sendCustomRequest(request, method, body);
        QCoro::waitFor(qCoro(reply).waitForFinished());
        reply->deleteLater();
        return reply->readAll();
    }
    QString userId;

private:
    const Server& live;
    QNetworkAccessManager network;
    QString token;
};

} // namespace LiveServer
