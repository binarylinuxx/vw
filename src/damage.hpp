#pragma once

#include "vw/renderer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace vw {

class Digest {
 public:
  void add(std::uint32_t word) {
    a_ = std::rotl(a_ ^ word, 27) * 0x9E3779B185EBCA87ULL + 0x85EBCA77C2B2AE63ULL;
    b_ = std::rotl(b_ + word, 31) * 0xC2B2AE3D27D4EB4FULL + 0x165667B19E3779F9ULL;
  }
  void add(std::uint64_t value) {
    add(static_cast<std::uint32_t>(value));
    add(static_cast<std::uint32_t>(value >> 32U));
  }
  void add(float value) { add(std::bit_cast<std::uint32_t>(value)); }
  void add(std::span<const float> values) {
    add(static_cast<std::uint64_t>(values.size()));
    for (const float value : values) add(value);
  }
  void add(std::string_view text) {
    add(static_cast<std::uint64_t>(text.size()));
    for (const char c : text) add(static_cast<std::uint32_t>(static_cast<unsigned char>(c)));
  }
  std::array<std::uint64_t, 2> value() const { return {a_, b_}; }

 private:
  std::uint64_t a_ = 0x27D4EB2F165667C5ULL;
  std::uint64_t b_ = 0x9FB21C651E98DF25ULL;
};

// What a buffer shows: one item for each rectangle and raster, in draw order.
struct Contents {
  struct Item {
    std::array<std::uint64_t, 2> digest{};
    Box box;
  };
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::vector<Item> items;
  // Some shader samples what is under it, anywhere on the surface.
  bool backdrop = false;

  Box bounds() const { return {0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)}; }
};

// Boxes stay at least this far apart: a workgroup drawn for one never
// reaches into another.
inline constexpr std::int32_t damage_gap = 8;

// Where `after` can differ from `before`; empty when they look the same.
std::vector<Box> changed_boxes(const Contents& before, const Contents& after);

}  // namespace vw
