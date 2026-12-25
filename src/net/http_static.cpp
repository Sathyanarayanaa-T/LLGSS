#include "net/http_static.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

#include <openssl/evp.h>
#include <openssl/sha.h>

namespace llgss::net {
namespace {

std::string ToLowerAscii(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

std::string TrimAscii(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

bool ContainsEncodedTraversal(std::string_view path) {
    for (std::size_t i = 0; i < path.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(path[i]);
        if (ch == '\0' || ch == '\\') {
            return true;
        }
        if (ch == '%') {
            if (i + 2 >= path.size()) {
                return true; // Truncated percent escape
            }
            const auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex_val(path[i + 1]);
            const int lo = hex_val(path[i + 2]);
            if (hi < 0 || lo < 0) {
                return true;
            }
            const int decoded = (hi << 4) | lo;
            if (decoded == 0 || decoded == '/' || decoded == '\\' || decoded == '.') {
                return true;
            }
            i += 2;
        }
    }
    return false;
}

bool IsPathWithinRoot(const std::filesystem::path& root_canonical,
                      const std::filesystem::path& candidate_canonical) {
    auto root_it = root_canonical.begin();
    auto cand_it = candidate_canonical.begin();
    for (; root_it != root_canonical.end(); ++root_it, ++cand_it) {
        if (cand_it == candidate_canonical.end() || *cand_it != *root_it) {
            return false;
        }
    }
    return cand_it != candidate_canonical.end();
}

} // namespace

std::optional<std::string_view> HttpRequestHead::GetHeader(std::string_view lower_name) const noexcept {
    auto it = headers.find(std::string(lower_name));
    if (it == headers.end()) {
        return std::nullopt;
    }
    return std::string_view(it->second);
}

std::string_view MimeTypeForExtension(std::string_view path) noexcept {
    const std::filesystem::path p(path);
    const std::string ext = ToLowerAscii(p.extension().string());
    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".wasm") return "application/wasm";
    if (ext == ".txt") return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

std::optional<std::filesystem::path> ResolveStaticAssetPath(
    const std::filesystem::path& web_root,
    std::string_view request_target) {
    if (web_root.empty() || request_target.empty() || request_target.front() != '/') {
        return std::nullopt;
    }

    const std::size_t qpos = request_target.find_first_of("?#");
    std::string_view clean_path =
        (qpos == std::string_view::npos) ? request_target : request_target.substr(0, qpos);

    if (clean_path.empty() || ContainsEncodedTraversal(clean_path)) {
        return std::nullopt;
    }

    if (clean_path == "/") {
        clean_path = "/index.html";
    }

    // Strip leading '/' and validate every path segment.
    std::string_view rel_view = clean_path.substr(1);
    if (rel_view.empty()) {
        return std::nullopt;
    }

    std::size_t seg_start = 0;
    while (seg_start < rel_view.size()) {
        const std::size_t slash = rel_view.find('/', seg_start);
        const std::string_view seg =
            rel_view.substr(seg_start, slash == std::string_view::npos ? std::string::npos : slash - seg_start);
        if (seg.empty() || seg == "." || seg == ".." || seg.find(':') != std::string_view::npos) {
            return std::nullopt;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        seg_start = slash + 1;
    }

    std::error_code ec;
    const std::filesystem::path root_canonical = std::filesystem::weakly_canonical(web_root, ec);
    if (ec || !std::filesystem::is_directory(root_canonical, ec) || ec) {
        return std::nullopt;
    }

    const std::filesystem::path joined = root_canonical / std::filesystem::path(rel_view);
    const std::filesystem::path candidate_canonical = std::filesystem::canonical(joined, ec);
    if (ec) {
        return std::nullopt;
    }

    if (!IsPathWithinRoot(root_canonical, candidate_canonical)) {
        return std::nullopt;
    }

    if (!std::filesystem::is_regular_file(candidate_canonical, ec) || ec) {
        return std::nullopt;
    }

    return candidate_canonical;
}

std::optional<HttpRequestHead> ParseHttpRequestHead(std::string_view raw_head) {
    const std::size_t line_end = raw_head.find("\r\n");
    if (line_end == std::string_view::npos) {
        return std::nullopt;
    }

    HttpRequestHead head;
    {
        std::istringstream iss{std::string(raw_head.substr(0, line_end))};
        std::string version;
        if (!(iss >> head.method >> head.target >> version)) {
            return std::nullopt;
        }
        if (version.rfind("HTTP/", 0) != 0) {
            return std::nullopt;
        }
    }

    const std::size_t qpos = head.target.find('?');
    head.path = (qpos == std::string::npos) ? head.target : head.target.substr(0, qpos);

    std::size_t pos = line_end + 2;
    while (pos < raw_head.size()) {
        const std::size_t next = raw_head.find("\r\n", pos);
        if (next == std::string_view::npos || next == pos) {
            break;
        }
        const std::string_view line = raw_head.substr(pos, next - pos);
        pos = next + 2;

        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) {
            continue;
        }
        const std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
        const std::string val = TrimAscii(line.substr(colon + 1));
        head.headers.insert_or_assign(key, val);
    }

    return head;
}

std::string ComputeWebSocketAccept(std::string_view client_key) {
    static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string combined(client_key);
    combined.append(kGuid);

    unsigned char digest[SHA_DIGEST_LENGTH]{};
    unsigned int digest_len = 0;
    EVP_Digest(combined.data(), combined.size(), digest, &digest_len, EVP_sha1(), nullptr);

    char b64[64]{};
    EVP_EncodeBlock(reinterpret_cast<unsigned char*>(b64), digest, static_cast<int>(digest_len));
    return std::string(b64);
}

std::string FormatHttpResponse(int status_code,
                               std::string_view reason,
                               std::string_view content_type,
                               std::string_view body) {
    std::ostringstream out;
    out << "HTTP/1.1 " << status_code << ' ' << reason << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n\r\n";
    std::string resp = out.str();
    resp.append(body);
    return resp;
}

} // namespace llgss::net
