#pragma once
// Direction B mounts that administrator terminals can see too (#149).
//
// WSL runs programs started from an elevated Windows window in a mount
// namespace of their own: a copy of the normal one, taken when the first such
// program starts. "/" is private in both, so a FUSE mount made in one after
// that moment never appears in the other. /mnt/wsl is the exception: WSL
// mounts it shared, in one peer group across every namespace (and distro), so
// a mount under it propagates everywhere, unmounts included.
//
// So the FUSE mount goes to /mnt/wsl/wsldrive-<uid>/<name>, and the mountpoint
// the user asked for becomes a symlink to it. /mnt/wsl is world-writable, so
// nothing there is trusted until checked: the directory must be ours, private,
// and in a sticky parent (so no one else can rename or replace it). Anything
// unexpected means "mount at the path itself, as before", never "mount
// somewhere we did not mean to".
#ifndef _WIN32

#include <string>
#include <sys/types.h>
#include <unistd.h>

namespace wsld::mount {

struct SharedMountpoint {
  std::string link;    // the user's mountpoint, now a symlink
  std::string target;  // where the FUSE mount goes
};

/// What to do. `use` false means: mount at the path itself, as before, and
/// `reason` says why, for a one-line note (empty when there is nothing to say).
struct SharedDecision {
  bool use = false;
  SharedMountpoint where;
  std::string reason;
};

/// Decides and prepares. `link` is the absolute, normalised mountpoint the user
/// gave; `shared_root` is /mnt/wsl (a parameter for tests); `require_shared`
/// checks /proc/self/mountinfo that `shared_root` really is a shared mount
/// (tests turn it off). On success the symlink exists and points at an empty,
/// private target directory. A missing mountpoint, an empty directory and our
/// own symlink from an earlier run are accepted; a directory with anything in
/// it, a file, or a symlink to anywhere else is left alone.
[[nodiscard]] SharedDecision prepare_shared_mountpoint(const std::string& link,
                                                       const std::string& shared_root = "/mnt/wsl",
                                                       uid_t uid = ::getuid(), bool require_shared = true);

/// After the unmount: the symlink becomes an empty directory again (as the
/// mountpoint was before, or as a mount made at the path itself leaves it), and
/// the target directory is removed. Only touches the link if it is still ours.
void release_shared_mountpoint(const SharedMountpoint& where);

}  // namespace wsld::mount

#endif
