#include "core/lx_metadata.hpp"

#include <cstring>

namespace wsld::lx {

namespace {

constexpr std::size_t kHeader = 8;  // NextEntryOffset(4) Flags(1) NameLength(1) ValueLength(2)

std::uint32_t load_u32(const std::byte* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint16_t load_u16(const std::byte* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8));
}

bool iequal(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    char x = a[i];
    char y = b[i];
    if (x >= 'a' && x <= 'z') x = static_cast<char>(x - 'a' + 'A');
    if (y >= 'a' && y <= 'z') y = static_cast<char>(y - 'a' + 'A');
    if (x != y) return false;
  }
  return true;
}

}  // namespace

std::vector<std::byte> encode_u32_ea(std::string_view name, std::uint32_t value) {
  // Entries are ULONG-aligned; a single entry only needs its own size rounded.
  const std::size_t raw = kHeader + name.size() + 1 + 4;
  std::vector<std::byte> out((raw + 3) & ~std::size_t{3}, std::byte{0});
  // NextEntryOffset = 0 (last entry), Flags = 0.
  out[5] = static_cast<std::byte>(name.size());
  out[6] = std::byte{4};  // EaValueLength, little-endian
  std::memcpy(out.data() + kHeader, name.data(), name.size());
  std::byte* v = out.data() + kHeader + name.size() + 1;
  for (int i = 0; i < 4; ++i) v[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
  return out;
}

std::optional<std::uint32_t> find_u32_ea(std::span<const std::byte> buf, std::string_view name) noexcept {
  std::size_t pos = 0;
  while (pos + kHeader <= buf.size()) {
    const std::byte* e = buf.data() + pos;
    const std::uint32_t next = load_u32(e);
    const std::size_t name_len = static_cast<std::size_t>(e[5]);
    const std::size_t value_len = load_u16(e + 6);
    const std::size_t end = pos + kHeader + name_len + 1 + value_len;
    if (end > buf.size()) return std::nullopt;  // truncated or corrupt chain
    const std::string_view entry_name(reinterpret_cast<const char*>(e + kHeader), name_len);
    if (iequal(entry_name, name)) {
      if (value_len != 4) return std::nullopt;
      return load_u32(e + kHeader + name_len + 1);
    }
    if (next == 0) return std::nullopt;
    pos += next;
  }
  return std::nullopt;
}

}  // namespace wsld::lx
