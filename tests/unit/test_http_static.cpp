#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "net/http_static.hpp"

namespace llgss::net {
namespace {

class TempWebRoot {
public:
    TempWebRoot() {
        dir_ = std::filesystem::temp_directory_path() / "llgss_test_web_root";
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::create_directories(dir_ / "assets");
        std::ofstream(dir_ / "index.html") << "<html></html>";
        std::ofstream(dir_ / "app.js") << "// js";
        std::ofstream(dir_ / "assets" / "style.css") << "body {}";
        outside_file_ = std::filesystem::temp_directory_path() / "llgss_test_secret.txt";
        std::ofstream(outside_file_) << "secret";
        std::filesystem::create_symlink(outside_file_, dir_ / "escape.txt", ec);
    }

    ~TempWebRoot() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        std::filesystem::remove(outside_file_, ec);
    }

    const std::filesystem::path& path() const noexcept { return dir_; }

private:
    std::filesystem::path dir_;
    std::filesystem::path outside_file_;
};

TEST(HttpStaticTest, MimeTypesMatchCommonWebAssets) {
    EXPECT_EQ(MimeTypeForExtension("index.html"), "text/html; charset=utf-8");
    EXPECT_EQ(MimeTypeForExtension("/path/app.JS"), "application/javascript; charset=utf-8");
    EXPECT_EQ(MimeTypeForExtension("style.css"), "text/css; charset=utf-8");
    EXPECT_EQ(MimeTypeForExtension("metrics.json"), "application/json; charset=utf-8");
    EXPECT_EQ(MimeTypeForExtension("icon.svg"), "image/svg+xml");
    EXPECT_EQ(MimeTypeForExtension("img.png"), "image/png");
    EXPECT_EQ(MimeTypeForExtension("mod.wasm"), "application/wasm");
    EXPECT_EQ(MimeTypeForExtension("file.bin"), "application/octet-stream");
}

TEST(HttpStaticTest, ResolvesValidAssetsAndBlocksTraversal) {
    TempWebRoot root;

    const auto index = ResolveStaticAssetPath(root.path(), "/");
    ASSERT_TRUE(index.has_value());
    EXPECT_EQ(index->filename(), "index.html");

    const auto js = ResolveStaticAssetPath(root.path(), "/app.js?v=123");
    ASSERT_TRUE(js.has_value());
    EXPECT_EQ(js->filename(), "app.js");

    const auto css = ResolveStaticAssetPath(root.path(), "/assets/style.css");
    ASSERT_TRUE(css.has_value());
    EXPECT_EQ(css->filename(), "style.css");

    // Traversal and unsafe paths must be rejected.
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/../llgss_test_secret.txt").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/assets/../../llgss_test_secret.txt").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/%2e%2e/llgss_test_secret.txt").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/..%2findex.html").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/assets\\..\\index.html").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), std::string_view("/index.html\0.png", 16)).has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/assets").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/escape.txt").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "/missing.html").has_value());
    EXPECT_FALSE(ResolveStaticAssetPath(root.path(), "index.html").has_value());
}

TEST(HttpStaticTest, Rfc6455WebSocketAcceptTestVector) {
    // Official RFC 6455 Section 1.3 vector.
    EXPECT_EQ(ComputeWebSocketAccept("dGhlIHNhbXBsZSBub25jZQ=="),
              "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(HttpStaticTest, ParseRequestHeadAndFormatResponse) {
    const std::string raw =
        "GET /ws?profile=auto HTTP/1.1\r\n"
        "Host: 127.0.0.1:8080\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Key: abc123\r\n"
        "\r\n";
    const auto head = ParseHttpRequestHead(raw);
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->method, "GET");
    EXPECT_EQ(head->path, "/ws");
    EXPECT_EQ(head->target, "/ws?profile=auto");
    EXPECT_EQ(head->GetHeader("upgrade"), "websocket");
    EXPECT_EQ(head->GetHeader("sec-websocket-key"), "abc123");

    const std::string resp = FormatHttpResponse(200, "OK", "text/plain", "hello");
    EXPECT_NE(resp.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp.find("Content-Length: 5\r\n"), std::string::npos);
    EXPECT_NE(resp.find("\r\n\r\nhello"), std::string::npos);
}

} // namespace
} // namespace llgss::net
