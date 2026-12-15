#include "core/lx_metadata.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <vector>

using wsld::NodeKind;
namespace lx = wsld::lx;

TEST(LxMetadata, ModeValueCarriesTheFileType) {
  EXPECT_EQ(lx::mode_value(NodeKind::File, 0755), 0100755u);
  EXPECT_EQ(lx::mode_value(NodeKind::Directory, 0700), 040700u);
  EXPECT_EQ(lx::mode_value(NodeKind::Symlink, 0777), 0120777u);
  // Only the permission bits of the argument are used.
  EXPECT_EQ(lx::mode_value(NodeKind::File, 0170644), 0100644u);
}

TEST(LxMetadata, PermFromRejectsAMismatchedType) {
  EXPECT_EQ(lx::perm_from(0100755, NodeKind::File), 0755u);
  EXPECT_EQ(lx::perm_from(040700, NodeKind::Directory), 0700u);
  EXPECT_EQ(lx::perm_from(04755, NodeKind::File), 04755u);  // no type bits: accepted
  EXPECT_FALSE(lx::perm_from(040755, NodeKind::File).has_value());
  EXPECT_FALSE(lx::perm_from(0100644, NodeKind::Directory).has_value());
}

TEST(LxMetadata, EncodeMatchesTheNtLayout) {
  const auto b = lx::encode_u32_ea("$LXMOD", 0100755);
  ASSERT_EQ(b.size() % 4, 0u);
  ASSERT_GE(b.size(), 8u + 6 + 1 + 4);
  EXPECT_EQ(b[0], std::byte{0});  // NextEntryOffset = 0
  EXPECT_EQ(b[4], std::byte{0});  // Flags
  EXPECT_EQ(b[5], std::byte{6});  // EaNameLength
  EXPECT_EQ(b[6], std::byte{4});  // EaValueLength (LE)
  EXPECT_EQ(b[7], std::byte{0});
  EXPECT_EQ(static_cast<char>(b[8]), '$');
  EXPECT_EQ(b[8 + 6], std::byte{0});  // name terminator
  // 0100755 = 0x81ED, little-endian
  EXPECT_EQ(b[15], std::byte{0xED});
  EXPECT_EQ(b[16], std::byte{0x81});
  EXPECT_EQ(b[17], std::byte{0});
  EXPECT_EQ(b[18], std::byte{0});
}

TEST(LxMetadata, RoundTripsAndMatchesCaseInsensitively) {
  const auto b = lx::encode_u32_ea("$LXMOD", 0100600);
  EXPECT_EQ(lx::find_u32_ea(b, "$LXMOD"), 0100600u);
  EXPECT_EQ(lx::find_u32_ea(b, "$lxmod"), 0100600u);
  EXPECT_FALSE(lx::find_u32_ea(b, "$LXUID").has_value());
}

TEST(LxMetadata, WalksAChainOfEntries) {
  auto uid = lx::encode_u32_ea("$LXUID", 1000);
  const auto mod = lx::encode_u32_ea("$LXMOD", 0100755);
  // Link the first entry to the second.
  const auto off = static_cast<std::uint32_t>(uid.size());
  uid[0] = static_cast<std::byte>(off & 0xFF);
  uid[1] = static_cast<std::byte>((off >> 8) & 0xFF);
  std::vector<std::byte> chain = uid;
  chain.insert(chain.end(), mod.begin(), mod.end());
  EXPECT_EQ(lx::find_u32_ea(chain, "$LXUID"), 1000u);
  EXPECT_EQ(lx::find_u32_ea(chain, "$LXMOD"), 0100755u);
}

TEST(LxMetadata, NeverReadsPastATruncatedBuffer) {
  auto b = lx::encode_u32_ea("$LXMOD", 0100755);
  for (std::size_t n = 0; n < b.size(); ++n) {
    const std::span<const std::byte> cut(b.data(), n);
    // Any result is acceptable except reading out of bounds (ASan/UBSan would
    // flag it); a cut inside the value must not produce a value.
    if (n < 8 + 6 + 1 + 4) {
      EXPECT_FALSE(lx::find_u32_ea(cut, "$LXMOD").has_value()) << n;
    }
  }
  // A chain whose NextEntryOffset points past the end stops cleanly.
  b[0] = std::byte{0xFF};
  EXPECT_EQ(lx::find_u32_ea(b, "$LXMOD"), 0100755u);
  EXPECT_FALSE(lx::find_u32_ea(b, "$LXUID").has_value());
}

TEST(LxMetadata, RejectsAValueOfTheWrongWidth) {
  auto b = lx::encode_u32_ea("$LXMOD", 1);
  b[6] = std::byte{2};  // claim a 2-byte value
  EXPECT_FALSE(lx::find_u32_ea(b, "$LXMOD").has_value());
}
