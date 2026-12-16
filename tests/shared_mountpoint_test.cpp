// prepare_shared_mountpoint / release_shared_mountpoint (#149), against a
// scratch directory standing in for /mnt/wsl. The mountinfo check is off here:
// a scratch directory is not a shared mount, and that check has its own tests.
#include "mount/shared_mountpoint.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace wsld::mount {
namespace {

namespace fs = std::filesystem;

class SharedMountpoint : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("wsld-shared-" + std::to_string(::getpid()) + "-" +
                                        ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(dir_);
    fs::create_directories(dir_ / "home");
    root_ = (dir_ / "mntwsl").string();
    fs::create_directory(root_);
    ::chmod(root_.c_str(), 01777);  // like /mnt/wsl: world-writable, sticky
    link_ = (dir_ / "home" / "win").string();
  }
  void TearDown() override {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }
  SharedDecision prepare() const { return prepare_shared_mountpoint(link_, root_, ::getuid(), false); }
  std::string base() const { return root_ + "/wsldrive-" + std::to_string(::getuid()); }
  static unsigned mode_of(const std::string& p) {
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0 ? st.st_mode & 07777 : 0;
  }

  fs::path dir_;
  std::string root_;
  std::string link_;
};

TEST_F(SharedMountpoint, AMissingMountpointBecomesASymlinkAndComesBackAsADirectory) {
  const SharedDecision d = prepare();
  ASSERT_TRUE(d.use) << d.reason;
  EXPECT_EQ(d.where.link, link_);
  EXPECT_TRUE(d.where.target.starts_with(base() + "/"));
  EXPECT_TRUE(fs::is_symlink(link_));
  EXPECT_EQ(fs::read_symlink(link_).string(), d.where.target);
  EXPECT_EQ(mode_of(base()), 0700U);
  EXPECT_EQ(mode_of(d.where.target), 0700U);

  release_shared_mountpoint(d.where);
  EXPECT_FALSE(fs::is_symlink(link_));
  EXPECT_TRUE(fs::is_directory(link_));
  EXPECT_FALSE(fs::exists(d.where.target));
}

TEST_F(SharedMountpoint, AnEmptyDirectoryIsReplacedAndOurOwnLinkIsReused) {
  fs::create_directory(link_);
  const SharedDecision d = prepare();
  ASSERT_TRUE(d.use) << d.reason;
  EXPECT_TRUE(fs::is_symlink(link_));
  // A second mount after a crash finds its own link and keeps it.
  const SharedDecision again = prepare();
  ASSERT_TRUE(again.use) << again.reason;
  EXPECT_EQ(again.where.target, d.where.target);
  release_shared_mountpoint(d.where);
  EXPECT_TRUE(fs::is_directory(link_) && !fs::is_symlink(link_));
}

TEST_F(SharedMountpoint, AnythingWithContentIsLeftAlone) {
  fs::create_directory(link_);
  std::ofstream(fs::path(link_) / "keep.txt") << "mine";
  SharedDecision d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("not empty"), std::string::npos) << d.reason;
  EXPECT_TRUE(fs::exists(fs::path(link_) / "keep.txt"));

  fs::remove_all(link_);
  std::ofstream(link_) << "a file";
  d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_TRUE(fs::is_regular_file(link_));

  fs::remove(link_);
  fs::create_symlink(dir_ / "home", link_);
  d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("somewhere else"), std::string::npos) << d.reason;
  EXPECT_EQ(fs::read_symlink(link_), dir_ / "home");
}

TEST_F(SharedMountpoint, ADirectorySomeoneElsePreparedIsNotTrusted) {
  // Too open: anyone could have put things in it, or could later.
  fs::create_directory(base());
  ::chmod(base().c_str(), 0755);
  SharedDecision d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("not private"), std::string::npos) << d.reason;
  EXPECT_FALSE(fs::exists(link_));  // nothing touched on the user's side

  // A symlink planted in its place, to make us mount somewhere else.
  fs::remove(base());
  fs::create_directory(dir_ / "elsewhere");
  fs::create_directory_symlink(dir_ / "elsewhere", base());
  d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("not a directory"), std::string::npos) << d.reason;
  EXPECT_TRUE(fs::is_empty(dir_ / "elsewhere"));
}

TEST_F(SharedMountpoint, ARootWithoutTheStickyBitIsNotTrusted) {
  ::chmod(root_.c_str(), 0777);  // others could rename our directory away
  const SharedDecision d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_NE(d.reason.find("sticky"), std::string::npos) << d.reason;
}

TEST_F(SharedMountpoint, NoSharedRootOrAMountpointAlreadyInItNeedsNothing) {
  fs::remove_all(root_);
  SharedDecision d = prepare();
  EXPECT_FALSE(d.use);
  EXPECT_TRUE(d.reason.empty());  // not WSL: nothing to tell the user

  fs::create_directory(root_);
  ::chmod(root_.c_str(), 01777);
  d = prepare_shared_mountpoint(root_ + "/mine", root_, ::getuid(), false);
  EXPECT_FALSE(d.use);
  EXPECT_TRUE(d.reason.empty());
}

TEST_F(SharedMountpoint, ReleaseOnlyUndoesItsOwnLink) {
  const SharedDecision d = prepare();
  ASSERT_TRUE(d.use) << d.reason;
  // The user pointed the path somewhere else meanwhile.
  fs::remove(link_);
  fs::create_directory_symlink(dir_ / "home", link_);
  release_shared_mountpoint(d.where);
  EXPECT_EQ(fs::read_symlink(link_), dir_ / "home");
}

}  // namespace
}  // namespace wsld::mount
