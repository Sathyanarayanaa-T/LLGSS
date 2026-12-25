#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace llgss::platform::linux_cap {

inline constexpr std::size_t kMaxPortalTokenLength = 512;

/// Resolves `$XDG_STATE_HOME/llgss/portal_token`, falling back to
/// `$HOME/.local/state/llgss/portal_token`. Returns empty path if neither is set.
[[nodiscard]] std::filesystem::path ResolveDefaultPortalTokenPath();

/// Validates and trims trailing CR/LF from a ScreenCast `restore_token`.
/// Returns nullopt if empty, oversized, or containing whitespace/control characters.
[[nodiscard]] std::optional<std::string> SanitizePortalToken(std::string_view raw_token);

/// Loads a previously persisted `restore_token` from `path`.
/// Gracefully returns nullopt if the file is missing, corrupt, oversized, or unreadable.
[[nodiscard]] std::optional<std::string> LoadPortalToken(const std::filesystem::path& path);

/// Atomically persists `token` to `path` with restrictive `0600` permissions (and `0700` dir).
/// On failure, leaves any existing token file intact and populates `error_out` if non-null.
[[nodiscard]] bool SavePortalToken(const std::filesystem::path& path,
                                   std::string_view token,
                                   std::string* error_out = nullptr);

} // namespace llgss::platform::linux_cap
