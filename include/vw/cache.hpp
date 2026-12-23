#pragma once

#include <cstddef>

namespace vw {

// Bytes of pixels each raster cache holds. A cache over its limit drops what
// was used longest ago; pixels a surface still shows are never dropped from
// fitted and canvas, so those can exceed their limit while on screen.
struct CacheSizes {
  // Rasterized text.
  std::size_t text = 32U << 20U;
  // Rasterized glyphs, shared by every text that contains them.
  std::size_t glyphs = 4U << 20U;
  // Decoded image files.
  std::size_t images = 64U << 20U;
  // Images cropped and scaled to the size they are drawn at.
  std::size_t fitted = 64U << 20U;
  // Canvas widgets; dropping one also drops its script's state.
  std::size_t canvas = 64U << 20U;
  // Text and image pixels kept in GPU buffers between frames.
  std::size_t gpu = 128U << 20U;
};

CacheSizes cache_limits();
// Takes effect the next time each cache is used. Callable from any thread.
void set_cache_limits(const CacheSizes& limits);
// What the caches hold now.
CacheSizes cache_usage();

}  // namespace vw
