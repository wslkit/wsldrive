#pragma once

// Mapping from a change the far side reported to the Windows change
// notification a Direction A mount raises for it, so `ReadDirectoryChangesW`
// watchers (Explorer, IDEs, build tools) see edits made inside WSL.
//
// The values are WinFsp's FUSE notify actions (fuse_common.h,
// FSP_FUSE_NOTIFY_*), repeated here so the mapping is platform-independent and
// unit-testable; fsp_fuse_notify turns each into a FILE_ACTION_* plus a
// FILE_NOTIFY_CHANGE_* filter. They are part of WinFsp's DLL ABI and fixed;
// the FUSE2 header that defines them cannot be included beside the FUSE3 one.

#include "core/types.hpp"

#include <cstdint>

namespace wsld {

namespace notify_action {
inline constexpr std::uint32_t kNone = 0;
inline constexpr std::uint32_t kMkdir = 0x0001;     // FILE_ACTION_ADDED, DIR_NAME
inline constexpr std::uint32_t kRmdir = 0x0002;     // FILE_ACTION_REMOVED, DIR_NAME
inline constexpr std::uint32_t kCreate = 0x0004;    // FILE_ACTION_ADDED, FILE_NAME
inline constexpr std::uint32_t kUnlink = 0x0008;    // FILE_ACTION_REMOVED, FILE_NAME
inline constexpr std::uint32_t kUtime = 0x0040;     // FILE_ACTION_MODIFIED, LAST_WRITE
inline constexpr std::uint32_t kTruncate = 0x0100;  // FILE_ACTION_MODIFIED, SIZE
}  // namespace notify_action

/// The notify action for one applied change. A rename has no single action in
/// WinFsp's FUSE layer, so its halves become a removal at the old name and an
/// addition at the new one - what a watcher needs to refresh both directories.
/// `Unknown` (a subtree expansion with no watcher event behind it) reads as a
/// modification, which is always a safe thing to tell a watcher.
[[nodiscard]] constexpr std::uint32_t notify_action_for(ChangeKind change, NodeKind kind) noexcept {
  const bool dir = kind == NodeKind::Directory;
  switch (change) {
    case ChangeKind::Created:
    case ChangeKind::MovedTo:
      return dir ? notify_action::kMkdir : notify_action::kCreate;
    case ChangeKind::Removed:
    case ChangeKind::MovedFrom:
      return dir ? notify_action::kRmdir : notify_action::kUnlink;
    case ChangeKind::Modified:
    case ChangeKind::Unknown:
      // A directory's own "modified" is its listing changing, which the child's
      // own added/removed notification already reports.
      return dir ? notify_action::kNone : notify_action::kUtime | notify_action::kTruncate;
  }
  return notify_action::kNone;
}

}  // namespace wsld
