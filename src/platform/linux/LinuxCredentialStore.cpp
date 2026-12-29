#include <libsecret/secret.h>

#include "../CredentialStore.h"
#include "../common/CredentialStoreFileBackend.h"

#include <QCoreApplication>
#include <QDeadlineTimer>

#include <atomic>
#include <future>
#include <limits>
#include <thread>

namespace Spool::CredentialStore {
namespace {

    // Shutdown drains the registry and database workers. Give final writes a
    // chance to land, but never wait for the user or a stuck D-Bus service.
    std::atomic<qint64> stopAt = std::numeric_limits<qint64>::max();

    void watchShutdown()
    {
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, [] { stopAt = QDeadlineTimer(500).deadline(); });
    }
    Q_COREAPP_STARTUP_FUNCTION(watchShutdown)

    bool stopping()
    {
        return QDeadlineTimer::current().deadline() >= stopAt;
    }

    QMutex keyring;

    // libsecret can wait for a Prompt.Completed even after cancellation.
    // Own every argument by value so an unresponsive call can outlive its
    // caller during exit. No application objects are touched on this thread.
    template <class Work> auto onKeyring(Work work) -> std::invoke_result_t<Work, GCancellable *>
    {
        using Result = std::invoke_result_t<Work, GCancellable *>;
        QMutexLocker lock(&keyring);
        if (stopping())
            return {};
        auto cancel = std::shared_ptr<GCancellable>(g_cancellable_new(), g_object_unref);
        std::packaged_task<Result()> task([cancel, work = std::move(work)] { return work(cancel.get()); });
        auto result = task.get_future();
        std::thread thread(std::move(task));
        while (result.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
            if (stopping()) {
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

    // Backup inspection and restore can overlap. A dismissed unlock is
    // shared across accounts until the desktop unlocks the keyring.
    bool dismissed = false;

    bool locked(GHashTable *attrs, GCancellable *cancel)
    {
        g_autolist(SecretItem) found
            = secret_service_search_sync(nullptr, nullptr, attrs, SECRET_SEARCH_NONE, cancel, nullptr);
        return found && secret_item_get_locked(SECRET_ITEM(found->data));
    }

    QString lookup(const QString& profileId, GCancellable *cancel)
    {
        g_autoptr(GHashTable) attrs = attributes(profileId);
        if (dismissed && locked(attrs, cancel))
            return {};
        g_autoptr(SecretValue) value = secret_service_lookup_sync(nullptr, nullptr, attrs, cancel, nullptr);
        if (!value) {
            dismissed |= locked(attrs, cancel);
            return {};
        }
        dismissed = false;
        gsize size = 0;
        const char *bytes = secret_value_get(value, &size);
        return QString::fromUtf8(bytes, qsizetype(size));
    }

} // namespace

QString load(const QString& profileId)
{
    if (profileId.isEmpty())
        return {};
    if (FileBackend::enabled())
        return FileBackend::load(profileId);
    return onKeyring([profileId](GCancellable *cancel) { return lookup(profileId, cancel); });
}

bool save(const QString& profileId, const QString& accessToken)
{
    if (profileId.isEmpty() || accessToken.isEmpty())
        return false;
    if (FileBackend::enabled())
        return FileBackend::save(profileId, accessToken);
    return onKeyring([profileId, accessToken](GCancellable *cancel) {
        g_autoptr(GHashTable) attrs = attributes(profileId);
        if (dismissed) {
            g_autoptr(SecretCollection) collection = secret_collection_for_alias_sync(
                nullptr, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, nullptr);
            if (!collection || secret_collection_get_locked(collection))
                return false;
        }
        const auto bytes = accessToken.toUtf8();
        g_autoptr(SecretValue) value = secret_value_new(bytes.constData(), bytes.size(), "text/plain");
        const bool stored = secret_service_store_sync(
            nullptr, nullptr, attrs, SECRET_COLLECTION_DEFAULT, "Spool", value, cancel, nullptr);
        if (!stored) {
            g_autoptr(SecretCollection) collection = secret_collection_for_alias_sync(
                nullptr, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, cancel, nullptr);
            dismissed = collection && secret_collection_get_locked(collection);
        }
        return stored && lookup(profileId, cancel) == accessToken;
    });
}

bool remove(const QString& profileId)
{
    if (profileId.isEmpty())
        return true;
    if (FileBackend::enabled())
        return FileBackend::remove(profileId);
    return onKeyring([profileId](GCancellable *cancel) {
        g_autoptr(GHashTable) attrs = attributes(profileId);
        secret_service_clear_sync(nullptr, nullptr, attrs, cancel, nullptr);
        // A locked keyring clears nothing, and answers as if nothing were stored.
        g_autoptr(GError) error = nullptr;
        g_autolist(SecretItem) left
            = secret_service_search_sync(nullptr, nullptr, attrs, SECRET_SEARCH_ALL, cancel, &error);
        return !error && !left;
    });
}

void clear()
{
    if (FileBackend::enabled()) {
        FileBackend::clear();
        return;
    }
    onKeyring([](GCancellable *cancel) {
        g_autoptr(GHashTable) attrs = attributes();
        return secret_service_clear_sync(nullptr, nullptr, attrs, cancel, nullptr);
    });
}

} // namespace Spool::CredentialStore
