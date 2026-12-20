// wsldrive: client CLI. For now a measurement tool for the transport + agent
// layer; the WinFsp mount front-end lands on top of RemoteRoot.
//
//   wsldrive fetch --connect tcp://127.0.0.1:7788 [--watch] [--read <path>] [--lookups N]
//   wsldrive fetch --listen hv://7788          (wait for the WSL2 agent to dial in)
#include "agent/client.hpp"
#include "agent/fsmonitor.hpp"
#include "core/auth_token.hpp"
#include "core/mount_paths.hpp"
#include "net/frame_channel.hpp"
#include "net/socket.hpp"
#include "tools/mount_registry.hpp"

#ifdef _WIN32
// wide.hpp sits under _WIN32, not WSLDRIVE_HAVE_WINFSP: `doctor` needs it and
// exists in every Windows build, including one made without the WinFsp SDK.
#include "platform/win/wide.hpp"

#include <windows.h>
#include <shellapi.h>


#include <fcntl.h>
#include <io.h>
#endif
#ifdef WSLDRIVE_HAVE_MOUNT
#include "mount/fuse_mount.hpp"
#include "mount/shared_mountpoint.hpp"
#include <atomic>
#endif
#include <filesystem>
#ifdef WSLDRIVE_HAVE_WINFSP
#include "platform/win/wsl_launch.hpp"
#endif
#if defined(WSLDRIVE_HAVE_MOUNT) && !defined(_WIN32)
#include "platform/linux/win_launch.hpp"
#include <csignal>
#endif

#include <algorithm>
#include <optional>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include "core/version.hpp"
#include "core/wsl_diagnosis.hpp"

#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

void print_version(const char* who) { std::printf("%s %s\n", who, std::string(wsld::kVersionString).c_str()); }

#ifdef _WIN32
// Runs a command with no window and returns its exit code (or a non-zero
// sentinel if it could not be started). doctor only ever needs pass/fail.
DWORD run_quiet(std::wstring cmd) {
  cmd.push_back(L'\0');
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  DWORD code = 1;
  if (::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    ::WaitForSingleObject(pi.hProcess, 15000);
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(pi.hThread);
  }
  return code;
}

// Like run_quiet, but also returns what the command wrote (stdout and stderr
// together). A command still running after `timeout_ms` is killed.
std::pair<DWORD, std::string> run_capture(std::wstring cmd, DWORD timeout_ms) {
  SECURITY_ATTRIBUTES sa{.nLength = sizeof(SECURITY_ATTRIBUTES), .lpSecurityDescriptor = nullptr, .bInheritHandle = TRUE};
  HANDLE read_end = nullptr;
  HANDLE write_end = nullptr;
  if (!::CreatePipe(&read_end, &write_end, &sa, 0)) return {1, {}};
  ::SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);  // only the write end goes to the child
  cmd.push_back(L'\0');
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = nullptr;
  si.hStdOutput = write_end;
  si.hStdError = write_end;
  PROCESS_INFORMATION pi{};
  const bool started =
      ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
  ::CloseHandle(write_end);  // so the read below sees EOF once the child exits
  if (!started) {
    ::CloseHandle(read_end);
    return {1, {}};
  }
  std::string out;
  std::thread reader([&] {
    char buf[4096];
    DWORD n = 0;
    while (::ReadFile(read_end, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
  });
  if (::WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_TIMEOUT) ::TerminateProcess(pi.hProcess, 1);
  reader.join();
  DWORD code = 1;
  ::GetExitCodeProcess(pi.hProcess, &code);
  ::CloseHandle(pi.hProcess);
  ::CloseHandle(pi.hThread);
  ::CloseHandle(read_end);
  return {code, std::move(out)};
}

// Starts a command without waiting for it. The caller kills it via the returned
// handle; nullptr means it could not be started.
HANDLE spawn_quiet(std::wstring cmd) {
  cmd.push_back(L'\0');
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    return nullptr;
  ::CloseHandle(pi.hThread);
  return pi.hProcess;
}
std::wstring widen(std::string_view s) { return wsld::platform::win::to_wide(s); }

// Median round-trip time, in milliseconds, from inside the distro back to a
// listener on Windows over loopback. std::nullopt if it could not be measured.
//
// This one number decides whether Direction B needs the Hyper-V socket
// transport, and it cannot be inferred from the installed WSL version: a
// running WSL2 VM keeps the kernel it booted with, so a machine can carry the
// improvement for months without it taking effect. Two machines on identical
// WSL versions can differ, which is why this measures rather than checks.
//
// Uses bash's /dev/tcp rather than our own binaries, so it works before
// anything has been staged into the distro. The distro end is a plain echo
// (`cat <&3 >&3`); all the timing happens here.
std::optional<double> probe_loopback_rtt(const std::string& distro) {
  auto listener = wsld::net::Listener::bind(*wsld::net::Endpoint::parse("tcp://127.0.0.1:0"));
  if (!listener) return std::nullopt;
  // Endpoint::port is a uint32_t; keep it that way rather than narrowing to
  // uint16_t just to format it (MSVC 14.51 treats that conversion as an error
  // under /W4 /WX, and there is no reason to convert at all).
  const std::uint32_t port = listener->local().port;
  const std::wstring d = distro.empty() ? L"" : L" -d " + widen(distro);
  HANDLE echo = spawn_quiet(L"wsl.exe" + d + L" -e bash -lc \"exec 3<>/dev/tcp/127.0.0.1/" +
                            std::to_wstring(port) + L"; cat <&3 >&3\"");
  std::optional<double> result;
  if (auto peer = listener->accept(std::chrono::seconds(10))) {
    std::vector<double> rtt;
    std::byte out{std::byte{42}};
    std::byte in{};
    for (int i = 0; i < 20; ++i) {
      const auto t0 = std::chrono::steady_clock::now();
      if (!peer->send_all(std::span<const std::byte>(&out, 1))) break;
      if (!peer->recv_exact(std::span<std::byte>(&in, 1))) break;
      rtt.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    if (rtt.size() >= 5) {
      std::sort(rtt.begin(), rtt.end());
      result = rtt[rtt.size() / 2];
    }
    peer->close();
  }
  if (echo != nullptr) {
    ::TerminateProcess(echo, 0);
    ::CloseHandle(echo);
  }
  listener->close();
  return result;
}

// Below this, plain TCP is as good as the Hyper-V socket transport for
// Direction B. The slow path was seconds per round-trip, not milliseconds, so
// the threshold does not have to be delicate.
constexpr double kFastLoopbackMs = 5.0;

// One argument quoted for CreateProcess, by the rules CommandLineToArgvW (and
// so wsl.exe) uses to split it again: backslashes are literal except in front
// of a quote, where they and the quote are escaped.
std::wstring quote_win_arg(std::wstring_view a) {
  if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) return std::wstring(a);
  std::wstring out = L"\"";
  std::size_t i = 0;
  while (true) {
    std::size_t backslashes = 0;
    while (i < a.size() && a[i] == L'\\') {
      ++i;
      ++backslashes;
    }
    if (i == a.size()) {
      out.append(backslashes * 2, L'\\');  // they now precede the closing quote
      break;
    }
    if (a[i] == L'"')
      out.append(backslashes * 2 + 1, L'\\');
    else
      out.append(backslashes, L'\\');
    out.push_back(a[i++]);
  }
  out.push_back(L'"');
  return out;
}

#ifdef WSLDRIVE_HAVE_WINFSP
// `--wsl-root ~/x` reaches the agent as typed; the record needs the absolute
// path, or a /home/... path given to `wsldrive path` would never match it. One
// `printenv HOME` in the distro answers that. Left as typed if it fails.
std::string resolve_wsl_home(const std::string& distro, const std::string& root) {
  if (root.empty() || root[0] != '~' || (root.size() > 1 && root[1] != '/')) return root;
  ::_putenv_s("WSL_UTF8", "1");
  const std::string cmd = "wsl.exe" + (distro.empty() ? std::string() : " -d \"" + distro + "\"") +
                          " -e printenv HOME 2>NUL";
  std::FILE* pipe = ::_popen(cmd.c_str(), "r");
  if (pipe == nullptr) return root;
  std::string home;
  char buf[512];
  while (std::fgets(buf, sizeof(buf), pipe) != nullptr) home += buf;
  if (::_pclose(pipe) != 0) return root;
  while (!home.empty() && (home.back() == '\n' || home.back() == '\r')) home.pop_back();
  if (home.empty() || home[0] != '/') return root;
  return home + root.substr(1);
}
#endif

#endif

// Command-line arguments as UTF-8. On Windows argv is in the ANSI code page,
// which cannot hold the U+F0xx names an escaped path contains, so the wide
// command line is split again instead.
std::vector<std::string> utf8_args(int argc, char** argv) {
#ifdef _WIN32
  int n = 0;
  LPWSTR* w = ::CommandLineToArgvW(::GetCommandLineW(), &n);
  if (w != nullptr) {
    std::vector<std::string> out;
    if (n == argc)
      for (int i = 0; i < n; ++i) out.push_back(wsld::platform::win::to_utf8(w[i]));
    ::LocalFree(w);
    if (!out.empty()) return out;
  }
#endif
  return std::vector<std::string>(argv, argv + argc);
}

// A path printed for a person or a script. On a Windows console it goes out as
// UTF-16, so an escaped name shows as itself rather than as code-page debris.
void print_path_line(std::string_view s) {
#ifdef _WIN32
  HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD mode = 0;
  if (out != nullptr && out != INVALID_HANDLE_VALUE && ::GetConsoleMode(out, &mode)) {
    const std::wstring w = widen(s) + L"\n";
    DWORD written = 0;
    ::WriteConsoleW(out, w.data(), static_cast<DWORD>(w.size()), &written, nullptr);
    return;
  }
#endif
  std::fwrite(s.data(), 1, s.size(), stdout);
  std::fputc('\n', stdout);
}

#ifdef _WIN32
// Microsoft Defender's path and process exclusions, from the registry. Only an
// elevated process may read them (as with Get-MpPreference); the key's absence
// means Defender is not the antivirus here.
struct DefenderExclusions {
  enum class State : std::uint8_t { NoDefender, Unreadable, Read };
  State state = State::NoDefender;
  std::vector<std::string> paths;      // UTF-8, as stored
  std::vector<std::string> processes;  // file names or full paths

  [[nodiscard]] bool has_path(std::string_view p) const { return wsld::windows_path_listed(paths, p); }
  [[nodiscard]] bool has_process(std::string_view exe) const { return wsld::process_listed(processes, exe); }
};

DefenderExclusions read_defender_exclusions() {
  DefenderExclusions out;
  HKEY root = nullptr;
  if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Defender", 0, KEY_READ, &root) !=
      ERROR_SUCCESS)
    return out;  // an ordinary user can open this one; failing means no Defender
  ::RegCloseKey(root);
  const auto names = [&](const wchar_t* sub, std::vector<std::string>& into) {
    HKEY k = nullptr;
    const std::wstring path = std::wstring(L"SOFTWARE\\Microsoft\\Windows Defender\\Exclusions\\") + sub;
    const LSTATUS st = ::RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ, &k);
    if (st == ERROR_FILE_NOT_FOUND) return true;  // no exclusions of this kind
    if (st != ERROR_SUCCESS) return false;
    for (DWORD i = 0;; ++i) {
      wchar_t name[32768];
      DWORD len = static_cast<DWORD>(std::size(name));
      if (::RegEnumValueW(k, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
      into.push_back(wsld::platform::win::to_utf8(std::wstring_view(name, len)));
    }
    ::RegCloseKey(k);
    return true;
  };
  out.state = names(L"Paths", out.paths) && names(L"Processes", out.processes) ? DefenderExclusions::State::Read
                                                                                : DefenderExclusions::State::Unreadable;
  return out;
}

std::string current_dir_utf8() {
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  if (ec) return {};
  return wsld::platform::win::to_utf8(cwd.wstring());
}
#endif

// `p` made absolute against the current directory, unless it already is in
// either style (a Linux path given on Windows, or the other way round, is left
// for the translation to judge).
std::string make_absolute(const std::string& p) {
  if (wsld::path_style(p)) return p;
  std::error_code ec;
#ifdef _WIN32
  const std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(widen(p)), ec);
  return ec ? p : wsld::platform::win::to_utf8(abs.wstring());
#else
  const std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(p), ec);
  return ec ? p : abs.string();
