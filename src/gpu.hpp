#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <list>
#include <map>
#include <memory>
#include <vector>

namespace vw::gpu {

void check(VkResult result, const char* operation);

// Destroyed after everything made on it, wherever that ends up.
struct Device {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice handle = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memory{};

  Device() = default;
  ~Device();
  Device(const Device&) = delete;
  Device& operator=(const Device&) = delete;

  // The first of `wanted` with a usable memory type that has room.
  VkDeviceMemory allocate(const VkMemoryRequirements& requirements,
                          std::initializer_list<VkMemoryPropertyFlags> wanted, const void* next,
                          const char* what) const;
};

struct Buffer {
  std::shared_ptr<const Device> device;
  VkBuffer handle = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize size = 0;
  void* mapping = nullptr;

  Buffer() = default;
  ~Buffer();
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;
};

// Mapped for as long as it lives.
std::shared_ptr<Buffer> make_buffer(std::shared_ptr<const Device> device, VkDeviceSize size, VkBufferUsageFlags usage,
                                    std::initializer_list<VkMemoryPropertyFlags> wanted, const char* what);

struct Image {
  std::shared_ptr<const Device> device;
  VkImage handle = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;

  Image() = default;
  ~Image();
  Image(const Image&) = delete;
  Image& operator=(const Image&) = delete;
};

// `exported`: linear, in memory that can be shared as a DMA-BUF.
std::shared_ptr<Image> make_image(std::shared_ptr<const Device> device, std::uint32_t width, std::uint32_t height,
                                  VkFormat format, VkImageUsageFlags usage, bool exported, const char* what);

// Raster pixels kept in GPU buffers between frames, each uploaded once however
// often and wherever it is drawn. Pixels are known by the object holding them.
class PixelStore {
 public:
  struct Block {
    std::shared_ptr<Buffer> buffer;
    std::uint32_t words = 0;
    bool large = false;
    std::uint32_t used = 0;
    std::map<std::uint32_t, std::uint32_t> free;
  };
  struct Stored {
    const Block* block = nullptr;
    std::uint32_t offset = 0;
    std::uint64_t id = 0;
  };

  PixelStore(std::shared_ptr<const Device> device, VkDeviceSize largest_binding);
  ~PixelStore();

  // `frame`: the submission that will read it.
  Stored upload(const std::shared_ptr<const void>& owner, const void* data, std::size_t words, std::uint64_t frame);
  // Drops pixels nothing holds any more, then the least recently drawn ones
  // over the limit. Leaves what a submission after `completed` reads.
  void collect(std::uint64_t completed, std::size_t limit);
  void drop_empty_blocks(std::size_t keep);

 private:
  struct Key {
    std::weak_ptr<const void> owner;
    const void* data = nullptr;
    bool operator<(const Key& other) const {
      if (owner.owner_before(other.owner)) return true;
      if (other.owner.owner_before(owner)) return false;
      return std::less<const void*>{}(data, other.data);
    }
  };
  struct Entry {
    Block* block = nullptr;
    std::uint32_t offset = 0;
    std::uint32_t words = 0;
    std::uint64_t id = 0;
    std::uint64_t last_frame = 0;
    std::list<const Key*>::iterator recent;
  };
  using Entries = std::map<Key, Entry>;

  Block& place(std::uint32_t words, std::uint32_t& offset);
  Entries::iterator release(Entries::iterator entry);

  std::shared_ptr<const Device> device_;
  std::uint32_t largest_words_ = 0;
  std::uint32_t shared_words_ = 0;
  std::vector<std::unique_ptr<Block>> blocks_;
  Entries entries_;
  std::list<const Key*> recent_;
  std::uint64_t next_id_ = 1;
  std::size_t bytes_ = 0;
};

}  // namespace vw::gpu
