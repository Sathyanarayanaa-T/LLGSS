#include <gtest/gtest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/linux/portal_token_store.hpp"

namespace {

using namespace llgss::platform::linux_cap;

class TempDirGuard {
public:
    TempDirGuard() {
        const auto base = std::filesystem::temp_directory_path();
        path_ = base / ("llgss_token_test_" + std::to_string(::getpid()) + "_" +
                        std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

TEST(PortalTokenStoreTest, SaveLoadRoundTripAndRestrictivePermissions) {
    TempDirGuard tmp;
    const auto token_path = tmp.path() / "nested" / "portal_token";

    std::string err;
    ASSERT_TRUE(SavePortalToken(token_path, "abc-123-restore-token", &err)) << err;

    struct stat st{};
    ASSERT_EQ(::stat(token_path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);

    const auto loaded = LoadPortalToken(token_path);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(*loaded, "abc-123-restore-token");
}

TEST(PortalTokenStoreTest, AtomicOverwriteLeavesNoTempFiles) {
    TempDirGuard tmp;
    const auto token_path = tmp.path() / "portal_token";

    ASSERT_TRUE(SavePortalToken(token_path, "token-v1"));
    ASSERT_TRUE(SavePortalToken(token_path, "token-v2"));

    const auto loaded = LoadPortalToken(token_path);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(*loaded, "token-v2");

    std::size_t file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(tmp.path())) {
        (void)entry;
        ++file_count;
    }
    EXPECT_EQ(file_count, 1U);
}

TEST(PortalTokenStoreTest, RecoversFromMissingCorruptAndOversizedFiles) {
    TempDirGuard tmp;
    EXPECT_FALSE(LoadPortalToken(tmp.path() / "does_not_exist").has_value());
    EXPECT_FALSE(LoadPortalToken(tmp.path()).has_value());

    const auto corrupt_path = tmp.path() / "corrupt";
    {
        std::ofstream ofs(corrupt_path, std::ios::binary);
        ofs << "bad token with spaces\n";
    }
    EXPECT_FALSE(LoadPortalToken(corrupt_path).has_value());

    const auto oversized_path = tmp.path() / "oversized";
    {
        std::ofstream ofs(oversized_path, std::ios::binary);
        ofs << std::string(kMaxPortalTokenLength + 10U, 'x');
    }
    EXPECT_FALSE(LoadPortalToken(oversized_path).has_value());

    // Empty and control-char tokens rejected on save, preserving existing good token.
    const auto good_path = tmp.path() / "good";
    ASSERT_TRUE(SavePortalToken(good_path, "valid-token"));
    EXPECT_FALSE(SavePortalToken(good_path, ""));
    EXPECT_FALSE(SavePortalToken(good_path, "bad\ttoken"));
    EXPECT_FALSE(SavePortalToken(good_path, std::string(kMaxPortalTokenLength + 1U, 'a')));
    EXPECT_EQ(LoadPortalToken(good_path), "valid-token");
}

TEST(PortalTokenStoreTest, ResolvesDefaultPathFromXdgStateHome) {
    const char* old_xdg = std::getenv("XDG_STATE_HOME");
    std::string saved_xdg = old_xdg != nullptr ? old_xdg : "";
    const bool had_xdg = old_xdg != nullptr;

    ::setenv("XDG_STATE_HOME", "/tmp/llgss-xdg-state", 1);
    EXPECT_EQ(ResolveDefaultPortalTokenPath(), "/tmp/llgss-xdg-state/llgss/portal_token");

    if (had_xdg) {
        ::setenv("XDG_STATE_HOME", saved_xdg.c_str(), 1);
    } else {
        ::unsetenv("XDG_STATE_HOME");
    }
}

} // namespace