#endif
}

// wsldrive path [-w|-u] <path>
int run_path_command(const std::vector<std::string>& args) {
  std::optional<wsld::PathStyle> want;
  std::string input;
  bool options_done = false;
  for (std::size_t i = 2; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (!options_done && a == "-w")
      want = wsld::PathStyle::Windows;
    else if (!options_done && a == "-u")
      want = wsld::PathStyle::Linux;
    else if (!options_done && a == "--")
      options_done = true;
    else if (input.empty() && !a.empty())
      input = a;
    else {
      std::fputs("usage: wsldrive path [-w|-u] <path>\n", stderr);
      return 2;
    }
  }
  if (input.empty()) {
    std::fputs("usage: wsldrive path [-w|-u] <path>\n", stderr);
    return 2;
  }
  const std::string abs = make_absolute(input);
  const auto style = wsld::path_style(abs);
  if (!style) {
    std::fprintf(stderr, "wsldrive path: '%s' is not an absolute path\n", input.c_str());
    return 2;
  }
  const wsld::PathStyle target =
      want.value_or(*style == wsld::PathStyle::Windows ? wsld::PathStyle::Linux : wsld::PathStyle::Windows);
  if (target == *style) {
    // Already on the requested side; like `wslpath -u /x`, hand it back (normalised).
    auto n = target == wsld::PathStyle::Windows ? wsld::normalize_windows_path(abs) : wsld::normalize_linux_path(abs);
    if (!n) {
      std::fprintf(stderr, "wsldrive path: '%s' is not a valid path\n", input.c_str());
      return 2;
    }
    print_path_line(*n);
    return 0;
  }
  const std::vector<wsld::MountRecord> mounts = wsld::tools::active_mounts();
  auto r = target == wsld::PathStyle::Linux ? wsld::to_linux_path(abs, mounts) : wsld::to_windows_path(abs, mounts);
  if (!r) {
    if (r.error() == wsld::Errc::NotFound)
      std::fprintf(stderr, "wsldrive path: '%s' is not on an active wsldrive mount%s\n", abs.c_str(),
                   mounts.empty() ? " (no mounts are running)" : "");
    else
      std::fprintf(stderr, "wsldrive path: '%s' has no %s equivalent (a name the other side cannot hold)\n",
                   abs.c_str(), target == wsld::PathStyle::Windows ? "Windows" : "Linux");
    return 1;
  }
  print_path_line(r->path);
  return 0;
}

#ifdef _WIN32
// wsldrive shell [<command> [args...]]: wsl.exe in the distro behind the mount
// holding the current directory, started in the matching Linux directory.
// Plain `wsl.exe` from W:\proj cannot: it does not know W: is a WSL path.
int run_shell_command(const std::vector<std::string>& args) {
  const std::string cwd = current_dir_utf8();
  const std::vector<wsld::MountRecord> mounts = wsld::tools::active_mounts();
  auto r = wsld::to_linux_path(cwd, mounts);
  if (!r) {
    std::fprintf(stderr, "wsldrive shell: the current directory (%s) is not on an active wsldrive mount\n",
                 cwd.c_str());
    return 1;
  }
  std::wstring cmd = L"wsl.exe";
  if (!r->mount->distro.empty()) cmd += L" -d " + quote_win_arg(widen(r->mount->distro));
  cmd += L" --cd " + quote_win_arg(widen(r->path));
  std::size_t first = 2;
  if (first < args.size() && args[first] == "--") ++first;
  if (first < args.size()) {
    cmd += L" --";
    for (std::size_t i = first; i < args.size(); ++i) cmd += L" " + quote_win_arg(widen(args[i]));
  }
  cmd.push_back(L'\0');
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    std::fprintf(stderr, "wsldrive shell: could not start wsl.exe (error %lu)\n", ::GetLastError());
    return 1;
  }
  ::CloseHandle(pi.hThread);
  // Ctrl+C belongs to the shell now; this process only waits for it.
  ::SetConsoleCtrlHandler(nullptr, TRUE);
  ::WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  ::GetExitCodeProcess(pi.hProcess, &code);
  ::CloseHandle(pi.hProcess);
  return static_cast<int>(code);
}
#endif

