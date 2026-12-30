#include <libsecret/secret.h>

#include "../CredentialStore.h"
#include "../common/CredentialStoreFileBackend.h"

#include <QCoreApplication>
#include <QDeadlineTimer>

#include <algorithm>
#include <atomic>
#include <future>
#include <mutex>
#include <thread>

namespace Spool::CredentialStore {
namespace {

    // Shutdown drains the registry and database workers. Give final writes a
    // chance to land, but never wait for the user or a stuck D-Bus service.
    std::atomic<qint64> quitAt = 0;

    void watchShutdown()
    {
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, [] { quitAt = QDeadlineTimer::current().deadline(); });
    }
    Q_COREAPP_STARTUP_FUNCTION(watchShutdown)

    QMutex keyring;
    std::atomic_bool dismissed = false;

    // Keep the same client identity for KeePassXC, but open a fresh service
    // proxy per operation. A previous owner may have left the bus.
    bool connected(GCancellable *cancel)
    {
        static std::mutex mutex;
        static std::shared_ptr<GDBusConnection> bus;
        std::lock_guard lock(mutex);
        if (!bus || g_dbus_connection_is_closed(bus.get())) {
            auto *connection = g_bus_get_sync(G_BUS_TYPE_SESSION, cancel, nullptr);
            if (!connection)
                return false;
            bus.reset(connection, g_object_unref);
        }
        return true;
    }

    // libsecret can wait for a Prompt.Completed even after cancellation.
    // Own every argument by value so an unresponsive call can outlive its
    // caller during exit. No application objects are touched on this thread.
    template <class Work> auto onKeyring(Work work) -> std::invoke_result_t<Work, SecretService *, GCancellable *>
    {
        using Result = std::invoke_result_t<Work, SecretService *, GCancellable *>;
        QMutexLocker lock(&keyring);
        const auto started = QDeadlineTimer::current().deadline();
        if (const auto quit = quitAt.load(); quit && started >= quit + 2000)
            return {};
        auto cancel = std::shared_ptr<GCancellable>(g_cancellable_new(), g_object_unref);
        std::packaged_task<Result()> task([cancel, work = std::move(work)]() -> Result {
            if (!connected(cancel.get()))
                return {};
            g_autoptr(SecretService) service
                = secret_service_open_sync(SECRET_TYPE_SERVICE, nullptr, SECRET_SERVICE_NONE, cancel.get(), nullptr);
            return service ? work(service, cancel.get()) : Result {};
        });
        auto result = task.get_future();
        std::thread thread(std::move(task));
        while (result.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
            const auto quit = quitAt.load();
            if (!quit)
                continue;
            // Start the allowance at quit for an outstanding prompt, and
            // at the operation itself for saves queued by final reports.
            const auto deadline = std::min(quit + 2000, std::max(quit, started) + 500);
            if (QDeadlineTimer::current().deadline() >= deadline) {
                g_cancellable_cancel(cancel.get());
                thread.detach();
                return {};
            }
        }
        thread.join();
        return result.get();
    }

    // Keep secret-tool's schema-less attributes, so existing entries are
    // updated in place on both KWallet and GNOME Keyring.
    GHashTable *attributes(const QString& profileId = {})
    {
        auto *result = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        g_hash_table_insert(result, g_strdup("application"), g_strdup("spool"));
        if (!profileId.isEmpty())
            g_hash_table_insert(result, g_strdup("profile"), g_strdup(profileId.toUtf8().constData()));
        return result;
    }

    bool defaultLocked(SecretService *service, GCancellable *cancel)
    {
        g_autoptr(SecretCollection) collection = secret_collection_for_alias_sync(
            service, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, nullptr);
        return !collection || secret_collection_get_locked(collection);
    }

    QString contents(SecretValue *value)
    {
        if (!value)
            return {};
        gsize size = 0;
        const char *bytes = secret_value_get(value, &size);
        return QString::fromUtf8(bytes, qsizetype(size));
    }

