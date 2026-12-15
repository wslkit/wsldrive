#pragma once

// NTFS extended attributes, for DrvFs-compatible POSIX metadata ($LXMOD; see
// core/lx_metadata.hpp). Windows only.

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_set>

namespace wsld::platform::win {

/// The uint32 value of EA `name` on `p`, or nullopt when the file has none, it
/// is not four bytes, or the file cannot be opened. Opens the file (does not
/// follow a reparse point) with FILE_READ_EA only, so it never blocks writers.
[[nodiscard]] std::optional<std::uint32_t> read_u32_ea(const std::filesystem::path& p, const char* name) noexcept;

/// Sets EA `name` on `p` to a uint32 value.
[[nodiscard]] Result<void> write_u32_ea(const std::filesystem::path& p, const char* name, std::uint32_t value) noexcept;

/// Names (as UTF-16, exactly as stored) of the entries of directory `dir` that
/// carry any extended attributes at all. One extra enumeration of the
/// directory, which is what lets a scan skip opening every file that has none
/// - nearly all of them, on a volume nobody has chmod'ed through DrvFs.
/// Empty on error.
[[nodiscard]] std::unordered_set<std::wstring> entries_with_eas(const std::filesystem::path& dir);

}  // namespace wsld::platform::win
