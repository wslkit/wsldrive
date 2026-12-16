#include "core/mount_paths.hpp"

#include "core/win_names.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace wsld {
namespace {

MountRecord direction_a(std::string drive, std::string wsl_root, std::string distro = "Ubuntu") {
  return {.direction = MountDirection::WslOnWindows,
          .mountpoint = std::move(drive),
          .far_root = std::move(wsl_root),
          .distro = std::move(distro),
          .pid = 100,
          .control = {},
          .control_key = {},
          .target = {}};
}

MountRecord direction_b(std::string dir, std::string win_root) {
  return {.direction = MountDirection::WindowsOnWsl,
          .mountpoint = std::move(dir),
          .far_root = std::move(win_root),
          .distro = "Ubuntu",
          .pid = 200,
          .control = {},
          .control_key = {},
          .target = {}};
}

std::string linux_of(std::string_view win, const std::vector<MountRecord>& m) {
  auto r = to_linux_path(win, m);
  return r ? r->path : std::string("<") + to_string(r.error()) + ">";
}

std::string windows_of(std::string_view lin, const std::vector<MountRecord>& m) {
  auto r = to_windows_path(lin, m);
  return r ? r->path : std::string("<") + to_string(r.error()) + ">";
}

TEST(MountPaths, PathStyle) {
  EXPECT_EQ(path_style("C:\\x"), PathStyle::Windows);
  EXPECT_EQ(path_style("w:"), PathStyle::Windows);
  EXPECT_EQ(path_style("\\\\server\\share"), PathStyle::Windows);
  EXPECT_EQ(path_style("/home/me"), PathStyle::Linux);
  EXPECT_EQ(path_style("~"), PathStyle::Linux);
  EXPECT_EQ(path_style("~/x"), PathStyle::Linux);
  EXPECT_EQ(path_style("~bob"), std::nullopt);
  EXPECT_EQ(path_style("relative\\x"), std::nullopt);
  EXPECT_EQ(path_style(""), std::nullopt);
}

TEST(MountPaths, NormalizeWindows) {
  EXPECT_EQ(*normalize_windows_path("w:"), "W:\\");
  EXPECT_EQ(*normalize_windows_path("w:/"), "W:\\");
  EXPECT_EQ(*normalize_windows_path("C:/Users//me/./x/"), "C:\\Users\\me\\x");
  EXPECT_EQ(*normalize_windows_path("C:\\a\\b\\..\\c"), "C:\\a\\c");
  EXPECT_EQ(*normalize_windows_path("C:\\..\\..\\a"), "C:\\a");  // ".." stops at the root
  EXPECT_EQ(*normalize_windows_path("\\\\?\\C:\\a"), "C:\\a");
  EXPECT_EQ(*normalize_windows_path("\\\\srv\\share\\..\\x"), "\\\\srv\\share\\x");
  EXPECT_FALSE(normalize_windows_path("C:foo"));
  EXPECT_FALSE(normalize_windows_path("\\\\srv"));
  EXPECT_FALSE(normalize_windows_path("foo\\bar"));
  EXPECT_FALSE(normalize_windows_path("/home/x"));
}

TEST(MountPaths, NormalizeLinux) {
  EXPECT_EQ(*normalize_linux_path("/"), "/");
  EXPECT_EQ(*normalize_linux_path("//home///me/./p/"), "/home/me/p");
  EXPECT_EQ(*normalize_linux_path("/a/b/../../../c"), "/c");
  EXPECT_EQ(*normalize_linux_path("/a\\b"), "/a\\b");  // a backslash is a name byte on Linux
  EXPECT_EQ(*normalize_linux_path("~"), "~");
  EXPECT_EQ(*normalize_linux_path("~/p/../q"), "~/q");
  EXPECT_FALSE(normalize_linux_path("rel/x"));
  EXPECT_FALSE(normalize_linux_path("C:\\x"));
}

TEST(MountPaths, DirectionARoundTrip) {
  const std::vector<MountRecord> m{direction_a("W:", "/home/me/proj")};
  EXPECT_EQ(linux_of("W:\\src\\x.cpp", m), "/home/me/proj/src/x.cpp");
  EXPECT_EQ(linux_of("W:\\", m), "/home/me/proj");
  EXPECT_EQ(linux_of("W:", m), "/home/me/proj");
  EXPECT_EQ(linux_of("W:/src/x.cpp", m), "/home/me/proj/src/x.cpp");
  EXPECT_EQ(windows_of("/home/me/proj/src/x.cpp", m), "W:\\src\\x.cpp");
  EXPECT_EQ(windows_of("/home/me/proj", m), "W:\\");
  EXPECT_EQ(windows_of("/home/me/proj/", m), "W:\\");
  for (const char* p : {"/home/me/proj/a/b/c", "/home/me/proj/x"})
    EXPECT_EQ(linux_of(windows_of(p, m), m), p);
}

TEST(MountPaths, DirectionBRoundTrip) {
  const std::vector<MountRecord> m{direction_b("/home/me/win", "C:/Users/me")};
  EXPECT_EQ(windows_of("/home/me/win/docs/a.txt", m), "C:\\Users\\me\\docs\\a.txt");
  EXPECT_EQ(windows_of("/home/me/win", m), "C:\\Users\\me");
  EXPECT_EQ(linux_of("C:\\Users\\me\\docs\\a.txt", m), "/home/me/win/docs/a.txt");
  EXPECT_EQ(linux_of("c:\\users\\ME", m), "/home/me/win");
  for (const char* p : {"C:\\Users\\me\\docs\\a.txt", "C:\\Users\\me\\x"})
    EXPECT_EQ(windows_of(linux_of(p, m), m), p);
}

TEST(MountPaths, DriveLetterAndWindowsPrefixIgnoreCase) {
  const std::vector<MountRecord> m{direction_a("w:", "/srv"), direction_a("C:\\Mnt\\Src", "/data", "Debian")};
  EXPECT_EQ(linux_of("W:\\a", m), "/srv/a");
  EXPECT_EQ(linux_of("w:\\a", m), "/srv/a");
  EXPECT_EQ(linux_of("c:\\mnt\\SRC\\Readme.md", m), "/data/Readme.md");  // tail keeps its case
  EXPECT_EQ(windows_of("/srv/a", m), "W:\\a");                            // the drive is upper-cased
  // Linux stays case-sensitive.
  EXPECT_EQ(windows_of("/SRV/a", m), "<not found>");
}

TEST(MountPaths, EscapedNamesRoundTripInDirectionA) {
  const std::vector<MountRecord> m{direction_a("W:", "/home/me/proj")};
  const std::string raw = "/home/me/proj/odd:dir/what?.txt/trail.";
  const std::string win = windows_of(raw, m);
  EXPECT_EQ(win, "W:\\" + escape_for_windows("odd:dir") + "\\" + escape_for_windows("what?.txt") + "\\" +
                     escape_for_windows("trail."));
  EXPECT_EQ(win.find(':', 2), std::string::npos);  // nothing illegal left past the drive
  EXPECT_EQ(win.find('?'), std::string::npos);
  EXPECT_EQ(linux_of(win, m), raw);
  // A user who types the raw character gets the same Linux name.
  EXPECT_EQ(linux_of("W:\\what?.txt", m), "/home/me/proj/what?.txt");
  // A backslash cannot be shown on Windows: the mount drops such names.
  EXPECT_EQ(windows_of("/home/me/proj/a\\b", m), "<invalid path>");
}

TEST(MountPaths, DirectionBCarriesNamesVerbatim) {
  const std::vector<MountRecord> m{direction_b("/mnt/w", "D:\\work")};
  const std::string pua_name = escape_for_windows("a:b");  // e.g. a file WSL's drvfs created
  EXPECT_EQ(linux_of("D:\\work\\" + pua_name, m), "/mnt/w/" + pua_name);
  EXPECT_EQ(windows_of("/mnt/w/" + pua_name, m), "D:\\work\\" + pua_name);
  // A Linux name Windows cannot hold has no Windows path.
  EXPECT_EQ(windows_of("/mnt/w/a:b", m), "<invalid path>");
  EXPECT_EQ(windows_of("/mnt/w/trailing.", m), "<invalid path>");
}

TEST(MountPaths, SpacesSurvive) {
  const std::vector<MountRecord> a{direction_a("W:", "/home/me/My Projects")};
  EXPECT_EQ(linux_of("W:\\Some Dir\\a b.txt", a), "/home/me/My Projects/Some Dir/a b.txt");
  EXPECT_EQ(windows_of("/home/me/My Projects/Some Dir/a b.txt", a), "W:\\Some Dir\\a b.txt");
  // A trailing space is illegal on Windows and travels escaped.
  EXPECT_EQ(windows_of("/home/me/My Projects/x ", a), "W:\\" + escape_for_windows("x "));
  EXPECT_EQ(linux_of(windows_of("/home/me/My Projects/x ", a), a), "/home/me/My Projects/x ");

  const std::vector<MountRecord> b{direction_b("/home/me/win docs", "C:\\Users\\me\\My Documents")};
  EXPECT_EQ(windows_of("/home/me/win docs/a b", b), "C:\\Users\\me\\My Documents\\a b");
  EXPECT_EQ(linux_of("C:\\Users\\me\\My Documents\\a b", b), "/home/me/win docs/a b");
}

TEST(MountPaths, OutsideEveryMountIsNotFound) {
  const std::vector<MountRecord> m{direction_a("W:", "/home/me/proj"), direction_b("/mnt/w", "D:\\work")};
  EXPECT_EQ(to_linux_path("X:\\a", m).error(), Errc::NotFound);
  EXPECT_EQ(to_linux_path("D:\\workspace", m).error(), Errc::NotFound);  // a sibling, not a child
  EXPECT_EQ(to_windows_path("/home/me/project", m).error(), Errc::NotFound);
  EXPECT_EQ(to_windows_path("/home/me", m).error(), Errc::NotFound);
  EXPECT_EQ(to_windows_path("/x", std::vector<MountRecord>{}).error(), Errc::NotFound);
  EXPECT_EQ(to_linux_path("relative", m).error(), Errc::InvalidPath);
  EXPECT_EQ(to_windows_path("W:\\a", m).error(), Errc::InvalidPath);
}

TEST(MountPaths, LongestPrefixWins) {
  // Order must not matter: the deepest root that covers the path is chosen.
  const std::vector<MountRecord> m{direction_b("/mnt", "C:\\"), direction_b("/mnt/deep/er", "E:\\x"),
                                   direction_b("/mnt/deep", "D:\\y")};
  EXPECT_EQ(windows_of("/mnt/deep/er/f", m), "E:\\x\\f");
  EXPECT_EQ(windows_of("/mnt/deep/f", m), "D:\\y\\f");
  EXPECT_EQ(windows_of("/mnt/deeper/f", m), "C:\\deeper\\f");
  EXPECT_EQ(windows_of("/mnt/f", m), "C:\\f");
  auto r = to_windows_path("/mnt/deep/er", m);
  ASSERT_TRUE(r);
  EXPECT_EQ(r->mount, &m[1]);

  const std::vector<MountRecord> w{direction_a("C:\\mnt", "/a"), direction_a("C:\\mnt\\inner", "/b")};
  EXPECT_EQ(linux_of("C:\\MNT\\Inner\\z", w), "/b/z");
  EXPECT_EQ(linux_of("C:\\mnt\\innerx\\z", w), "/a/innerx/z");
}

TEST(MountPaths, DotDotIsResolvedBeforeMatching) {
  const std::vector<MountRecord> m{direction_a("W:", "/home/me/proj")};
  EXPECT_EQ(linux_of("W:\\a\\..\\b\\.\\c", m), "/home/me/proj/b/c");
  EXPECT_EQ(linux_of("W:\\..\\..\\b", m), "/home/me/proj/b");  // cannot climb out of a drive
  EXPECT_EQ(windows_of("/home/me/proj/a/../b", m), "W:\\b");
  // On the Linux side ".." can leave the mount, and then the path is not on it.
  EXPECT_EQ(windows_of("/home/me/proj/../other", m), "<not found>");
  EXPECT_EQ(windows_of("/home/me/other/../proj/x", m), "W:\\x");
}

TEST(MountPaths, UnresolvedHomeRoot) {
  const std::vector<MountRecord> m{direction_a("W:", "~/proj")};
  EXPECT_EQ(linux_of("W:\\a", m), "~/proj/a");
  EXPECT_EQ(windows_of("~/proj/a", m), "W:\\a");
}

TEST(MountPaths, UncWindowsRoot) {
  const std::vector<MountRecord> m{direction_b("/mnt/share", "\\\\nas\\media")};
  EXPECT_EQ(windows_of("/mnt/share/a", m), "\\\\nas\\media\\a");
  EXPECT_EQ(linux_of("\\\\NAS\\Media\\a", m), "/mnt/share/a");
}

TEST(MountPaths, RecordRoundTrip) {
  const MountRecord rec = direction_a("W:", "/home/me/My Projects", "Ubuntu-24.04");
  auto text = format_mount_record(rec);
  ASSERT_TRUE(text);
  auto back = parse_mount_record(*text);
  ASSERT_TRUE(back);
  EXPECT_EQ(back->direction, rec.direction);
  EXPECT_EQ(back->mountpoint, rec.mountpoint);
  EXPECT_EQ(back->far_root, rec.far_root);
  EXPECT_EQ(back->distro, rec.distro);
  EXPECT_EQ(back->pid, rec.pid);

  const MountRecord b = direction_b("/home/me/win", "C:\\Users\\me");
  auto bt = parse_mount_record(*format_mount_record(b));
  ASSERT_TRUE(bt);
  EXPECT_EQ(bt->direction, MountDirection::WindowsOnWsl);
  EXPECT_EQ(bt->far_root, "C:\\Users\\me");
}

TEST(MountPaths, RecordCarriesTheFsmonitorControlEndpoint) {
  MountRecord rec = direction_a("W:\\", "/home/u/src");
  rec.control = "tcp://127.0.0.1:50123";
  rec.control_key = "0123abcd";
  auto text = format_mount_record(rec);
  ASSERT_TRUE(text.has_value());
  auto back = parse_mount_record(*text);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->control, rec.control);
  EXPECT_EQ(back->control_key, rec.control_key);
  // A record without them (an older mount) still parses, with no endpoint.
  auto plain = parse_mount_record(*format_mount_record(direction_a("W:\\", "/home/u/src")));
  ASSERT_TRUE(plain.has_value());
  EXPECT_TRUE(plain->control.empty());
  EXPECT_TRUE(plain->control_key.empty());
  rec.control_key = "a\nb";
  EXPECT_FALSE(format_mount_record(rec).has_value());
}

