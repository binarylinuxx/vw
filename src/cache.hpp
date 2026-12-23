#pragma once

#include "vw/cache.hpp"

#include <atomic>

namespace vw::detail {

struct CacheCounter {
  std::atomic<std::size_t> limit;
  std::atomic<std::size_t> used{0};
};

struct CacheCounters {
  CacheCounter text{CacheSizes{}.text};
  CacheCounter glyphs{CacheSizes{}.glyphs};
  CacheCounter images{CacheSizes{}.images};
  CacheCounter fitted{CacheSizes{}.fitted};
  CacheCounter canvas{CacheSizes{}.canvas};
  CacheCounter gpu{CacheSizes{}.gpu};
};

CacheCounters& cache_counters();

}  // namespace vw::detail
