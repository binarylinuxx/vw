#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "vw/scene.hpp"

namespace vw {

struct Contents;

// Pixels from (x0, y0) up to, not including, (x1, y1).
struct Box {
  std::int32_t x0 = 0;
  std::int32_t y0 = 0;
  std::int32_t x1 = 0;
  std::int32_t y1 = 0;

  bool empty() const { return x0 >= x1 || y0 >= y1; }
  bool operator==(const Box&) const = default;
};

// A buffer the compositor can show, reused once it lets go of it.
struct FrameBuffer {
  FrameBuffer() = default;
  ~FrameBuffer();
  FrameBuffer(const FrameBuffer&) = delete;
  FrameBuffer& operator=(const FrameBuffer&) = delete;

  std::uint32_t width = 0;
  std::uint32_t height = 0;
  int fd = -1;
  std::uint32_t stride = 0;
  std::uint64_t modifier = 0;
  bool shared_memory = false;
  // DRM fourcc of the pixels: AB24, or AB30/AB48 for deeper scenes.
  std::uint32_t drm_format = 0x34324241U;
  // Between a commit and the compositor's wl_buffer.release.
  bool busy = false;

  std::shared_ptr<const Contents> contents;
  struct Storage;
  std::shared_ptr<Storage> storage;
};
using Frame = std::shared_ptr<FrameBuffer>;

// One surface's buffers.
class FrameChain;

class Renderer {
 public:
  Renderer();
  ~Renderer();
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  std::shared_ptr<FrameChain> make_chain() const;
  // Draws what changed since the buffer it picks was last drawn.
  Frame render(const Scene& scene, FrameChain& chain) const;
  // Marks the frame as the one being shown; returns where it differs from the
  // one shown before.
  static std::vector<Box> commit(FrameChain& chain, const Frame& frame);
  bool uses_shared_memory() const noexcept;

  // Surfaces that stopped drawing give back their spare buffers at trim_due().
  std::optional<std::chrono::steady_clock::time_point> trim_due() const;
  void trim(std::chrono::steady_clock::time_point now) const;

 private:
  struct State;
  State* state_;
};

}  // namespace vw
