#include "core/change_journal.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace wsld {
namespace {

using Paths = std::vector<std::string>;

TEST(ChangeJournal, AnUnknownTokenMeansEverything) {
  ChangeJournal j("aaaa");
  j.record("a.txt");
  for (const char* t : {"", "garbage", "wsldrive:", "wsldrive:aaaa", "wsldrive:aaaa:", "wsldrive:aaaa:x",
                        "wsldrive:aaaa:1x", "wsldrive:bbbb:0", "wsldrive:aaa:0", "wsldrive:aaaa:99"}) {
    const auto c = j.since(t, "");
    EXPECT_TRUE(c.everything) << t;
    EXPECT_TRUE(c.paths.empty()) << t;
    EXPECT_EQ(c.token, j.token());
  }
}

TEST(ChangeJournal, ReportsWhatChangedSinceAToken) {
  ChangeJournal j("aaaa");
  const std::string t0 = j.token();
  EXPECT_TRUE(j.since(t0, "").paths.empty());
  EXPECT_FALSE(j.since(t0, "").everything);

  j.record("src/a.c");
  j.record("docs", /*subtree=*/true);
  j.record("src/a.c");  // reported once
  const std::string t1 = j.token();
  EXPECT_NE(t1, t0);
  j.record("b.txt");

  const auto all = j.since(t0, "");
  EXPECT_FALSE(all.everything);
  EXPECT_EQ(all.paths, (Paths{"src/a.c", "docs/", "b.txt"}));
  EXPECT_EQ(all.token, j.token());
  EXPECT_EQ(j.since(t1, "").paths, (Paths{"b.txt"}));
  EXPECT_TRUE(j.since(j.token(), "").paths.empty());
}

TEST(ChangeJournal, FiltersToTheRepositoryAndMakesPathsRelativeToIt) {
  ChangeJournal j("aaaa");
  const std::string t0 = j.token();
  j.record("repo/src/a.c");
  j.record("repo2/x");       // a sibling whose name starts the same
  j.record("other/y");
  j.record("repo");          // the repository directory's own attributes
  j.record("repo/lib", true);
  j.record("");              // the mount root's own attributes
  const auto c = j.since(t0, "repo/");
  EXPECT_FALSE(c.everything);
  EXPECT_EQ(c.paths, (Paths{"src/a.c", "lib/"}));
  EXPECT_EQ(j.since(t0, "nested/deeper").paths, Paths{});
}

TEST(ChangeJournal, ASubtreeChangeAtOrAboveTheRepositoryIsEverything) {
  for (const char* above : {"", "work", "work/repo"}) {
    ChangeJournal j("aaaa");
    const std::string t0 = j.token();
    j.record("work/repo/a.c");
    j.record(above, /*subtree=*/true);
    const auto c = j.since(t0, "work/repo");
    EXPECT_TRUE(c.everything) << above;
    EXPECT_TRUE(c.paths.empty()) << above;
  }
  ChangeJournal j("aaaa");
  const std::string t0 = j.token();
  j.record("", true);
  EXPECT_TRUE(j.since(t0, "").everything);
}

TEST(ChangeJournal, ATokenOlderThanTheRingIsEverything) {
  ChangeJournal j("aaaa", /*capacity=*/3);
  const std::string t0 = j.token();
  j.record("1");
  const std::string t1 = j.token();
  j.record("2");
  j.record("3");
  EXPECT_EQ(j.since(t0, "").paths, (Paths{"1", "2", "3"}));  // exactly full
  j.record("4");                                              // "1" falls out
  EXPECT_TRUE(j.since(t0, "").everything);
  EXPECT_EQ(j.since(t1, "").paths, (Paths{"2", "3", "4"}));
}

TEST(ChangeJournal, RepeatedChangesToOnePathTakeOneSlot) {
  ChangeJournal j("aaaa", /*capacity=*/3);
  const std::string t0 = j.token();
  j.record("other");
  const std::string t1 = j.token();
  for (int i = 0; i < 1000; ++i) j.record("big.bin");  // a file written chunk by chunk
  const std::string t2 = j.token();
  j.record("big.bin");
  EXPECT_EQ(j.since(t0, "").paths, (Paths{"other", "big.bin"}));
  EXPECT_EQ(j.since(t1, "").paths, (Paths{"big.bin"}));
  EXPECT_EQ(j.since(t2, "").paths, (Paths{"big.bin"}));  // changed again after t2
  EXPECT_TRUE(j.since(j.token(), "").paths.empty());
}

TEST(ChangeJournal, AResetInvalidatesEveryEarlierToken) {
  ChangeJournal j("aaaa");
  const std::string t0 = j.token();
  j.record("a");
  const std::string t1 = j.token();
  j.reset();
  EXPECT_TRUE(j.since(t0, "").everything);
  EXPECT_TRUE(j.since(t1, "").everything);
  const std::string t2 = j.token();
  EXPECT_NE(t2, t1);
  EXPECT_FALSE(j.since(t2, "").everything);
  j.record("b");
  EXPECT_EQ(j.since(t2, "").paths, (Paths{"b"}));
}

TEST(ChangeJournal, AnotherInstanceNeverAcceptsTheToken) {
  ChangeJournal a("aaaa"), b("bbbb");
  a.record("x");
  b.record("x");
  EXPECT_TRUE(b.since(a.token(), "").everything);  // same sequence, different mount
}

}  // namespace
}  // namespace wsld
