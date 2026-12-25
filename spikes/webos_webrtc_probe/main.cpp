#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <rtc/rtc.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <opus/opus.h>
}

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kAudioSampleRate = 48000;
constexpr int kAudioChannels = 2;
constexpr int kAudioFrameSamples = 480; // 10 ms @ 48 kHz
constexpr double kPi = 3.14159265358979323846;

std::atomic<bool> g_stop{false};
std::atomic<std::uint64_t> g_active_sessions{0};
Clock::time_point g_start_time = Clock::now();

void SignalHandler(int) {
    g_stop.store(true, std::memory_order_release);
}

struct ProbeConfig {
    int http_port = 8080;
    int https_port = 8443;
    bool enable_tls = false;
    bool tls_only = false;
    std::string cert_path;
    std::string key_path;
    std::string profile = "42e02a";
    std::string encoder = "libx264";
    int bitrate_kbps = 15000;
    int fps = 60;
    int duration_sec = 0;
    std::filesystem::path web_dir = LLGSS_PROBE_DEFAULT_WEB_DIR;
};

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string ToUpper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

std::vector<std::string> DetectLanIpv4() {
    std::vector<std::string> ips;
    ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) {
        return ips;
    }
    for (ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        const auto* sa = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
        char buf[INET_ADDRSTRLEN]{};
        if (!inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
            continue;
        }
        std::string ip(buf);
        if (ip.rfind("127.", 0) == 0) {
            continue;
        }
        if (std::find(ips.begin(), ips.end(), ip) == ips.end()) {
            ips.push_back(std::move(ip));
        }
    }
    freeifaddrs(ifaddr);
    return ips;
}

// -----------------------------------------------------------------------------
// Minimal JSON helpers (no extra third-party JSON dependency for the spike)
// -----------------------------------------------------------------------------
std::string JsonEscape(std::string_view in) {
    std::string out;
    out.reserve(in.size() + 16);
    for (char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\r': out += "\\r"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::optional<std::string> JsonGetString(std::string_view json, std::string_view key) {
    std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return std::nullopt;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return std::nullopt;
    ++pos;

    std::string value;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') return value;
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
                case '"': value.push_back('"'); break;
                case '\\': value.push_back('\\'); break;
                case '/': value.push_back('/'); break;
                case 'r': value.push_back('\r'); break;
                case 'n': value.push_back('\n'); break;
                case 't': value.push_back('\t'); break;
                default: value.push_back(esc); break;
            }
        } else {
            value.push_back(c);
        }
    }
    return std::nullopt;
}

// -----------------------------------------------------------------------------
// Base64 + SHA-1 via OpenSSL (for RFC 6455 WebSocket handshake)
// -----------------------------------------------------------------------------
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

// -----------------------------------------------------------------------------
// Self-signed TLS certificate generator (for optional HTTPS/WSS testing)
// -----------------------------------------------------------------------------
bool GenerateSelfSignedCert(const std::filesystem::path& cert_path,
                            const std::filesystem::path& key_path,
                            const std::vector<std::string>& lan_ips) {
    std::error_code ec;
    std::filesystem::create_directories(cert_path.parent_path(), ec);

    EVP_PKEY* pkey = EVP_RSA_gen(2048);
    if (!pkey) return false;

    X509* x509 = X509_new();
    if (!x509) {
        EVP_PKEY_free(pkey);
        return false;
    }

    X509_set_version(x509, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), -3600);
    X509_gmtime_adj(X509_get_notAfter(x509), 30L * 24 * 3600);
    X509_set_pubkey(x509, pkey);

    X509_NAME* name = X509_NAME_new();
    if (!name) {
        X509_free(x509);
        EVP_PKEY_free(pkey);
        return false;
    }
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("LLGSS webOS Probe"), -1, -1, 0);
    X509_set_subject_name(x509, name);
    X509_set_issuer_name(x509, name);
    X509_NAME_free(name);

    std::string san = "DNS:localhost,IP:127.0.0.1";
    for (const auto& ip : lan_ips) {
        san += ",IP:" + ip;
    }
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, x509, x509, nullptr, nullptr, 0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name, san.c_str());
    if (ext) {
        X509_add_ext(x509, ext, -1);
        X509_EXTENSION_free(ext);
    }

    bool ok = X509_sign(x509, pkey, EVP_sha256()) > 0;
    if (ok) {
        FILE* cf = std::fopen(cert_path.c_str(), "wb");
        FILE* kf = std::fopen(key_path.c_str(), "wb");
        ok = cf && kf &&
             PEM_write_X509(cf, x509) == 1 &&
             PEM_write_PrivateKey(kf, pkey, nullptr, nullptr, 0, nullptr, nullptr) == 1;
        if (cf) std::fclose(cf);
        if (kf) std::fclose(kf);
    }

    X509_free(x509);
    EVP_PKEY_free(pkey);
    return ok;
}

SSL_CTX* CreateSslContext(const std::string& cert_path, const std::string& key_path) {
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return nullptr;
    if (SSL_CTX_use_certificate_file(ctx, cert_path.c_str(), SSL_FILETYPE_PEM) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) <= 0 ||
        SSL_CTX_check_private_key(ctx) <= 0) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    return ctx;
}

// -----------------------------------------------------------------------------
// Minimal 5x7 bitmap font for crisp latency/frame-counter overlay on YUV420P
// -----------------------------------------------------------------------------
struct Glyph {
    char ch;
    std::array<std::uint8_t, 7> rows;
};

