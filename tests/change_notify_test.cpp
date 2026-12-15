#include "core/change_notify.hpp"

#include <gtest/gtest.h>

namespace na = wsld::notify_action;
using wsld::ChangeKind;
using wsld::NodeKind;
using wsld::notify_action_for;

TEST(ChangeNotify, CreateAndRemoveDistinguishFilesFromDirectories) {
  EXPECT_EQ(notify_action_for(ChangeKind::Created, NodeKind::File), na::kCreate);
  EXPECT_EQ(notify_action_for(ChangeKind::Created, NodeKind::Directory), na::kMkdir);
  EXPECT_EQ(notify_action_for(ChangeKind::Removed, NodeKind::File), na::kUnlink);
  EXPECT_EQ(notify_action_for(ChangeKind::Removed, NodeKind::Directory), na::kRmdir);
  // A symlink is listed as a file on the Windows side.
  EXPECT_EQ(notify_action_for(ChangeKind::Created, NodeKind::Symlink), na::kCreate);
}

TEST(ChangeNotify, RenameHalvesBecomeRemoveThenAdd) {
  EXPECT_EQ(notify_action_for(ChangeKind::MovedFrom, NodeKind::File), na::kUnlink);
  EXPECT_EQ(notify_action_for(ChangeKind::MovedTo, NodeKind::File), na::kCreate);
  EXPECT_EQ(notify_action_for(ChangeKind::MovedFrom, NodeKind::Directory), na::kRmdir);
  EXPECT_EQ(notify_action_for(ChangeKind::MovedTo, NodeKind::Directory), na::kMkdir);
}

TEST(ChangeNotify, ModificationReportsWriteAndSize) {
  EXPECT_EQ(notify_action_for(ChangeKind::Modified, NodeKind::File), na::kUtime | na::kTruncate);
  EXPECT_EQ(notify_action_for(ChangeKind::Unknown, NodeKind::File), na::kUtime | na::kTruncate);
  // A directory's listing change is reported through its children instead.
  EXPECT_EQ(notify_action_for(ChangeKind::Modified, NodeKind::Directory), na::kNone);
}

TEST(ChangeNotify, IsUsableAtCompileTime) {
  static_assert(notify_action_for(ChangeKind::Created, NodeKind::File) == na::kCreate);
  SUCCEED();
}
