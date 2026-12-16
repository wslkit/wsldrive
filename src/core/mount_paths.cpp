#include "core/mount_paths.hpp"

#include "core/win_names.hpp"

#include <charconv>
#include <vector>

namespace wsld {
namespace {

// An absolute path taken apart: the root ("X:", "\\server\share", "" for '/',
// "~") and the normalised components below it. Matching and translation work on
// this form, so a mount root and a path are compared component by component and
// "/a/bc" is never mistaken for being under "/a/b".
struct SplitPath {
  std::string root;
  std::vector<std::string> comps;
};

constexpr bool is_win_sep(char c) noexcept { return c == '\\' || c == '/'; }
constexpr bool is_drive_letter(char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
constexpr char ascii_upper(char c) noexcept { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (ascii_upper(a[i]) != ascii_upper(b[i])) return false;
  return true;
}

// Appends the components of `rest` (separated by any byte `sep` accepts) to
// `out`, applying "." and ".." lexically. ".." at the root stays at the root,
// as it does for a real path walk.
template <class Sep>
void push_components(std::string_view rest, Sep sep, std::vector<std::string>& out) {
  std::size_t i = 0;
  while (i < rest.size()) {
    while (i < rest.size() && sep(rest[i])) ++i;
    std::size_t j = i;
    while (j < rest.size() && !sep(rest[j])) ++j;
    const std::string_view comp = rest.substr(i, j - i);
    i = j;
    if (comp.empty() || comp == ".") continue;
    if (comp == "..") {
      if (!out.empty()) out.pop_back();
      continue;
    }
    out.emplace_back(comp);
  }
}

Result<SplitPath> split_windows(std::string_view p) {
  // The Win32 verbatim prefix in front of a drive path ("\\?\C:\x") adds nothing here.
  if (p.size() >= 6 && p.substr(0, 4) == "\\\\?\\" && is_drive_letter(p[4]) && p[5] == ':') p.remove_prefix(4);
  SplitPath out;
  std::string_view rest;
  if (p.size() >= 2 && is_drive_letter(p[0]) && p[1] == ':') {
    if (p.size() > 2 && !is_win_sep(p[2])) return fail(Errc::InvalidPath);  // "C:foo" is drive-relative
    out.root = {ascii_upper(p[0]), ':'};
    rest = p.substr(2);
  } else if (p.size() >= 2 && is_win_sep(p[0]) && is_win_sep(p[1])) {
    // \\server\share: both parts belong to the root, ".." cannot climb above them.
    std::vector<std::string> parts;
    std::size_t i = 2;
    for (int k = 0; k < 2; ++k) {
      while (i < p.size() && is_win_sep(p[i])) ++i;
      std::size_t j = i;
      while (j < p.size() && !is_win_sep(p[j])) ++j;
      if (j == i) return fail(Errc::InvalidPath);
      parts.emplace_back(p.substr(i, j - i));
      i = j;
    }
    out.root = "\\\\" + parts[0] + "\\" + parts[1];
    rest = p.substr(i);
  } else {
    return fail(Errc::InvalidPath);
  }
  push_components(rest, is_win_sep, out.comps);
  return out;
}

Result<SplitPath> split_linux(std::string_view p) {
  SplitPath out;
  std::string_view rest;
  if (!p.empty() && p[0] == '/') {
    rest = p.substr(1);
  } else if (!p.empty() && p[0] == '~' && (p.size() == 1 || p[1] == '/')) {
    out.root = "~";
    rest = p.substr(1);
  } else {
    return fail(Errc::InvalidPath);
  }
  push_components(rest, [](char c) { return c == '/'; }, out.comps);
  return out;
}

std::string join_windows(const SplitPath& s) {
  std::string out = s.root;
  out.push_back('\\');
  for (std::size_t i = 0; i < s.comps.size(); ++i) {
    if (i != 0) out.push_back('\\');
    out += s.comps[i];
  }
  return out;
}

std::string join_linux(const SplitPath& s) {
  std::string out = s.root;
  if (s.comps.empty()) return out.empty() ? std::string("/") : out;
  for (const std::string& c : s.comps) {
    out.push_back('/');
    out += c;
  }
  return out;
}

// Number of components `root` contributes if it is a prefix of `path`, or
// std::nullopt if it is not. Windows compares without ASCII case.
std::optional<std::size_t> prefix_len(const SplitPath& root, const SplitPath& path, bool ignore_case) {
  const auto eq = [&](std::string_view a, std::string_view b) { return ignore_case ? iequals(a, b) : a == b; };
  if (!eq(root.root, path.root) || root.comps.size() > path.comps.size()) return std::nullopt;
  for (std::size_t i = 0; i < root.comps.size(); ++i)
    if (!eq(root.comps[i], path.comps[i])) return std::nullopt;
  return root.comps.size();
}

const std::string& windows_root_of(const MountRecord& m) {
  return m.direction == MountDirection::WslOnWindows ? m.mountpoint : m.far_root;
}
const std::string& linux_root_of(const MountRecord& m) {
  return m.direction == MountDirection::WslOnWindows ? m.far_root : m.mountpoint;
}

struct Match {
  const MountRecord* mount = nullptr;
  std::size_t depth = 0;
};

// Longest-prefix match of `path` against each mount's root on the same side.
// Records whose root does not parse are skipped, not fatal: one bad record must
// not take every other mount's translation down with it.
// A Direction B mount under /mnt/wsl is reached through a symlink, so a Linux
// path may spell it either way: through the link, or the way getcwd() resolves
// it. Both match.
const std::string& linux_alias_of(const MountRecord& m) {
  static const std::string kNone;
  return m.direction == MountDirection::WindowsOnWsl ? m.target : kNone;
}
const std::string& no_alias(const MountRecord&) {
  static const std::string kNone;
  return kNone;
}

template <class RootOf, class AliasOf, class Split>
Match best_match(const SplitPath& path, std::span<const MountRecord> mounts, RootOf root_of, AliasOf alias_of,
                 Split split, bool ignore_case) {
  Match best;
  for (const MountRecord& m : mounts) {
    for (const std::string* r : {&root_of(m), &alias_of(m)}) {
      if (r->empty()) continue;
      auto root = split(*r);
      if (!root) continue;
      const auto len = prefix_len(*root, path, ignore_case);
      if (len && (best.mount == nullptr || *len > best.depth)) best = {&m, *len};
    }
  }
  return best;
}

}  // namespace

std::optional<PathStyle> path_style(std::string_view path) noexcept {
  if (path.size() >= 2 && is_drive_letter(path[0]) && path[1] == ':') return PathStyle::Windows;
  if (path.size() >= 2 && path[0] == '\\' && path[1] == '\\') return PathStyle::Windows;
  if (!path.empty() && (path[0] == '/' || (path[0] == '~' && (path.size() == 1 || path[1] == '/'))))
    return PathStyle::Linux;
  return std::nullopt;
}

Result<std::string> normalize_windows_path(std::string_view path) {
  auto s = split_windows(path);
  if (!s) return fail(s.error());
  return join_windows(*s);
}

Result<std::string> normalize_linux_path(std::string_view path) {
  auto s = split_linux(path);
  if (!s) return fail(s.error());
  return join_linux(*s);
}

Result<TranslatedPath> to_linux_path(std::string_view windows_path, std::span<const MountRecord> mounts) {
  auto in = split_windows(windows_path);
  if (!in) return fail(in.error());
  const Match m = best_match(*in, mounts, windows_root_of, no_alias, split_windows, /*ignore_case=*/true);
  if (m.mount == nullptr) return fail(Errc::NotFound);
  auto out = split_linux(linux_root_of(*m.mount));
  if (!out) return fail(Errc::Corrupt);
  const bool escaped = m.mount->direction == MountDirection::WslOnWindows;
  for (std::size_t i = m.depth; i < in->comps.size(); ++i) {
    std::string name = escaped ? unescape_from_windows(in->comps[i]) : in->comps[i];
    // U+F02F and U+F000 decode to bytes no Linux name can hold; nothing on the
    // mount is ever shown that way, so such an input names nothing.
    if (name.find('/') != std::string::npos || name.find('\0') != std::string::npos) return fail(Errc::InvalidPath);
    out->comps.push_back(std::move(name));
  }
  return TranslatedPath{join_linux(*out), m.mount};
}

Result<TranslatedPath> to_windows_path(std::string_view linux_path, std::span<const MountRecord> mounts) {
  auto in = split_linux(linux_path);
  if (!in) return fail(in.error());
  const Match m = best_match(*in, mounts, linux_root_of, linux_alias_of, split_linux, /*ignore_case=*/false);
  if (m.mount == nullptr) return fail(Errc::NotFound);
  auto out = split_windows(windows_root_of(*m.mount));
  if (!out) return fail(Errc::Corrupt);
  const bool escaped = m.mount->direction == MountDirection::WslOnWindows;
  for (std::size_t i = m.depth; i < in->comps.size(); ++i) {
    const std::string& name = in->comps[i];
    // A backslash is a separator on Windows: Direction A drops such names, and
    // Direction B could never have created one.
    if (name.find('\\') != std::string::npos) return fail(Errc::InvalidPath);
    if (escaped)
      out->comps.push_back(escape_for_windows(name));
    else if (needs_escaping(name))
      return fail(Errc::InvalidPath);  // Direction B serves NTFS names verbatim; this one cannot exist there
    else
      out->comps.push_back(name);
  }
  return TranslatedPath{join_windows(*out), m.mount};
}

Result<MountRelative> mount_relative(std::string_view local_path, std::span<const MountRecord> mounts) {
  const auto style = path_style(local_path);
  if (!style) return fail(Errc::InvalidPath);
  const bool win = *style == PathStyle::Windows;
  auto in = win ? split_windows(local_path) : split_linux(local_path);
  if (!in) return fail(in.error());
  // Only mounts whose mountpoint is on this side; the others' roots fail to
  // split and are skipped.
  static const std::string kNone;
  const MountDirection here = win ? MountDirection::WslOnWindows : MountDirection::WindowsOnWsl;
  const auto local_root = [&](const MountRecord& m) -> const std::string& {
    return m.direction == here ? m.mountpoint : kNone;
  };
  const Match m = win ? best_match(*in, mounts, local_root, no_alias, split_windows, /*ignore_case=*/true)
                      : best_match(*in, mounts, local_root, linux_alias_of, split_linux, /*ignore_case=*/false);
  if (m.mount == nullptr) return fail(Errc::NotFound);
  MountRelative out{m.mount, {}};
  for (std::size_t i = m.depth; i < in->comps.size(); ++i) {
    std::string name = win ? unescape_from_windows(in->comps[i]) : in->comps[i];
    if (name.find('/') != std::string::npos || name.find('\0') != std::string::npos) return fail(Errc::InvalidPath);
    if (!out.rel.empty()) out.rel.push_back('/');
    out.rel += name;
  }
  return out;
}

bool windows_path_listed(std::span<const std::string> list, std::string_view path) {
  auto want = normalize_windows_path(path);
  if (!want) return false;
  for (const std::string& e : list) {
    auto have = normalize_windows_path(e);
    if (have && iequals(*have, *want)) return true;
  }
  return false;
}

std::string shared_mount_name(std::string_view mountpoint) {
  while (!mountpoint.empty() && mountpoint.front() == '/') mountpoint.remove_prefix(1);
  std::string out;
  out.reserve(mountpoint.size() + 8);
  for (const char c : mountpoint) {
    if (c == '%')
      out += "%25";
    else if (c == '-')
      out += "%2D";
    else if (c == '/')
      out += '-';
    else
      out += c;
  }
  if (out.size() <= 200) return out;
  std::uint64_t h = 0xcbf29ce484222325ULL;  // FNV-1a
  for (const char c : mountpoint) {
    h ^= static_cast<unsigned char>(c);
    h *= 0x100000001b3ULL;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hashed = "%h";
  for (int shift = 60; shift >= 0; shift -= 4) hashed += kHex[(h >> shift) & 0xF];
  return hashed;
}

bool mountinfo_is_shared(std::string_view mountinfo, std::string_view mountpoint) {
  // mountinfo spells space, tab, newline and backslash in a mountpoint as \ooo.
  const auto unescape = [](std::string_view s) {
    const auto octal = [](char c) { return c >= '0' && c <= '7'; };
    std::string r;
    r.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '\\' && s.size() - i >= 4 && octal(s[i + 1]) && octal(s[i + 2]) && octal(s[i + 3])) {
        r += static_cast<char>(((s[i + 1] - '0') << 6) | ((s[i + 2] - '0') << 3) | (s[i + 3] - '0'));
        i += 3;
      } else {
        r += s[i];
      }
    }
    return r;
  };
  const auto next = [](std::string_view& s) {
    const std::size_t sp = s.find(' ');
    const std::string_view tok = s.substr(0, sp);
    s = sp == std::string_view::npos ? std::string_view{} : s.substr(sp + 1);
    return tok;
  };
  bool shared = false;
  while (!mountinfo.empty()) {
    const std::size_t nl = mountinfo.find('\n');
    std::string_view line = mountinfo.substr(0, nl);
    mountinfo = nl == std::string_view::npos ? std::string_view{} : mountinfo.substr(nl + 1);
    // id parent major:minor root mountpoint options [optional fields...] - fstype source super-options
    for (int i = 0; i < 4; ++i) (void)next(line);
    if (line.empty() || unescape(next(line)) != mountpoint) continue;
    (void)next(line);  // the per-mount options
    shared = false;    // a later line at the same path is the mount on top
    for (std::string_view tok = next(line); !tok.empty() && tok != "-"; tok = next(line))
      if (tok.starts_with("shared:")) shared = true;
  }
  return shared;
}

bool process_listed(std::span<const std::string> list, std::string_view exe) {
  for (std::string_view e : list) {
    if (const std::size_t sep = e.find_last_of("\\/"); sep != std::string_view::npos) e.remove_prefix(sep + 1);
    if (iequals(e, exe)) return true;
  }
  return false;
}

std::string local_spelling(const MountRecord& mount, std::string_view rel) {
  if (mount.direction != MountDirection::WslOnWindows) return std::string(rel);
  std::string out;
  out.reserve(rel.size());
  while (!rel.empty()) {
    const std::size_t slash = rel.find('/');
    out += escape_for_windows(rel.substr(0, slash));
    if (slash == std::string_view::npos) break;
    out.push_back('/');
    rel.remove_prefix(slash + 1);
  }
  return out;
}

Result<std::string> format_mount_record(const MountRecord& rec) {
  for (const std::string* f : {&rec.mountpoint, &rec.far_root, &rec.distro, &rec.control, &rec.control_key, &rec.target})
    if (f->find_first_of("\r\n") != std::string::npos) return fail(Errc::InvalidArgument);
  std::string out = "direction=";
  out += rec.direction == MountDirection::WslOnWindows ? "wsl-on-windows" : "windows-on-wsl";
  out += "\nmountpoint=" + rec.mountpoint;
  out += "\nfar_root=" + rec.far_root;
  out += "\ndistro=" + rec.distro;
  out += "\npid=" + std::to_string(rec.pid);
  if (!rec.control.empty()) out += "\ncontrol=" + rec.control;
  if (!rec.control_key.empty()) out += "\ncontrol_key=" + rec.control_key;
  if (!rec.target.empty()) out += "\ntarget=" + rec.target;
  out += '\n';
  return out;
}

Result<MountRecord> parse_mount_record(std::string_view text) {
  MountRecord rec;
  bool have_dir = false, have_mp = false, have_root = false, have_pid = false;
  while (!text.empty()) {
    const std::size_t nl = text.find('\n');
    std::string_view line = text.substr(0, nl);
    text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const std::size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    const std::string_view key = line.substr(0, eq);
    const std::string_view val = line.substr(eq + 1);
    if (key == "direction") {
      if (val == "wsl-on-windows")
        rec.direction = MountDirection::WslOnWindows;
      else if (val == "windows-on-wsl")
        rec.direction = MountDirection::WindowsOnWsl;
      else
        return fail(Errc::Corrupt);
      have_dir = true;
    } else if (key == "mountpoint") {
      rec.mountpoint = val;
      have_mp = !val.empty();
    } else if (key == "far_root") {
      rec.far_root = val;
      have_root = !val.empty();
    } else if (key == "control") {
      rec.control = val;
    } else if (key == "control_key") {
      rec.control_key = val;
    } else if (key == "target") {
      rec.target = val;
    } else if (key == "distro") {
      rec.distro = val;
    } else if (key == "pid") {
      const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), rec.pid);
      if (ec != std::errc{} || ptr != val.data() + val.size()) return fail(Errc::Corrupt);
      have_pid = true;
    }
  }
  if (!have_dir || !have_mp || !have_root || !have_pid) return fail(Errc::Corrupt);
  return rec;
}

}  // namespace wsld
