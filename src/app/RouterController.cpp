#include "RouterController.h"

#include "../provider/ProviderRegistry.h"

#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaType>
#include <QSet>
#include <QSettings>

#include <algorithm>

namespace Spool {

namespace {

    constexpr auto kRestoreNextLaunchKey = "uiSession/restoreNextLaunch";
    constexpr auto kRestoreReasonKey = "uiSession/restoreReason";
    constexpr auto kSnapshotKey = "uiSession/snapshot";
    // A grid checkpoints its focus every time it settles on a row, and each
    // write of the settings file costs two fsyncs and a rename on the GUI
    // thread. Focus checkpoints are written together at most this often; a
    // crash loses no more than this much focus, never the route.
    constexpr int kCheckpointWriteDelayMs = 2000;

    bool recoverableRoute(const QString& route)
    {
        static const QSet<QString> routes = { QStringLiteral("home"), QStringLiteral("libraryGrid"),
            QStringLiteral("itemDetails"), QStringLiteral("personDetails"), QStringLiteral("search"),
            QStringLiteral("settings"), QStringLiteral("settingsSync"), QStringLiteral("subtitleSettings"),
            QStringLiteral("openSourceNotices"), QStringLiteral("providerDetails") };
        return routes.contains(route);
    }

    QVariantMap recoverableArgs(const QVariantMap& args)
    {
        static const QSet<QString> keys = { QStringLiteral("itemId"), QStringLiteral("itemType"),
            QStringLiteral("source"), QStringLiteral("returnRoute"), QStringLiteral("focusIndex"),
            QStringLiteral("libraryId"), QStringLiteral("personId"), QStringLiteral("personName"),
            QStringLiteral("personRole"), QStringLiteral("personType"), QStringLiteral("title"),
            QStringLiteral("seriesId"), QStringLiteral("seasonId"), QStringLiteral("moduleId"),
            QStringLiteral("rowKey"), QStringLiteral("categoryId"), QStringLiteral("advanced"), QStringLiteral("set"),
            QStringLiteral("browseKind"), QStringLiteral("browseId"), QStringLiteral("browseName"),
            QStringLiteral("browseCollection"), QStringLiteral("browseAccount"), QStringLiteral("browseSeed"),
            QStringLiteral("browseVisit") };
        QVariantMap safe;
        for (auto it = args.cbegin(); it != args.cend(); ++it) {
            if (!keys.contains(it.key()))
                continue;
            const QVariant& value = it.value();
            if (value.metaType().id() == QMetaType::Bool || value.canConvert<qlonglong>()
                || value.metaType().id() == QMetaType::QString) {
                safe.insert(it.key(), value);
            }
        }
        return safe;
    }

    QVariantMap recoverableFrame(const QVariantMap& value)
    {
        const QString route = value.value(QStringLiteral("route")).toString();
        if (!recoverableRoute(route))
            return {};
        return { { QStringLiteral("route"), route },
            { QStringLiteral("args"), recoverableArgs(value.value(QStringLiteral("args")).toMap()) } };
    }

} // namespace

RouterController::RouterController(QObject *parent)
    : RouterController(QStringLiteral("login"), parent)
{
}

RouterController::RouterController(const QString& startRoute, QObject *parent)
    : QObject(parent)
    , m_route(startRoute)
{
    m_checkpointTimer.setSingleShot(true);
    m_checkpointTimer.setInterval(kCheckpointWriteDelayMs);
    connect(&m_checkpointTimer, &QTimer::timeout, this, &RouterController::persistSnapshot);
    // A suspended app can be killed without another word, so it keeps no
    // checkpoint back.
    if (auto *application = qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
        connect(application, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            if (state != Qt::ApplicationActive && m_checkpointTimer.isActive())
                persistSnapshot();
        });
    }
}

QString RouterController::route() const
{
    return m_route;
}

QString RouterController::previousRoute() const
{
    return m_previousRoute;
}

QVariantMap RouterController::args() const
{
    return m_args;
}

QVariantList RouterController::stack() const
{
    return m_stack;
}

bool RouterController::canPop() const
{
    return !m_stack.isEmpty();
}
bool RouterController::canForward() const
{
    return !m_forwardStack.isEmpty();
}

bool RouterController::recoveryPending() const
{
    return m_recoveryPending;
}

