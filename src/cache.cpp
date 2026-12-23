#include "cache.hpp"

namespace vw {

detail::CacheCounters& detail::cache_counters() {
  static CacheCounters counters;
  return counters;
}

CacheSizes cache_limits() {
  const auto& c = detail::cache_counters();
  return {c.text.limit, c.glyphs.limit, c.images.limit, c.fitted.limit, c.canvas.limit, c.gpu.limit};
}

void set_cache_limits(const CacheSizes& limits) {
  auto& c = detail::cache_counters();
  c.text.limit = limits.text;
  c.glyphs.limit = limits.glyphs;
  c.images.limit = limits.images;
  c.fitted.limit = limits.fitted;
  c.canvas.limit = limits.canvas;
  c.gpu.limit = limits.gpu;
}

CacheSizes cache_usage() {
  const auto& c = detail::cache_counters();
  return {c.text.used, c.glyphs.used, c.images.used, c.fitted.used, c.canvas.used, c.gpu.used};
}

}  // namespace vw