constexpr std::array<Glyph, 29> kFont{{
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {':', {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
}};

const Glyph& LookupGlyph(char c) {
    char up = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const auto& g : kFont) {
        if (g.ch == up) return g;
    }
    return kFont.back();
}

void FillRectY(AVFrame* f, int x0, int y0, int w, int h, std::uint8_t y_val) {
    int x1 = std::clamp(x0 + w, 0, f->width);
    int y1 = std::clamp(y0 + h, 0, f->height);
    x0 = std::clamp(x0, 0, f->width);
    y0 = std::clamp(y0, 0, f->height);
    for (int y = y0; y < y1; ++y) {
        std::memset(f->data[0] + y * f->linesize[0] + x0, y_val, static_cast<std::size_t>(x1 - x0));
    }
}

void FillRectUV(AVFrame* f, int x0, int y0, int w, int h, std::uint8_t u_val, std::uint8_t v_val) {
    int cx0 = std::clamp(x0 / 2, 0, f->width / 2);
    int cy0 = std::clamp(y0 / 2, 0, f->height / 2);
    int cx1 = std::clamp((x0 + w) / 2, 0, f->width / 2);
    int cy1 = std::clamp((y0 + h) / 2, 0, f->height / 2);
    for (int y = cy0; y < cy1; ++y) {
        std::memset(f->data[1] + y * f->linesize[1] + cx0, u_val, static_cast<std::size_t>(cx1 - cx0));
        std::memset(f->data[2] + y * f->linesize[2] + cx0, v_val, static_cast<std::size_t>(cx1 - cx0));
    }
}

void DrawText(AVFrame* f, int x, int y, std::string_view text, int scale) {
    const int box_w = static_cast<int>(text.size()) * 6 * scale + 2 * scale;
    const int box_h = 9 * scale;
    FillRectY(f, x - scale, y - scale, box_w, box_h, 16);
    FillRectUV(f, x - scale, y - scale, box_w, box_h, 128, 128);

    int cx = x;
    for (char ch : text) {
        const auto& g = LookupGlyph(ch);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if ((g.rows[row] >> (4 - col)) & 1u) {
                    FillRectY(f, cx + col * scale, y + row * scale, scale, scale, 240);
                }
            }
        }
        cx += 6 * scale;
    }
}

void FillColorBars(AVFrame* f) {
    // 7 standard SMPTE-inspired colors in limited-range YUV (BT.709-like).
    struct Yuv { std::uint8_t y, u, v; };
    constexpr std::array<Yuv, 7> kBars{{
        {180, 128, 128}, // white/gray
        {168,  44, 136}, // yellow
        {145, 147,  44}, // cyan
        {133,  63,  52}, // green
        { 63, 193, 204}, // magenta
        { 51, 109, 212}, // red
        { 28, 212, 120}, // blue
    }};
    const int bar_w = f->width / static_cast<int>(kBars.size());
    for (std::size_t i = 0; i < kBars.size(); ++i) {
        const int x0 = static_cast<int>(i) * bar_w;
        const int w = (i + 1 == kBars.size()) ? (f->width - x0) : bar_w;
        FillRectY(f, x0, 0, w, f->height, kBars[i].y);
        FillRectUV(f, x0, 0, w, f->height, kBars[i].u, kBars[i].v);
    }
    // Dark lower band for readable text overlay.
    FillRectY(f, 0, 740, f->width, 340, 22);
    FillRectUV(f, 0, 740, f->width, 340, 128, 128);
}

void DrawBarcode(AVFrame* f, std::uint32_t frame_id) {
    constexpr int kBitW = 12;
    constexpr int kBitH = 24;
    FillRectY(f, 24, 24, 32 * kBitW + 8, kBitH + 8, 16);
    FillRectUV(f, 24, 24, 32 * kBitW + 8, kBitH + 8, 128, 128);
    for (int i = 0; i < 32; ++i) {
        const bool bit = ((frame_id >> (31 - i)) & 1u) != 0;
        FillRectY(f, 28 + i * kBitW, 28, kBitW - 2, kBitH, bit ? 235 : 32);
    }
}

// -----------------------------------------------------------------------------
// Profile mapping helper
// -----------------------------------------------------------------------------
struct ProfileSpec {
    std::string profile_level_id;
    const char* x264_profile;
    const char* x264_level;
    const char* x264_extra_params;
};

ProfileSpec ResolveProfile(std::string profile) {
    profile = ToLower(std::move(profile));
    if (profile == "42e028") return {"42e028", "baseline", "4.0", ""};
    if (profile == "4d002a") return {"4d002a", "main", "4.2", ":cabac=1"};
    if (profile == "64002a") return {"64002a", "high", "4.2", ":cabac=1:8x8dct=1"};
    return {"42e02a", "baseline", "4.2", ""};
}

std::string ExtractSpsProfileLevelId(const std::uint8_t* data, std::size_t size) {
    // Scan Annex-B start codes for SPS (NAL unit type 7) and format bytes [1..3].
    for (std::size_t i = 0; i + 7 < size; ++i) {
        std::size_t start = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            start = i + 3;
        } else if (i + 8 < size && data[i] == 0 && data[i + 1] == 0 &&
                   data[i + 2] == 0 && data[i + 3] == 1) {
            start = i + 4;
        } else {
            continue;
        }
        if (start + 3 < size && (data[start] & 0x1Fu) == 7u) {
            std::ostringstream os;
            os << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(data[start + 1])
               << std::setw(2) << static_cast<int>(data[start + 2])
               << std::setw(2) << static_cast<int>(data[start + 3]);
            return os.str();
        }
    }
    return {};
}

std::optional<std::pair<int, std::string>> SelectNegotiatedH264Codec(const rtc::Description& answer) {
    for (int i = 0; i < answer.mediaCount(); ++i) {
        auto v = answer.media(i);
        if (!std::holds_alternative<const rtc::Description::Media*>(v)) continue;
        const auto* media = std::get<const rtc::Description::Media*>(v);
        if (media->type() != "video") continue;
        for (int pt : media->payloadTypes()) {
            const auto* map = media->rtpMap(pt);
            if (!map || ToLower(map->format) != "h264") continue;
            std::string prof = "42e02a";
            for (const auto& fmtp : map->fmtps) {
                const std::string lower = ToLower(fmtp);
                const std::size_t pos = lower.find("profile-level-id=");
                if (pos != std::string::npos && pos + 17 + 6 <= lower.size()) {
                    prof = lower.substr(pos + 17, 6);
                    break;
                }
            }
            return std::make_pair(pt, prof);
        }
    }
    return std::nullopt;
}

