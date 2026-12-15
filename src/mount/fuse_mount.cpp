#include "mount/fuse_mount.hpp"

#include "core/change_notify.hpp"
#include "core/metadata_tree.hpp"
#include "core/path.hpp"

// One implementation over the FUSE3 high-level API: WinFsp-FUSE on Windows
// (Direction A) and libfuse3 on Linux (Direction B). The API is source-
// compatible apart from a few types (fuse_stat vs stat) aliased below and the
// Windows-only DLL load and filename escaping.
#ifdef _WIN32
#include <fuse3/fuse.h>  // FUSE_USE_VERSION comes from the winfsp::fuse3 target
#include <windows.h>
#include "core/win_names.hpp"
using StatT = struct fuse_stat;
using StatvfsT = struct fuse_statvfs;
using OffT = fuse_off_t;
using ModeT = fuse_mode_t;
using TimespecT = struct fuse_timespec;
using DevT = fuse_dev_t;
#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
#ifndef S_IFMT
#define S_IFMT 0170000
#endif
#else
#define FUSE_USE_VERSION 31
#include <fuse3/fuse.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/statvfs.h>
using StatT = struct stat;
using StatvfsT = struct statvfs;
using OffT = off_t;
using ModeT = mode_t;
using TimespecT = struct timespec;
using DevT = dev_t;
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wsld::mount {

namespace {

struct Context {
  agent::RemoteRoot* root;
  bool writeback = false;
  // Non-null only where change notification is on (Linux). The handlers below
  // consult it before acting, because a handful of the requests they see are
  // the bridge's own and must be answered here rather than forwarded.
  FsNotifyBridge* notify = nullptr;
#ifdef _WIN32
  // WinFsp's FUSE2-level handle, captured in op_init. The FUSE3 API has no
  // notify call; fsp_fuse_notify takes this handle, which is what
  // fuse_get_context()->fuse holds inside any callback (fuse2to3.c).
  std::atomic<void*> fuse2{nullptr};
#endif
};

Context* ctx() { return static_cast<Context*>(fuse_get_context()->private_data); }

// Per-open-file write buffer used in write-back mode. Coalesces a contiguous run
// of writes and flushes it on fsync/flush/release (or when it grows past a cap).
struct WriteHandle {
  std::string path;
  std::uint64_t start = 0;  // offset of buf[0] within the file
  std::vector<std::byte> buf;
};

constexpr std::size_t kWriteBackCap = 8u << 20;

WriteHandle* handle_of(struct fuse_file_info* fi) {
  return fi != nullptr ? reinterpret_cast<WriteHandle*>(static_cast<std::uintptr_t>(fi->fh)) : nullptr;
}

// Flushes a write handle's buffer to the agent. Returns 0 or a negative errno.
int flush_handle(WriteHandle* h);

// Largest number of paths waiting for a kernel page-cache punch. Past this the
// mount stops queueing: `auto_cache` still revalidates each file on its next
// open, so the effect of dropping one is a late invalidation, not a stale read.
constexpr std::size_t kInvalQueueCap = 4096;

// Inverse of to_rel(): a tree key (relative, '/'-separated) as the absolute
// path FUSE uses. '/' is never escaped, so the whole path escapes in one go.
std::string to_fuse_path(std::string_view rel) {
#ifdef _WIN32
  return "/" + escape_for_windows(rel);
#else
  return "/" + std::string(rel);
#endif
}

#ifdef _WIN32
// winfsp-x64.dll is delay-loaded; load it (default search path, then the
// registry InstallDir) so the binary runs without WinFsp's bin dir on PATH.
bool load_winfsp_dll() {
  if (::LoadLibraryW(L"winfsp-x64.dll") != nullptr) return true;
  HKEY key{};
  if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\WinFsp", 0, KEY_READ | KEY_WOW64_32KEY, &key) !=
      ERROR_SUCCESS)
    return false;
  wchar_t dir[MAX_PATH]{};
  DWORD size = sizeof(dir);
  const LSTATUS rc = ::RegQueryValueExW(key, L"InstallDir", nullptr, nullptr, reinterpret_cast<LPBYTE>(dir), &size);
  ::RegCloseKey(key);
  if (rc != ERROR_SUCCESS) return false;
  std::wstring path = dir;
  if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
  path += L"bin\\winfsp-x64.dll";
  return ::LoadLibraryW(path.c_str()) != nullptr;
}

// fsp_fuse_notify(env, struct fuse* (FUSE2), path, action): exported by
// winfsp-x64.dll but declared only in the FUSE2 headers, which cannot be
// included beside the FUSE3 ones. Resolved at run time; null on a WinFsp too
// old to have it (pre-2021), in which case notifications are simply off.
using FspFuseNotifyFn = int (*)(struct fsp_fuse_env*, void*, const char*, std::uint32_t);
FspFuseNotifyFn resolve_fsp_fuse_notify() {
  const HMODULE dll = ::GetModuleHandleW(L"winfsp-x64.dll");
  if (dll == nullptr) return nullptr;
  return reinterpret_cast<FspFuseNotifyFn>(reinterpret_cast<void*>(::GetProcAddress(dll, "fsp_fuse_notify")));
}

#endif

// Name shown in a directory listing: on Windows, escape characters illegal in
// NTFS names; on Linux the raw name is already valid.
std::string present_name(std::string_view raw) {
#ifdef _WIN32
  return escape_for_windows(raw);
#else
  return std::string(raw);
#endif
}

// FUSE paths are absolute ("/", "/a/b"); the tree uses relative '/'-separated
// keys. On Windows, decode the escaped form back to the raw name.
std::string to_rel(const char* path) {
  if (path == nullptr) return {};
  while (*path == '/') ++path;
#ifdef _WIN32
  return unescape_from_windows(path);
#else
  return std::string(path);
#endif
}

// Permission bits to report. Linux (Direction B) shows what the far side
// reports - the real mode from a Linux agent, the DrvFs $LXMOD one from a
// Windows agent run with --metadata, otherwise the one synthesised from the
// read-only attribute - so `chmod +x` and ssh key modes survive (#125). The
// owner always gets write on a directory and read on everything: a mode the
// mounting user cannot traverse would lock them out of their own files on a
// volume whose real access control is the Windows ACL. Windows (Direction A)
// keeps fixed bits; WinFsp turns modes into ACLs, and Linux modes are not
// Windows access rules.
std::uint32_t perm_bits([[maybe_unused]] const Attributes& a, std::uint32_t fallback) {
#ifdef _WIN32
  return fallback;
#else
  if (a.mode == 0) return fallback;  // never reported (created locally, pre-scan)
  const std::uint32_t owner_floor = a.kind == NodeKind::Directory ? 0700u : 0400u;
  return (a.mode & 07777u) | owner_floor;
#endif
}

void fill_stat(const MetadataTree::Node& n, StatT* st) {
  std::memset(st, 0, sizeof(*st));
#ifndef _WIN32
  // Report the mounting user as the owner. Left at 0 the whole tree looks
  // root-owned, and tools that check ownership refuse to touch it — git aborts
  // with "detected dubious ownership" on any repo living on the mount. The
  // backing store (NTFS via the Windows agent) has no POSIX owner to preserve.
  st->st_uid = ::getuid();
  st->st_gid = ::getgid();
#endif
  if (n.attr.kind == NodeKind::Directory) {
    st->st_mode = static_cast<ModeT>(S_IFDIR | perm_bits(n.attr, 0755));
    st->st_nlink = 2;
  } else if (n.attr.kind == NodeKind::Symlink) {
    st->st_mode = static_cast<ModeT>(S_IFLNK | 0777);
    st->st_nlink = 1;
    st->st_size = static_cast<OffT>(n.attr.size);
  } else {
    st->st_mode = static_cast<ModeT>(S_IFREG | perm_bits(n.attr, 0644));
    st->st_nlink = 1;
    st->st_size = static_cast<OffT>(n.attr.size);
  }
  st->st_mtim.tv_sec = static_cast<decltype(st->st_mtim.tv_sec)>(n.attr.mtime_ns / 1'000'000'000);
  st->st_mtim.tv_nsec = static_cast<decltype(st->st_mtim.tv_nsec)>(n.attr.mtime_ns % 1'000'000'000);
  st->st_atim = st->st_mtim;
  st->st_ctim = st->st_mtim;
}

// The change-notification bridge's own requests, if there is one. Each returns
// false the moment notification is off, so the ordinary path is one null check.
int caller_pid() {
  const struct fuse_context* c = fuse_get_context();
  return c != nullptr ? static_cast<int>(c->pid) : 0;
}

enum class PokeVerdict {
  NotOurs,  // an ordinary request; forward it across the boundary
  Claimed,  // the poke we are waiting for; answer it here and raise the event
  Refuse,   // from the bridge's thread but not the poke we expected; see below
};

// A mutation request from the bridge's own thread is never forwarded, even when
// it is not the poke that was expected. The bridge issues no genuine mutations,
// so forwarding one could only re-apply a change the far side already made —
// and for a creation that means replacing the file whose arrival prompted the
// notification with an empty one. A refused poke costs a missed event; a
// forwarded one costs data.
PokeVerdict claim_poke(FsNotifyBridge::Poke what, std::string_view rel, std::string_view rel2 = {}) {
  FsNotifyBridge* b = ctx()->notify;
  if (b == nullptr) return PokeVerdict::NotOurs;
  const int caller = caller_pid();
  if (b->claim(caller, what, rel, rel2)) return PokeVerdict::Claimed;
  return b->is_poke_thread(caller) ? PokeVerdict::Refuse : PokeVerdict::NotOurs;
}

// Fills `st` with a minimal stat for a path the mirror no longer has, so the
// bridge's own removal or rename can proceed far enough for the kernel to raise
// the event. Only ever returned to the bridge's thread.
void fill_ghost_stat(NodeKind kind, StatT* st) {
  std::memset(st, 0, sizeof(*st));
#ifndef _WIN32
  st->st_uid = ::getuid();
  st->st_gid = ::getgid();
#endif
  st->st_mode = static_cast<ModeT>(kind == NodeKind::Directory ? (S_IFDIR | 0755) : (S_IFREG | 0644));
  st->st_nlink = kind == NodeKind::Directory ? 2 : 1;
}

int op_getattr(const char* path, StatT* st, struct fuse_file_info*) {
  const std::string rel = to_rel(path);
  if (FsNotifyBridge* b = ctx()->notify; b != nullptr) {
    NodeKind kind = NodeKind::File;
    switch (b->pretend(caller_pid(), rel, kind)) {
      case FsNotifyBridge::Pretend::Absent: return -ENOENT;  // so ->mknod / ->mkdir runs
      case FsNotifyBridge::Pretend::Present:                 // so ->unlink / ->rename runs
        fill_ghost_stat(kind, st);
        return 0;
      case FsNotifyBridge::Pretend::Nothing: break;
    }
  }
  return ctx()->root->with_tree([&](const MetadataTree& t) -> int {
    const auto id = t.lookup(rel, LookupMode::CaseInsensitive);
    if (!id) return -ENOENT;
    fill_stat(t.node(*id), st);
    return 0;
  });
}

int op_readdir(const char* path, void* buf, fuse_fill_dir_t filler, OffT, struct fuse_file_info*,
               enum fuse_readdir_flags) {
  const std::string rel = to_rel(path);
  return ctx()->root->with_tree([&](const MetadataTree& t) -> int {
    const auto id = t.lookup(rel, LookupMode::CaseInsensitive);
    if (!id) return -ENOENT;
    if (!t.node(*id).is_dir()) return -ENOTDIR;
    filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    int rc = 0;
    t.for_each_child(*id, [&](NodeId c) {
      if (rc != 0) return;
      const std::string name = present_name(t.name(c));
      StatT st;
      fill_stat(t.node(c), &st);
      rc = filler(buf, name.c_str(), &st, 0, static_cast<fuse_fill_dir_flags>(0));
    });
    return 0;
  });
}

int op_open(const char* path, struct fuse_file_info* fi) {
  const std::string rel = to_rel(path);
  const int rc = ctx()->root->with_tree([&](const MetadataTree& t) -> int {
    const auto id = t.lookup(rel, LookupMode::CaseInsensitive);
    if (!id) return -ENOENT;
    if (t.node(*id).is_dir()) return -EISDIR;
    return 0;
  });
  if (rc == 0 && ctx()->writeback && fi != nullptr)
    fi->fh = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(new WriteHandle{rel, 0, {}}));
  return rc;
}

int err_to_errno(Errc e) {
  switch (e) {
    case Errc::NotFound: return -ENOENT;
    case Errc::AlreadyExists: return -EEXIST;
    case Errc::NotADirectory: return -ENOTDIR;
    case Errc::IsADirectory: return -EISDIR;
    case Errc::InvalidPath:
    case Errc::InvalidArgument: return -EINVAL;
    case Errc::Timeout: return -ETIMEDOUT;
    case Errc::ConnectionClosed: return -EIO;
    default: return -EIO;
  }
}

int op_create(const char* path, ModeT mode, struct fuse_file_info* fi) {
  const std::string rel = to_rel(path);
  // A creation poke arrives here, not at op_mknod. libfuse's FUSE_MKNOD handler
  // tries `create` first for a regular file and only falls back to `mknod` if
  // that answers ENOSYS, so the mount having a `create` means `mknod` is never
  // reached for the case the bridge uses. Missing this cost the far side a
  // file: the poke was forwarded as a genuine create, which replaces the file
  // whose arrival prompted the notification with an empty one.
  switch (claim_poke(FsNotifyBridge::Poke::Mknod, rel)) {
    case PokeVerdict::Claimed: return 0;  // fi->fh stays 0: no write handle, nothing to release
    case PokeVerdict::Refuse: return -EIO;
    case PokeVerdict::NotOurs: break;
  }
  auto r = ctx()->root->create_file(rel, static_cast<std::uint32_t>(mode) & 0777u);
  if (!r) return err_to_errno(r.error());
  if (ctx()->writeback && fi != nullptr)
    fi->fh = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(new WriteHandle{rel, 0, {}}));
  return 0;
}

int flush_handle(WriteHandle* h) {
  if (h == nullptr || h->buf.empty()) return 0;
  auto r = ctx()->root->write(h->path, h->start, h->buf);
  if (!r) return err_to_errno(r.error());
  h->start += h->buf.size();
  h->buf.clear();
  return 0;
}

int op_write(const char* path, const char* buf, size_t size, OffT offset, struct fuse_file_info* fi) {
  WriteHandle* h = handle_of(fi);
  if (ctx()->writeback && h != nullptr) {
    const auto off = static_cast<std::uint64_t>(offset);
    // Only a write contiguous with the buffer can extend it; otherwise flush and restart.
    if (!h->buf.empty() && off != h->start + h->buf.size()) {
      if (int rc = flush_handle(h); rc != 0) return rc;
    }
    if (h->buf.empty()) h->start = off;
    const auto* p = reinterpret_cast<const std::byte*>(buf);
    h->buf.insert(h->buf.end(), p, p + size);
    if (h->buf.size() >= kWriteBackCap) {
      if (int rc = flush_handle(h); rc != 0) return rc;
    }
    return static_cast<int>(size);
  }
  auto r = ctx()->root->write(to_rel(path), static_cast<std::uint64_t>(offset),
                              std::as_bytes(std::span<const char>(buf, size)));
  if (!r) return err_to_errno(r.error());
  return static_cast<int>(*r);
}

int op_flush(const char*, struct fuse_file_info* fi) { return flush_handle(handle_of(fi)); }

int op_release(const char*, struct fuse_file_info* fi) {
  WriteHandle* h = handle_of(fi);
  const int rc = flush_handle(h);
  delete h;
  if (fi != nullptr) fi->fh = 0;
  return rc;
}

int op_truncate(const char* path, OffT size, struct fuse_file_info*) {
  auto r = ctx()->root->truncate(to_rel(path), static_cast<std::uint64_t>(size));
  return r ? 0 : err_to_errno(r.error());
}

// Not previously implemented, which made `mknod` fail with ENOSYS. It is here
// because the change-notification bridge creates a file through it — the kernel
// routes mknod of a regular file to ->create, which is what raises IN_CREATE —
// but the forwarding path below is a real gain of its own: tools that reach for
// mknod instead of open(O_CREAT) now work on the mount.
int op_mknod(const char* path, ModeT mode, DevT) {
  const std::string rel = to_rel(path);
  switch (claim_poke(FsNotifyBridge::Poke::Mknod, rel)) {
    case PokeVerdict::Claimed: return 0;
    case PokeVerdict::Refuse: return -EIO;
    case PokeVerdict::NotOurs: break;
  }
  if ((mode & S_IFMT) != 0 && (mode & S_IFMT) != S_IFREG) return -EPERM;  // no devices across the boundary
  auto r = ctx()->root->create_file(rel, static_cast<std::uint32_t>(mode) & 0777u);
  return r ? 0 : err_to_errno(r.error());
}

int op_mkdir(const char* path, ModeT mode) {
  const std::string rel = to_rel(path);
  switch (claim_poke(FsNotifyBridge::Poke::Mkdir, rel)) {
    case PokeVerdict::Claimed: return 0;
    case PokeVerdict::Refuse: return -EIO;
    case PokeVerdict::NotOurs: break;
  }
  auto r = ctx()->root->mkdir(rel, static_cast<std::uint32_t>(mode) & 0777u);
  return r ? 0 : err_to_errno(r.error());
}

int op_unlink(const char* path) {
  const std::string rel = to_rel(path);
  switch (claim_poke(FsNotifyBridge::Poke::Unlink, rel)) {
    case PokeVerdict::Claimed: return 0;
    case PokeVerdict::Refuse: return -EIO;
    case PokeVerdict::NotOurs: break;
  }
  auto r = ctx()->root->unlink(rel);
  return r ? 0 : err_to_errno(r.error());
}

int op_rmdir(const char* path) {
  const std::string rel = to_rel(path);
  switch (claim_poke(FsNotifyBridge::Poke::Rmdir, rel)) {
    case PokeVerdict::Claimed: return 0;
    case PokeVerdict::Refuse: return -EIO;
    case PokeVerdict::NotOurs: break;
  }
  auto r = ctx()->root->rmdir(rel);
  return r ? 0 : err_to_errno(r.error());
}

int op_rename(const char* from, const char* to, unsigned int) {
  const std::string rfrom = to_rel(from);
  const std::string rto = to_rel(to);
  switch (claim_poke(FsNotifyBridge::Poke::Rename, rfrom, rto)) {
    case PokeVerdict::Claimed: return 0;
    case PokeVerdict::Refuse: return -EIO;
    case PokeVerdict::NotOurs: break;
  }
  auto r = ctx()->root->rename(rfrom, rto);
  return r ? 0 : err_to_errno(r.error());
}

int op_read(const char* path, char* buf, size_t size, OffT offset, struct fuse_file_info* fi) {
  if (ctx()->writeback) {
    if (int rc = flush_handle(handle_of(fi)); rc != 0) return rc;  // never read stale bytes
  }
  const std::string rel = to_rel(path);
  const std::size_t want = std::min<size_t>(size, 16u << 20);
  // Read straight into the FUSE buffer: on a cache hit this avoids allocating
  // and copying an intermediate vector for every chunk the kernel asks for.
  auto n = ctx()->root->read_into(rel, static_cast<std::uint64_t>(offset),
                                  std::span<std::byte>(reinterpret_cast<std::byte*>(buf), want));
  if (!n) return err_to_errno(n.error());
  return static_cast<int>(*n);
}

// The target is handed over as stored on the serving side. A relative target
// resolves against the link's directory on the mount, which is what makes
// `.cache -> ../var/cache` or `python -> python3.12` work from the other side.
// An absolute Linux target seen from Windows (or vice versa) names a path that
// does not exist there - the link is then a dangling one, which is honest.
int op_readlink(const char* path, char* buf, size_t size) {
  if (size == 0) return -EINVAL;
  auto target = ctx()->root->readlink(to_rel(path));
  if (!target) return err_to_errno(target.error());
  const std::size_t n = std::min(target->size(), size - 1);  // FUSE wants a NUL-terminated string
  std::memcpy(buf, target->data(), n);
  buf[n] = '\0';
  return 0;
}

int op_statfs(const char*, StatvfsT* st) {
  // WinFsp refuses writes ("device error") without free space reported; advertise
  // a large backing store (the real limit is the served volume).
  std::memset(st, 0, sizeof(*st));
  st->f_bsize = 4096;
  st->f_frsize = 4096;
  st->f_blocks = std::uint64_t{1} << 32;  // ~16 TiB
  st->f_bfree = std::uint64_t{1} << 31;
  st->f_bavail = std::uint64_t{1} << 31;
  st->f_files = std::uint64_t{1} << 20;
  st->f_ffree = std::uint64_t{1} << 19;
  st->f_namemax = 255;
  return 0;
}

int op_fsync(const char*, int, struct fuse_file_info* fi) { return flush_handle(handle_of(fi)); }

// chmod is carried across (ChmodRequest): a Linux agent applies it, a Windows
// agent keeps it in the DrvFs $LXMOD attribute with --metadata and otherwise
// acknowledges it without storing it. It must not fail either way: git probes
// `core.filemode` by chmod-ing .git/config.lock and aborts the whole clone if
// that fails. utimens stays accepted-not-carried: the protocol has no message
// for it, and the mirror keeps reporting the mtime the agent reports.
int op_chmod(const char* path, ModeT mode, struct fuse_file_info*) {
  const std::string rel = to_rel(path);
#ifdef _WIN32
  // Direction A: Windows has no use for POSIX bits and calls this from ACL
  // edits; forwarding those would rewrite real Linux permissions from Windows
  // security descriptors. Accept and keep the Linux side's own mode.
  (void)mode;
  return ctx()->root->with_tree([&](const MetadataTree& t) {
    return t.lookup(rel, LookupMode::CaseInsensitive) ? 0 : -ENOENT;
  });
#else
  if (rel.empty()) return 0;  // the mount root's mode is the mountpoint's
  auto r = ctx()->root->chmod(rel, static_cast<std::uint32_t>(mode) & 07777u);
  return r ? 0 : err_to_errno(r.error());
#endif
}

int op_utimens(const char* path, const TimespecT[2], struct fuse_file_info*) {
  const std::string rel = to_rel(path);
  return ctx()->root->with_tree([&](const MetadataTree& t) {
    return t.lookup(rel, LookupMode::CaseInsensitive) ? 0 : -ENOENT;
  });
}

// Cache policy and connection negotiation. Everything here is FUSE-level
// negotiation the mount previously left at its defaults; none of it needs a
// kernel change.
void* op_init(struct fuse_conn_info* conn, struct fuse_config* cfg) {
  // Let the kernel keep a file's pages across opens and revalidate them against
  // (mtime, size) on the next open, instead of dropping them unconditionally.
  // `kernel_cache` would skip the revalidation entirely; `auto_cache` is the
  // same win for repeat reads without trusting the cache blindly, and getattr
  // is answered from the in-RAM mirror, so the check costs no round-trip. The
  // revalidation happens on open; FuseMount's invalidation hook covers the gap
  // between opens and shortens the window (see the comment on that thread).
  cfg->auto_cache = 1;
  cfg->entry_timeout = 1.0;
  cfg->attr_timeout = 1.0;
  // Do NOT cache negative lookups. A tool that asks "does the destination
  // exist?" immediately before creating it - which is what Rename-Item and
  // Move-Item do - leaves a cached "no" behind, and with a timeout that answer
  // outlives the rename that follows it. The name then reads as missing for up
  // to a second while an enumeration of the same directory lists it: exactly
  // the split the #88 conformance failures showed, where the mount and the
  // backing store both already held the right thing and only a per-name lookup
  // disagreed.
  //
  // It costs nothing here. The point of a negative cache is to save round trips
  // for names that are not there, and this mount answers every lookup from the
  // in-RAM mirror without crossing the boundary at all. Measured on the
  // serving-floor benchmark: walk, stat and read all unchanged. Zeroing
  // entry_timeout as well is a different matter - that put stat up from 14 ms
  // to ~200 ms and cost most of the read win - so the positive caches stay.
  cfg->negative_timeout = 0.0;

  if (conn != nullptr) {
    // Bigger payload per upcall. The transport already moves whole files in one
    // bulk request, so per-request cost dominates and a small cap just
    // multiplies the crossings. These are requests: the kernel clamps them.
    // max_read is deliberately not set here: libfuse cross-checks it against the
    // `-o max_read=` mount option and aborts the mount if the two disagree
    // ("init() and fuse_session_new() requested different maximum read size").
    // Raising max_write lifts the negotiated page count, which raises the read
    // size with it, so setting it separately buys nothing.
    conn->max_write = 1u << 20;
    conn->max_readahead = 1u << 20;
    // How many async requests the kernel keeps in flight. The default bounds
    // the read-ahead this client already implements, so raise it.
    conn->max_background = 64;
    conn->congestion_threshold = 48;

    // Capabilities must be filtered through `capable`: the offered set differs
    // between libfuse and WinFsp-FUSE, and asking for one that is not on offer
    // is an error rather than a no-op.
    unsigned want = FUSE_CAP_ASYNC_READ | FUSE_CAP_PARALLEL_DIROPS | FUSE_CAP_SPLICE_READ |
                    FUSE_CAP_SPLICE_WRITE | FUSE_CAP_SPLICE_MOVE;
#ifdef FUSE_CAP_CACHE_SYMLINKS
    want |= FUSE_CAP_CACHE_SYMLINKS;  // libfuse only; WinFsp-FUSE does not offer it
#endif
    conn->want |= (want & conn->capable);
    // Deliberately not requested:
    //  - FUSE_CAP_ATOMIC_O_TRUNC would hand a truncating open to op_open, which
    //    ignores fi->flags, so the truncation would be silently lost. Without
    //    it the kernel sends a separate setattr and op_truncate runs.
    //  - FUSE_CAP_WRITEBACK_CACHE would buffer writes in the kernel behind the
    //    --writeback coalescing this mount already does, with different flush
    //    points for the two.
    //  - FUSE_CAP_AUTO_INVAL_DATA covers the same ground as auto_cache above.
  }
#ifdef _WIN32
  static_cast<Context*>(fuse_get_context()->private_data)->fuse2.store(fuse_get_context()->fuse);
#endif
  return fuse_get_context()->private_data;
}

fuse_operations make_ops() {
  fuse_operations ops{};
  ops.init = op_init;
  ops.getattr = op_getattr;
  ops.readdir = op_readdir;
  ops.open = op_open;
  ops.read = op_read;
  ops.create = op_create;
  ops.write = op_write;
  ops.truncate = op_truncate;
  ops.mknod = op_mknod;
  ops.mkdir = op_mkdir;
  ops.unlink = op_unlink;
  ops.rmdir = op_rmdir;
  ops.rename = op_rename;
  ops.statfs = op_statfs;
  ops.readlink = op_readlink;  // without it every symlink in the tree shows as broken
  ops.fsync = op_fsync;
  ops.chmod = op_chmod;      // accepted (not persisted) - git aborts a clone without it
  ops.utimens = op_utimens;  // likewise, so `touch` and build tools work
  ops.flush = op_flush;
  ops.release = op_release;
  return ops;
}

}  // namespace

