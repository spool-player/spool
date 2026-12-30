#pragma once

#include "ProviderMediaPage.h"

#include <QCoroTask>
#include <QHostAddress>
#include <QObject>
#include <QUrl>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>
#include <stdexcept>

class QNetworkAccessManager;
class QWebSocket;

namespace Spool {

inline constexpr QLatin1StringView PlaybackPlaceScope("playback-place");
inline constexpr QLatin1StringView LastStopScope("last-stop");

// Preserve the stable rejection string for scripts and provider pages. The
// optional detail is one of the host's fixed codes, never a reply or URL.
struct LoginNetworkError final : std::runtime_error {
    explicit LoginNetworkError(const char *detail)
        : std::runtime_error("network_error")
        , cause(QString::fromLatin1(detail))
    {
    }
    QString cause;
};

// A provider's code with what the host saw of the server's last answer.
struct ProviderFailure final : std::runtime_error {
    ProviderFailure(const char *code, qint64 retryAfterMs, bool webPage)
        : std::runtime_error(code)
        , retryAfterMs(retryAfterMs)
        , webPage(webPage)
    {
    }
    qint64 retryAfterMs;
    bool webPage;
};

// One provider module on its own worker thread and QJSEngine. JS
// values never leave the worker; results are converted to native values
// there. The host picks source IDs and the origins each source may reach.
class ScriptRuntime final : public QObject {
    Q_OBJECT
public:
    // Runs on the worker thread for its network objects, so TLS trust
    // decisions the viewer made apply to provider traffic too.
    struct NetworkHooks {
        std::function<void(QNetworkAccessManager *)> network;
        std::function<void(QWebSocket *, QUrl)> socket;
        // Native fixture injection; never exposed to provider code.
        std::function<QList<QHostAddress>()> lanTargets;
    };

    ScriptRuntime(QString entryPoint, QVariantMap device, NetworkHooks hooks = {}, QObject *parent = nullptr,
        QString providerId = {});
    ~ScriptRuntime() override;

    // An origin of "*" lets the source reach any HTTP(S) origin.
    // capabilities maps the module's manifest declarations to true, not authorization.
    QCoro::Task<QVariantMap> addSource(QString sourceId, QVariantMap configuration, QList<QUrl> origins,
        QVariantMap capabilities = {}, bool loginDraft = false,
        std::shared_ptr<std::atomic_bool> activationApproval = {});
    QCoro::Task<QVariantMap> call(QString sourceId, QString method, QVariantMap arguments = {}, QString scope = {});
    // Listing path: decoded on the worker straight into native items.
    QCoro::Task<ProviderMediaPage> callMediaPage(
        QString sourceId, QString method, QVariantMap arguments = {}, QString scope = {}, int maximumItems = 100);
    // Details path: `{item: {...}}` decoded on the worker.
    QCoro::Task<MovieItem> callItem(QString sourceId, QString method, QVariantMap arguments = {}, QString scope = {});
    // Guide path: `{programmes: [...]}` decoded on the worker.
    QCoro::Task<std::vector<LiveProgramme>> callGuide(
        QString sourceId, QString method, QVariantMap arguments = {}, QString scope = {});
    void cancelScope(const QString& sourceId, const QString& scope);
    // Reports already called still finish, then the sign-out, for 3 s each.
    void reserveStop(const QString& sourceId);
    void removeSource(const QString& sourceId, bool signOut = false);
    int inFlightOperations() const;
    // The server's clock minus this device's, in ms. Zero until an answer says.
    qint64 serverClockOffset(const QString& sourceId) const;
    bool listening(const QString& sourceId) const;
    // A supplied false token stages the grant without authorizing traffic.
    // The caller commits it only after rechecking its consent/generation barrier.
    // Dropping an uncommitted token never enables its origins.
    QCoro::Task<void> grantOrigins(
        QString sourceId, QList<QUrl> origins, std::shared_ptr<std::atomic_bool> approval = {});
    QCoro::Task<void> allowLanDiscovery(QString sourceId);
    void cancelLanDiscovery(QString sourceId);

signals:
    // host.emit(type, payload) from a source, delivered on the owner's thread.
    void event(const QString& sourceId, const QString& type, const QVariantMap& payload);
    // The module overran its execution budget and every source is gone.
    void interrupted();

private:
    struct Private;
    std::unique_ptr<Private> d;
};

} // namespace Spool