void RouterController::beginSession(bool broughtBack)
{
    if (m_sessionStarted)
        return;
    m_sessionStarted = true;

    m_recoveryPending = broughtBack && restoreSnapshot();
    if (m_recoveryPending) {
        emit recoveryPendingChanged();
        return;
    }
    // What an earlier run left is not what this one is on.
    QSettings().remove(QLatin1String(kSnapshotKey));
    persistSnapshot();
}

void RouterController::recoverIfRequested(const QString& expectedReason)
{
    QSettings settings;
    if (!settings.value(QLatin1String(kRestoreNextLaunchKey)).toBool())
        return;
    const QString reason = settings.value(QLatin1String(kRestoreReasonKey)).toString();
    settings.remove(QLatin1String(kRestoreNextLaunchKey));
    settings.remove(QLatin1String(kRestoreReasonKey));
    settings.sync();
    if (reason == expectedReason)
        beginSession(true);
}

void RouterController::requestRecoveryOnNextLaunch(const QString& reason)
{
    if (!m_sessionStarted)
        return;
    m_recoveryRequested = true;
    persistSnapshot();
    QSettings settings;
    settings.setValue(QLatin1String(kRestoreNextLaunchKey), true);
    settings.setValue(QLatin1String(kRestoreReasonKey), reason);
    settings.sync();
}

void RouterController::markCleanShutdown()
{
    if (!m_sessionStarted)
        return;
    persistSnapshot();
    QSettings settings;
    if (!m_recoveryRequested) {
        settings.setValue(QLatin1String(kRestoreNextLaunchKey), false);
        settings.remove(QLatin1String(kRestoreReasonKey));
    }
    settings.sync();
}

QVariantMap RouterController::frame(const QString& route, const QVariantMap& args) const
{
    return { { QStringLiteral("route"), route }, { QStringLiteral("args"), args } };
}

void RouterController::setFrame(const QString& route, const QVariantMap& args, const QString& previousRoute)
{
    const bool routeChanged = route != m_route || args != m_args || previousRoute != m_previousRoute;
    if (!routeChanged) {
        finishRecovery();
        return;
    }
    m_previousRoute = previousRoute;
    m_route = route.isEmpty() ? QStringLiteral("home") : route;
    m_args = args;
    emit this->routeChanged();
    persistSnapshot();
    // Navigation takes precedence over waiting for the previous page.
    finishRecovery();
}

void RouterController::followAccounts(ProviderRegistry *registry)
{
    m_viewerTimer.setSingleShot(true);
    connect(registry, &ProviderRegistry::accountChanged, this, [this](const AccountTransition& change) {
        const bool left = change.data >= AccountData::Suspend;
        m_viewerLeft |= left;
        if (left || (m_viewerLeft && change.to == AccountPhase::Running))
            m_viewerTimer.start(0);
    });
    connect(&m_viewerTimer, &QTimer::timeout, registry, [this, registry] {
        const QVariantList accounts = registry->accounts();
        const bool active = std::ranges::any_of(accounts, [](const QVariant& value) {
            const QVariantMap account = value.toMap();
            return account.value(QStringLiteral("enabled")).toBool()
                && account.value(QStringLiteral("connectionState")).toString() == QStringLiteral("active");
        });
        resetForViewerChange(active);
        // Until someone else is there, the next to come begins anew as well.
        m_viewerLeft = !active;
    });
}

void RouterController::resetForViewerChange(bool active)
{
    QSettings().remove(QLatin1String(kSnapshotKey));
    // Profiles & servers may be asking about the person taking over.
    if (m_route == QStringLiteral("accounts"))
        reset(m_route, m_args);
    else
        reset(active ? QStringLiteral("home") : QStringLiteral("accounts"));
}

void RouterController::reset(const QString& route, const QVariantMap& args)
{
    const bool historyChanged = !m_stack.isEmpty() || !m_forwardStack.isEmpty();
    m_stack.clear();
    m_forwardStack.clear();
    setFrame(route, args, QStringLiteral("home"));
    if (historyChanged)
        emit stackChanged();
    persistSnapshot();
}

void RouterController::push(const QString& route, const QVariantMap& args)
{
    if (route.isEmpty() || (route == m_route && args == m_args))
        return;
    const QString previous = m_route;
    m_stack.push_back(frame(m_route, m_args));
    m_forwardStack.clear();
    emit stackChanged();
    setFrame(route, args, previous);
}

