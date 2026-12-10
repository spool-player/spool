#pragma once

namespace Spool {

// Holds one activation of OpenSSL's default provider for the whole process.
//
// Wherever Qt links OpenSSL 3 (Linux, webOS, Android), QCryptographicHash hashes
// through it: each hash loads the "default" provider and unloads it again when
// the hash is destroyed. When Qt's load is the one that created the provider,
// as it is when Spool hashes before its first TLS connection, that unload
// drops the provider's activation count to zero. OpenSSL then removes and
// frees every method the provider registered while libcurl, ngtcp2 and Qt's
// TLS backend walk them on other threads, which is a use-after-free inside
// libcrypto during certificate decoding and algorithm fetches. With one
// activation held from before the first hash, Qt's unloads never reach zero.
//
// Call it first in main(), before anything can hash. It returns false only if
// OpenSSL refused the load, and does nothing where Qt hashes without OpenSSL.
bool pinOpenSslDefaultProvider();

} // namespace Spool
