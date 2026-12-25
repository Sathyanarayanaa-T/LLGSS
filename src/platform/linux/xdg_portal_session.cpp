#include "platform/linux/xdg_portal_session.hpp"

#include <systemd/sd-bus.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <string_view>

#include "platform/linux/portal_token_store.hpp"

namespace llgss::platform::linux_cap {
namespace {

constexpr const char* kPortalService = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalObjectPath = "/org/freedesktop/portal/desktop";
constexpr const char* kScreenCastInterface = "org.freedesktop.portal.ScreenCast";
constexpr const char* kRequestInterface = "org.freedesktop.portal.Request";
constexpr const char* kSessionInterface = "org.freedesktop.portal.Session";

struct BusMsgDeleter {
    void operator()(sd_bus_message* m) const noexcept {
        if (m != nullptr) {
            sd_bus_message_unref(m);
        }
    }
};
using BusMsgPtr = std::unique_ptr<sd_bus_message, BusMsgDeleter>;

struct PortalResponseWaiter {
    bool completed = false;
    uint32_t response_code = 2; // 0 = success, 1 = cancelled, 2 = error
    std::string session_handle;
    std::string restore_token;
    uint32_t stream_node_id = 0;
    uint32_t stream_width = 0;
    uint32_t stream_height = 0;
    bool has_stream = false;
};

std::string SanitizeSenderName(std::string_view unique_name) {
    if (!unique_name.empty() && unique_name.front() == ':') {
        unique_name.remove_prefix(1);
    }
    std::string out(unique_name);
    std::replace(out.begin(), out.end(), '.', '_');
    return out;
}

int ParsePortalResponseResults(sd_bus_message* m, PortalResponseWaiter& state) {
    int rc = sd_bus_message_enter_container(m, 'a', "{sv}");
    if (rc < 0) {
        return rc;
    }

    while ((rc = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
        const char* key = nullptr;
        rc = sd_bus_message_read_basic(m, 's', &key);
        if (rc < 0 || key == nullptr) {
            sd_bus_message_exit_container(m);
            break;
        }
        const std::string_view key_sv(key);

        if (key_sv == "session_handle") {
            const char* val = nullptr;
            if (sd_bus_message_read(m, "v", "s", &val) >= 0 && val != nullptr) {
                state.session_handle = val;
            } else {
                sd_bus_message_skip(m, "v");
            }
        } else if (key_sv == "restore_token") {
            const char* val = nullptr;
            if (sd_bus_message_read(m, "v", "s", &val) >= 0 && val != nullptr) {
                state.restore_token = val;
            } else {
                sd_bus_message_skip(m, "v");
            }
        } else if (key_sv == "streams") {
            if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") >= 0) {
                if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") >= 0) {
                    while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
                        uint32_t node_id = 0;
                        uint32_t width = 0;
                        uint32_t height = 0;
                        if (sd_bus_message_read_basic(m, 'u', &node_id) >= 0) {
                            if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
                                while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                                    const char* prop_key = nullptr;
                                    if (sd_bus_message_read_basic(m, 's', &prop_key) >= 0 &&
                                        prop_key != nullptr &&
                                        std::string_view(prop_key) == "size") {
                                        int32_t w = 0;
                                        int32_t h = 0;
                                        if (sd_bus_message_read(m, "v", "(ii)", &w, &h) >= 0 &&
                                            w > 0 && h > 0) {
                                            width = static_cast<uint32_t>(w);
                                            height = static_cast<uint32_t>(h);
                                        } else {
                                            sd_bus_message_skip(m, "v");
                                        }
                                    } else {
                                        sd_bus_message_skip(m, "v");
                                    }
                                    sd_bus_message_exit_container(m);
                                }
                                sd_bus_message_exit_container(m);
                            }
                            if (!state.has_stream && node_id != 0) {
                                state.has_stream = true;
                                state.stream_node_id = node_id;
                                state.stream_width = width;
                                state.stream_height = height;
                            }
                        }
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                }
                sd_bus_message_exit_container(m);
            } else {
                sd_bus_message_skip(m, "v");
            }
        } else {
            sd_bus_message_skip(m, "v");
        }

        sd_bus_message_exit_container(m);
    }

    sd_bus_message_exit_container(m);
    return 0;
}

