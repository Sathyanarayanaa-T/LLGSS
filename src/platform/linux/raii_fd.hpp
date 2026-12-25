#pragma once

#include <unistd.h>

#include <utility>

namespace llgss::platform::linux_cap {

/// Move-only RAII owner for a POSIX file descriptor.
class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            Reset(std::exchange(other.fd_, -1));
        }
        return *this;
    }

    ~UniqueFd() noexcept { Reset(); }

    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return valid(); }
    [[nodiscard]] int get() const noexcept { return fd_; }

    /// Duplicates the held descriptor (returns invalid UniqueFd if unset or dup fails).
    [[nodiscard]] UniqueFd Dup() const noexcept {
        if (fd_ < 0) {
            return {};
        }
        return UniqueFd(::dup(fd_));
    }

    /// Transfers ownership out of this wrapper without closing the descriptor.
    [[nodiscard]] int Release() noexcept { return std::exchange(fd_, -1); }

    /// Closes the currently held descriptor (if valid) and adopts `new_fd`.
    void Reset(int new_fd = -1) noexcept {
        const int old = std::exchange(fd_, new_fd);
        if (old >= 0) {
            ::close(old);
        }
    }

private:
    int fd_ = -1;
};

} // namespace llgss::platform::linux_cap
