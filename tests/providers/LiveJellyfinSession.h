#pragma once

// Shared by the live-jellyfin selectors: sign in to a real server the way
// the provider's login screen does.

#include "TestRequire.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>

#include <QCoroTask>

#include <functional>
#include <iostream>

namespace LiveJellyfin {

using namespace Spool;
using SpoolTests::require;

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

inline // Sign in the way ui/Login.qml does, and wait for the account to start.
    QString signIn(
        ProviderRegistry& registry, SourceHub& hub, const QString& server, const QString& user, const QString& password)
{
    auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("spool.jellyfin")));
    require(login, "Jellyfin needs a login screen");
    QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), QUrl(server)));
    const QVariantMap probe = QCoro::waitFor(
        registry.callSource(login->sourceId(), QStringLiteral("probe"), { { QStringLiteral("server"), server } }));
    require(!probe.value(QStringLiteral("id")).toString().isEmpty(), "probe identifies the server");
    std::cout << "server: " << probe.value(QStringLiteral("name")).toString().toStdString() << ' '
              << probe.value(QStringLiteral("version")).toString().toStdString() << '\n';
    bool rejected = false;
    try {
        QCoro::waitFor(registry.callSource(login->sourceId(), QStringLiteral("authenticate"),
            { { "server", server }, { "username", user }, { "password", password + "-wrong" } }));
    } catch (const std::exception& error) {
        rejected = true;
        std::cout << "wrong password: " << error.what() << '\n';
    }
    require(rejected, "a wrong password is refused");
    const QVariantMap account = QCoro::waitFor(registry.callSource(login->sourceId(), QStringLiteral("authenticate"),
        { { "server", server }, { "username", user }, { "password", password } }));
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

} // namespace LiveJellyfin