void usage() {
  std::fprintf(stderr, "wsldrive %s\n", std::string(wsld::kVersionString).c_str());
  std::fputs(
      "usage:\n"
      "  wsldrive fetch (--connect <endpoint> | --listen <endpoint>) [--watch] [--read <path> [--chunk KiB]] [--lookups N]\n"
#ifdef _WIN32
      "  wsldrive doctor [--distro X] [--hvsocket] [--port N] [--probe-transport] [--pause]\n"
      "  wsldrive probe-transport [--distro X]              (loopback round-trip, ms; for scripts)\n"
      "                                                       (check the WinFsp + WSL environment)\n"
#endif
#ifdef WSLDRIVE_HAVE_MOUNT
      "  wsldrive mount <mountpoint> --connect <endpoint> [--writeback] [--no-prefetch] [--no-inotify|--no-notify]\n"
      "                       [--no-reconnect] [--reconnect-timeout S] [--wake-wsl]\n"
      "                                                       (attach to an agent)\n"
#endif
#if defined(WSLDRIVE_HAVE_MOUNT) && !defined(_WIN32)
      "  wsldrive mount <dir> --win-root <winpath> --win-agent <wsldrived.exe> [--hvsocket [--vm-guid G]]\n"
      "     add --metadata                                    (keep chmod on NTFS, DrvFs-compatible)\n"
      "     add --direct-mount                                (mount at <dir> itself; terminals run as\n"
      "                                                        administrator will not see it)\n"
      "                                                       (Direction B: serve a Windows path into WSL)\n"
#endif
#ifdef WSLDRIVE_HAVE_WINFSP
      "  wsldrive mount <drive> --distro <name> --wsl-root <path> [--agent <path>] [--port N]\n"
      "                                                       (auto-launch the agent in the distro)\n"
      "     add --hvsocket [--vm-guid <guid>]                 (use the Hyper-V socket transport)\n"
#endif
      "  wsldrive path [-w|-u] <path>                         (translate a path across an active mount;\n"
      "                                                        -w: to Windows, -u: to Linux, default: the other side)\n"
#ifdef _WIN32
      "  wsldrive shell [<command> [args...]]                 (wsl.exe in the distro behind the current\n"
      "                                                        directory's mount, started in the matching directory)\n"
#endif
      "  wsldrive fsmonitor --install | --uninstall            (in a git repository on a mount: git status\n"
      "                                                        asks the mount what changed instead of scanning)\n"
      "  wsldrive --version\n"
      ,
      stderr);
}

double ms(std::chrono::nanoseconds d) { return std::chrono::duration<double, std::milli>(d).count(); }

#ifdef WSLDRIVE_HAVE_MOUNT
std::atomic<bool> g_mount_stop{false};
#ifdef _WIN32
BOOL WINAPI mount_ctrl_handler(DWORD type) {
  if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
    g_mount_stop.store(true);
    return TRUE;  // handled: don't let the default handler kill us before cleanup
  }
  return FALSE;
}
#else
extern "C" void mount_signal_handler(int) { g_mount_stop.store(true); }
#endif
void install_mount_signal_handler() {
#ifdef _WIN32
  ::SetConsoleCtrlHandler(mount_ctrl_handler, TRUE);
#else
  std::signal(SIGINT, mount_signal_handler);
  std::signal(SIGTERM, mount_signal_handler);
#endif
}
#endif

}  // namespace

namespace {

// --- git fsmonitor (#127) ----------------------------------------------------

std::string current_dir_any() {
#ifdef _WIN32
  return current_dir_utf8();
#else
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  return ec ? std::string() : cwd.string();
#endif
}

// This executable's own path, '/'-separated, for the hook script to call back.
std::string self_path() {
#ifdef _WIN32
  std::wstring buf(32768, L'\0');
  const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) return {};
  buf.resize(n);
  std::string s = wsld::platform::win::to_utf8(buf);
  std::replace(s.begin(), s.end(), '\\', '/');
  return s;
#else
  std::error_code ec;
  const auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::string() : p.string();
#endif
}

// Runs a git command in the current directory; its trimmed stdout lines, or
// nullopt if it failed.
std::optional<std::vector<std::string>> run_git(const std::string& args) {
#ifdef _WIN32
  std::FILE* pipe = ::_popen(("git " + args + " 2>NUL").c_str(), "r");
#else
  std::FILE* pipe = ::popen(("git " + args + " 2>/dev/null").c_str(), "r");
#endif
  if (pipe == nullptr) return std::nullopt;
  std::string out;
  char buf[1024];
  while (std::fgets(buf, sizeof(buf), pipe) != nullptr) out += buf;
#ifdef _WIN32
  if (::_pclose(pipe) != 0) return std::nullopt;
#else
  if (::pclose(pipe) != 0) return std::nullopt;
#endif
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < out.size()) {
    std::size_t nl = out.find('\n', start);
    if (nl == std::string::npos) nl = out.size();
    std::string line = out.substr(start, nl - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(std::move(line));
    start = nl + 1;
  }
  return lines;
}

// How git should start this program as its hook: the path, or on Windows its
// 8.3 short form when the path has spaces. git runs a hook path free of shell
// characters directly, and anything else through `sh -c`, which costs ~50 ms
// on Windows - as much as the whole `git status` it is meant to speed up.
std::string hook_command() {
  std::string self = self_path();
#ifdef _WIN32
  if (self.find(' ') != std::string::npos) {
    const std::wstring wide = widen(self);
    std::wstring shrt(32768, L'\0');
    const DWORD n = ::GetShortPathNameW(wide.c_str(), shrt.data(), static_cast<DWORD>(shrt.size()));
    if (n != 0 && n < shrt.size()) {
      shrt.resize(n);
      std::string s = wsld::platform::win::to_utf8(shrt);
      std::replace(s.begin(), s.end(), '\\', '/');
      if (s.find(' ') == std::string::npos) return s;
    }
  }
#endif
  // Still works with spaces, through the shell.
  return self.find(' ') == std::string::npos ? self : "\"" + self + "\"";
}

// `wsldrive fsmonitor --install | --uninstall`, in the repository holding the
// current directory. The settings live in .git/wsldrive-fsmonitor.config,
// pulled into the repository's config only for git that reaches the
// repository through the mount (an includeIf on the git dir as it is seen
// from there). git on the far side - in WSL on the ext4 tree, or on Windows
// on the NTFS folder - sees another git dir and never loads it, so it neither
// tries to run a program of the other OS nor asks a mount it is not using.
int install_fsmonitor(bool install) {
  const std::string cwd = current_dir_any();
  const std::vector<wsld::MountRecord> mounts = wsld::tools::active_mounts();  // where->mount points in here
  auto where = wsld::mount_relative(cwd, mounts);
  if (install && (!where || where->mount->control.empty())) {
    std::fprintf(stderr,
                 "wsldrive fsmonitor: %s is not on an active wsldrive mount (or the mount predates this version)\n",
                 cwd.c_str());
    return 1;
  }
  auto info = run_git("rev-parse --show-toplevel --absolute-git-dir");
  if (!info || info->size() < 2) {
    std::fprintf(stderr, "wsldrive fsmonitor: %s is not inside a git working tree\n", cwd.c_str());
    return 1;
  }
  const std::string& top = (*info)[0];
  const std::string& git_dir = (*info)[1];
  const std::string settings = git_dir + "/wsldrive-fsmonitor.config";
  const std::string section = "includeIf.gitdir" + std::string(where && where->mount->direction ==
                                                                              wsld::MountDirection::WslOnWindows
                                                                          ? "/i"
                                                                          : "") +
                              ":" + git_dir;
  if (git_dir.find('"') != std::string::npos) {
    std::fprintf(stderr, "wsldrive fsmonitor: unsupported git directory %s\n", git_dir.c_str());
    return 1;
  }

  (void)run_git("config --local --remove-section \"" + section + "\"");  // a previous install, if any
  if (!install) {
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(settings), ec);
    std::printf("removed the fsmonitor hook from %s\n", top.c_str());
    return 0;
  }
  const std::string hook = hook_command();
  if (hook.empty() || hook.find('\'') != std::string::npos) {
    std::fprintf(stderr, "wsldrive fsmonitor: cannot determine this program's path\n");
    return 1;
  }
  const std::string file = "--file \"" + settings + "\" ";
  const std::string quoted_hook = hook.front() == '"' ? "\"\\" + hook.substr(0, hook.size() - 1) + "\\\"\"" : hook;
  if (!run_git("config " + file + "core.fsmonitor " + quoted_hook) ||
      !run_git("config " + file + "core.fsmonitorHookVersion 2") ||
      !run_git("config " + file + "core.untrackedCache true") ||
      !run_git("config --local \"" + section + ".path\" wsldrive-fsmonitor.config")) {
    std::fprintf(stderr, "wsldrive fsmonitor: git config failed\n");
    return 1;
  }
  std::printf("git status in %s now asks the mount what changed (core.fsmonitor = %s)\n", top.c_str(), hook.c_str());
  if (where->mount->direction == wsld::MountDirection::WslOnWindows)
    std::printf(
        "note: on a Windows drive, git for Windows already lists each directory in one call, so the\n"
        "      hook mostly adds its own start-up (~35 ms per git status; measured 77 -> 111 ms on a\n"
        "      10,000-file repository). It pays off in much larger repositories. To undo:\n"
        "      wsldrive fsmonitor --uninstall\n");
  return 0;
}