TEST(MountPaths, MountRelativeSpellsThePathTheWayTheFarSideDoes) {
  const std::vector<MountRecord> m{direction_a("W:\\", "/home/u/src"), direction_a("X:\\deep", "/srv"),
                                   direction_b("/mnt/w", "C:\\Users\\u")};
  const std::string odd = escape_for_windows("a:b");
  ASSERT_NE(odd, "a:b");

  auto a = mount_relative("w:\\proj\\" + odd + "\\x.c", m);  // the drive letter's case does not matter
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(a->mount, &m[0]);
  EXPECT_EQ(a->rel, "proj/a:b/x.c");
  auto root = mount_relative("W:\\", m);
  ASSERT_TRUE(root.has_value());
  EXPECT_EQ(root->rel, "");
  auto folder = mount_relative("X:\\deep\\repo", m);
  ASSERT_TRUE(folder.has_value());
  EXPECT_EQ(folder->mount, &m[1]);
  EXPECT_EQ(folder->rel, "repo");

  auto b = mount_relative("/mnt/w/repo/a:b", m);  // Direction B names are verbatim
  ASSERT_TRUE(b.has_value());
  EXPECT_EQ(b->mount, &m[2]);
  EXPECT_EQ(b->rel, "repo/a:b");

  // Only mountpoints count: the far side of a mount is not on it.
  EXPECT_EQ(mount_relative("/home/u/src/proj", m).error(), Errc::NotFound);
  EXPECT_EQ(mount_relative("C:\\Users\\u\\repo", m).error(), Errc::NotFound);
  EXPECT_EQ(mount_relative("Y:\\repo", m).error(), Errc::NotFound);
  EXPECT_EQ(mount_relative("relative\\path", m).error(), Errc::InvalidPath);
}

