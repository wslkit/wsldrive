#include "tools/mount_registry.hpp"

#ifdef _WIN32
#include <windows.h>

#include <cwctype>
#else
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

namespace wsld::tools {
namespace {

#ifdef _WIN32
// True if `pid` is a running process whose image is a wsldrive binary. Checking
// the name as well as the pid keeps a record from a crashed mount from coming
// back to life when Windows hands the same pid to something else.
bool is_live_wsldrive(std::uint64_t pid) {
  if (pid == 0 || pid > 0xFFFFFFFFull) return false;
  HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (h == nullptr) return ::GetLastError() == ERROR_ACCESS_DENIED;  // exists, but not ours to inspect
  DWORD code = 0;
  bool live = ::GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
  if (live) {
    wchar_t image[MAX_PATH * 2]{};
    DWORD size = static_cast<DWORD>(std::size(image));
    if (::QueryFullProcessImageNameW(h, 0, image, &size)) {
      std::wstring name = std::filesystem::path(std::wstring(image, size)).filename().wstring();
      for (wchar_t& c : name) c = static_cast<wchar_t>(std::towlower(c));
      live = name.starts_with(L"wsldrive");
    }
  }
  ::CloseHandle(h);
  return live;
}
#else
bool is_live_wsldrive(std::uint64_t pid) {
  if (pid == 0 || pid > static_cast<std::uint64_t>(INT32_MAX)) return false;
  const auto p = static_cast<pid_t>(pid);
  if (::kill(p, 0) != 0 && errno != EPERM) return false;
  // /proc/<pid>/comm guards against pid reuse; if it cannot be read, trust kill().
  std::ifstream comm("/proc/" + std::to_string(pid) + "/comm");
  std::string name;
  if (comm && std::getline(comm, name)) return name.starts_with("wsldrive");
  return true;
}
#endif

}  // namespace

std::filesystem::path mounts_dir() {
#ifdef _WIN32
  if (const wchar_t* local = ::_wgetenv(L"LOCALAPPDATA"); local != nullptr && *local != L'\0')
    return std::filesystem::path(local) / L"wsldrive" / L"mounts";
  return {};
#else
  if (const char* run = std::getenv("XDG_RUNTIME_DIR"); run != nullptr && *run != '\0')
    return std::filesystem::path(run) / "wsldrive" / "mounts";
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0')
    return std::filesystem::path(home) / ".local" / "state" / "wsldrive" / "mounts";
  return {};
#endif
}

std::uint64_t current_pid() noexcept {
#ifdef _WIN32
  return ::GetCurrentProcessId();
#else
  return static_cast<std::uint64_t>(::getpid());
#endif
}

MountRegistration::MountRegistration(const MountRecord& rec) {
  const std::filesystem::path dir = mounts_dir();
  auto text = format_mount_record(rec);
  if (dir.empty() || !text) return;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return;
  const std::string stem = std::to_string(rec.pid);
  const std::filesystem::path tmp = dir / (stem + ".tmp");
  const std::filesystem::path file = dir / (stem + ".mount");
#ifndef _WIN32
  // The record carries the fsmonitor control key: this user's only. The
  // fallback under ~/.local/state is not private the way XDG_RUNTIME_DIR is,
  // so the directory and the file are narrowed before the key is written.
  // (%LOCALAPPDATA% is private to its user already.)
  using std::filesystem::perms;
  std::filesystem::permissions(dir, perms::owner_all, ec);
  if (ec) return;
  { std::ofstream create(tmp, std::ios::binary | std::ios::trunc); }
  std::filesystem::permissions(tmp, perms::owner_read | perms::owner_write, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return;
  }
#endif
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << *text;
    if (!out.flush()) {
      std::filesystem::remove(tmp, ec);
      return;
    }
  }
  // Written aside and renamed into place, so a reader never sees half a record.
  std::filesystem::rename(tmp, file, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return;
  }
  file_ = file;
}

MountRegistration::~MountRegistration() {
  if (file_.empty()) return;
  std::error_code ec;
  std::filesystem::remove(file_, ec);
}

std::vector<MountRecord> active_mounts() {
  std::vector<MountRecord> out;
  const std::filesystem::path dir = mounts_dir();
  if (dir.empty()) return out;
  std::vector<std::filesystem::path> stale;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const std::filesystem::path& file = it->path();
    if (file.extension() != ".mount") continue;
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto rec = parse_mount_record(text);
    if (!rec) continue;
    if (!is_live_wsldrive(rec->pid)) {
      stale.push_back(file);  // left by a mount that did not exit cleanly
      continue;
    }
    out.push_back(std::move(*rec));
  }
  for (const auto& file : stale) std::filesystem::remove(file, ec);
  return out;
}

}  // namespace wsld::tools