// -----------------------------------------------------------------------------
// Socket + optional TLS connection wrapper
// -----------------------------------------------------------------------------
struct Conn {
    int fd = -1;
    SSL* ssl = nullptr;
    std::mutex write_mu;

    ~Conn() {
        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
        }
        if (fd >= 0) {
            ::close(fd);
        }
    }

    ssize_t Read(void* buf, std::size_t len) {
        if (ssl) {
            return SSL_read(ssl, buf, static_cast<int>(len));
        }
        return ::recv(fd, buf, len, 0);
    }

    bool WriteAll(const void* data, std::size_t len) {
        std::lock_guard<std::mutex> lock(write_mu);
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        std::size_t sent = 0;
        while (sent < len) {
            ssize_t n = 0;
            if (ssl) {
                n = SSL_write(ssl, ptr + sent, static_cast<int>(len - sent));
            } else {
                n = ::send(fd, ptr + sent, len - sent, MSG_NOSIGNAL);
            }
            if (n <= 0) return false;
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    bool ReadExact(void* buf, std::size_t len) {
        auto* ptr = static_cast<std::uint8_t*>(buf);
        std::size_t got = 0;
        while (got < len && !g_stop.load(std::memory_order_acquire)) {
            ssize_t n = Read(ptr + got, len - got);
            if (n <= 0) return false;
            got += static_cast<std::size_t>(n);
        }
        return got == len;
    }
};

bool WsSendFrame(Conn& conn, std::uint8_t opcode, std::string_view payload) {
    std::vector<std::uint8_t> frame;
    frame.reserve(payload.size() + 10);
    frame.push_back(static_cast<std::uint8_t>(0x80u | opcode));
    const std::size_t len = payload.size();
    if (len < 126) {
        frame.push_back(static_cast<std::uint8_t>(len));
    } else if (len <= 0xFFFF) {
        frame.push_back(126);
        frame.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<std::uint8_t>(len & 0xFF));
    } else {
        frame.push_back(127);
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<std::uint8_t>((static_cast<std::uint64_t>(len) >> (i * 8)) & 0xFF));
        }
    }
    frame.insert(frame.end(), payload.begin(), payload.end());
    return conn.WriteAll(frame.data(), frame.size());
}

bool WsSendText(Conn& conn, std::string_view text) {
    return WsSendFrame(conn, 0x01, text);
}

std::optional<std::pair<std::uint8_t, std::string>> WsReadFrame(Conn& conn) {
    std::uint8_t hdr[2]{};
    if (!conn.ReadExact(hdr, 2)) return std::nullopt;

    const std::uint8_t opcode = hdr[0] & 0x0Fu;
    const bool masked = (hdr[1] & 0x80u) != 0;
    std::uint64_t len = hdr[1] & 0x7Fu;
    if (len == 126) {
        std::uint8_t ext[2]{};
        if (!conn.ReadExact(ext, 2)) return std::nullopt;
        len = (static_cast<std::uint64_t>(ext[0]) << 8) | ext[1];
    } else if (len == 127) {
        std::uint8_t ext[8]{};
        if (!conn.ReadExact(ext, 8)) return std::nullopt;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
    }
    if (len > 2 * 1024 * 1024) return std::nullopt;

    std::uint8_t mask[4]{};
    if (masked && !conn.ReadExact(mask, 4)) return std::nullopt;

    std::string payload(static_cast<std::size_t>(len), '\0');
    if (len > 0 && !conn.ReadExact(payload.data(), static_cast<std::size_t>(len))) {
        return std::nullopt;
    }
    if (masked) {
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ mask[i % 4]);
        }
    }
    return std::make_pair(opcode, std::move(payload));
}

// -----------------------------------------------------------------------------
// Per-peer WebRTC media session (1080p60 H.264 + 48 kHz stereo Opus)
// -----------------------------------------------------------------------------
class ProbeSession {
public:
    ProbeSession(const ProbeConfig& cfg, std::string profile_id, std::shared_ptr<Conn> conn)
        : cfg_(cfg),
          requested_profile_(ToLower(std::move(profile_id))),
          auto_fallback_(requested_profile_ == "auto"),
          profile_(ResolveProfile(auto_fallback_ ? "64002a" : requested_profile_)),
          conn_(std::move(conn)) {
        g_active_sessions.fetch_add(1, std::memory_order_relaxed);
    }

    ~ProbeSession() {
        Stop();
        g_active_sessions.fetch_sub(1, std::memory_order_relaxed);
    }

    bool Start() {
        rtc::Configuration rtc_cfg;
        rtc_cfg.iceServers.clear(); // LAN only
        rtc_cfg.enableIceTcp = false;

        pc_ = std::make_shared<rtc::PeerConnection>(rtc_cfg);

        pc_->onLocalDescription([this](rtc::Description desc) {
            const std::string msg =
                std::string(R"({"type":"offer","sdp":")") + JsonEscape(std::string(desc)) + R"("})";
            std::cout << "[probe] sending offer (profile-level-id=" << profile_.profile_level_id << ")\n";
            WsSendText(*conn_, msg);
        });

        pc_->onLocalCandidate([this](rtc::Candidate cand) {
            const std::string msg =
                std::string(R"({"type":"candidate","candidate":")") +
                JsonEscape(std::string(cand)) + R"(","mid":")" +
                JsonEscape(cand.mid()) + R"("})";
            WsSendText(*conn_, msg);
        });

