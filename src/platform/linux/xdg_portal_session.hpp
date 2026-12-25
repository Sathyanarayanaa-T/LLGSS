#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

#include "core/video_types.hpp"
#include "platform/linux/raii_fd.hpp"

struct sd_bus;
struct sd_bus_slot;

namespace llgss::platform::linux_cap {

struct PortalSessionOptions {
    core::DisplayTarget target{};
    bool include_cursor = true;
    std::filesystem::path token_path; // Empty => ResolveDefaultPortalTokenPath()
    uint32_t response_timeout_ms = 60000;
};

struct PortalStreamInfo {
    uint32_t node_id = 0;
    UniqueFd pipewire_fd;
    uint32_t width = 0;
    uint32_t height = 0;
    bool restored_from_token = false;
};

/// RAII D-Bus client for `org.freedesktop.portal.ScreenCast` via `sd-bus`.
///
/// Implements:
///   CreateSession -> SelectSources (with restore_token) -> Start -> OpenPipeWireRemote
/// with cooperative cancellation (`Stop()`) and atomic `restore_token` persistence.
class XdgPortalSession {
public:
    XdgPortalSession() = default;
    ~XdgPortalSession() noexcept;

    XdgPortalSession(const XdgPortalSession&) = delete;
    XdgPortalSession& operator=(const XdgPortalSession&) = delete;

    /// Runs the ScreenCast portal handshake and populates `out_stream`.
    /// Fails gracefully with `last_error()` set if no session bus/portal is available.
    [[nodiscard]] bool Open(const PortalSessionOptions& options, PortalStreamInfo& out_stream);

    /// Cooperatively cancels any in-flight portal wait, closes the remote session,
    /// removes D-Bus signal slots, and releases the bus connection. Safe to call repeatedly.
    void Stop() noexcept;

    [[nodiscard]] bool is_open() const noexcept {
        return open_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::string last_error() const;
    [[nodiscard]] std::filesystem::path active_token_path() const;

private:
    std::string NextToken(const char* prefix);
    std::string BuildExpectedRequestPath(std::string_view handle_token) const;

    mutable std::mutex state_mutex_;
    sd_bus* bus_ = nullptr;
    sd_bus_slot* active_slot_ = nullptr;
    std::string session_handle_;
    std::string sender_name_sanitized_;
    std::filesystem::path token_path_;
    std::string last_error_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> open_{false};
    std::atomic<uint64_t> token_counter_{0};
};

} // namespace llgss::platform::linux_cap