FuseMount::~FuseMount() { unmount(); }

Result<void> FuseMount::mount(const std::string& mountpoint, bool writeback, bool notify_changes) {
#ifdef _WIN32
  if (!load_winfsp_dll()) return fail(Errc::Unsupported);
#endif

  static Context context;  // FUSE keeps a single mount per process here
  context.root = &root_;
  context_ = &context;
#ifdef _WIN32
  context.fuse2.store(nullptr);  // set again by op_init for this mount
#endif
  // Every handler below resolves case-insensitively (a Windows volume has to,
  // and Direction B keeps the same behaviour so both mounts agree). The client
  // has to resolve the same way, or a read of `readme.md` against a stored
  // `README.md` passes the lookup here and then misses the cache, the
  // read-ahead, and - against a case-sensitive agent - the file itself.
  root_.set_lookup_mode(LookupMode::CaseInsensitive);
  context.writeback = writeback;
  // Wired in before the loop starts so no request can reach a handler while
  // this is half-set; the bridge itself is started further down, once there is
  // a live mount for it to poke.
  context.notify = notify_changes && FsNotifyBridge::supported() ? &notify_ : nullptr;
  static fuse_operations ops = make_ops();

  struct fuse_args args = FUSE_ARGS_INIT(0, nullptr);
  fuse_opt_add_arg(&args, "wsldrive");
#ifdef _WIN32
  // uid/gid = -1 maps ownership to the caller; rellinks keeps symlinks relative.
  fuse_opt_add_arg(&args, "-ouid=-1,gid=-1,rellinks,FileSystemName=wsldrive,volname=wsldrive");
#endif
  if (std::getenv("WSLDRIVE_FUSE_DEBUG") != nullptr) fuse_opt_add_arg(&args, "-d");

  struct fuse* f = fuse_new(&args, &ops, sizeof(ops), &context);
  fuse_opt_free_args(&args);
  if (f == nullptr) return fail(Errc::IoError);

  if (fuse_mount(f, mountpoint.c_str()) != 0) {
    fuse_destroy(f);
    return fail(Errc::IoError);
  }
  fuse_ = f;
  mountpoint_ = mountpoint;
  mounted_.store(true);

  // Drop the kernel's cached pages for a path the far side changed. Without
  // this the change is still not lost - the kernel notices it when the
  // attribute cache expires - but it is late by up to attr_timeout: with a file
  // held open across a far-side rewrite, kernel 6.18 kept serving the old bytes
  // for 981 ms, against 5 ms with this punch in place.
  //
  // It runs on its own thread because fuse_invalidate_path() blocks until the
  // kernel has dropped the pages, and doing that on RemoteRoot's reader thread
  // would stall every other reply behind it.
  //
  // Linux only, because on Windows there is nothing to punch with.
  // WinFsp-FUSE's fuse_invalidate_path is a stub — inc/fuse3/fuse.h, unchanged
  // from v2.0 through master:
  //
  //     FSP_FUSE_SYM(
  //     int fuse3_invalidate_path(struct fuse3 *f, const char *path),
  //     {
  //         (void)f;
  //         (void)path;
  //         return -ENOENT;
  //     })
  //
  // winfsp_fuse.h maps that spelling onto the standard one and FSP_FUSE_SYM
  // expands to `static inline`, so the call never leaves the translation unit,
  // never reaches the DLL, and invalidates nothing. An earlier version of this
  // comment recorded that WinFsp "showed no difference from the page-cache
  // change either way" and concluded it was free there. The measurement was
  // right and the conclusion was wrong: it is free because it does nothing.
  //
  // So Direction A does not punch. What it does instead, on the same thread and
  // queue, is raise a Windows change notification for each applied change
  // (fsp_fuse_notify -> FspFileSystemNotify), so ReadDirectoryChangesW watchers
  // - Explorer, IDEs, build tools - see edits made inside WSL (#124). That call
  // is an IOCTL to the WinFsp driver, so it also belongs off the reader thread.
#ifdef _WIN32
  notify_fn_ = notify_changes ? reinterpret_cast<void*>(resolve_fsp_fuse_notify()) : nullptr;
  if (notify_changes && notify_fn_ == nullptr)
    std::fprintf(stderr, "wsldrive: this WinFsp has no fsp_fuse_notify; Windows change notification is off\n");
  const bool run_inval = notify_fn_ != nullptr;
#else
  const bool run_inval = true;
#endif
  if (run_inval) {
    {
      std::lock_guard lock(inval_mu_);
      inval_stop_ = false;
      inval_queue_.clear();
    }
    inval_ = std::thread([this] { inval_loop(); });
    // Only the paths the client actually applied: an op it discarded as stale
    // relative to its own mutation changed nothing, and punching or notifying
    // for it would act on an event already judged obsolete. This also leaves
    // the raw-batch InvalidationHook free for `wsldrive watch`.
    root_.set_invalidated_paths_hook([this](std::span<const agent::RemoteRoot::AppliedChange> changes) {
      // Two consumers of the same signal, and they want different things from
      // it. The page-cache punch only needs to know which paths moved on; the
      // notifications need to know what happened to each of them.
      {
        std::lock_guard lock(inval_mu_);
        if (inval_stop_) return;
        for (const auto& c : changes) {
          if (c.rescan) continue;  // no path to name; the whole mirror was replaced
          if (inval_queue_.size() >= kInvalQueueCap) break;
#ifdef _WIN32
          const std::uint32_t action = notify_action_for(c.change, c.kind);
          if (action == notify_action::kNone) continue;
          inval_queue_.push_back({to_fuse_path(c.path), action});
#else
          inval_queue_.push_back({to_fuse_path(c.path), 0});
#endif
        }
        inval_cv_.notify_one();
      }
#ifndef _WIN32
      notify_.post(changes);
#endif
    });
  }

  loop_ = std::thread([this] {
    // Deliberately single-threaded. fuse_loop_mt() has been measured against
    // this repeatedly (3000 files, agent and mount both in WSL over loopback,
    // so only the serving path is timed) and loses every time:
    //
    //                              single-threaded   fuse_loop_mt
    //   warm read                      210 ms           289 ms
    //   warm read, 8 in parallel        78 ms           117 ms
    //   COLD read, 8 in parallel       155 ms           222 ms
    //   COLD read, sequential          298 ms           380 ms
    //
    // The cold parallel row is the one that settles it. An earlier version of
    // this comment reserved judgement there, on the grounds that threads should
    // help when requests genuinely block on the far side rather than being
    // served from cache. They do not: the client below already pipelines its
    // boundary crossings (one bulk ReadMany per directory, plus the async
    // prefetcher), so the FUSE hop is not what limits concurrency, and adding
    // threads there buys dispatch overhead and lock contention with nothing to
    // overlap.
    //
    // Still untested, and the only reason to revisit: the same comparison
    // across the real VM boundary, where per-request latency is higher than
    // loopback. Higher latency favours overlapping, so it is the case most
    // likely to change the answer - though the client's batching means few
    // requests are ever in flight at the FUSE hop regardless.
    fuse_loop(static_cast<struct fuse*>(fuse_));
    mounted_.store(false);
  });

  // Last, because the bridge's first act is to confirm it is pointed at a live
  // FUSE mount, and nothing answers a request on this mount until the loop
  // above is running. It does that on its own thread, so this does not wait.
  if (context.notify != nullptr) {
    notify_.set_invalidate([this](const std::string& rel) {
      std::lock_guard lock(inval_mu_);
      if (inval_stop_ || inval_queue_.size() >= kInvalQueueCap) return;
      inval_queue_.push_back({to_fuse_path(rel), 0});
      inval_cv_.notify_one();
    });
    if (auto r = notify_.start(mountpoint); !r)
      std::fprintf(stderr, "wsldrive: change notification unavailable on this platform\n");
  }
  return {};
}