        pc_->onStateChange([this](rtc::PeerConnection::State state) {
            std::cout << "[probe] peer state -> " << static_cast<int>(state) << '\n';
            if (state == rtc::PeerConnection::State::Connected) {
                StartMediaThreads();
            } else if (state == rtc::PeerConnection::State::Failed ||
                       state == rtc::PeerConnection::State::Closed ||
                       state == rtc::PeerConnection::State::Disconnected) {
                session_stop_.store(true, std::memory_order_release);
            }
        });

        // Video track (H.264 90 kHz)
        constexpr rtc::SSRC kVideoSsrc = 1;
        rtc::Description::Video video_desc("video", rtc::Description::Direction::SendOnly);
        if (auto_fallback_) {
            // Advertise High -> Main -> Constrained Baseline so clients that reject
            // High (e.g. LG webOS) seamlessly fall back without breaking audio.
            video_desc.addH264Codec(
                96, "profile-level-id=64002a;packetization-mode=1;level-asymmetry-allowed=1");
            video_desc.addH264Codec(
                98, "profile-level-id=4d002a;packetization-mode=1;level-asymmetry-allowed=1");
            video_desc.addH264Codec(
                100, "profile-level-id=42e02a;packetization-mode=1;level-asymmetry-allowed=1");
        } else {
            video_desc.addH264Codec(
                96, "profile-level-id=" + profile_.profile_level_id +
                        ";packetization-mode=1;level-asymmetry-allowed=1");
        }
        video_desc.addSSRC(kVideoSsrc, "llgss-video");
        video_desc.setBitrate(cfg_.bitrate_kbps);
        video_track_ = pc_->addTrack(video_desc);

        video_rtp_cfg_ = std::make_shared<rtc::RtpPacketizationConfig>(
            kVideoSsrc, "llgss-video", 96, rtc::H264RtpPacketizer::ClockRate);
        auto h264_packetizer = std::make_shared<rtc::H264RtpPacketizer>(
            rtc::NalUnit::Separator::StartSequence, video_rtp_cfg_);
        auto video_sr = std::make_shared<rtc::RtcpSrReporter>(video_rtp_cfg_);
        h264_packetizer->addToChain(video_sr);
        h264_packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
        video_track_->setMediaHandler(h264_packetizer);
        video_track_->chainMediaHandler(std::make_shared<rtc::PliHandler>([this]() {
            force_idr_.store(true, std::memory_order_release);
        }));

        // Audio track (Opus 48 kHz stereo)
        constexpr rtc::SSRC kAudioSsrc = 2;
        rtc::Description::Audio audio_desc("audio", rtc::Description::Direction::SendOnly);
        audio_desc.addOpusCodec(111);
        audio_desc.addSSRC(kAudioSsrc, "llgss-audio");
        audio_track_ = pc_->addTrack(audio_desc);

        auto audio_rtp_cfg = std::make_shared<rtc::RtpPacketizationConfig>(
            kAudioSsrc, "llgss-audio", 111, rtc::OpusRtpPacketizer::DefaultClockRate);
        auto opus_packetizer = std::make_shared<rtc::OpusRtpPacketizer>(audio_rtp_cfg);
        auto audio_sr = std::make_shared<rtc::RtcpSrReporter>(audio_rtp_cfg);
        opus_packetizer->addToChain(audio_sr);
        opus_packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
        audio_track_->setMediaHandler(opus_packetizer);

        pc_->setLocalDescription();
        return true;
    }

    void SetAnswer(const std::string& sdp) {
        if (!pc_) return;
        rtc::Description answer(sdp, rtc::Description::Type::Answer);
        if (auto selected = SelectNegotiatedH264Codec(answer)) {
            const auto& [pt, prof] = *selected;
            std::lock_guard<std::mutex> lock(profile_mu_);
            profile_ = ResolveProfile(prof);
            if (video_rtp_cfg_) {
                video_rtp_cfg_->payloadType = static_cast<std::uint8_t>(pt);
            }
            std::cout << "[probe] answer negotiated H.264 PT=" << pt
                      << " profile-level-id=" << profile_.profile_level_id << '\n';
        } else {
            std::cout << "[probe] answer contained NO H.264 codec!\n";
        }
        pc_->setRemoteDescription(answer);
    }

    void AddCandidate(const std::string& cand, const std::string& mid) {
        if (pc_ && !cand.empty()) {
            pc_->addRemoteCandidate(rtc::Candidate(cand, mid));
        }
    }

    void Stop() {
        bool expected = false;
        if (!stopped_.compare_exchange_strong(expected, true)) return;
        session_stop_.store(true, std::memory_order_release);
        if (video_thread_.joinable()) video_thread_.join();
        if (audio_thread_.joinable()) audio_thread_.join();
        if (pc_) {
            pc_->onLocalDescription(nullptr);
            pc_->onLocalCandidate(nullptr);
            pc_->onStateChange(nullptr);
            pc_->close();
            pc_.reset();
        }
        std::cout << "[probe] session cleaned up\n";
    }

