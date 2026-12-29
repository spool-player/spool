#include <libsecret/secret.h>

#include "../CredentialStore.h"
#include "../common/CredentialStoreFileBackend.h"

namespace Spool::CredentialStore {
namespace {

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

} // namespace

QString load(const QString& profileId)
{
    if (profileId.isEmpty())
        return {};
    if (FileBackend::enabled())
        return FileBackend::load(profileId);
    g_autoptr(GHashTable) attrs = attributes(profileId);
    g_autoptr(SecretValue) value = secret_service_lookup_sync(nullptr, nullptr, attrs, nullptr, nullptr);
    if (!value)
        return {};
    gsize size = 0;
    const char *bytes = secret_value_get(value, &size);
    return QString::fromUtf8(bytes, qsizetype(size));
}

bool save(const QString& profileId, const QString& accessToken)
{
    if (profileId.isEmpty() || accessToken.isEmpty())
        return false;
    if (FileBackend::enabled())
        return FileBackend::save(profileId, accessToken);
    g_autoptr(GHashTable) attrs = attributes(profileId);
    const auto bytes = accessToken.toUtf8();
    g_autoptr(SecretValue) value = secret_value_new(bytes.constData(), bytes.size(), "text/plain");
    return secret_service_store_sync(
               nullptr, nullptr, attrs, SECRET_COLLECTION_DEFAULT, "Spool", value, nullptr, nullptr)
        && load(profileId) == accessToken;
}

bool remove(const QString& profileId)
{
    if (profileId.isEmpty())
        return true;
    if (FileBackend::enabled())
        return FileBackend::remove(profileId);
    g_autoptr(GHashTable) attrs = attributes(profileId);
    secret_service_clear_sync(nullptr, nullptr, attrs, nullptr, nullptr);
    // A locked keyring clears nothing, and answers as if nothing were stored.
    g_autoptr(GError) error = nullptr;
    g_autolist(SecretItem) left
        = secret_service_search_sync(nullptr, nullptr, attrs, SECRET_SEARCH_ALL, nullptr, &error);
    return !error && !left;
}

void clear()
{
    if (FileBackend::enabled()) {
        FileBackend::clear();
        return;
    }
    g_autoptr(GHashTable) attrs = attributes();
    secret_service_clear_sync(nullptr, nullptr, attrs, nullptr, nullptr);
}

} // namespace Spool::CredentialStore