void RouterController::replace(const QString& route, const QVariantMap& args)
{
    if (route.isEmpty())
        return;
    const bool hadForwardHistory = !m_forwardStack.isEmpty();
    m_forwardStack.clear();
    setFrame(route, args, m_route);
    if (hadForwardHistory)
        emit stackChanged();
}

bool RouterController::pop(const QString& fallbackRoute)
{
    if (m_stack.isEmpty()) {
        replace(fallbackRoute.isEmpty() ? QStringLiteral("home") : fallbackRoute);
        return false;
    }
    const QVariantMap top = m_stack.takeLast().toMap();
    m_forwardStack.push_back(frame(m_route, m_args));
    emit stackChanged();
    setFrame(top.value(QStringLiteral("route")).toString(), top.value(QStringLiteral("args")).toMap(), m_route);
    return true;
}

bool RouterController::forward()
{
    if (m_forwardStack.isEmpty())
        return false;
    const QVariantMap next = m_forwardStack.takeLast().toMap();
    m_stack.push_back(frame(m_route, m_args));
    emit stackChanged();
    setFrame(next.value(QStringLiteral("route")).toString(), next.value(QStringLiteral("args")).toMap(), m_route);
    return true;
}

void RouterController::checkpoint(const QVariantMap& args)
{
    const QVariantMap safe = recoverableArgs(args);
    for (auto it = safe.cbegin(); it != safe.cend(); ++it)
        m_args.insert(it.key(), it.value());
    if (m_sessionStarted && !m_checkpointTimer.isActive())
        m_checkpointTimer.start();
}

void RouterController::finishRecovery()
{
    if (!m_recoveryPending)
        return;
    m_recoveryPending = false;
    emit recoveryPendingChanged();
    QSettings settings;
    settings.setValue(QLatin1String(kRestoreNextLaunchKey), false);
    settings.remove(QLatin1String(kRestoreReasonKey));
    settings.sync();
}

void RouterController::persistSnapshot()
{
    m_checkpointTimer.stop();
    if (!m_sessionStarted)
        return;
    if (!recoverableRoute(m_route))
        return;

    QVariantList safeStack;
    safeStack.reserve(m_stack.size());
    for (const QVariant& value : m_stack) {
        const QVariantMap safe = recoverableFrame(value.toMap());
        if (!safe.isEmpty())
            safeStack.push_back(safe);
    }
    const QVariantMap snapshot = { { QStringLiteral("schema"), 1 }, { QStringLiteral("route"), m_route },
        { QStringLiteral("previousRoute"),
            recoverableRoute(m_previousRoute) ? m_previousRoute : QStringLiteral("home") },
        { QStringLiteral("args"), recoverableArgs(m_args) }, { QStringLiteral("stack"), safeStack } };
    const QByteArray encoded = QJsonDocument::fromVariant(snapshot).toJson(QJsonDocument::Compact);
    // An unchanged snapshot is not rewritten. It is compared with what the
    // file holds, not a copy kept here, so nothing that changes the key
    // behind the router's back can make it skip a write it needs.
    QSettings settings;
    if (settings.value(QLatin1String(kSnapshotKey)).toByteArray() == encoded)
        return;
    settings.setValue(QLatin1String(kSnapshotKey), encoded);
}

bool RouterController::restoreSnapshot()
{
    const QByteArray encoded = QSettings().value(QLatin1String(kSnapshotKey)).toByteArray();
    const QJsonDocument document = QJsonDocument::fromJson(encoded);
    if (!document.isObject())
        return false;
    const QVariantMap snapshot = document.object().toVariantMap();
    if (snapshot.value(QStringLiteral("schema")).toInt() != 1)
        return false;
    const QString route = snapshot.value(QStringLiteral("route")).toString();
    if (!recoverableRoute(route))
        return false;

    QVariantList safeStack;
    for (const QVariant& value : snapshot.value(QStringLiteral("stack")).toList()) {
        const QVariantMap safe = recoverableFrame(value.toMap());
        if (!safe.isEmpty())
            safeStack.push_back(safe);
    }
    m_route = route;
    m_previousRoute = snapshot.value(QStringLiteral("previousRoute"), QStringLiteral("home")).toString();
    if (!recoverableRoute(m_previousRoute))
        m_previousRoute = QStringLiteral("home");
    m_args = recoverableArgs(snapshot.value(QStringLiteral("args")).toMap());
    m_stack = std::move(safeStack);
    m_forwardStack.clear();
    return true;
}

} // namespace Spool