private:
    void StartMediaThreads() {
        bool expected = false;
        if (!media_started_.compare_exchange_strong(expected, true)) return;
        video_thread_ = std::thread([this]() { RunVideoLoop(); });
        audio_thread_ = std::thread([this]() { RunAudioLoop(); });
    }

    void RunVideoLoop() {
        const AVCodec* codec = avcodec_find_encoder_by_name(cfg_.encoder.c_str());
        if (!codec) {
            std::cerr << "[probe] encoder '" << cfg_.encoder << "' not found, falling back to libx264\n";
            codec = avcodec_find_encoder_by_name("libx264");
        }
        if (!codec) {
            std::cerr << "[probe] no H.264 encoder available\n";
            return;
        }

        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        ctx->width = kWidth;
        ctx->height = kHeight;
        ctx->time_base = AVRational{1, cfg_.fps};
        ctx->framerate = AVRational{cfg_.fps, 1};
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        ctx->max_b_frames = 0;
        ctx->gop_size = 999999; // Infinite GOP; IDR on PLI/start
        ctx->bit_rate = static_cast<int64_t>(cfg_.bitrate_kbps) * 1000;
        ctx->rc_max_rate = ctx->bit_rate;
        ctx->rc_buffer_size = static_cast<int>(ctx->bit_rate / cfg_.fps);

        ProfileSpec active_profile;
        {
            std::lock_guard<std::mutex> lock(profile_mu_);
            active_profile = profile_;
        }

        if (std::string_view(codec->name) == "libx264") {
            av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
            av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
            av_opt_set(ctx->priv_data, "profile", active_profile.x264_profile, 0);
            av_opt_set(ctx->priv_data, "level", active_profile.x264_level, 0);
            // preset=ultrafast disables cabac/8x8dct, causing x264 to silently downgrade
            // main/high SPS headers to 42c02a unless explicitly enabled.
            const std::string x264_params =
                std::string("repeat-headers=1:b-pyramid=none:rc-lookahead=0") +
                active_profile.x264_extra_params;
            av_opt_set(ctx->priv_data, "x264-params", x264_params.c_str(), 0);
        } else if (std::string_view(codec->name) == "h264_nvenc") {
            av_opt_set(ctx->priv_data, "tune", "ull", 0);
            av_opt_set(ctx->priv_data, "rc", "cbr", 0);
            av_opt_set(ctx->priv_data, "zerolatency", "1", 0);
        }

        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            std::cerr << "[probe] failed to open encoder " << codec->name << '\n';
            avcodec_free_context(&ctx);
            return;
        }
        std::cout << "[probe] video encoder ready: " << codec->name
                  << " (" << kWidth << "x" << kHeight << "@" << cfg_.fps
                  << ", profile=" << active_profile.profile_level_id
                  << ", bitrate=" << cfg_.bitrate_kbps << " kbps)\n";
        bool logged_sps = false;

        AVFrame* frame = av_frame_alloc();
        frame->format = ctx->pix_fmt;
        frame->width = kWidth;
        frame->height = kHeight;
        av_frame_get_buffer(frame, 32);

        // Render static color bars once into base buffers.
        av_frame_make_writable(frame);
        FillColorBars(frame);
        std::vector<std::uint8_t> base_y(
            frame->data[0], frame->data[0] + frame->linesize[0] * kHeight);
        std::vector<std::uint8_t> base_u(
            frame->data[1], frame->data[1] + frame->linesize[1] * (kHeight / 2));
        std::vector<std::uint8_t> base_v(
            frame->data[2], frame->data[2] + frame->linesize[2] * (kHeight / 2));

        AVPacket* pkt = av_packet_alloc();
        const auto frame_period = std::chrono::microseconds(1000000 / cfg_.fps);
        const auto session_t0 = Clock::now();
        std::uint32_t frame_id = 0;

        while (!g_stop.load(std::memory_order_acquire) &&
               !session_stop_.load(std::memory_order_acquire)) {
            const auto target_time = session_t0 + frame_period * frame_id;
            std::this_thread::sleep_until(target_time);
            if (g_stop.load(std::memory_order_acquire) ||
                session_stop_.load(std::memory_order_acquire)) {
                break;
            }

            if (!video_track_ || !video_track_->isOpen()) {
                continue;
            }

            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    Clock::now() - g_start_time)
                                    .count();

            av_frame_make_writable(frame);
            std::memcpy(frame->data[0], base_y.data(), base_y.size());
            std::memcpy(frame->data[1], base_u.data(), base_u.size());
            std::memcpy(frame->data[2], base_v.data(), base_v.size());

            // Moving vertical white bar for visual 60 FPS smoothness check.
            const int bar_x = static_cast<int>((frame_id * 24) % (kWidth - 36));
            FillRectY(frame, bar_x, 90, 36, 620, 240);
            FillRectUV(frame, bar_x, 90, 36, 620, 128, 128);

            DrawBarcode(frame, frame_id);

            std::ostringstream l1, l2, l3;
            l1 << "FRAME " << std::setw(6) << std::setfill('0') << frame_id
               << "  MS " << std::setw(6) << std::setfill('0') << (now_ms % 1000000);
            l2 << "PROF " << ToUpper(active_profile.profile_level_id)
               << "  RES 1080P" << cfg_.fps;
            l3 << "ENCODER " << ToUpper(codec->name);
            DrawText(frame, 80, 775, l1.str(), 6);
            DrawText(frame, 80, 860, l2.str(), 5);
            DrawText(frame, 80, 940, l3.str(), 4);

            frame->pts = static_cast<int64_t>(frame_id);
            if (frame_id == 0 || force_idr_.exchange(false, std::memory_order_acq_rel)) {
                frame->pict_type = AV_PICTURE_TYPE_I;
                frame->flags |= AV_FRAME_FLAG_KEY;
            } else {
                frame->pict_type = AV_PICTURE_TYPE_NONE;
                frame->flags &= ~AV_FRAME_FLAG_KEY;
            }

            if (avcodec_send_frame(ctx, frame) >= 0) {
                while (avcodec_receive_packet(ctx, pkt) == 0) {
                    if (!logged_sps) {
                        const std::string sps_prof = ExtractSpsProfileLevelId(
                            pkt->data, static_cast<std::size_t>(pkt->size));
                        if (!sps_prof.empty()) {
                            std::cout << "[probe] emitted SPS profile-level-id=" << sps_prof
                                      << " (negotiated=" << active_profile.profile_level_id << ")\n";
                            logged_sps = true;
                        }
                    }
                    const auto sample_ts = std::chrono::duration<double>(
                        static_cast<double>(frame_id) / static_cast<double>(cfg_.fps));
                    try {
                        video_track_->sendFrame(
                            reinterpret_cast<const rtc::byte*>(pkt->data),
                            static_cast<std::size_t>(pkt->size),
                            sample_ts);
                    } catch (...) {
                        session_stop_.store(true, std::memory_order_release);
                    }
                    av_packet_unref(pkt);
                }
            }
            ++frame_id;
        }

        av_packet_free(&pkt);
        av_frame_free(&frame);
        avcodec_free_context(&ctx);
    }

    void RunAudioLoop() {
        int err = OPUS_OK;
        OpusEncoder* enc = opus_encoder_create(
            kAudioSampleRate, kAudioChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
        if (err != OPUS_OK || !enc) {
            std::cerr << "[probe] failed to create Opus encoder: " << err << '\n';
            return;
        }
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(128000));
        opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));

        std::array<opus_int16, kAudioFrameSamples * kAudioChannels> pcm{};
        std::array<unsigned char, 1276> packet{};
        const auto period = std::chrono::microseconds(10000); // 10 ms
        const auto session_t0 = Clock::now();
        std::uint64_t tick = 0;
        double phase = 0.0;

        while (!g_stop.load(std::memory_order_acquire) &&
               !session_stop_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_until(session_t0 + period * tick);
            if (g_stop.load(std::memory_order_acquire) ||
                session_stop_.load(std::memory_order_acquire)) {
                break;
            }
            if (!audio_track_ || !audio_track_->isOpen()) {
                ++tick;
                continue;
            }

            // 440 Hz tone + brief 880 Hz sync blip every 1.0 s (100 ticks).
            const bool blip = (tick % 100) < 3;
            const double freq = blip ? 880.0 : 440.0;
            const double amp = blip ? 9000.0 : 4500.0;
            const double inc = (2.0 * kPi * freq) / static_cast<double>(kAudioSampleRate);

            for (int i = 0; i < kAudioFrameSamples; ++i) {
                const auto s = static_cast<opus_int16>(std::sin(phase) * amp);
                pcm[static_cast<std::size_t>(i * 2)] = s;
                pcm[static_cast<std::size_t>(i * 2 + 1)] = s;
                phase += inc;
                if (phase >= 2.0 * kPi) phase -= 2.0 * kPi;
            }

            const int encoded = opus_encode(
                enc, pcm.data(), kAudioFrameSamples, packet.data(),
                static_cast<opus_int32>(packet.size()));
            if (encoded > 0) {
                const auto sample_ts = std::chrono::duration<double>(
                    static_cast<double>(tick * kAudioFrameSamples) /
                    static_cast<double>(kAudioSampleRate));
                try {
                    audio_track_->sendFrame(
                        reinterpret_cast<const rtc::byte*>(packet.data()),
                        static_cast<std::size_t>(encoded),
                        sample_ts);
                } catch (...) {
                    session_stop_.store(true, std::memory_order_release);
                }
            }
            ++tick;
        }

        opus_encoder_destroy(enc);
    }

    const ProbeConfig& cfg_;
    std::string requested_profile_;
    bool auto_fallback_ = false;
    std::mutex profile_mu_;
    ProfileSpec profile_;
    std::shared_ptr<Conn> conn_;
    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::RtpPacketizationConfig> video_rtp_cfg_;
    std::shared_ptr<rtc::Track> video_track_;
    std::shared_ptr<rtc::Track> audio_track_;
    std::atomic<bool> force_idr_{true};
    std::atomic<bool> session_stop_{false};
    std::atomic<bool> media_started_{false};
    std::atomic<bool> stopped_{false};
    std::thread video_thread_;
    std::thread audio_thread_;
};

