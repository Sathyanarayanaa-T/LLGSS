#include "net/tls_cert.hpp"

#include <openssl/asn1.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "core/network_config.hpp"

namespace llgss::net {
namespace {

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
};

struct X509Deleter {
    void operator()(X509* x) const noexcept { X509_free(x); }
};

struct X509NameDeleter {
    void operator()(X509_NAME* n) const noexcept { X509_NAME_free(n); }
};

struct X509ExtDeleter {
    void operator()(X509_EXTENSION* e) const noexcept { X509_EXTENSION_free(e); }
};

std::string LastOpenSslError() {
    const unsigned long err = ERR_get_error();
    if (err == 0) {
        return "unknown OpenSSL error";
    }
    char buf[256]{};
    ERR_error_string_n(err, buf, sizeof(buf));
    return std::string(buf);
}

} // namespace

void SslCtxDeleter::operator()(ssl_ctx_st* ctx) const noexcept {
    SSL_CTX_free(ctx);
}

TlsContextPtr CreateInMemorySelfSignedTlsContext(const std::vector<std::string>& lan_ips,
                                                 std::string& error_out) {
    std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> pkey(EVP_RSA_gen(2048));
    if (!pkey) {
        error_out = "EVP_RSA_gen failed: " + LastOpenSslError();
        return nullptr;
    }

    std::unique_ptr<X509, X509Deleter> x509(X509_new());
    if (!x509) {
        error_out = "X509_new failed: " + LastOpenSslError();
        return nullptr;
    }

    X509_set_version(x509.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509.get()), 1);
    X509_gmtime_adj(X509_get_notBefore(x509.get()), -3600);
    X509_gmtime_adj(X509_get_notAfter(x509.get()), 30L * 24L * 3600L);
    if (X509_set_pubkey(x509.get(), pkey.get()) != 1) {
        error_out = "X509_set_pubkey failed: " + LastOpenSslError();
        return nullptr;
    }

    std::unique_ptr<X509_NAME, X509NameDeleter> name(X509_NAME_new());
    if (!name) {
        error_out = "X509_NAME_new failed: " + LastOpenSslError();
        return nullptr;
    }
    if (X509_NAME_add_entry_by_txt(name.get(),
                                   "CN",
                                   MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("LLGSS Local Host"),
                                   -1,
                                   -1,
                                   0) != 1) {
        error_out = "X509_NAME_add_entry_by_txt failed: " + LastOpenSslError();
        return nullptr;
    }
    if (X509_set_subject_name(x509.get(), name.get()) != 1 ||
        X509_set_issuer_name(x509.get(), name.get()) != 1) {
        error_out = "X509_set_subject_name/issuer_name failed: " + LastOpenSslError();
        return nullptr;
    }

    std::string san = "DNS:localhost,IP:127.0.0.1";
    for (const auto& ip : lan_ips) {
        uint32_t parsed = 0;
        if (core::ParseIpv4(ip, parsed) && ip != "127.0.0.1") {
            san += ",IP:" + ip;
        }
    }

    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, x509.get(), x509.get(), nullptr, nullptr, 0);
    std::unique_ptr<X509_EXTENSION, X509ExtDeleter> ext(
        X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name, san.c_str()));
    if (ext) {
        X509_add_ext(x509.get(), ext.get(), -1);
    }

    if (X509_sign(x509.get(), pkey.get(), EVP_sha256()) <= 0) {
        error_out = "X509_sign failed: " + LastOpenSslError();
        return nullptr;
    }

    TlsContextPtr ctx(SSL_CTX_new(TLS_server_method()));
    if (!ctx) {
        error_out = "SSL_CTX_new failed: " + LastOpenSslError();
        return nullptr;
    }

    if (SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1) {
        error_out = "SSL_CTX_set_min_proto_version failed: " + LastOpenSslError();
        return nullptr;
    }

    if (SSL_CTX_use_certificate(ctx.get(), x509.get()) != 1) {
        error_out = "SSL_CTX_use_certificate failed: " + LastOpenSslError();
        return nullptr;
    }
    if (SSL_CTX_use_PrivateKey(ctx.get(), pkey.get()) != 1) {
        error_out = "SSL_CTX_use_PrivateKey failed: " + LastOpenSslError();
        return nullptr;
    }
    if (SSL_CTX_check_private_key(ctx.get()) != 1) {
        error_out = "SSL_CTX_check_private_key failed: " + LastOpenSslError();
        return nullptr;
    }

    // Verify OpenSSL 4.x const X509_NAME* access compiles cleanly.
    const X509_NAME* subject = X509_get_subject_name(x509.get());
    if (!subject) {
        error_out = "X509_get_subject_name returned null";
        return nullptr;
    }

    return ctx;
}

} // namespace llgss::net
