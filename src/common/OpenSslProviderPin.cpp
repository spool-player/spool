#include "common/OpenSslProviderPin.h"

#ifdef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
#include <openssl/evp.h>
#include <openssl/provider.h>
#endif

namespace Spool {

bool pinOpenSslDefaultProvider()
{
#ifdef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
    // Deliberately never unloaded: the held activation is the fix. Keeping
    // the pointer in static storage for the whole process also tells
    // LeakSanitizer the provider is still referenced after OPENSSL_cleanup.
    static OSSL_PROVIDER *const provider = [] {
        // A fetch has OpenSSL activate its own fallback default provider, so
        // the store holds one "default" for this load and for Qt's to find.
        EVP_MD_free(EVP_MD_fetch(nullptr, "SHA2-256", nullptr));
        return OSSL_PROVIDER_try_load(nullptr, "default", 1);
    }();
    return provider != nullptr;
#else
    return true;
#endif
}

} // namespace Spool