// -----------------------------------------------------------------------------
// HTTP/1.1 + RFC 6455 WebSocket connection handler
// -----------------------------------------------------------------------------
std::string LoadFile(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

void SendHttpResponse(Conn& conn, int code, const char* status,
                      const char* content_type, std::string_view body) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << code << ' ' << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n\r\n";
    const std::string h = hdr.str();
    conn.WriteAll(h.data(), h.size());
    if (!body.empty()) {
        conn.WriteAll(body.data(), body.size());
    }
}

void HandleClient(std::shared_ptr<Conn> conn, const ProbeConfig& cfg,
                  const std::vector<std::string>& lan_ips) {
    std::string req;
    req.reserve(1024);
    char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        ssize_t n = conn->Read(buf, sizeof(buf));
        if (n <= 0) return;
        req.append(buf, static_cast<std::size_t>(n));
    }

    const std::size_t line_end = req.find("\r\n");
    if (line_end == std::string::npos) return;
    std::istringstream rl(req.substr(0, line_end));
    std::string method, target;
    rl >> method >> target;
    if (method != "GET") {
        SendHttpResponse(*conn, 405, "Method Not Allowed", "text/plain", "Method Not Allowed");
        return;
    }

    const std::size_t qpos = target.find('?');
    const std::string path = (qpos == std::string::npos) ? target : target.substr(0, qpos);

    // Parse headers (lowercased keys).
    std::string ws_key;
    bool is_ws_upgrade = false;
    std::size_t pos = line_end + 2;
    while (pos < req.size()) {
        const std::size_t next = req.find("\r\n", pos);
        if (next == std::string::npos || next == pos) break;
        const std::string line = req.substr(pos, next - pos);
        pos = next + 2;
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = ToLower(line.substr(0, colon));
        std::string val = line.substr(colon + 1);
        while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) val.erase(val.begin());
        while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();
        if (key == "upgrade" && ToLower(val) == "websocket") is_ws_upgrade = true;
        if (key == "sec-websocket-key") ws_key = val;
    }

    if (path == "/ws" && is_ws_upgrade && !ws_key.empty()) {
        const std::string accept = ComputeWebSocketAccept(ws_key);
        std::ostringstream resp;
        resp << "HTTP/1.1 101 Switching Protocols\r\n"
             << "Upgrade: websocket\r\n"
             << "Connection: Upgrade\r\n"
             << "Sec-WebSocket-Accept: " << accept << "\r\n\r\n";
        const std::string rs = resp.str();
        if (!conn->WriteAll(rs.data(), rs.size())) return;

        std::unique_ptr<ProbeSession> session;
        while (!g_stop.load(std::memory_order_acquire)) {
            auto frame = WsReadFrame(*conn);
            if (!frame) break;
            const auto& [opcode, payload] = *frame;
            if (opcode == 0x08) {
                break; // Close
            }
            if (opcode == 0x09) {
                WsSendFrame(*conn, 0x0A, payload); // Pong
                continue;
            }
            if (opcode != 0x01) {
                continue;
            }

            auto type = JsonGetString(payload, "type");
            if (!type) continue;

            if (*type == "hello") {
                if (session) session.reset();
                const std::string req_profile =
                    JsonGetString(payload, "profile").value_or(cfg.profile);
                session = std::make_unique<ProbeSession>(cfg, req_profile, conn);
                if (!session->Start()) {
                    WsSendText(*conn, R"({"type":"error","message":"failed to start WebRTC session"})");
                    session.reset();
                }
            } else if (*type == "answer" && session) {
                if (auto sdp = JsonGetString(payload, "sdp")) {
                    session->SetAnswer(*sdp);
                }
            } else if (*type == "candidate" && session) {
                auto cand = JsonGetString(payload, "candidate").value_or("");
                auto mid = JsonGetString(payload, "mid").value_or("0");
                session->AddCandidate(cand, mid);
            }
        }
        session.reset();
        return;
    }

    if (path == "/health") {
        const auto uptime_s = std::chrono::duration_cast<std::chrono::seconds>(
                                  Clock::now() - g_start_time)
                                  .count();
        std::ostringstream js;
        js << R"({"ok":true,"active_sessions":)" << g_active_sessions.load()
           << R"(,"uptime_sec":)" << uptime_s
           << R"(,"default_profile":")" << JsonEscape(cfg.profile)
           << R"(","encoder":")" << JsonEscape(cfg.encoder)
           << R"(","tls":)" << (cfg.enable_tls ? "true" : "false")
           << R"(,"lan_ips":[)";
        for (std::size_t i = 0; i < lan_ips.size(); ++i) {
            if (i) js << ',';
            js << '"' << JsonEscape(lan_ips[i]) << '"';
        }
        js << "]}";
        SendHttpResponse(*conn, 200, "OK", "application/json", js.str());
        return;
    }

    if (path == "/" || path == "/index.html") {
        const std::string html = LoadFile(cfg.web_dir / "index.html");
        if (html.empty()) {
            SendHttpResponse(*conn, 500, "Internal Server Error", "text/plain", "index.html missing");
            return;
        }
        SendHttpResponse(*conn, 200, "OK", "text/html; charset=utf-8", html);
        return;
    }

    if (path == "/app.js") {
        const std::string js = LoadFile(cfg.web_dir / "app.js");
        if (js.empty()) {
            SendHttpResponse(*conn, 404, "Not Found", "text/plain", "app.js missing");
            return;
        }
        SendHttpResponse(*conn, 200, "OK", "application/javascript; charset=utf-8", js);
        return;
    }

    SendHttpResponse(*conn, 404, "Not Found", "text/plain", "Not Found");
}