TEST(MountPaths, LocalSpellingEscapesOnlyForADirectionADrive) {
  const MountRecord a = direction_a("W:\\", "/home/u/src");
  const MountRecord b = direction_b("/mnt/w", "C:\\Users\\u");
  const std::string odd = escape_for_windows("a:b");
  EXPECT_EQ(local_spelling(a, "dir/a:b/f"), "dir/" + odd + "/f");
  EXPECT_EQ(local_spelling(a, "dir/a:b/"), "dir/" + odd + "/");  // a subtree keeps its slash
  EXPECT_EQ(local_spelling(a, "plain/name.txt"), "plain/name.txt");
  EXPECT_EQ(local_spelling(b, "dir/a:b/f"), "dir/a:b/f");
}

TEST(MountPaths, SharedMountNameIsReadableAndUnambiguous) {
  EXPECT_EQ(shared_mount_name("/home/me/win"), "home-me-win");
  // '-' and '/' would otherwise collide: "a-/b" and "a/-b" must differ.
  EXPECT_EQ(shared_mount_name("/a-/b"), "a%2D-b");
  EXPECT_EQ(shared_mount_name("/a/-b"), "a-%2Db");
  EXPECT_EQ(shared_mount_name("/100%/x"), "100%25-x");
  const std::string long_path = "/" + std::string(300, 'x');
  const std::string hashed = shared_mount_name(long_path);
  EXPECT_TRUE(hashed.starts_with("%h"));
  EXPECT_EQ(hashed.size(), 18U);  // "%h" + 16 hex digits
  EXPECT_NE(hashed, shared_mount_name(long_path + "y"));
}

