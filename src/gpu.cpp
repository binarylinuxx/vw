#include "gpu.hpp"

#include "cache.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace vw::gpu {

void check(VkResult result, const char* operation) {
  if (result != VK_SUCCESS)
    throw std::runtime_error(std::string(operation) + " failed (Vulkan error " + std::to_string(result) + ")");
}

Device::~Device() {
  if (handle != VK_NULL_HANDLE) vkDestroyDevice(handle, nullptr);
  if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
}

VkDeviceMemory Device::allocate(const VkMemoryRequirements& requirements,
                                std::initializer_list<VkMemoryPropertyFlags> wanted, const void* next,
                                const char* what) const {
  VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
  for (const VkMemoryPropertyFlags flags : wanted) {
    for (std::uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
      if ((requirements.memoryTypeBits & (1U << index)) == 0U ||
          (memory.memoryTypes[index].propertyFlags & flags) != flags)
        continue;
      const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, next, requirements.size, index};
      VkDeviceMemory allocated = VK_NULL_HANDLE;
      result = vkAllocateMemory(handle, &info, nullptr, &allocated);
      if (result == VK_SUCCESS) return allocated;
    }
  }
  check(result, (std::string("vkAllocateMemory(") + what + ")").c_str());
  return VK_NULL_HANDLE;
}

Buffer::~Buffer() {
  if (handle != VK_NULL_HANDLE) vkDestroyBuffer(device->handle, handle, nullptr);
  if (memory != VK_NULL_HANDLE) vkFreeMemory(device->handle, memory, nullptr);
}

std::shared_ptr<Buffer> make_buffer(std::shared_ptr<const Device> device, VkDeviceSize size, VkBufferUsageFlags usage,
                                    std::initializer_list<VkMemoryPropertyFlags> wanted, const char* what) {
  auto buffer = std::make_shared<Buffer>();
  buffer->device = std::move(device);
  buffer->size = size;
  const VkDevice handle = buffer->device->handle;
  const VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, usage,
                                VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  check(vkCreateBuffer(handle, &info, nullptr, &buffer->handle), "vkCreateBuffer");
  VkMemoryRequirements requirements{};
  vkGetBufferMemoryRequirements(handle, buffer->handle, &requirements);
  buffer->memory = buffer->device->allocate(requirements, wanted, nullptr, what);
  check(vkBindBufferMemory(handle, buffer->handle, buffer->memory, 0), "vkBindBufferMemory");
  check(vkMapMemory(handle, buffer->memory, 0, VK_WHOLE_SIZE, 0, &buffer->mapping), "vkMapMemory");
  return buffer;
}

Image::~Image() {
  if (view != VK_NULL_HANDLE) vkDestroyImageView(device->handle, view, nullptr);
  if (handle != VK_NULL_HANDLE) vkDestroyImage(device->handle, handle, nullptr);
  if (memory != VK_NULL_HANDLE) vkFreeMemory(device->handle, memory, nullptr);
}

std::shared_ptr<Image> make_image(std::shared_ptr<const Device> device, std::uint32_t width, std::uint32_t height,
                                  VkFormat format, VkImageUsageFlags usage, bool exported, const char* what) {
  auto image = std::make_shared<Image>();
  image->device = std::move(device);
  image->width = width;
  image->height = height;
  image->format = format;
  const VkDevice handle = image->device->handle;

  constexpr std::uint64_t linear = 0;
  const VkImageDrmFormatModifierListCreateInfoEXT modifiers{
      VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, nullptr, 1, &linear};
  const VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifiers,
                                                 VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
  const VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, exported ? &external : nullptr, 0,
      VK_IMAGE_TYPE_2D, format, {width, height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
      exported ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_OPTIMAL, usage,
      VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
  check(vkCreateImage(handle, &info, nullptr, &image->handle), "vkCreateImage");
  VkMemoryRequirements requirements{};
  vkGetImageMemoryRequirements(handle, image->handle, &requirements);
  const VkExportMemoryAllocateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr,
                                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
  image->memory = image->device->allocate(requirements, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT},
                                          exported ? &export_info : nullptr, what);
  check(vkBindImageMemory(handle, image->handle, image->memory, 0), "vkBindImageMemory");
  const VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, image->handle,
      VK_IMAGE_VIEW_TYPE_2D, format, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  check(vkCreateImageView(handle, &view, nullptr, &image->view), "vkCreateImageView");
  return image;
}

