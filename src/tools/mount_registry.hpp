#pragma once

#include "core/mount_paths.hpp"

#include <filesystem>
#include <vector>

namespace wsld::tools {

/// Where active mounts are recorded, one file per mounting process:
/// %LOCALAPPDATA%\wsldrive\mounts on Windows; $XDG_RUNTIME_DIR/wsldrive/mounts
/// (or ~/.local/state/wsldrive/mounts without one) on Linux. Empty if neither
/// variable is set.
[[nodiscard]] std::filesystem::path mounts_dir();

/// This process's id, as recorded in MountRecord::pid.
[[nodiscard]] std::uint64_t current_pid() noexcept;

/// Writes this process's mount record on construction and removes it on
/// destruction (a clean unmount). A record left behind by a crash is ignored by
/// active_mounts() once its pid is gone, and deleted there. Best-effort: a
/// failure to record leaves the mount working, only `wsldrive path` unaware.
class MountRegistration {
 public:
  explicit MountRegistration(const MountRecord& rec);
  ~MountRegistration();
  MountRegistration(const MountRegistration&) = delete;
  MountRegistration& operator=(const MountRegistration&) = delete;

  [[nodiscard]] bool recorded() const noexcept { return !file_.empty(); }

 private:
  std::filesystem::path file_;
};

/// Records of mounts whose process is still running. Records of dead processes
/// (or of a pid since reused by something that is not wsldrive) are skipped and
/// removed; unreadable ones are skipped.
[[nodiscard]] std::vector<MountRecord> active_mounts();

}  // namespace wsld::tools
