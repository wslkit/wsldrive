#pragma once

// POSIX metadata stored on NTFS the way WSL's DrvFs stores it with the
// `metadata` mount option: extended attributes named $LXMOD, $LXUID and $LXGID,
// each a little-endian uint32. $LXMOD holds the full st_mode, file type bits
// included. Using the same encoding keeps a file chmod'ed through a wsldrive
// mount interoperable with /mnt/c mounted with `-o metadata`, and vice versa.
//
// Everything here is pure byte layout, so it is unit-tested on both platforms;
// the NtQueryEaFile / NtSetEaFile calls that move these buffers live in
// platform/win/ntfs_ea.

#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace wsld::lx {

inline constexpr std::string_view kModeEa = "$LXMOD";

inline constexpr std::uint32_t kTypeMask = 0170000;
inline constexpr std::uint32_t kTypeDir = 0040000;
inline constexpr std::uint32_t kTypeReg = 0100000;
inline constexpr std::uint32_t kTypeLnk = 0120000;
inline constexpr std::uint32_t kPermMask = 07777;

/// The $LXMOD value for a node of `kind` with permission bits `perm`.
[[nodiscard]] constexpr std::uint32_t mode_value(NodeKind kind, std::uint32_t perm) noexcept {
  const std::uint32_t type = kind == NodeKind::Directory ? kTypeDir : kind == NodeKind::Symlink ? kTypeLnk : kTypeReg;
  return type | (perm & kPermMask);
}

/// Permission bits from a stored $LXMOD value, or nullopt when the value
/// cannot be one DrvFs wrote: a type that disagrees with what the file
/// actually is would mean the attribute belongs to something else.
[[nodiscard]] constexpr std::optional<std::uint32_t> perm_from(std::uint32_t value, NodeKind kind) noexcept {
  const std::uint32_t type = value & kTypeMask;
  const bool ok = type == 0 || (kind == NodeKind::Directory && type == kTypeDir) ||
                  (kind == NodeKind::File && type == kTypeReg) || (kind == NodeKind::Symlink && type == kTypeLnk);
  if (!ok) return std::nullopt;
  return value & kPermMask;
}

/// One FILE_FULL_EA_INFORMATION entry setting `name` to a uint32 value:
///   ULONG NextEntryOffset; UCHAR Flags; UCHAR EaNameLength;
///   USHORT EaValueLength; CHAR EaName[EaNameLength + 1]; value bytes.
/// The buffer is what NtSetEaFile takes.
[[nodiscard]] std::vector<std::byte> encode_u32_ea(std::string_view name, std::uint32_t value);

/// The value of `name` in a FILE_FULL_EA_INFORMATION chain as returned by
/// NtQueryEaFile, when present and exactly four bytes. Never reads past `buf`.
/// EA names are case-insensitive on NTFS (and stored upper-case).
[[nodiscard]] std::optional<std::uint32_t> find_u32_ea(std::span<const std::byte> buf, std::string_view name) noexcept;

}  // namespace wsld::lx