int CreateListenSocket(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 16) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void RunAcceptLoop(int listen_fd, SSL_CTX* ssl_ctx, const ProbeConfig& cfg,
                   const std::vector<std::string>& lan_ips) {
    while (!g_stop.load(std::memory_order_acquire)) {
        pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        int rc = ::poll(&pfd, 1, 200);
        if (rc <= 0) continue;

        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) continue;

        int yes = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));

        auto conn = std::make_shared<Conn>();
        conn->fd = cfd;
        if (ssl_ctx) {
            SSL* ssl = SSL_new(ssl_ctx);
            SSL_set_fd(ssl, cfd);
            if (SSL_accept(ssl) <= 0) {
                SSL_free(ssl);
                continue;
            }
            conn->ssl = ssl;
        }

        std::thread([conn, &cfg, &lan_ips]() {
            HandleClient(conn, cfg, lan_ips);
        }).detach();
    }
}

void PrintUsage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --http-port <N>      Plain HTTP/WS port (default: 8080, 0 to disable)\n"
              << "  --tls                Enable self-signed HTTPS/WSS listener\n"
              << "  --tls-only           Disable plain HTTP/WS when --tls is set\n"
              << "  --https-port <N>     HTTPS/WSS port (default: 8443)\n"
              << "  --cert <path>        PEM certificate (auto-generated if omitted)\n"
              << "  --key <path>         PEM private key (auto-generated if omitted)\n"
              << "  --profile <hex>      Initial H.264 profile-level-id (default: 42e02a)\n"
              << "  --encoder <name>     libx264 | h264_nvenc | h264_vaapi (default: libx264)\n"
              << "  --bitrate <kbps>     CBR bitrate in kbps (default: 15000)\n"
              << "  --fps <N>            Target FPS (default: 60)\n"
              << "  --web-dir <path>     Directory containing index.html and app.js\n"
              << "  --duration-sec <N>   Auto-exit after N seconds (default: 0 = run forever)\n";
}