TEST(MountPaths, MountinfoSaysWhetherAMountIsShared) {
  // The lines WSL 3.1.0 writes for these mounts (other fields shortened).
  const std::string mi =
      "322 1 8:48 / / rw,relatime - ext4 /dev/sdd rw\n"
      "330 322 0:44 / /mnt/wsl rw,relatime shared:1 - tmpfs none rw\n"
      "341 322 0:56 / /mnt/c rw,noatime shared:27 master:3 - 9p drvfs rw\n"
      "352 322 0:60 / /tmp/a\\040b rw,relatime shared:9 - tmpfs none rw\n"
      "360 322 0:78 / /tmp/wsld rw,relatime - fuse /dev/fuse rw\n";
  EXPECT_TRUE(mountinfo_is_shared(mi, "/mnt/wsl"));
  EXPECT_TRUE(mountinfo_is_shared(mi, "/mnt/c"));
  EXPECT_TRUE(mountinfo_is_shared(mi, "/tmp/a b"));  // octal escape decoded
  EXPECT_FALSE(mountinfo_is_shared(mi, "/"));
  EXPECT_FALSE(mountinfo_is_shared(mi, "/tmp/wsld"));
  EXPECT_FALSE(mountinfo_is_shared(mi, "/mnt"));  // not a mountpoint at all
  // A private mount on top of a shared one is what counts.
  EXPECT_FALSE(mountinfo_is_shared(mi + "400 330 0:90 / /mnt/wsl rw - tmpfs none rw\n", "/mnt/wsl"));
  // "shared:" after the separator is a super-option, not a peer group.
  EXPECT_FALSE(mountinfo_is_shared("1 1 0:1 / /x rw - fuse shared:5 rw\n", "/x"));
  EXPECT_FALSE(mountinfo_is_shared("", "/mnt/wsl"));
}

