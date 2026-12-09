#include "common/OpenSslProviderPin.h"

#ifdef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
#include <openssl/evp.h>
#include <openssl/provider.h>
#endif

namespace Spool {

bool pinOpenSslDefaultProvider()
{
#ifdef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
    static const bool pinned = [] {
        // A fetch has OpenSSL activate its own fallback default provider, so
        // the store holds one "default" for this load and for Qt's to find.
        EVP_MD_free(EVP_MD_fetch(nullptr, "SHA2-256", nullptr));
        // Deliberately never unloaded: the held activation is the fix.
        return OSSL_PROVIDER_try_load(nullptr, "default", 1) != nullptr;
    }();
    return pinned;
#else
    return true;
#endif
}

} // namespace Spool