bool ParseArgs(int argc, char** argv, ProbeConfig& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        auto need_val = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << '\n';
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            PrintUsage(argv[0]);
            std::exit(0);
        } else if (arg == "--http-port") {
            if (auto* v = need_val("--http-port")) cfg.http_port = std::atoi(v);
            else return false;
        } else if (arg == "--https-port") {
            if (auto* v = need_val("--https-port")) cfg.https_port = std::atoi(v);
            else return false;
        } else if (arg == "--tls") {
            cfg.enable_tls = true;
        } else if (arg == "--tls-only") {
            cfg.enable_tls = true;
            cfg.tls_only = true;
        } else if (arg == "--cert") {
            if (auto* v = need_val("--cert")) cfg.cert_path = v;
            else return false;
        } else if (arg == "--key") {
            if (auto* v = need_val("--key")) cfg.key_path = v;
            else return false;
        } else if (arg == "--profile") {
            if (auto* v = need_val("--profile")) cfg.profile = v;
            else return false;
        } else if (arg == "--encoder") {
            if (auto* v = need_val("--encoder")) cfg.encoder = v;
            else return false;
        } else if (arg == "--bitrate") {
            if (auto* v = need_val("--bitrate")) cfg.bitrate_kbps = std::clamp(std::atoi(v), 1000, 30000);
            else return false;
        } else if (arg == "--fps") {
            if (auto* v = need_val("--fps")) cfg.fps = std::clamp(std::atoi(v), 15, 120);
            else return false;
        } else if (arg == "--web-dir") {
            if (auto* v = need_val("--web-dir")) cfg.web_dir = v;
            else return false;
        } else if (arg == "--duration-sec") {
            if (auto* v = need_val("--duration-sec")) cfg.duration_sec = std::max(0, std::atoi(v));
            else return false;
        } else {
            std::cerr << "Unknown option: " << arg << '\n';
            return false;
        }
    }
    if (cfg.tls_only) cfg.http_port = 0;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);

    ProbeConfig cfg;
    if (!ParseArgs(argc, argv, cfg)) {
        return 1;
    }

    if (!std::filesystem::exists(cfg.web_dir / "index.html")) {
        std::cerr << "[probe] web dir missing index.html: " << cfg.web_dir << '\n';
        return 1;
    }

    rtc::InitLogger(rtc::LogLevel::Warning);
    const auto lan_ips = DetectLanIpv4();

    int http_fd = -1;
    int https_fd = -1;
    SSL_CTX* ssl_ctx = nullptr;

    if (cfg.http_port > 0) {
        http_fd = CreateListenSocket(cfg.http_port);
        if (http_fd < 0) {
            std::cerr << "[probe] failed to bind HTTP port " << cfg.http_port << '\n';
            return 1;
        }
    }

    if (cfg.enable_tls) {
        if (cfg.cert_path.empty() || cfg.key_path.empty()) {
            const std::filesystem::path dir = "/tmp/llgss_webos_probe";
            cfg.cert_path = (dir / "probe_cert.pem").string();
            cfg.key_path = (dir / "probe_key.pem").string();
            if (!GenerateSelfSignedCert(cfg.cert_path, cfg.key_path, lan_ips)) {
                std::cerr << "[probe] failed to generate self-signed TLS cert\n";
                if (http_fd >= 0) ::close(http_fd);
                return 1;
            }
            std::cout << "[probe] generated self-signed cert: " << cfg.cert_path << '\n';
        }
        ssl_ctx = CreateSslContext(cfg.cert_path, cfg.key_path);
        if (!ssl_ctx) {
            std::cerr << "[probe] failed to initialize TLS context\n";
            if (http_fd >= 0) ::close(http_fd);
            return 1;
        }
        https_fd = CreateListenSocket(cfg.https_port);
        if (https_fd < 0) {
            std::cerr << "[probe] failed to bind HTTPS port " << cfg.https_port << '\n';
            SSL_CTX_free(ssl_ctx);
            if (http_fd >= 0) ::close(http_fd);
            return 1;
        }
    }

    if (http_fd < 0 && https_fd < 0) {
        std::cerr << "[probe] no listeners enabled\n";
        return 1;
    }

    std::cout << "LLGSS Phase 0 — LG webOS WebRTC Probe ready\n";
    if (http_fd >= 0) {
        std::cout << "  HTTP/WS  : http://127.0.0.1:" << cfg.http_port << "/\n";
        for (const auto& ip : lan_ips) {
            std::cout << "             http://" << ip << ":" << cfg.http_port << "/\n";
        }
    }
    if (https_fd >= 0) {
        std::cout << "  HTTPS/WSS: https://127.0.0.1:" << cfg.https_port << "/\n";
        for (const auto& ip : lan_ips) {
            std::cout << "             https://" << ip << ":" << cfg.https_port << "/\n";
        }
    }
    std::cout << "  Profile  : " << cfg.profile << "  Encoder: " << cfg.encoder
              << "  Bitrate: " << cfg.bitrate_kbps << " kbps  FPS: " << cfg.fps << '\n';

    std::vector<std::thread> listeners;
    if (http_fd >= 0) {
        listeners.emplace_back([&]() { RunAcceptLoop(http_fd, nullptr, cfg, lan_ips); });
    }
    if (https_fd >= 0) {
        listeners.emplace_back([&]() { RunAcceptLoop(https_fd, ssl_ctx, cfg, lan_ips); });
    }

    if (cfg.duration_sec > 0) {
        const auto deadline = Clock::now() + std::chrono::seconds(cfg.duration_sec);
        while (!g_stop.load(std::memory_order_acquire) && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        g_stop.store(true, std::memory_order_release);
    } else {
        while (!g_stop.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    for (auto& t : listeners) {
        if (t.joinable()) t.join();
    }
    if (http_fd >= 0) ::close(http_fd);
    if (https_fd >= 0) ::close(https_fd);
    if (ssl_ctx) SSL_CTX_free(ssl_ctx);
    return 0;
}