TEST(MountPaths, AMountUnderMntWslMatchesEitherSpelling) {
  MountRecord b = direction_b("/home/me/win", "C:\\Users\\me");
  b.target = "/mnt/wsl/wsldrive-1000/home-me-win";
  auto text = format_mount_record(b);
  ASSERT_TRUE(text);
  auto back = parse_mount_record(*text);
  ASSERT_TRUE(back);
  EXPECT_EQ(back->target, b.target);
  EXPECT_EQ(parse_mount_record(*format_mount_record(direction_b("/x", "C:\\x")))->target, "");

  const std::vector<MountRecord> m{b};
  // getcwd() inside the mount gives the target; both spellings translate.
  EXPECT_EQ(to_windows_path("/home/me/win/src/a.c", m)->path, "C:\\Users\\me\\src\\a.c");
  EXPECT_EQ(to_windows_path("/mnt/wsl/wsldrive-1000/home-me-win/src/a.c", m)->path, "C:\\Users\\me\\src\\a.c");
  // Back to Linux it is spelled the way the user named the mountpoint.
  EXPECT_EQ(to_linux_path("C:\\Users\\me\\src", m)->path, "/home/me/win/src");
  auto rel = mount_relative("/mnt/wsl/wsldrive-1000/home-me-win/repo/src", m);
  ASSERT_TRUE(rel);
  EXPECT_EQ(rel->rel, "repo/src");
  EXPECT_FALSE(mount_relative("/mnt/wsl/wsldrive-1000/other", m));
}