    bool verify(SecretService *service, GHashTable *attrs, const QString& expected, GCancellable *cancel)
    {
        const auto flags = SecretSearchFlags(SECRET_SEARCH_ALL | SECRET_SEARCH_LOAD_SECRETS);
        g_autolist(SecretItem) matches = secret_service_search_sync(service, nullptr, attrs, flags, cancel, nullptr);
        if (!matches)
            return false;
        // An older entry in another collection can come first. Never delete
        // it until the default collection has returned the complete new value.
        g_autoptr(SecretCollection) collection = matches->next
            ? secret_collection_for_alias_sync(
                  service, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, nullptr)
            : nullptr;
        if (matches->next && !collection)
            return false;
        for (auto *entry = matches; entry; entry = entry->next) {
            if (collection) {
                const QByteArray prefix = QByteArray(g_dbus_proxy_get_object_path(G_DBUS_PROXY(collection))) + '/';
                if (!g_str_has_prefix(g_dbus_proxy_get_object_path(G_DBUS_PROXY(entry->data)), prefix.constData()))
                    continue;
            }
            g_autoptr(SecretValue) value = secret_item_get_secret(SECRET_ITEM(entry->data));
            if (contents(value) != expected)
                continue;
            for (auto *other = matches; other; other = other->next)
                if (other != entry && !secret_item_delete_sync(SECRET_ITEM(other->data), cancel, nullptr))
                    qWarning("Could not remove a duplicate keyring entry");
            return true;
        }
        return false;
    }

} // namespace

QString load(const QString& profileId)
{
    if (profileId.isEmpty())
        return {};
    if (FileBackend::enabled())
        return FileBackend::load(profileId);
    return onKeyring([profileId](SecretService *service, GCancellable *cancel) {
        // A missing record says nothing about whether the viewer refused a prompt.
        // Unlock the default explicitly, then let lookup handle other collections.
        g_autoptr(SecretCollection) collection = secret_collection_for_alias_sync(
            service, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, nullptr);
        if (collection && secret_collection_get_locked(collection)) {
            if (dismissed)
                return QString {};
            GList objects { collection, nullptr, nullptr };
            const int unlocked = secret_service_unlock_sync(service, &objects, cancel, nullptr, nullptr);
            if (unlocked <= 0) {
                dismissed = unlocked == 0;
                return QString {};
            }
        }
        dismissed = false;
        g_autoptr(GHashTable) attrs = attributes(profileId);
        g_autoptr(SecretValue) value = secret_service_lookup_sync(service, nullptr, attrs, cancel, nullptr);
        return contents(value);
    });
}

bool save(const QString& profileId, const QString& accessToken, bool signIn)
{
    if (profileId.isEmpty() || accessToken.isEmpty())
        return false;
    if (FileBackend::enabled())
        return FileBackend::save(profileId, accessToken);
    return onKeyring([profileId, accessToken, signIn](SecretService *service, GCancellable *cancel) {
        g_autoptr(GHashTable) attrs = attributes(profileId);
        if (!signIn && dismissed && defaultLocked(service, cancel))
            return false;
        const auto bytes = accessToken.toUtf8();
        g_autoptr(SecretValue) value = secret_value_new(bytes.constData(), bytes.size(), "text/plain");
        const bool stored = secret_service_store_sync(
            service, nullptr, attrs, SECRET_COLLECTION_DEFAULT, "Spool", value, cancel, nullptr);
        dismissed = !stored && defaultLocked(service, cancel);
        return stored && verify(service, attrs, accessToken, cancel);
    });
}

bool remove(const QString& profileId)
{
    if (profileId.isEmpty())
        return true;
    if (FileBackend::enabled())
        return FileBackend::remove(profileId);
    return onKeyring([profileId](SecretService *service, GCancellable *cancel) {
        g_autoptr(GHashTable) attrs = attributes(profileId);
        secret_service_clear_sync(service, nullptr, attrs, cancel, nullptr);
        // A locked keyring clears nothing, and answers as if nothing were stored.
        g_autoptr(GError) error = nullptr;
        g_autolist(SecretItem) left
            = secret_service_search_sync(service, nullptr, attrs, SECRET_SEARCH_ALL, cancel, &error);
        return !error && !left;
    });
}

void clear()
{
    if (FileBackend::enabled()) {
        FileBackend::clear();
        return;
    }
    onKeyring([](SecretService *service, GCancellable *cancel) {
        g_autoptr(GHashTable) attrs = attributes();
        return secret_service_clear_sync(service, nullptr, attrs, cancel, nullptr);
    });
}

} // namespace Spool::CredentialStore