// git's core.fsmonitor hook, protocol v2: `wsldrive 2 <token>`, which is how
// git calls the program it is configured with. Prints the mount's token for
// "now", a NUL, then every path changed since `token` under the repository,
// each NUL-terminated; "/" alone when that is not known. Any failure exits
// non-zero without output, and git falls back to a full scan: never worse
// than having no hook.
int run_fsmonitor_hook(std::string_view version, std::string_view token) {
  if (version != "2") return 1;  // v1 asks with a timestamp, which a mount cannot answer
  const std::vector<wsld::MountRecord> mounts = wsld::tools::active_mounts();
  auto where = wsld::mount_relative(current_dir_any(), mounts);
  if (!where || where->mount->control.empty() || where->mount->control_key.empty()) return 1;
  auto ep = wsld::net::Endpoint::parse(where->mount->control);
  if (!ep) return 1;
  auto c = wsld::agent::query_fsmonitor(*ep, where->mount->control_key, token, where->rel);
  if (!c) return 1;
#ifdef _WIN32
  (void)::_setmode(::_fileno(stdout), _O_BINARY);
#endif
  std::string out = c->token;
  out.push_back('\0');
  if (c->everything) {
    out += "/";
    out.push_back('\0');
  } else {
    for (const std::string& p : c->paths) {
      out += wsld::local_spelling(*where->mount, p);
      out.push_back('\0');
    }
  }
  return std::fwrite(out.data(), 1, out.size(), stdout) == out.size() && std::fflush(stdout) == 0 ? 0 : 1;
}

// wsldrive fsmonitor (--install | --uninstall | <version> <token>)
int run_fsmonitor_command(const std::vector<std::string>& args) {
  if (args.size() >= 3 && (args[2] == "--install" || args[2] == "--uninstall"))
    return install_fsmonitor(args[2] == "--install");
  if (args.size() >= 3) return run_fsmonitor_hook(args[2], args.size() >= 4 ? args[3] : std::string());
  std::fprintf(stderr, "usage: wsldrive fsmonitor --install | --uninstall   (in a git repository on a mount)\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  // Answered before anything else, so it still works on a machine where the
  // rest of the environment (WinFsp, a distro, a reachable agent) is not set
  // up - which is exactly when someone needs to know which build they have.
  if (argc >= 2) {
    const std::string_view first = argv[1];
    if (first == "--version" || first == "-V" || first == "version") {
      print_version("wsldrive");
      return 0;
    }
  }
  const std::string_view command = argc >= 2 ? std::string_view(argv[1]) : std::string_view{};
  const std::vector<std::string> uargs = utf8_args(argc, argv);

  if (command == "path") return run_path_command(uargs);
  if (command == "fsmonitor") return run_fsmonitor_command(uargs);
  // How git calls its core.fsmonitor program: `<program> <version> <token>`.
  if (command == "1" || command == "2") return run_fsmonitor_hook(command, argc >= 3 ? uargs[2] : std::string());
#ifdef _WIN32
  if (command == "shell") return run_shell_command(uargs);
#endif

#ifdef _WIN32
  // Machine-readable form of doctor's transport probe, for the installer: prints
  // the median round-trip in milliseconds and nothing else, exits 0 when it is
  // fast enough for plain TCP and 1 when it is not (2 if it could not measure).
  // The installer picks the Direction B transport from this rather than from a
  // WSL version number, which would be wrong on any VM that has not restarted
  // since its kernel updated.
  if (command == "probe-transport") {
    std::string distro;
    for (int i = 2; i < argc; ++i) {
      const std::string_view a = argv[i];
      if (a == "--distro" && i + 1 < argc) distro = argv[++i];
      else {
        std::fprintf(stderr, "probe-transport: unknown option %.*s\n", static_cast<int>(a.size()), a.data());
        return 2;
      }
    }
    const auto rtt = probe_loopback_rtt(distro);
    if (!rtt) return 2;
    std::printf("%.3f\n", *rtt);
    return *rtt < kFastLoopbackMs ? 0 : 1;
  }

  if (command == "doctor") {
    // doctor [--distro X] [--hvsocket] [--port N] [--pause]
    std::string want_distro;
    int want_port = 0;
    bool check_hv = false;
    bool probe_transport = false;
    bool pause_at_end = false;
    for (int i = 2; i < argc; ++i) {
      const std::string_view a = argv[i];
      if (a == "--distro" && i + 1 < argc) want_distro = argv[++i];
      else if (a == "--port" && i + 1 < argc) want_port = std::atoi(argv[++i]);
      else if (a == "--hvsocket") check_hv = true;
      else if (a == "--probe-transport") probe_transport = true;
      else if (a == "--pause") pause_at_end = true;   // the installer runs doctor in a console that closes
      else {
        std::fprintf(stderr, "doctor: unknown option %.*s\n", static_cast<int>(a.size()), a.data());
        return 2;
      }
    }
    int problems = 0;
    // WinFsp: present at build time?
#ifdef WSLDRIVE_HAVE_WINFSP
    std::printf("[ok]   wsldrive was built with WinFsp support (mount available)\n");
#else
    std::printf("[warn] wsldrive was built without WinFsp; the mount command is unavailable\n");
    ++problems;
#endif
    // WinFsp runtime: registry InstallDir.
    {
      HKEY key{};
      wchar_t dir[MAX_PATH]{};
      DWORD size = sizeof(dir);
      bool found = false;
      if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\WinFsp", 0, KEY_READ | KEY_WOW64_32KEY, &key) ==
          ERROR_SUCCESS) {
        found = ::RegQueryValueExW(key, L"InstallDir", nullptr, nullptr, reinterpret_cast<LPBYTE>(dir), &size) ==
                ERROR_SUCCESS;
        ::RegCloseKey(key);
      }
      if (found)
        std::printf("[ok]   WinFsp runtime installed\n");
      else {
        std::printf("[fail] WinFsp runtime not found (install from https://winfsp.dev)\n");
        ++problems;
      }
    }
    // wsl.exe on PATH.
    {
      wchar_t path[MAX_PATH]{};
      if (::SearchPathW(nullptr, L"wsl.exe", nullptr, MAX_PATH, path, nullptr) > 0)
        std::printf("[ok]   wsl.exe found on PATH\n");
      else {
        std::printf("[fail] wsl.exe not found on PATH\n");
        ++problems;
      }
    }
    // WSL actually runs: `wsl.exe -e true`.
    {
      const auto [code, out] = run_capture(L"wsl.exe -e true", 10000);
      if (code == 0)
        std::printf("[ok]   WSL is functional (ran a command in the default distro)\n");
      else {
        std::printf("[fail] could not run a command via WSL (exit %lu)\n", code);
        if (const std::string err = wsld::wsl_error_code(out); !err.empty())
          std::printf("       wsl.exe: Error code: %s\n", err.c_str());
        if (const auto hint = wsld::diagnose_wsl_failure(out)) {
          std::string_view advice = hint->advice;
          while (!advice.empty()) {
            const std::size_t nl = std::min(advice.find('\n'), advice.size());
            std::printf("       %.*s\n", static_cast<int>(nl), advice.data());
            advice.remove_prefix(std::min(nl + 1, advice.size()));
          }
        }
        ++problems;
      }
    }
    // The named distro, not just the default one. `mount --distro X` fails for
    // its own reasons if X is not there, and doctor was not checking it.
    if (!want_distro.empty()) {
      if (run_quiet(L"wsl.exe -d " + widen(want_distro) + L" -e true") == 0)
        std::printf("[ok]   distro '%s' runs commands\n", want_distro.c_str());
      else {
        std::printf("[fail] distro '%s' did not run a command (is the name right? `wsl -l -v`)\n",
                    want_distro.c_str());
        ++problems;
      }
    }

    // The agent staged into the distro by the installer. Without it, a mount
    // that auto-launches the agent fails at launch rather than at configure.
    {
      const std::wstring d = want_distro.empty() ? L"" : L" -d " + widen(want_distro);
      const std::wstring where = want_distro.empty() ? L"the default distro" : widen(want_distro);
      if (run_quiet(L"wsl.exe" + d + L" -e sh -c \"test -x \\\"$HOME/.local/bin/wsldrived\\\"\"") == 0)
        std::printf("[ok]   agent staged in %ls (~/.local/bin/wsldrived)\n", where.c_str());
      else
        std::printf("[warn] no agent staged in %ls; `mount --agent <path>` or re-run the installer\n",
                    where.c_str());  // not a failure: --agent can point elsewhere
    }

    // Hyper-V socket service GUIDs. Direction B needs these registered, and the
    // docs send people to doctor to find out - which it could not answer.
    if (check_hv) {
      const int first = want_port != 0 ? want_port : 5700;
      int registered = 0;
      for (int p = first; p < first + 10; ++p) {
        wchar_t sub[160]{};
        _snwprintf_s(sub, _TRUNCATE,
                     L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Virtualization\\GuestCommunicationServices\\"
                     L"%08X-facb-11e6-bd58-64006a7986d3",
                     static_cast<unsigned>(p));
        HKEY k{};
        if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub, 0, KEY_READ, &k) == ERROR_SUCCESS) {
          ++registered;
          ::RegCloseKey(k);
        }
      }
      if (registered == 10)
        std::printf("[ok]   hvsocket service GUIDs registered for ports %d-%d\n", first, first + 9);
      else {
        std::printf("[fail] only %d/10 hvsocket GUIDs registered for ports %d-%d\n"
                    "       run scripts\\register-hvsocket.ps1 elevated, then `wsl --shutdown`\n",
                    registered, first, first + 9);
        ++problems;
      }
    }

    // Is the loopback port actually free? A stale agent holding it turns into a
    // confusing mount failure later.
    if (want_port != 0) {
      wsld::net::init_network();
      auto ep = wsld::net::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(want_port));
      bool free_port = false;
      if (ep) {
        auto l = wsld::net::Listener::bind(*ep);
        if (l) {
          free_port = true;
          l->close();
        }
      }
      if (free_port) {
        std::printf("[ok]   TCP port %d is free\n", want_port);
      } else {
        std::printf("[fail] TCP port %d is in use (a previous agent still running?)\n", want_port);
        ++problems;
      }
    }

    // How long is a round-trip from inside the distro back to Windows over
    // loopback? That one number decides whether Direction B needs the Hyper-V
    // socket transport, and it cannot be inferred from the installed WSL
    // version: a running WSL2 VM keeps the kernel it booted with, so a machine
    // can carry the improvement for months without it taking effect.
    //
    // Measured with bash's /dev/tcp rather than our own binaries, so it works
    // before anything has been staged into the distro. The distro end is a
    // plain echo (`cat <&3 >&3`); all the timing happens here.
    if (probe_transport) {
      if (const auto rtt = probe_loopback_rtt(want_distro)) {
        std::printf("[ok]   loopback round-trip from the distro: %.3f ms\n", *rtt);
        if (*rtt < kFastLoopbackMs)
          std::printf("       fast enough for Direction B over plain TCP; hvsocket is not required here\n");
        else
          std::printf("       slow: Direction B needs the Hyper-V socket transport on this machine\n");
      } else {
        std::printf("[warn] transport probe: could not measure (no bash /dev/tcp in the distro?)\n");
      }
    }

    // Microsoft Defender reads a file through the drive to scan it, which
    // makes every first open slow, and touching a stopped distro through
    // \\wsl.localhost is what restarts WSL behind a `wsl --shutdown`
    // (microsoft/WSL#42511). An exclusion for the drive and for wsldrive's
    // own processes avoids both. Advice only, never a failure (#129).
    {
      std::vector<std::string> drives;
      for (const wsld::MountRecord& m : wsld::tools::active_mounts())
        if (m.direction == wsld::MountDirection::WslOnWindows) drives.push_back(m.mountpoint);
      const DefenderExclusions ex = read_defender_exclusions();
      std::string cmd = "Add-MpPreference -ExclusionPath ";
      if (drives.empty()) {
        cmd += "'W:\\'";
      } else {
        for (std::size_t i = 0; i < drives.size(); ++i) cmd += (i == 0 ? "'" : ",'") + drives[i] + "'";
      }
      cmd += " -ExclusionProcess 'wsldrive.exe','wsldrived.exe'";
      if (ex.state == DefenderExclusions::State::NoDefender) {
        // Another antivirus product; nothing here can say what it does.
      } else if (ex.state == DefenderExclusions::State::Unreadable) {
        std::printf("[info] Microsoft Defender: an exclusion keeps it from scanning every file through the drive\n"
                    "       (only an elevated prompt can see whether one exists). From an elevated PowerShell:\n"
                    "       %s\n",
                    cmd.c_str());
      } else {
        std::vector<std::string> missing;
        for (const std::string& d : drives)
          if (!ex.has_path(d)) missing.push_back(d);
        const bool procs = ex.has_process("wsldrive.exe") && ex.has_process("wsldrived.exe");
        if (missing.empty() && procs) {
          std::printf("[ok]   Microsoft Defender excludes %s wsldrive's processes\n",
                      drives.empty() ? "" : "the mounted drives and");
        } else {
          std::printf("[warn] Microsoft Defender scans %s; from an elevated PowerShell:\n       %s\n",
                      missing.empty() ? "files wsldrive's processes open" : "every file read through the drive",
                      cmd.c_str());
        }
      }
    }

    struct PauseAtExit {
      bool on;
      ~PauseAtExit() {
        if (!on) return;
        std::printf("\nPress Enter to close...");
        std::fflush(stdout);
        (void)std::getchar();
      }
    } pause_guard{pause_at_end};

    std::printf("\n%s\n", problems == 0 ? "All checks passed. Mount with: wsldrive mount W: --distro <name> --wsl-root <path>"
                                        : "Some checks failed; resolve the items above before mounting.");
    return problems == 0 ? 0 : 1;
  }
