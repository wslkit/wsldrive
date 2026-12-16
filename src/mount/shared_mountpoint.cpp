#ifndef _WIN32

#include "mount/shared_mountpoint.hpp"

#include "core/mount_paths.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char** environ;

namespace wsld::mount {
namespace {

std::optional<struct stat> lstat_of(const std::string& p, int* err = nullptr) {
  struct stat st{};
  if (::lstat(p.c_str(), &st) != 0) {
    if (err != nullptr) *err = errno;
    return std::nullopt;
  }
  if (err != nullptr) *err = 0;
  return st;
}

std::string link_text(const std::string& p) {
  std::string buf(4096, '\0');
  const ssize_t n = ::readlink(p.c_str(), buf.data(), buf.size());
  if (n < 0 || static_cast<std::size_t>(n) >= buf.size()) return {};
  buf.resize(static_cast<std::size_t>(n));
  return buf;
}

// Ours, private, a real directory: what every directory we mount into must be.
std::string check_private_dir(const std::string& p, uid_t uid) {
  const auto st = lstat_of(p);
  if (!st) return p + ": " + std::strerror(errno);
  if (!S_ISDIR(st->st_mode)) return p + " is not a directory";
  if (st->st_uid != uid) return p + " belongs to another user";
  if ((st->st_mode & 077) != 0) return p + " is not private (mode " + std::to_string(st->st_mode & 0777) + ")";
  return {};
}

// A wsldrive that died left its FUSE mount behind: every access says ENOTCONN
// until it is unmounted. fusermount3 may do that for the user who mounted it.
void detach_dead_mount(const std::string& p) {
  const char* argv[] = {"fusermount3", "-u", "-z", p.c_str(), nullptr};
  pid_t pid = 0;
  if (::posix_spawnp(&pid, "fusermount3", nullptr, nullptr, const_cast<char* const*>(argv), environ) != 0) return;
  int status = 0;
  (void)::waitpid(pid, &status, 0);
}

SharedDecision fallback(std::string reason) {
  SharedDecision d;
  d.reason = std::move(reason);
  return d;
}

}  // namespace

SharedDecision prepare_shared_mountpoint(const std::string& link, const std::string& shared_root, uid_t uid,
                                         bool require_shared) {
  // Already under /mnt/wsl: it propagates as it is.
  if (link == shared_root || link.starts_with(shared_root + "/")) return {};

  // The shared root: a real, sticky directory (so the entries others create
  // there cannot touch ours), mounted shared.
  const auto root = lstat_of(shared_root);
  if (!root || !S_ISDIR(root->st_mode)) return {};  // not WSL, or no /mnt/wsl: nothing to say
  if ((root->st_mode & S_ISVTX) == 0) return fallback(shared_root + " is not sticky");
  if (require_shared) {
    std::ifstream in("/proc/self/mountinfo");
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (!wsld::mountinfo_is_shared(text, shared_root)) return {};  // nothing would propagate: not worth a note
  }

  // Our directory in it. mkdir is a no-op when it exists; whoever made it, the
  // check below decides whether it is ours.
  const std::string base = shared_root + "/wsldrive-" + std::to_string(uid);
  (void)::mkdir(base.c_str(), 0700);
  if (auto why = check_private_dir(base, uid); !why.empty()) return fallback(why);

  const std::string target = base + "/" + wsld::shared_mount_name(link);
  (void)::mkdir(target.c_str(), 0700);
  int err = 0;
  if (!lstat_of(target, &err) && err == ENOTCONN) detach_dead_mount(target);
  if (auto why = check_private_dir(target, uid); !why.empty()) return fallback(why);
  // A live mount there means another wsldrive already serves this mountpoint.
  if (const auto b = lstat_of(base), t = lstat_of(target); b && t && b->st_dev != t->st_dev)
    return fallback(target + " is already mounted");

  // The user's mountpoint becomes a symlink to it.
  if (const auto st = lstat_of(link, &err); !st) {
    if (err != ENOENT) return fallback(link + ": " + std::strerror(err));
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(link).parent_path(), ec);
  } else if (S_ISLNK(st->st_mode)) {
    if (link_text(link) != target) return fallback(link + " is a symlink to somewhere else");
    return SharedDecision{.use = true, .where = {link, target}, .reason = {}};  // ours, from an earlier run
  } else if (S_ISDIR(st->st_mode)) {
    // Only an empty directory that is not itself a mountpoint.
    const auto parent = lstat_of(std::filesystem::path(link).parent_path().string());
    if (parent && parent->st_dev != st->st_dev) return fallback(link + " is already a mountpoint");
    if (::rmdir(link.c_str()) != 0)
      return fallback(errno == ENOTEMPTY || errno == EEXIST ? link + " is not empty"
                                                            : link + ": " + std::strerror(errno));
  } else {
    return fallback(link + " is not a directory");
  }
  if (::symlink(target.c_str(), link.c_str()) != 0) {
    const int e = errno;
    (void)::mkdir(link.c_str(), 0755);  // leave a mountpoint where there was one
    return fallback(link + ": " + std::strerror(e));
  }
  return SharedDecision{.use = true, .where = {link, target}, .reason = {}};
}

void release_shared_mountpoint(const SharedMountpoint& where) {
  if (const auto st = lstat_of(where.link); st && S_ISLNK(st->st_mode) && link_text(where.link) == where.target) {
    if (::unlink(where.link.c_str()) == 0) (void)::mkdir(where.link.c_str(), 0755);
  }
  (void)::rmdir(where.target.c_str());
}

}  // namespace wsld::mount

#endif
