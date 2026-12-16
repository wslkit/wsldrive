#pragma once

#include "core/error.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace wsld {

/// Which way a mount points. The two directions differ in which side holds the
/// mountpoint and in how names are carried across:
///
///  - WslOnWindows (Direction A): a WSL directory served as a Windows drive
///    letter or folder. Names illegal on Windows are shown escaped to U+F0xx
///    (see core/win_names.hpp), so a Windows path is unescaped on the way to
///    Linux and a Linux path escaped on the way to Windows.
///  - WindowsOnWsl (Direction B): a Windows folder mounted inside WSL. Names are
///    carried verbatim; a Linux name Windows cannot hold has no Windows path.
enum class MountDirection : std::uint8_t { WslOnWindows, WindowsOnWsl };

/// One active mount, as recorded in the per-user state directory while the
/// mount runs. Pure data: reading, writing and liveness live in the CLI.
struct MountRecord {
  MountDirection direction = MountDirection::WslOnWindows;
  std::string mountpoint;  // A: "W:" or a Windows folder; B: a Linux directory
  std::string far_root;    // A: the served WSL path;      B: the served Windows path
  std::string distro;      // the WSL distro on the Linux side; empty = unknown/default
  std::uint64_t pid = 0;   // the mounting wsldrive process
  // Where the mount answers git's fsmonitor hook (#127), and the key it wants.
  // Empty when it does not. The record is readable by its user only.
  std::string control;
  std::string control_key;
  // Direction B: where the FUSE mount really is, when `mountpoint` is a symlink
  // to it (a mount under /mnt/wsl, visible to administrator terminals too).
  // Paths spelled either way match. Empty when the mount is at `mountpoint`.
  std::string target;
};

enum class PathStyle : std::uint8_t { Windows, Linux };

/// Style of an absolute path: "X:..." or "\\server\share..." is Windows, a
/// leading '/' or '~' is Linux. std::nullopt for anything relative.
[[nodiscard]] std::optional<PathStyle> path_style(std::string_view path) noexcept;

/// Lexically normalises an absolute Windows path: '/' becomes '\', repeated
/// separators and "." collapse, ".." removes the previous component (and stops
/// at the root), the drive letter is upper-cased. "x:" and "x:/" both give "X:\".
/// UNC roots ("\\server\share") are kept as a unit. InvalidPath if not absolute.
[[nodiscard]] Result<std::string> normalize_windows_path(std::string_view path);

/// The same for a Linux path ('/' only; a backslash is an ordinary name byte).
/// A leading "~" is accepted as an opaque root, for a mount recorded before the
/// home directory could be resolved. InvalidPath if neither '/' nor '~' leads.
[[nodiscard]] Result<std::string> normalize_linux_path(std::string_view path);

struct TranslatedPath {
  std::string path;
  const MountRecord* mount = nullptr;  // the mount the input fell under
};

/// Windows path on (or behind) a mount -> the matching Linux path. The mount
/// whose Windows-side root is the longest prefix wins; the comparison ignores
/// ASCII case, as NTFS and the WinFsp mount do. NotFound if no mount covers it,
/// InvalidPath if the input is not an absolute Windows path.
[[nodiscard]] Result<TranslatedPath> to_linux_path(std::string_view windows_path,
                                                   std::span<const MountRecord> mounts);

/// Linux path -> Windows path; the inverse of to_linux_path. Case-sensitive.
/// InvalidPath also when a name cannot exist on the Windows side (Direction B:
/// any name escape_for_windows would remap; Direction A: a backslash, which the
/// mount drops).
[[nodiscard]] Result<TranslatedPath> to_windows_path(std::string_view linux_path,
                                                     std::span<const MountRecord> mounts);

/// Where `local_path` (a path on this side of a mount: a Windows path for a
/// Direction A drive, a Linux path for a Direction B mount) sits inside the
/// served tree. `rel` is spelled the way the far side and the mount's change
/// journal spell it: '/'-separated, U+F0xx escapes undone on a Direction A
/// drive, empty for the mount root. The longest matching mountpoint wins.
/// NotFound if no mount covers the path. `mount` points into `mounts`.
struct MountRelative {
  const MountRecord* mount = nullptr;
  std::string rel;
};
[[nodiscard]] Result<MountRelative> mount_relative(std::string_view local_path,
                                                  std::span<const MountRecord> mounts);

/// A path relative to the served root, as the far side spells it, the way
/// programs on this side of `mount` see it: escaped for Windows on a
/// Direction A drive, unchanged otherwise. A trailing '/' is kept.
[[nodiscard]] std::string local_spelling(const MountRecord& mount, std::string_view rel);

/// Whether an antivirus exclusion list (Microsoft Defender's, as stored) covers
/// exactly `path`: compared as Windows paths, without case, `/` and `\\`
/// alike, a trailing separator ignored. Entries that do not parse are skipped.
[[nodiscard]] bool windows_path_listed(std::span<const std::string> list, std::string_view path);

/// Whether a process exclusion list names `exe` (a file name), either alone or
/// as the last component of a full path. Without case.
[[nodiscard]] bool process_listed(std::span<const std::string> list, std::string_view exe);

/// The name a Direction B mount of `mountpoint` (an absolute, normalised Linux
/// path) gets under the shared /mnt/wsl tree: the path without its leading
/// '/', with '%' and '-' escaped as %25 and %2D and '/' written as '-'.
/// "/home/me/win" gives "home-me-win". Distinct paths give distinct names. A
/// name longer than 200 bytes becomes "%h" and a 64-bit hash of the path in hex,
/// which no escaped name can spell (its % is always followed by 25 or 2D).
[[nodiscard]] std::string shared_mount_name(std::string_view mountpoint);

/// Whether the mount at `mountpoint` is in a shared peer group, according to
/// the text of /proc/self/mountinfo (mountpoints there escape space, tab,
/// newline and backslash as octal). Only the last mount at that path counts,
/// as it is the one on top.
[[nodiscard]] bool mountinfo_is_shared(std::string_view mountinfo, std::string_view mountpoint);

/// The mount record's on-disk form: a few "key=value" lines. InvalidArgument if
/// a field holds a line break (it could not be read back).
[[nodiscard]] Result<std::string> format_mount_record(const MountRecord& rec);

/// Parses format_mount_record's output. Unknown keys are ignored, so a newer
/// writer does not break an older reader. Corrupt if a required field is missing.
[[nodiscard]] Result<MountRecord> parse_mount_record(std::string_view text);

}  // namespace wsld