TEST(MountPaths, DefenderExclusionMatching) {
  const std::vector<std::string> paths{"w:", "C:\\Users\\me\\src\\", "D:/Data", "not a path"};
  EXPECT_TRUE(windows_path_listed(paths, "W:\\"));  // "w:" is the drive root
  EXPECT_TRUE(windows_path_listed(paths, "c:\\users\\ME\\src"));
  EXPECT_TRUE(windows_path_listed(paths, "D:\\data\\"));
  EXPECT_FALSE(windows_path_listed(paths, "C:\\Users\\me"));  // a parent is not the same exclusion here
  EXPECT_FALSE(windows_path_listed(paths, "X:\\"));
  EXPECT_FALSE(windows_path_listed(paths, "relative"));
  EXPECT_FALSE(windows_path_listed({}, "W:\\"));

  const std::vector<std::string> procs{"WSLDRIVE.EXE", "C:\\Program Files\\wsldrive\\wsldrived.exe", "other.exe"};
  EXPECT_TRUE(process_listed(procs, "wsldrive.exe"));
  EXPECT_TRUE(process_listed(procs, "wsldrived.exe"));  // the last component of a full path
  EXPECT_FALSE(process_listed(procs, "wsldrivew.exe"));
  EXPECT_FALSE(process_listed(procs, "drive.exe"));
}

TEST(MountPaths, RecordParsingIsStrictWhereItMatters) {
  // CRLF (a file edited on Windows) and unknown keys are fine.
  auto r = parse_mount_record("direction=wsl-on-windows\r\nmountpoint=W:\r\nfar_root=/x\r\npid=7\r\nfuture=1\r\n");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->mountpoint, "W:");
  EXPECT_EQ(r->pid, 7u);
  EXPECT_TRUE(r->distro.empty());
  EXPECT_EQ(parse_mount_record("mountpoint=W:\nfar_root=/x\npid=7\n").error(), Errc::Corrupt);
  EXPECT_EQ(parse_mount_record("direction=sideways\nmountpoint=W:\nfar_root=/x\npid=7\n").error(), Errc::Corrupt);
  EXPECT_EQ(parse_mount_record("direction=wsl-on-windows\nmountpoint=W:\nfar_root=/x\npid=7x\n").error(),
            Errc::Corrupt);
  EXPECT_EQ(parse_mount_record("").error(), Errc::Corrupt);
  MountRecord bad = direction_a("W:", "/a\nb");
  EXPECT_EQ(format_mount_record(bad).error(), Errc::InvalidArgument);
}

TEST(MountPaths, BadRecordDoesNotHideGoodOnes) {
  const std::vector<MountRecord> m{direction_a("not a path", "/x"), direction_a("W:", "/home/me")};
  EXPECT_EQ(linux_of("W:\\a", m), "/home/me/a");
}

}  // namespace
}  // namespace wsld
