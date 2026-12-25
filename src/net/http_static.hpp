#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace llgss::net {

struct HttpRequestHead {
    std::string method;
    std::string target;
    std::string path; // target without query string
    std::unordered_map<std::string, std::string> headers; // lowercased header names

    [[nodiscard]] std::optional<std::string_view> GetHeader(std::string_view lower_name) const noexcept;
};

/// Returns the HTTP `Content-Type` header value for a static asset path.
[[nodiscard]] std::string_view MimeTypeForExtension(std::string_view path) noexcept;

/// Safely resolves an HTTP request path inside `web_root`.
/// Rejects null bytes, backslashes, percent-encoded separators/dots, `..` traversal,
/// directories, and symlinks escaping `web_root`. Maps `/` to `index.html`.
[[nodiscard]] std::optional<std::filesystem::path> ResolveStaticAssetPath(
    const std::filesystem::path& web_root,
    std::string_view request_target);

/// Parses an HTTP/1.1 request head (request line + headers up to `\r\n\r\n`).
[[nodiscard]] std::optional<HttpRequestHead> ParseHttpRequestHead(std::string_view raw_head);

/// Computes the RFC 6455 `Sec-WebSocket-Accept` header value via OpenSSL SHA-1 + Base64.
[[nodiscard]] std::string ComputeWebSocketAccept(std::string_view client_key);

/// Formats an HTTP/1.1 response with `Connection: close` and `Cache-Control: no-store`.
[[nodiscard]] std::string FormatHttpResponse(int status_code,
                                             std::string_view reason,
                                             std::string_view content_type,
                                             std::string_view body);

} // namespace llgss::net