void FuseMount::inval_loop() {
  for (;;) {
    InvalItem item;
    {
      std::unique_lock lock(inval_mu_);
      inval_cv_.wait(lock, [this] { return inval_stop_ || !inval_queue_.empty(); });
      if (inval_stop_) return;
      item = std::move(inval_queue_.front());
      inval_queue_.pop_front();
    }
#ifdef _WIN32
    // The handle appears once WinFsp has called op_init, which is before it
    // serves any request, so no change can be lost to a mount that is not up.
    void* f2 = static_cast<Context*>(context_)->fuse2.load();
    if (f2 == nullptr) continue;
    // Best effort: a failure means the driver had no watcher interested.
    (void)reinterpret_cast<FspFuseNotifyFn>(notify_fn_)(fsp_fuse_env(), f2, item.path.c_str(), item.action);
#else
    // Best effort: a failure here means the kernel had nothing cached for the
    // path, which is the common case and not worth reporting.
    (void)fuse_invalidate_path(static_cast<struct fuse*>(fuse_), item.path.c_str());
#endif
  }
}

void FuseMount::unmount() {
  if (fuse_ == nullptr) return;
  auto* f = static_cast<struct fuse*>(fuse_);
  // Stop feeding the invalidation thread, and join it, before the fuse handle
  // it dereferences goes away. Harmless where the thread was never started.
  root_.set_invalidated_paths_hook({});
  // The bridge issues filesystem calls against this mount, so it has to be
  // stopped and joined before the mount is torn out from under it.
  notify_.stop();
  {
    std::lock_guard lock(inval_mu_);
    inval_stop_ = true;
    inval_queue_.clear();
  }
  inval_cv_.notify_all();
  if (inval_.joinable()) inval_.join();
  fuse_exit(f);
  fuse_unmount(f);
  if (loop_.joinable()) loop_.join();
  fuse_destroy(f);
  fuse_ = nullptr;
  mounted_.store(false);
}

}  // namespace wsld::mount
