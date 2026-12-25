#pragma once

#include <memory>
#include <string>
#include <vector>

struct ssl_ctx_st;

namespace llgss::net {

struct SslCtxDeleter {
    void operator()(ssl_ctx_st* ctx) const noexcept;
};

using TlsContextPtr = std::unique_ptr<ssl_ctx_st, SslCtxDeleter>;

/// Generates an in-memory self-signed RSA-2048 X.509 certificate + TLS server context
/// with Subject Alternative Names for `localhost`, `127.0.0.1`, and `lan_ips`.
/// Compatible with OpenSSL 3.x and 4.x (`const X509_NAME*`).
[[nodiscard]] TlsContextPtr CreateInMemorySelfSignedTlsContext(
    const std::vector<std::string>& lan_ips,
    std::string& error_out);

} // namespace llgss::net