int OnRequestResponseSignal(sd_bus_message* m, void* userdata, sd_bus_error*) {
    auto* state = static_cast<PortalResponseWaiter*>(userdata);
    if (state == nullptr) {
        return 0;
    }

    uint32_t code = 2;
    if (sd_bus_message_read_basic(m, 'u', &code) < 0) {
        state->response_code = 2;
        state->completed = true;
        return 0;
    }
    state->response_code = code;
    if (code == 0) {
        (void)ParsePortalResponseResults(m, *state);
    }
    state->completed = true;
    return 0;
}

int AppendSvString(sd_bus_message* m, const char* key, const char* value) {
    int rc = sd_bus_message_open_container(m, 'e', "sv");
    if (rc < 0) return rc;
    rc = sd_bus_message_append_basic(m, 's', key);
    if (rc < 0) return rc;
    rc = sd_bus_message_open_container(m, 'v', "s");
    if (rc < 0) return rc;
    rc = sd_bus_message_append_basic(m, 's', value);
    if (rc < 0) return rc;
    rc = sd_bus_message_close_container(m);
    if (rc < 0) return rc;
    return sd_bus_message_close_container(m);
}

int AppendSvUint32(sd_bus_message* m, const char* key, uint32_t value) {
    int rc = sd_bus_message_open_container(m, 'e', "sv");
    if (rc < 0) return rc;
    rc = sd_bus_message_append_basic(m, 's', key);
    if (rc < 0) return rc;
    rc = sd_bus_message_open_container(m, 'v', "u");
    if (rc < 0) return rc;
    rc = sd_bus_message_append_basic(m, 'u', &value);
    if (rc < 0) return rc;
    rc = sd_bus_message_close_container(m);
    if (rc < 0) return rc;
    return sd_bus_message_close_container(m);
}

int AppendSvBool(sd_bus_message* m, const char* key, bool value) {
    const int b = value ? 1 : 0;
    int rc = sd_bus_message_open_container(m, 'e', "sv");
    if (rc < 0) return rc;
    rc = sd_bus_message_append_basic(m, 's', key);
    if (rc < 0) return rc;
    rc = sd_bus_message_open_container(m, 'v', "b");
    if (rc < 0) return rc;
    rc = sd_bus_message_append_basic(m, 'b', &b);
    if (rc < 0) return rc;
    rc = sd_bus_message_close_container(m);
    if (rc < 0) return rc;
    return sd_bus_message_close_container(m);
}

std::string SdBusErrorText(const char* step, int rc, const sd_bus_error& err) {
    std::string out(step);
    out += ": ";
    if (err.message != nullptr && err.message[0] != '\0') {
        out += err.message;
    } else if (err.name != nullptr && err.name[0] != '\0') {
        out += err.name;
    } else {
        out += std::strerror(rc < 0 ? -rc : rc);
    }
    return out;
}

bool WaitForResponse(sd_bus* bus,
                     PortalResponseWaiter& waiter,
                     std::atomic<bool>& stop_requested,
                     uint32_t timeout_ms,
                     std::string& error_out) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (!waiter.completed) {
        if (stop_requested.load(std::memory_order_acquire)) {
            error_out = "portal request cancelled by Stop()";
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            error_out = "timed out waiting for XDG ScreenCast portal response";
            return false;
        }
        const auto remaining_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::min(deadline - now, std::chrono::steady_clock::duration(std::chrono::milliseconds(50))));
        const uint64_t wait_us =
            remaining_us.count() > 0 ? static_cast<uint64_t>(remaining_us.count()) : 1000ULL;

        int rc = sd_bus_process(bus, nullptr);
        if (rc < 0) {
            error_out = std::string("sd_bus_process failed: ") + std::strerror(-rc);
            return false;
        }
        if (waiter.completed) {
            break;
        }
        if (rc == 0) {
            rc = sd_bus_wait(bus, wait_us);
            if (rc < 0 && rc != -EINTR) {
                error_out = std::string("sd_bus_wait failed: ") + std::strerror(-rc);
                return false;
            }
        }
    }

    if (waiter.response_code == 1) {
        error_out = "user cancelled XDG ScreenCast portal prompt";
        return false;
    }
    if (waiter.response_code != 0) {
        error_out = "XDG ScreenCast portal request failed with response code " +
                    std::to_string(waiter.response_code);
        return false;
    }
    return true;
}

} // namespace

XdgPortalSession::~XdgPortalSession() noexcept {
    Stop();
}

