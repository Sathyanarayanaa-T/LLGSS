#include "platform/linux/portal_token_store.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <vector>

#include "platform/linux/raii_fd.hpp"

namespace llgss::platform::linux_cap {
namespace {

bool WriteAll(int fd, const char* data, std::size_t len) noexcept {
    std::size_t written = 0;
    while (written < len) {
        const ssize_t rc = ::write(fd, data + written, len - written);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += static_cast<std::size_t>(rc);
    }
    return true;
}

std::string ErrnoMessage(const char* prefix, int err) {
    return std::string(prefix) + ": " + std::strerror(err);
}

} // namespace

std::filesystem::path ResolveDefaultPortalTokenPath() {
    if (const char* xdg_state = std::getenv("XDG_STATE_HOME");
        xdg_state != nullptr && xdg_state[0] == '/') {
        return std::filesystem::path(xdg_state) / "llgss" / "portal_token";
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return std::filesystem::path(home) / ".local" / "state" / "llgss" / "portal_token";
    }
    return {};
}

std::optional<std::string> SanitizePortalToken(std::string_view raw_token) {
    while (!raw_token.empty() && (raw_token.back() == '\n' || raw_token.back() == '\r')) {
        raw_token.remove_suffix(1);
    }
    if (raw_token.empty() || raw_token.size() > kMaxPortalTokenLength) {
        return std::nullopt;
    }
    for (unsigned char ch : raw_token) {
        if (ch <= 0x20U || ch == 0x7FU) {
            return std::nullopt;
        }
    }
    return std::string(raw_token);
}

std::optional<std::string> LoadPortalToken(const std::filesystem::path& path) {
    if (path.empty()) {
        return std::nullopt;
    }

    int open_flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    open_flags |= O_NOFOLLOW;
#endif
    UniqueFd fd(::open(path.c_str(), open_flags));
    if (!fd.valid()) {
        return std::nullopt;
    }

    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return std::nullopt;
    }
    if (st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > kMaxPortalTokenLength + 2U) {
        return std::nullopt;
    }

    std::string buf(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t total = 0;
    while (total < buf.size()) {
        const ssize_t rc = ::read(fd.get(), buf.data() + total, buf.size() - total);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::nullopt;
        }
        if (rc == 0) {
            break;
        }
        total += static_cast<std::size_t>(rc);
    }
    buf.resize(total);
    return SanitizePortalToken(buf);
}

bool SavePortalToken(const std::filesystem::path& path,
                     std::string_view token,
                     std::string* error_out) {
    auto set_err = [error_out](const std::string& msg) {
        if (error_out != nullptr) {
            *error_out = msg;
        }
    };

    if (path.empty()) {
        set_err("portal token path is empty");
        return false;
    }
    const auto sanitized = SanitizePortalToken(token);
    if (!sanitized.has_value()) {
        set_err("portal restore_token is invalid or oversized");
        return false;
    }

    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            set_err("failed to create portal token directory: " + ec.message());
            return false;
        }
        ::chmod(parent.c_str(), 0700);
    }

    const std::string tmpl_str = path.string() + ".tmp.XXXXXX";
    std::vector<char> tmpl(tmpl_str.begin(), tmpl_str.end());
    tmpl.push_back('\0');

    UniqueFd tmp_fd(::mkostemp(tmpl.data(), O_CLOEXEC));
    if (!tmp_fd.valid()) {
        set_err(ErrnoMessage("mkostemp failed", errno));
        return false;
    }

    auto cleanup_tmp = [&tmpl]() {
        ::unlink(tmpl.data());
    };

    if (::fchmod(tmp_fd.get(), 0600) != 0) {
        const int err = errno;
        tmp_fd.Reset();
        cleanup_tmp();
        set_err(ErrnoMessage("fchmod(0600) failed", err));
        return false;
    }

    const std::string payload = *sanitized + "\n";
    if (!WriteAll(tmp_fd.get(), payload.data(), payload.size())) {
        const int err = errno;
        tmp_fd.Reset();
        cleanup_tmp();
        set_err(ErrnoMessage("write failed", err));
        return false;
    }

    if (::fsync(tmp_fd.get()) != 0) {
        const int err = errno;
        tmp_fd.Reset();
        cleanup_tmp();
        set_err(ErrnoMessage("fsync failed", err));
        return false;
    }

    tmp_fd.Reset();

    if (::rename(tmpl.data(), path.c_str()) != 0) {
        const int err = errno;
        cleanup_tmp();
        set_err(ErrnoMessage("rename failed", err));
        return false;
    }

    return true;
}

} // namespace llgss::platform::linux_cap