#endif

#ifdef WSLDRIVE_HAVE_MOUNT
  if (command == "mount") {
    if (argc < 3) {
      usage();
      return 2;
    }
    const std::string mountpoint = uargs[2];
    std::string connect, listen, distro, wsl_root, agent_path, win_root, win_agent;
    std::string auth_token = wsld::auth_token_from_env();  // inherited for --connect; generated for auto-launch
    std::uint32_t port = 51789;
    bool have_distro = false;
    bool writeback = false;
    bool hvsocket = false;
    bool prefetch = true;
    bool direct_mount = false;  // Linux: mount at the path itself, not under /mnt/wsl (#149)
    bool notify_changes = true;
    bool ntfs_metadata = false;
    bool reconnect = true;
    [[maybe_unused]] bool wake_wsl = false;  // #129: by default a lost link never starts a stopped WSL (Windows only)
    std::chrono::milliseconds reconnect_wait = std::chrono::seconds(30);
    std::string vm_guid;
    for (int i = 3; i < argc; ++i) {
      const std::string_view a = uargs[static_cast<std::size_t>(i)];
      auto val = [&]() -> std::string { return (i + 1 < argc) ? uargs[static_cast<std::size_t>(++i)] : std::string(); };
      if (a == "--connect")
        connect = val();
      else if (a == "--listen")
        listen = val();
      else if (a == "--hvsocket")
        hvsocket = true;
      else if (a == "--vm-guid")
        vm_guid = val();
      else if (a == "--win-root")
        win_root = val();
      else if (a == "--win-agent")
        win_agent = val();
      else if (a == "--writeback")
        writeback = true;
      else if (a == "--wake-wsl")
        wake_wsl = true;
      else if (a == "--no-reconnect")
        reconnect = false;
      else if (a == "--reconnect-timeout")
        reconnect_wait = std::chrono::seconds(std::stoul(val()));
      else if (a == "--direct-mount")
        direct_mount = true;
      else if (a == "--no-prefetch")
        prefetch = false;
      else if (a == "--metadata")
        ntfs_metadata = true;
      else if (a == "--no-inotify" || a == "--no-notify")
        notify_changes = false;
      else if (a == "--distro") {
        distro = val();
        have_distro = true;
      } else if (a == "--wsl-root")
        wsl_root = val();
      else if (a == "--agent")
        agent_path = val();
      else if (a == "--port")
        port = static_cast<std::uint32_t>(std::stoul(val()));
      else {
        usage();
        return 2;
      }
    }

#ifdef WSLDRIVE_HAVE_WINFSP
    // Auto-launch mode (Windows only): start wsldrived in the distro, then connect.
    wsld::platform::WslAgent agent;
    std::optional<wsld::platform::WslAgentSpec> agent_spec;  // kept to relaunch the agent on reconnect
    if (have_distro) {
      if (wsl_root.empty()) {
        std::fprintf(stderr, "wsldrive: --wsl-root is required with --distro\n");
        return 2;
      }
      // At logon after a reboot the distro may not be up yet (WSL2 starts
      // lazily). Wait for it before launching the agent so the auto-start mount
      // does not lose a cold-boot race; a hard failure returns non-zero so the
      // scheduled task's retry can take over.
      std::printf("waiting for WSL (%s) to be ready...\n", distro.empty() ? "default distro" : distro.c_str());
      std::fflush(stdout);
      if (!wsld::platform::wait_wsl_ready(distro, std::chrono::seconds(90))) {
        std::fprintf(stderr, "wsldrive: distro '%s' is not available (not installed, or did not start within 90s)\n",
                     distro.empty() ? "(default)" : distro.c_str());
        return 1;
      }
      // WSL2 routes hvsocket host->guest: the agent listens on vsock and this
      // client connects to the guest VM over AF_HYPERV. Needs a registered vsock
      // port (scripts/register-hvsocket.ps1) and the VM's GUID.
      if (hvsocket && port == 51789) port = 5700;  // a registered vsock port by default
      // Per-mount shared secret: generated here, handed to the agent through the
      // environment (WSLENV forwards it into the distro, so it never appears on a
      // command line) and presented by this client in the Hello handshake.
      auth_token = wsld::generate_auth_token();
      if (auth_token.empty()) {
        std::fprintf(stderr, "wsldrive: could not generate an authentication token\n");
        return 1;
      }
      wsld::platform::WslAgentSpec spec{
          .distro = distro, .agent_path = agent_path, .wsl_root = wsl_root, .port = port, .token = auth_token};
      if (hvsocket) {
        std::string guid = vm_guid.empty() ? wsld::platform::discover_wsl_vm_guid() : vm_guid;
        if (guid.empty()) {
          std::fprintf(stderr,
                       "wsldrive: could not determine the WSL VM GUID for --hvsocket.\n"
                       "  Pass --vm-guid <guid> (from an elevated `hcsdiag list`), or run elevated.\n");
          return 2;
        }
        spec.listen = "vsock://any:" + std::to_string(port);
        connect = "hv://{" + guid + "}:" + std::to_string(port);
      }
      if (auto r = agent.start(spec); !r) {
        std::fprintf(stderr, "wsldrive: failed to launch agent in distro '%s'\n", distro.c_str());
        return 1;
      }
      agent_spec = spec;
      if (!hvsocket) connect = "tcp://127.0.0.1:" + std::to_string(port);
      std::printf("launched agent in %s over %s, waiting for it to listen...\n",
                  distro.empty() ? "(default distro)" : distro.c_str(), hvsocket ? "hvsocket" : "tcp");
      std::fflush(stdout);
      // A hvsocket connect() blocks for a long OS timeout if the service is not
      // yet listening (unlike TCP's fast refusal), so let the agent bind first.
      if (hvsocket) std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    } else
#endif
        if (connect.empty() && listen.empty() && win_root.empty()) {
      usage();
      return 2;
    }

    std::string fuse_at = mountpoint;  // where the FUSE mount itself goes
#ifndef _WIN32
    // Linux (Direction B). A mount made here is invisible to programs started
    // from an administrator window, which WSL runs in a mount namespace of
    // their own. Under /mnt/wsl it propagates to both, so the mount goes there
    // and the mountpoint becomes a symlink to it (#149). Failing any of the
    // checks behind that, it is made at the path itself, as before.
    std::optional<wsld::mount::SharedMountpoint> shared;
    if (!direct_mount) {
      if (auto abs = wsld::normalize_linux_path(make_absolute(mountpoint))) {
        auto d = wsld::mount::prepare_shared_mountpoint(*abs);
        if (d.use) {
          shared = d.where;
          fuse_at = d.where.target;
        } else if (!d.reason.empty()) {
          std::fprintf(stderr,
                       "wsldrive: note: mounting at %s itself, so terminals run as administrator will not see it\n"
                       "  (%s)\n",
                       mountpoint.c_str(), d.reason.c_str());
        }
      }
    }
    // Runs after the FUSE mount (declared later) is gone, on every way out.
    struct SharedRelease {
      std::optional<wsld::mount::SharedMountpoint>& s;
      ~SharedRelease() {
        if (s) wsld::mount::release_shared_mountpoint(*s);
      }
    } shared_release{shared};
    if (!shared) {
      std::error_code ec;
      std::filesystem::create_directories(mountpoint, ec);  // the FUSE mountpoint must exist
    }
#else
    (void)direct_mount;
#endif

    (void)distro;
    (void)wsl_root;
    (void)agent_path;
    (void)port;
    (void)hvsocket;
    (void)vm_guid;
    (void)win_root;
    (void)win_agent;
    (void)have_distro;
    (void)ntfs_metadata;  // used by the Direction B launch below (Linux builds with mount support)

#if defined(WSLDRIVE_HAVE_MOUNT) && !defined(_WIN32)
    // Direction B: this WSL client listens and auto-launches the Windows agent
    // (via interop) to serve a Windows path and dial back in.
    std::string win_agent_connect;
    wsld::platform::WinAgent win_proc;
    std::optional<wsld::platform::WinAgentSpec> win_spec;  // kept to relaunch the agent on reconnect
    if (!win_root.empty()) {
      if (win_agent.empty()) {
        std::fprintf(stderr, "wsldrive: --win-agent <path-to-wsldrived.exe> is required with --win-root\n");
        return 2;
      }
      if (hvsocket && port == 51789) port = 5700;
      // Per-mount shared secret for the agent we are about to launch.
      auth_token = wsld::generate_auth_token();
      if (auth_token.empty()) {
        std::fprintf(stderr, "wsldrive: could not generate an authentication token\n");
        return 1;
      }
      if (hvsocket) {
        std::string guid = vm_guid.empty() ? wsld::platform::discover_wsl_vm_guid() : vm_guid;
        if (guid.empty()) {
          std::fprintf(stderr, "wsldrive: could not determine the WSL VM GUID; pass --vm-guid <guid>\n");
          return 2;
        }
        listen = "vsock://any:" + std::to_string(port);
        win_agent_connect = "hv://{" + guid + "}:" + std::to_string(port);
      } else {
        listen = "tcp://127.0.0.1:" + std::to_string(port);  // loopback only: the Windows agent dials in locally
        win_agent_connect = "tcp://127.0.0.1:" + std::to_string(port);
      }
    }
#endif

    std::string source;
    wsld::Result<wsld::net::Socket> sock = wsld::fail(wsld::Errc::ConnectionClosed);
    std::optional<wsld::net::Listener> mount_listener;  // kept so a relaunched agent can dial in again
    if (!listen.empty()) {
      // Wait for the agent to dial in (used when the agent cannot accept inbound
      // connections, e.g. a Windows agent reaching a WSL client past the firewall).
      auto lep = wsld::net::Endpoint::parse(listen);
      if (!lep) {
        std::fprintf(stderr, "wsldrive: bad endpoint '%s'\n", listen.c_str());
        return 2;
      }
      auto l = wsld::net::Listener::bind(*lep);
      if (!l) {
        std::fprintf(stderr, "wsldrive: listen on %s failed: %s\n", lep->to_string().c_str(),
                     wsld::to_string(l.error()));
        return 1;
      }
      source = l->local().to_string();
      std::printf("waiting for agent on %s ...\n", source.c_str());
      std::fflush(stdout);
#if defined(WSLDRIVE_HAVE_MOUNT) && !defined(_WIN32)
      // The listener is up, so launch the Windows agent to dial back in now (an
      // AF_HYPERV connect would block if it were started before we were listening).
      if (!win_agent_connect.empty()) {
        win_spec = wsld::platform::WinAgentSpec{.exe = win_agent,
                                                .win_root = win_root,
                                                .connect = win_agent_connect,
                                                .token = auth_token,
                                                .metadata = ntfs_metadata};
        if (auto r = win_proc.start(*win_spec); !r) {
          std::fprintf(stderr, "wsldrive: failed to launch Windows agent '%s'\n", win_agent.c_str());
          return 1;
        }
        std::printf("launched Windows agent serving %s over %s\n", win_root.c_str(), hvsocket ? "hvsocket" : "tcp");
        std::fflush(stdout);
      }
#endif
      while (!g_mount_stop.load()) {
        auto s = l->accept(std::chrono::milliseconds(200));
        if (s) {
          sock = std::move(*s);
          break;
        }
        if (s.error() != wsld::Errc::Timeout) break;
      }
      mount_listener.emplace(std::move(*l));
    } else {
      auto ep = wsld::net::Endpoint::parse(connect);
      if (!ep) {
        std::fprintf(stderr, "wsldrive: bad endpoint '%s'\n", connect.c_str());
        return 2;
      }
      source = ep->to_string();
      // Poll for the agent to accept (auto-launch needs a moment; --connect is instant).
      // Generous window for a cold-boot distro that is still finishing startup.
      const int attempts = have_distro ? 300 : 1;
      for (int i = 0; i < attempts; ++i) {
        sock = wsld::net::connect(*ep);
        if (sock) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
    if (!sock) {
      std::fprintf(stderr, "wsldrive: connect/accept failed: %s (os error %d)\n", wsld::to_string(sock.error()),
                   wsld::net::last_socket_error());
      return 1;
    }
    wsld::agent::RemoteRoot root(std::make_unique<wsld::net::FrameChannel>(std::move(*sock)));
    root.set_auth_token(auth_token);
    // #128: a dropped connection is a pause. Re-dial the way the mount was
    // made: relaunch an agent this process started (it exits with its session,
    // --exit-when-idle), then connect to it, or wait for it to dial back in.
    if (reconnect) {
      root.enable_reconnect(
          [&]() -> wsld::Result<std::unique_ptr<wsld::net::FrameChannel>> {
            if (g_mount_stop.load()) return wsld::fail(wsld::Errc::ConnectionClosed);
#ifdef WSLDRIVE_HAVE_WINFSP
            if (agent_spec) {
              // Relaunching goes through wsl.exe, which boots a stopped VM. Unless
              // told to, wait for something else to start WSL (#129); until then
              // the mount serves what it has and fails the rest at once.
              if (!wake_wsl && wsld::platform::distro_running(agent_spec->distro) != true)
                return wsld::fail(wsld::Errc::Unavailable);
              agent.stop();
              if (!agent.start(*agent_spec)) return wsld::fail(wsld::Errc::IoError);
              if (hvsocket) std::this_thread::sleep_for(std::chrono::milliseconds(2500));  // see above
            }
#endif
#if defined(WSLDRIVE_HAVE_MOUNT) && !defined(_WIN32)
            if (win_spec) {
              win_proc.stop();
              if (!win_proc.start(*win_spec)) return wsld::fail(wsld::Errc::IoError);
            }
#endif
            if (mount_listener) {
              for (int i = 0; i < 50 && !g_mount_stop.load(); ++i) {  // ~10 s for the agent to dial in
                auto s = mount_listener->accept(std::chrono::milliseconds(200));
                if (s) return std::make_unique<wsld::net::FrameChannel>(std::move(*s));
                if (s.error() != wsld::Errc::Timeout) return wsld::fail(s.error());
              }
              return wsld::fail(wsld::Errc::Timeout);
            }
            auto rep = wsld::net::Endpoint::parse(connect);
            if (!rep) return wsld::fail(wsld::Errc::InvalidArgument);
            for (int i = 0; i < 50 && !g_mount_stop.load(); ++i) {  // ~5 s for a relaunched agent to listen
              auto s = wsld::net::connect(*rep);
              if (s) return std::make_unique<wsld::net::FrameChannel>(std::move(*s));
              std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            return wsld::fail(wsld::Errc::ConnectionClosed);
          },
          reconnect_wait);
    }
    if (auto h = root.connect(); !h) {
      std::fprintf(stderr, "wsldrive: handshake failed: %s\n", wsld::to_string(h.error()));
      return 1;
    }
    if (auto r = root.fetch_snapshot(); !r) {
      std::fprintf(stderr, "wsldrive: snapshot failed: %s\n", wsld::to_string(r.error()));
      return 1;
    }
    const auto ts = root.with_tree([](const wsld::MetadataTree& t) { return t.stats(); });
    std::printf("mounting %s (%zu nodes) at %s ...\n", source.c_str(), ts.nodes, mountpoint.c_str());
    if (ts.dropped > 0)
      std::printf("  note: %zu entries dropped (names this filesystem cannot represent, e.g. a backslash)\n",
                  ts.dropped);
    if (prefetch) {
      const std::size_t dirs = root.warm_cache();  // background warm-up so first reads are hot
      if (dirs > 0) std::printf("prefetching %zu directories in the background...\n", dirs);
    }
    wsld::mount::FuseMount fm(root);
    if (auto r = fm.mount(fuse_at, writeback, notify_changes); !r) {
      std::fprintf(stderr, "wsldrive: mount failed: %s\n", wsld::to_string(r.error()));
      return 1;
    }
    install_mount_signal_handler();
    // Recorded for `wsldrive path` / `wsldrive shell` while the mount runs, and
    // removed on the way out. Only when this process knows the far side's root,
    // i.e. it launched the agent; a bare --connect/--listen mount cannot say.
    std::optional<wsld::MountRecord> record;
#ifdef WSLDRIVE_HAVE_WINFSP
    if (have_distro) {
      auto mp = wsld::normalize_windows_path(make_absolute(mountpoint));
      auto far_path = wsld::normalize_linux_path(resolve_wsl_home(distro, wsl_root));
      if (mp && far_path)
        record = wsld::MountRecord{.direction = wsld::MountDirection::WslOnWindows,
                                   .mountpoint = *mp,
                                   .far_root = *far_path,
                                   .distro = distro,
                                   .pid = wsld::tools::current_pid(),
                                   .control = {},
                                   .control_key = {},
                                   .target = {}};
    }
#elif !defined(_WIN32)
    if (!win_root.empty()) {
      auto mp = wsld::normalize_linux_path(make_absolute(mountpoint));
      auto far_path = wsld::normalize_windows_path(win_root);
      const char* wsl_distro = std::getenv("WSL_DISTRO_NAME");
      if (mp && far_path)
        record = wsld::MountRecord{.direction = wsld::MountDirection::WindowsOnWsl,
                                   .mountpoint = *mp,
                                   .far_root = *far_path,
                                   .distro = wsl_distro != nullptr ? wsl_distro : "",
                                   .pid = wsld::tools::current_pid(),
                                   .control = {},
                                   .control_key = {},
                                   .target = shared ? shared->target : std::string{}};
    }
#endif
    // git's fsmonitor hook (`wsldrive fsmonitor`) finds the mount through its
    // record and asks it what changed (#127). Without a record nothing could
    // find it, so it is not started.
    std::unique_ptr<wsld::agent::FsmonitorServer> fsmonitor;
    if (record) {
      std::string key = wsld::generate_auth_token();
      if (!key.empty()) {
        if (auto s = wsld::agent::FsmonitorServer::start(root.changes(), key)) {
          fsmonitor = std::move(*s);
          record->control = fsmonitor->endpoint().to_string();
          record->control_key = std::move(key);
        }
      }
    }
    std::optional<wsld::tools::MountRegistration> registration;
    if (record) registration.emplace(*record);
    std::printf("mounted. Ctrl+C to unmount.\n");
#ifdef _WIN32
    if (notify_changes)
      std::printf("far-side changes raise Windows change notifications (--no-notify turns this off)\n");
#else
    if (notify_changes && wsld::mount::FsNotifyBridge::supported())
      std::printf("far-side changes are delivered to local inotify watchers (--no-inotify turns this off)\n");
#endif
    std::fflush(stdout);
    std::uint64_t rescans_seen = 0, rescan_failures_seen = 0;
    int link_state = 0;
    while (fm.mounted() && root.connected() && !g_mount_stop.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      // A rescan means the agent's watcher lost events and the mirror was
      // rebuilt from a fresh snapshot; worth a line in the log, since heavy
      // churn on the served tree is exactly when someone would look here.
      // 0 = up, 1 = reconnecting, 2 = waiting for WSL to be started by something else (#129)
      if (const int link = root.peer_unavailable() ? 2 : root.reconnecting() ? 1 : 0; link != link_state) {
        static constexpr const char* kLinkMsg[] = {
            "wsldrive: reconnected; mirror refreshed\n",
            "wsldrive: connection to the agent lost; reconnecting...\n",
            "wsldrive: WSL is not running; serving cached data, other requests fail until it starts "
            "(--wake-wsl starts it)\n"};
        link_state = link;
        std::fputs(kLinkMsg[link], stderr);
      }
      const auto st = root.stats();
      if (st.rescans != rescans_seen || st.rescan_failures != rescan_failures_seen) {
        rescans_seen = st.rescans;
        rescan_failures_seen = st.rescan_failures;
        std::fprintf(stderr, "wsldrive: watcher overflow on the agent; snapshot re-fetched (%llu ok, %llu failed)\n",
                     static_cast<unsigned long long>(st.rescans), static_cast<unsigned long long>(st.rescan_failures));
      }
    }
    // Always reported, not only on loss. Change delivery is invisible when it
    // works and equally invisible when it does not, so a count of what actually
    // went out is the only way to tell the two apart after the fact.
    if (const auto ns = fm.notify_stats(); ns.events != 0)
      std::printf("change notifications: %llu delivered, %llu failed, %llu dropped, %llu rescans (of %llu)\n",
                  static_cast<unsigned long long>(ns.delivered), static_cast<unsigned long long>(ns.failed),
                  static_cast<unsigned long long>(ns.dropped), static_cast<unsigned long long>(ns.rescans),
                  static_cast<unsigned long long>(ns.events));
    std::printf("unmounting...\n");
    std::fflush(stdout);
    fm.unmount();  // agent (if auto-launched) is stopped by its destructor on return
    return 0;
  }
#endif

  if (command != "fetch") {
    usage();
    return 2;
  }
  std::string connect, listen, read_path;
  bool watch = false;
  long lookups = 0;
  std::uint32_t chunk_kib = 1024;  // --read: request size, as a mount would issue them
  for (int i = 2; i < argc; ++i) {
    const std::string_view a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--connect")
      connect = next();
    else if (a == "--listen")
      listen = next();
    else if (a == "--watch")
      watch = true;
    else if (a == "--read")
      read_path = next();
    else if (a == "--chunk")
      chunk_kib = static_cast<std::uint32_t>(std::stoul(next()));
    else if (a == "--lookups")
      lookups = std::stol(next());
    else {
      usage();
      return 2;
    }
  }
  if (connect.empty() == listen.empty()) {
    usage();
    return 2;
  }

  wsld::net::Socket sock;
  if (!connect.empty()) {
    auto ep = wsld::net::Endpoint::parse(connect);
    if (!ep) {
      std::fprintf(stderr, "wsldrive: bad endpoint '%s'\n", connect.c_str());
      return 2;
    }
    auto s = wsld::net::connect(*ep);
    if (!s) {
      std::fprintf(stderr, "wsldrive: connect failed: %s (os error %d)\n", wsld::to_string(s.error()),
                   wsld::net::last_socket_error());
      return 1;
    }
    sock = std::move(*s);
  } else {
    auto ep = wsld::net::Endpoint::parse(listen);
    if (!ep) {
      std::fprintf(stderr, "wsldrive: bad endpoint '%s'\n", listen.c_str());
      return 2;
    }
    auto l = wsld::net::Listener::bind(*ep);
    if (!l) {
      std::fprintf(stderr, "wsldrive: listen failed: %s (os error %d)\n", wsld::to_string(l.error()),
                   wsld::net::last_socket_error());
      return 1;
    }
    std::fprintf(stderr, "wsldrive: waiting for agent on %s\n", l->local().to_string().c_str());
    auto s = l->accept();
    if (!s) {
      std::fprintf(stderr, "wsldrive: accept failed\n");
      return 1;
    }
    sock = std::move(*s);
  }

  wsld::agent::RemoteRoot root(std::make_unique<wsld::net::FrameChannel>(std::move(sock)));
  root.set_auth_token(wsld::auth_token_from_env());
  auto hello = root.connect();
  if (!hello) {
    std::fprintf(stderr, "wsldrive: handshake failed: %s\n", wsld::to_string(hello.error()));
    return 1;
  }
  auto rtt = root.ping();
  std::printf("connected: protocol v%u, agent capabilities 0x%llx, ping %.3f ms\n", hello->protocol_version,
              static_cast<unsigned long long>(hello->capabilities), rtt ? ms(*rtt) : -1.0);

  if (auto r = root.fetch_snapshot(); !r) {
    std::fprintf(stderr, "wsldrive: snapshot failed: %s\n", wsld::to_string(r.error()));
    return 1;
  }
  const auto st = root.stats();
  const auto tree_stats = root.with_tree([](const wsld::MetadataTree& t) { return t.stats(); });
  std::printf("snapshot: %zu nodes, %zu distinct names (%zu bytes), %zu case collisions, %zu wire bytes, %.1f ms\n",
              tree_stats.nodes, tree_stats.names, tree_stats.name_bytes, tree_stats.case_collisions,
              st.snapshot_bytes, ms(st.last_snapshot_time));
  if (tree_stats.dropped > 0)
    std::printf("          %zu entries dropped (names this filesystem cannot represent, e.g. a backslash)\n",
                tree_stats.dropped);

  if (lookups > 0) {
    std::vector<std::string> paths;
    root.with_tree([&](const wsld::MetadataTree& t) {
      std::vector<wsld::NodeId> stack{t.root()};
      while (!stack.empty() && paths.size() < 200000) {
        const wsld::NodeId n = stack.back();
        stack.pop_back();
        t.for_each_child(n, [&](wsld::NodeId c) {
          if (t.node(c).is_dir())
            stack.push_back(c);
          else
            paths.push_back(t.path_of(c));
        });
      }
    });
    if (!paths.empty()) {
      std::mt19937 rng(42);
      std::vector<const std::string*> probes(4096);
      for (auto& p : probes) p = &paths[rng() % paths.size()];
      const auto t0 = std::chrono::steady_clock::now();
      std::size_t hits = 0;
      for (long i = 0; i < lookups; ++i)
        hits += root.with_tree([&](const wsld::MetadataTree& t) {
          return t.lookup(*probes[static_cast<std::size_t>(i) & 4095], wsld::LookupMode::CaseInsensitive).has_value();
        });
      const auto dt = std::chrono::steady_clock::now() - t0;
      std::printf("lookups: %ld case-insensitive path lookups under shared lock, %zu hits, %.1f ns each\n", lookups, hits,
                  static_cast<double>(dt.count()) / static_cast<double>(lookups));
    }
  }

  if (!read_path.empty()) {
    // Read the whole file front to back in --chunk sized requests: a mount's
    // sequential reader, minus the FUSE layer, so the transport can be measured alone.
    const std::uint32_t chunk = std::max<std::uint32_t>(chunk_kib, 4u) * 1024u;
    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t total = 0;
    wsld::Errc err{};
    std::vector<std::byte> buf(chunk);
    for (;;) {
      auto n = root.read_into(read_path, total, buf);
      if (!n) {
        err = n.error();
        break;
      }
      total += *n;
      if (*n < chunk) break;
    }
    const auto dt = std::chrono::steady_clock::now() - t0;
    if (err != wsld::Errc{})
      std::printf("read %s: %s after %llu bytes\n", read_path.c_str(), wsld::to_string(err),
                  static_cast<unsigned long long>(total));
    else
      std::printf("read %s: %llu bytes in %.2f ms (%.1f MiB/s, %u KiB requests)\n", read_path.c_str(),
                  static_cast<unsigned long long>(total), ms(dt),
                  static_cast<double>(total) / (1024.0 * 1024.0) / (ms(dt) / 1000.0), chunk / 1024u);
  }

  if (watch) {
    std::printf("watching for invalidations (Ctrl+C to stop)...\n");
    root.set_invalidation_hook([&](const wsld::proto::InvalidationBatch& b) {
      const auto now = std::chrono::system_clock::now().time_since_epoch();
      std::printf("[gen %llu +%lld ms] %zu ops\n", static_cast<unsigned long long>(b.generation),
                  static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count() % 100000),
                  b.ops.size());
      for (const auto& op : b.ops) {
        const char* change = "";
        switch (op.change) {
          case wsld::ChangeKind::Created: change = " (created)"; break;
          case wsld::ChangeKind::Modified: change = " (modified)"; break;
          case wsld::ChangeKind::Removed: change = " (removed)"; break;
          case wsld::ChangeKind::MovedFrom: change = " (moved from)"; break;
          case wsld::ChangeKind::MovedTo: change = " (moved to)"; break;
          case wsld::ChangeKind::Unknown: break;
        }
        char cookie[32] = "";
        if (op.cookie != 0) std::snprintf(cookie, sizeof(cookie), " #%u", op.cookie);
        std::printf("   %s %s%s%s\n",
                    op.kind == wsld::InvalidationKind::Upsert   ? "upsert"
                    : op.kind == wsld::InvalidationKind::Remove ? "remove"
                                                                : "rescan",
                    op.path.c_str(), change, cookie);
      }
      std::fflush(stdout);
    });
    while (root.connected()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::printf("agent disconnected\n");
  }
  return 0;
}