std::string XdgPortalSession::NextToken(const char* prefix) {
    const uint64_t id = token_counter_.fetch_add(1, std::memory_order_relaxed) + 1ULL;
    return std::string(prefix) + "_" + std::to_string(::getpid()) + "_" + std::to_string(id);
}

std::string XdgPortalSession::BuildExpectedRequestPath(std::string_view handle_token) const {
    return "/org/freedesktop/portal/desktop/request/" + sender_name_sanitized_ + "/" +
           std::string(handle_token);
}

std::string XdgPortalSession::last_error() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_error_;
}

std::filesystem::path XdgPortalSession::active_token_path() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return token_path_;
}

bool XdgPortalSession::Open(const PortalSessionOptions& options, PortalStreamInfo& out_stream) {
    Stop();
    stop_requested_.store(false, std::memory_order_release);
    out_stream = {};

    auto set_error = [this](const std::string& msg) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_error_ = msg;
    };

    const std::filesystem::path resolved_token_path =
        options.token_path.empty() ? ResolveDefaultPortalTokenPath() : options.token_path;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        token_path_ = resolved_token_path;
        last_error_.clear();
    }

    sd_bus* raw_bus = nullptr;
    int rc = sd_bus_open_user(&raw_bus);
    if (rc < 0 || raw_bus == nullptr) {
        set_error(std::string("failed to open user D-Bus session (is DBUS_SESSION_BUS_ADDRESS set?): ") +
                  std::strerror(rc < 0 ? -rc : ENOENT));
        return false;
    }

    const char* unique_name = nullptr;
    rc = sd_bus_get_unique_name(raw_bus, &unique_name);
    if (rc < 0 || unique_name == nullptr) {
        sd_bus_unref(raw_bus);
        set_error(std::string("sd_bus_get_unique_name failed: ") + std::strerror(rc < 0 ? -rc : EINVAL));
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        bus_ = raw_bus;
        sender_name_sanitized_ = SanitizeSenderName(unique_name);
    }

    auto cleanup_on_failure = [this](const std::string& msg) {
        Stop();
        std::lock_guard<std::mutex> lock(state_mutex_);
        last_error_ = msg;
        return false;
    };

    auto call_portal_request = [&](const std::string& handle_token,
                                   sd_bus_message* req_msg,
                                   PortalResponseWaiter& waiter,
                                   const char* step_name,
                                   std::string& err_out) -> bool {
        const std::string expected_path = BuildExpectedRequestPath(handle_token);
        sd_bus_slot* slot = nullptr;
        int src = sd_bus_match_signal(raw_bus,
                                      &slot,
                                      kPortalService,
                                      expected_path.c_str(),
                                      kRequestInterface,
                                      "Response",
                                      OnRequestResponseSignal,
                                      &waiter);
        if (src < 0) {
            err_out = std::string(step_name) + ": sd_bus_match_signal failed: " + std::strerror(-src);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            active_slot_ = slot;
        }

        auto release_slot = [&]() {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (active_slot_ != nullptr) {
                sd_bus_slot_unref(active_slot_);
                active_slot_ = nullptr;
            }
        };

        sd_bus_error bus_err = SD_BUS_ERROR_NULL;
        sd_bus_message* raw_reply = nullptr;
        src = sd_bus_call(raw_bus, req_msg, 0, &bus_err, &raw_reply);
        BusMsgPtr reply(raw_reply);
        if (src < 0) {
            err_out = SdBusErrorText(step_name, src, bus_err);
            sd_bus_error_free(&bus_err);
            release_slot();
            return false;
        }
        sd_bus_error_free(&bus_err);

        const char* returned_path = nullptr;
        if (sd_bus_message_read_basic(reply.get(), 'o', &returned_path) >= 0 &&
            returned_path != nullptr && expected_path != returned_path) {
            // Re-subscribe if portal returned a non-standard request handle path.
            release_slot();
            sd_bus_slot* alt_slot = nullptr;
            src = sd_bus_match_signal(raw_bus,
                                      &alt_slot,
                                      kPortalService,
                                      returned_path,
                                      kRequestInterface,
                                      "Response",
                                      OnRequestResponseSignal,
                                      &waiter);
            if (src < 0) {
                err_out = std::string(step_name) + ": re-subscribe failed: " + std::strerror(-src);
                return false;
            }
            std::lock_guard<std::mutex> lock(state_mutex_);
            active_slot_ = alt_slot;
        }

        const bool ok =
            WaitForResponse(raw_bus, waiter, stop_requested_, options.response_timeout_ms, err_out);
        release_slot();
        return ok;
    };

    // 1. CreateSession
    std::string session_handle;
    {
        const std::string handle_token = NextToken("llgss_req");
        const std::string session_token = NextToken("llgss_sess");
        sd_bus_message* raw_msg = nullptr;
        rc = sd_bus_message_new_method_call(raw_bus,
                                            &raw_msg,
                                            kPortalService,
                                            kPortalObjectPath,
                                            kScreenCastInterface,
                                            "CreateSession");
        BusMsgPtr msg(raw_msg);
        if (rc < 0 || !msg) {
            return cleanup_on_failure("CreateSession: failed to build D-Bus message");
        }
        rc = sd_bus_message_open_container(msg.get(), 'a', "{sv}");
        if (rc >= 0) rc = AppendSvString(msg.get(), "handle_token", handle_token.c_str());
        if (rc >= 0) rc = AppendSvString(msg.get(), "session_handle_token", session_token.c_str());
        if (rc >= 0) rc = sd_bus_message_close_container(msg.get());
        if (rc < 0) {
            return cleanup_on_failure("CreateSession: failed to encode options");
        }

        PortalResponseWaiter waiter;
        std::string err;
        if (!call_portal_request(handle_token, msg.get(), waiter, "CreateSession", err)) {
            return cleanup_on_failure(err);
        }
        if (waiter.session_handle.empty()) {
            return cleanup_on_failure("CreateSession succeeded without returning session_handle");
        }
        session_handle = waiter.session_handle;
        std::lock_guard<std::mutex> lock(state_mutex_);
        session_handle_ = session_handle;
    }

    // 2. SelectSources (pass restore_token if present)
    const std::optional<std::string> stored_token = LoadPortalToken(resolved_token_path);
    const bool had_restore_token = stored_token.has_value();
    {
        const std::string handle_token = NextToken("llgss_req");
        sd_bus_message* raw_msg = nullptr;
        rc = sd_bus_message_new_method_call(raw_bus,
                                            &raw_msg,
                                            kPortalService,
                                            kPortalObjectPath,
                                            kScreenCastInterface,
                                            "SelectSources");
        BusMsgPtr msg(raw_msg);
        if (rc < 0 || !msg) {
            return cleanup_on_failure("SelectSources: failed to build D-Bus message");
        }
        rc = sd_bus_message_append_basic(msg.get(), 'o', session_handle.c_str());
        if (rc >= 0) rc = sd_bus_message_open_container(msg.get(), 'a', "{sv}");
        if (rc >= 0) rc = AppendSvString(msg.get(), "handle_token", handle_token.c_str());
        // 1 = MONITOR
        if (rc >= 0) rc = AppendSvUint32(msg.get(), "types", 1U);
        if (rc >= 0) rc = AppendSvBool(msg.get(), "multiple", false);
        // 2 = Embedded cursor, 1 = Hidden
        if (rc >= 0) {
            rc = AppendSvUint32(msg.get(), "cursor_mode", options.include_cursor ? 2U : 1U);
        }
        // 2 = Persist until explicitly revoked
        if (rc >= 0) rc = AppendSvUint32(msg.get(), "persist_mode", 2U);
        if (rc >= 0 && stored_token.has_value()) {
            rc = AppendSvString(msg.get(), "restore_token", stored_token->c_str());
        }
        if (rc >= 0) rc = sd_bus_message_close_container(msg.get());
        if (rc < 0) {
            return cleanup_on_failure("SelectSources: failed to encode options");
        }

        PortalResponseWaiter waiter;
        std::string err;
        if (!call_portal_request(handle_token, msg.get(), waiter, "SelectSources", err)) {
            return cleanup_on_failure(err);
        }
    }

    // 3. Start
    PortalResponseWaiter start_waiter;
    {
        const std::string handle_token = NextToken("llgss_req");
        sd_bus_message* raw_msg = nullptr;
        rc = sd_bus_message_new_method_call(raw_bus,
                                            &raw_msg,
                                            kPortalService,
                                            kPortalObjectPath,
                                            kScreenCastInterface,
                                            "Start");
        BusMsgPtr msg(raw_msg);
        if (rc < 0 || !msg) {
            return cleanup_on_failure("Start: failed to build D-Bus message");
        }
        rc = sd_bus_message_append_basic(msg.get(), 'o', session_handle.c_str());
        if (rc >= 0) rc = sd_bus_message_append_basic(msg.get(), 's', "");
        if (rc >= 0) rc = sd_bus_message_open_container(msg.get(), 'a', "{sv}");
        if (rc >= 0) rc = AppendSvString(msg.get(), "handle_token", handle_token.c_str());
        if (rc >= 0) rc = sd_bus_message_close_container(msg.get());
        if (rc < 0) {
            return cleanup_on_failure("Start: failed to encode options");
        }

        std::string err;
        if (!call_portal_request(handle_token, msg.get(), start_waiter, "Start", err)) {
            return cleanup_on_failure(err);
        }
        if (!start_waiter.has_stream || start_waiter.stream_node_id == 0) {
            return cleanup_on_failure("Start succeeded without returning any PipeWire stream node");
        }
    }

    if (!start_waiter.restore_token.empty() && !resolved_token_path.empty()) {
        std::string save_err;
        (void)SavePortalToken(resolved_token_path, start_waiter.restore_token, &save_err);
    }

    // 4. OpenPipeWireRemote
    UniqueFd pw_fd;
    {
        sd_bus_message* raw_msg = nullptr;
        rc = sd_bus_message_new_method_call(raw_bus,
                                            &raw_msg,
                                            kPortalService,
                                            kPortalObjectPath,
                                            kScreenCastInterface,
                                            "OpenPipeWireRemote");
        BusMsgPtr msg(raw_msg);
        if (rc < 0 || !msg) {
            return cleanup_on_failure("OpenPipeWireRemote: failed to build D-Bus message");
        }
        rc = sd_bus_message_append_basic(msg.get(), 'o', session_handle.c_str());
        if (rc >= 0) rc = sd_bus_message_open_container(msg.get(), 'a', "{sv}");
        if (rc >= 0) rc = sd_bus_message_close_container(msg.get());
        if (rc < 0) {
            return cleanup_on_failure("OpenPipeWireRemote: failed to encode options");
        }

        sd_bus_error bus_err = SD_BUS_ERROR_NULL;
        sd_bus_message* raw_reply = nullptr;
        rc = sd_bus_call(raw_bus, msg.get(), 0, &bus_err, &raw_reply);
        BusMsgPtr reply(raw_reply);
        if (rc < 0) {
            const std::string err = SdBusErrorText("OpenPipeWireRemote", rc, bus_err);
            sd_bus_error_free(&bus_err);
            return cleanup_on_failure(err);
        }
        sd_bus_error_free(&bus_err);

        int borrowed_fd = -1;
        rc = sd_bus_message_read_basic(reply.get(), 'h', &borrowed_fd);
        if (rc < 0 || borrowed_fd < 0) {
            return cleanup_on_failure("OpenPipeWireRemote did not return a valid PipeWire FD");
        }
        // sd_bus retains ownership of borrowed_fd inside `reply`; dup into UniqueFd.
        pw_fd.Reset(::dup(borrowed_fd));
        if (!pw_fd.valid()) {
            return cleanup_on_failure(std::string("dup(pipewire_fd) failed: ") + std::strerror(errno));
        }
    }

    out_stream.node_id = start_waiter.stream_node_id;
    out_stream.pipewire_fd = std::move(pw_fd);
    out_stream.width = start_waiter.stream_width > 0 ? start_waiter.stream_width : options.target.width;
    out_stream.height = start_waiter.stream_height > 0 ? start_waiter.stream_height : options.target.height;
    out_stream.restored_from_token = had_restore_token;

    open_.store(true, std::memory_order_release);
    return true;
}

void XdgPortalSession::Stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);

    sd_bus* bus = nullptr;
    sd_bus_slot* slot = nullptr;
    std::string session_handle;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        slot = active_slot_;
        active_slot_ = nullptr;
        session_handle = std::move(session_handle_);
        bus = bus_;
        bus_ = nullptr;
        open_.store(false, std::memory_order_release);
    }

    if (slot != nullptr) {
        sd_bus_slot_unref(slot);
    }

    if (bus != nullptr) {
        if (!session_handle.empty()) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message* reply = nullptr;
            (void)sd_bus_call_method(bus,
                                     kPortalService,
                                     session_handle.c_str(),
                                     kSessionInterface,
                                     "Close",
                                     &err,
                                     &reply,
                                     "");
            if (reply != nullptr) {
                sd_bus_message_unref(reply);
            }
            sd_bus_error_free(&err);
        }
        sd_bus_flush_close_unref(bus);
    }
}

} // namespace llgss::platform::linux_cap
