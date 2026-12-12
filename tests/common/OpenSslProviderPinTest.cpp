#include "common/OpenSslProviderPin.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <iostream>

#ifdef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#endif

namespace {

#ifdef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
using SpoolTests::require;

QByteArray certificateDer()
{
    QFile file(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem"));
    require(file.open(QIODevice::ReadOnly), "TLS fixture could not be opened");
    const QByteArray pem = file.readAll();
    BIO *bio = BIO_new_mem_buf(pem.constData(), int(pem.size()));
    X509 *certificate = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    require(certificate != nullptr, "TLS fixture is not a PEM certificate");
    unsigned char *der = nullptr;
    const int length = i2d_X509(certificate, &der);
    X509_free(certificate);
    require(length > 0, "TLS fixture could not be encoded as DER");
    QByteArray bytes(reinterpret_cast<const char *>(der), length);
    OPENSSL_free(der);
    return bytes;
}
#endif

} // namespace

// Qt's OpenSSL-backed hashes against the certificate decoding libcurl, ngtcp2
// and Qt's TLS backend do on other threads. Without the pin, a hash's unload
// frees the default provider's decoders while a parse walks them, and this
// crashes within seconds; with it, the decoders outlive every hash.
SPOOL_TEST_MAIN("openssl-provider-pin")
{
#ifndef SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER
    std::cout << "Qt does not hash through OpenSSL on this platform\n";
    return 77;
#else
    require(Spool::pinOpenSslDefaultProvider(), "OpenSSL refused to load its default provider");
    // Spool hashes before it makes any TLS connection, which is what lets
    // Qt's load create the default provider. Keep that order here.
    require(!QCryptographicHash::hash("spool", QCryptographicHash::Sha256).isEmpty(), "SHA-256 failed");
    const QByteArray der = certificateDer();

    std::atomic<bool> stop { false };
    std::atomic<bool> failed { false };
    std::vector<std::thread> threads;
    for (int n = 0; n < 4; ++n) {
        threads.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                if (QCryptographicHash::hash(der, QCryptographicHash::Sha256).isEmpty())
                    failed.store(true);
            }
        });
        threads.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                const auto *cursor = reinterpret_cast<const unsigned char *>(der.constData());
                X509 *certificate = d2i_X509(nullptr, &cursor, long(der.size()));
                EVP_PKEY *key = certificate ? X509_get_pubkey(certificate) : nullptr;
                if (!key)
                    failed.store(true);
                EVP_PKEY_free(key);
                X509_free(certificate);
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::seconds(8));
    stop.store(true);
    for (std::thread& thread : threads)
        thread.join();
    require(!failed.load(), "a hash or certificate decode failed under concurrency");
    return 0;
#endif
}