PixelStore::PixelStore(std::shared_ptr<const Device> device, VkDeviceSize largest_binding)
    : device_(std::move(device)) {
  constexpr VkDeviceSize shared_bytes = VkDeviceSize{8} << 20U;
  constexpr VkDeviceSize most = std::numeric_limits<std::uint32_t>::max();
  largest_words_ = static_cast<std::uint32_t>(std::min(largest_binding, most) / 4);
  shared_words_ = static_cast<std::uint32_t>(std::min<VkDeviceSize>(shared_bytes / 4, largest_words_));
}

PixelStore::~PixelStore() { detail::cache_counters().gpu.used -= bytes_; }

PixelStore::Stored PixelStore::upload(const std::shared_ptr<const void>& owner, const void* data, std::size_t words,
                                      std::uint64_t frame) {
  Key key{owner, data};
  if (const auto found = entries_.find(key); found != entries_.end()) {
    Entry& entry = found->second;
    entry.last_frame = frame;
    recent_.splice(recent_.end(), recent_, entry.recent);
    return {entry.block, entry.offset, entry.id};
  }
  if (words == 0 || words > largest_words_)
    throw std::runtime_error("image is too large for the GPU's storage buffers");
  Entry entry;
  entry.words = static_cast<std::uint32_t>(words);
  entry.block = &place(entry.words, entry.offset);
  entry.id = next_id_++;
  entry.last_frame = frame;
  std::memcpy(static_cast<std::uint32_t*>(entry.block->buffer->mapping) + entry.offset, data, words * 4);
  const auto added = entries_.emplace(std::move(key), entry).first;
  added->second.recent = recent_.insert(recent_.end(), &added->first);
  bytes_ += words * 4;
  detail::cache_counters().gpu.used += words * 4;
  return {entry.block, entry.offset, entry.id};
}

PixelStore::Block& PixelStore::place(std::uint32_t words, std::uint32_t& offset) {
  const bool large = words > shared_words_ / 2;
  Block* best = nullptr;
  std::uint32_t best_size = 0;
  for (const auto& block : blocks_) {
    if (block->large != large || (large && block->words / 2 > words)) continue;
    for (const auto& [at, size] : block->free) {
      if (size < words || (best != nullptr && size >= best_size)) continue;
      best = block.get();
      best_size = size;
      offset = at;
    }
  }
  if (best == nullptr) {
    auto block = std::make_unique<Block>();
    block->words = large ? words : shared_words_;
    block->large = large;
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    block->buffer = make_buffer(device_, VkDeviceSize{block->words} * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                {host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, host}, "raster");
    block->free.emplace(0, block->words);
    best = block.get();
    best_size = block->words;
    offset = 0;
    blocks_.push_back(std::move(block));
  }
  best->free.erase(offset);
  if (best_size > words) best->free.emplace(offset + words, best_size - words);
  best->used += words;
  return *best;
}

PixelStore::Entries::iterator PixelStore::release(Entries::iterator found) {
  const Entry& entry = found->second;
  Block& block = *entry.block;
  std::uint32_t offset = entry.offset;
  std::uint32_t size = entry.words;
  block.used -= size;
  bytes_ -= std::size_t{size} * 4;
  detail::cache_counters().gpu.used -= std::size_t{size} * 4;
  auto next = block.free.lower_bound(offset);
  if (next != block.free.end() && next->first == offset + size) {
    size += next->second;
    next = block.free.erase(next);
  }
  if (next != block.free.begin()) {
    const auto previous = std::prev(next);
    if (previous->first + previous->second == offset) {
      offset = previous->first;
      size += previous->second;
      block.free.erase(previous);
    }
  }
  block.free.emplace(offset, size);
  recent_.erase(entry.recent);
  return entries_.erase(found);
}

void PixelStore::collect(std::uint64_t completed, std::size_t limit) {
  for (auto entry = entries_.begin(); entry != entries_.end();)
    entry = entry->first.owner.expired() && entry->second.last_frame <= completed ? release(entry) : std::next(entry);
  for (auto oldest = recent_.begin(); bytes_ > limit && oldest != recent_.end();) {
    const auto found = entries_.find(**oldest);
    ++oldest;
    if (found->second.last_frame <= completed) release(found);
  }
  drop_empty_blocks(2);
}

void PixelStore::drop_empty_blocks(std::size_t keep) {
  std::erase_if(blocks_, [&](const auto& block) {
    if (block->used != 0) return false;
    if (keep == 0) return true;
    --keep;
    return false;
  });
}

}  // namespace vw::gpu
