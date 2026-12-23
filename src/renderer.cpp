#include "vw/renderer.hpp"
#include "vw/text.hpp"
#include "cache.hpp"
#include "damage.hpp"
#include "dmabuf_device.hpp"
#include "gpu.hpp"

#include <cerrno>
#include <charconv>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#endif

#include <vulkan/vulkan.h>

#include <array>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
#include <sys/mman.h>
#endif
#include <stdexcept>
#include <span>
#include <string>
#include <vector>
#include <unordered_map>
#include <unistd.h>

#include "vws.hpp"
#include "embed/clear_vws.hpp"
#include "embed/raster_vws.hpp"
#include "embed/rounded_rect_vws.hpp"

namespace vw {
namespace {

std::span<const std::uint8_t> builtin_shader(std::string_view name) {
  if (name == "rounded_rect") return rounded_rect_vws;
  if (name == "raster") return raster_vws;
  if (name == "clear") return clear_vws;
  return {};
}

using gpu::check;

constexpr std::array<const char*, 4> dmabuf_extensions{
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};

bool supports_linear_export(VkPhysicalDevice device) {
  constexpr std::uint64_t linear = 0;
  const VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
      nullptr, linear, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  const VkPhysicalDeviceExternalImageFormatInfo external{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      &modifier, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
  const VkPhysicalDeviceImageFormatInfo2 image{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external,
      VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0};
  VkExternalImageFormatProperties caps{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
                                        nullptr, {}};
  VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &caps, {}};
  return vkGetPhysicalDeviceImageFormatProperties2(device, &image, &properties) == VK_SUCCESS &&
      (caps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT);
}

struct DeviceChoice {
  VkPhysicalDevice device;
  std::uint32_t queue;
  VkPhysicalDeviceProperties properties;
  bool compositor_match;
};

DeviceChoice choose_device(std::span<const VkPhysicalDevice> devices) {
  const char* configured = std::getenv("VW_DEVICE");
  const std::string_view requested = configured ? configured : "";
  std::size_t requested_index = 0;
  const auto [end, index_error] = std::from_chars(
      requested.data(), requested.data() + requested.size(), requested_index);
  const bool by_index = !requested.empty() &&
      index_error == std::errc{} && end == requested.data() + requested.size();
  const auto preferred = requested.empty() ? detail::compositor_drm_device() : std::nullopt;
  std::optional<DeviceChoice> best;
  int best_rank = -1;
  std::size_t matches = 0;
  for (std::size_t i = 0; i < devices.size(); ++i) {
    const auto device = devices[i];
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    if (!requested.empty() && (by_index ? i != requested_index
        : std::string_view(properties.deviceName).find(requested) == std::string_view::npos)) continue;

    const bool cpu = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
#if !defined(VW_ENABLE_SOFTWARE_FALLBACK)
    if (cpu) continue;
#endif
    std::uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    std::uint32_t queue = 0;
    for (; queue < count; ++queue)
      if (families[queue].queueCount && (families[queue].queueFlags & VK_QUEUE_COMPUTE_BIT)) break;
    if (queue == count) continue;

    bool same = false;
    if (!cpu) {
      std::uint32_t count_extensions = 0;
      if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count_extensions, nullptr) != VK_SUCCESS)
        continue;
      std::vector<VkExtensionProperties> extensions(count_extensions);
      if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count_extensions, extensions.data()) != VK_SUCCESS)
        continue;
      extensions.resize(count_extensions);
      const auto has = [&](std::string_view name) {
        return std::ranges::any_of(extensions, [&](const auto& ext) { return name == ext.extensionName; });
      };
      if (!std::ranges::all_of(dmabuf_extensions, has) || !supports_linear_export(device)) continue;
      if (preferred && has(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
        VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
                                             nullptr, 0, 0, 0, 0, 0, 0};
        VkPhysicalDeviceProperties2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm, {}};
        vkGetPhysicalDeviceProperties2(device, &queried);
        // Feedback may name either the primary node or render node.
        const auto node_matches = [&](bool present, std::int64_t major_id, std::int64_t minor_id) {
          return present && major_id >= 0 && minor_id >= 0 &&
              *preferred == makedev(static_cast<unsigned>(major_id), static_cast<unsigned>(minor_id));
        };
        same = node_matches(drm.hasPrimary, drm.primaryMajor, drm.primaryMinor) ||
               node_matches(drm.hasRender, drm.renderMajor, drm.renderMinor);
      }
    }
    ++matches;
    const int rank = cpu ? 0 : (same ? 2 : 1);
    if (rank > best_rank) {
      best.emplace(DeviceChoice{device, queue, properties, same});
      best_rank = rank;
    }
  }
  if (!by_index && !requested.empty() && matches > 1)
    throw std::runtime_error("VW_DEVICE matches multiple Vulkan devices; use a zero-based index");
  if (best) return *best;
  if (!requested.empty())
    throw std::runtime_error("VW_DEVICE did not select a usable Vulkan device");
  throw std::runtime_error("no Vulkan device can export a linear DMA-BUF; "
                           "software Vulkan requires a build with VW_ENABLE_SOFTWARE_FALLBACK");
}

struct LoadedShader {
  std::vector<std::uint32_t> spirv;
  std::uint16_t flags = 0;
};

// A .vws file, or plain SPIR-V for compatibility. Plain SPIR-V says nothing
// about what it reads, so it is assumed to read everything.
LoadedShader load_shader(std::span<const std::uint8_t> bytes, const std::string& origin) {
  if (vws::is_vws(bytes)) {
    try {
      vws::Shader shader = vws::decode(bytes);
      return {std::move(shader.spirv), shader.flags};
    } catch (const std::exception& error) {
      throw std::runtime_error(origin + ": " + error.what());
    }
  }
  if (vws::is_spirv(bytes)) {
    LoadedShader shader{std::vector<std::uint32_t>(bytes.size() / 4),
                        static_cast<std::uint16_t>(vws::reads_backdrop | vws::reads_data)};
    std::memcpy(shader.spirv.data(), bytes.data(), bytes.size());
    return shader;
  }
  throw std::runtime_error(origin + ": not a .vws or SPIR-V shader (compile it with vw-shaderc)");
}

LoadedShader load_shader_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("could not open shader " + path.string());
  const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  return load_shader(bytes, path.string());
}

// The embedded copy, unless VW_SHADER_DIR holds a newer one to try out.
LoadedShader load_builtin(std::string_view name) {
  if (const char* directory = std::getenv("VW_SHADER_DIR"); directory != nullptr && *directory != '\0') {
    const auto path = std::filesystem::path(directory) / (std::string(name) + ".vws");
    std::error_code error;
    if (std::filesystem::exists(path, error)) return load_shader_file(path);
  }
  const std::span<const std::uint8_t> embedded = builtin_shader(name);
  if (embedded.empty()) throw std::runtime_error("vw was built without its " + std::string(name) + " shader");
  return load_shader(embedded, "built-in " + std::string(name));
}

// The Vulkan and DRM formats for a colour depth.
VkFormat vulkan_format(ColorDepth depth) {
  switch (depth) {
    case ColorDepth::bits10: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case ColorDepth::bits16: return VK_FORMAT_R16G16B16A16_UNORM;
    default: return VK_FORMAT_R8G8B8A8_UNORM;
  }
}

std::uint32_t drm_format(ColorDepth depth) {
  switch (depth) {
    case ColorDepth::bits10: return 0x30334241U;  // AB30
    case ColorDepth::bits16: return 0x38344241U;  // AB48
    default: return 0x34324241U;                  // AB24
  }
}

// Shaders declare their storage images rgba8. For a deeper target the
// SPIR-V is retargeted: every Rgba8 image format becomes Rgb10A2 or Rgba16,
// which needs the StorageImageExtendedFormats capability.
std::vector<std::uint32_t> retarget(std::vector<std::uint32_t> code, ColorDepth depth) {
  if (depth == ColorDepth::bits8 || code.size() < 5) return code;
  constexpr std::uint32_t op_capability = 17, op_type_image = 25;
  constexpr std::uint32_t format_rgba8 = 4, format_rgba16 = 10, format_rgb10a2 = 11;
  constexpr std::uint32_t extended_formats = 49;
  const std::uint32_t format = depth == ColorDepth::bits10 ? format_rgb10a2 : format_rgba16;
  bool patched = false, declared = false;
  for (std::size_t i = 5; i < code.size();) {
    const std::uint32_t count = code[i] >> 16U;
    const std::uint32_t opcode = code[i] & 0xFFFFU;
    if (count == 0 || i + count > code.size()) break;
    if (opcode == op_capability && count >= 2 && code[i + 1] == extended_formats) declared = true;
    if (opcode == op_type_image && count >= 9 && code[i + 8] == format_rgba8) {
      code[i + 8] = format;
      patched = true;
    }
    i += count;
  }
  if (patched && !declared) code.insert(code.begin() + 5, {2U << 16U | op_capability, extended_formats});
  return code;
}

std::size_t depth_index(ColorDepth depth) { return static_cast<std::size_t>(depth); }

// Where compiled GLSL is kept between runs: $XDG_CACHE_HOME/vw/shaders.
std::filesystem::path shader_cache_directory() {
  if (const char* cache = std::getenv("XDG_CACHE_HOME"); cache != nullptr && *cache != '\0')
    return std::filesystem::path(cache) / "vw/shaders";
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0')
    return std::filesystem::path(home) / ".cache/vw/shaders";
  return std::filesystem::temp_directory_path() / "vw-shaders";
}

// A .vws or SPIR-V file as it is; GLSL source compiled through vw-shaderc's
// code, reusing the cached .vws while it is newer than the source.
LoadedShader load_or_compile(const std::string& path, std::filesystem::file_time_type modified) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("could not open shader " + path);
  const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  if (!vws::is_glsl(bytes)) return load_shader(bytes, path);

  const std::string absolute = std::filesystem::absolute(path).string();
  const std::filesystem::path cached =
      shader_cache_directory() / std::format("{:016x}.vws", std::hash<std::string>{}(absolute));
  std::error_code error;
  const auto cached_time = std::filesystem::last_write_time(cached, error);
  if (!error && cached_time >= modified) {
    try {
      return load_shader_file(cached);
    } catch (const std::exception&) {
      // A torn or stale cache entry: compile again below.
    }
  }
  const vws::Shader shader = vws::compile(path);
  std::filesystem::create_directories(cached.parent_path(), error);
  if (!error) {
    const auto encoded = vws::encode(shader);
    const std::filesystem::path temporary = cached.string() + std::format(".{}.tmp", getpid());
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
    output.close();
    if (output) std::filesystem::rename(temporary, cached, error);
    else std::filesystem::remove(temporary, error);
  }
  return {shader.spirv, shader.flags};
}

// Seconds since vw started drawing: vw_time() in shaders.
float shader_time() {
  static const auto start = std::chrono::steady_clock::now();
  return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
}

// Named images a rectangle's shader passes can have (shader.glsl's vw_targets).
constexpr std::uint32_t pass_images = 8;

// A pass image's size: the rectangle grown by its padding on every side.
std::array<std::uint32_t, 2> pass_extent(const Rectangle& rectangle) {
  const float padding = std::ceil(rectangle.target_padding);
  return {static_cast<std::uint32_t>(std::ceil(rectangle.width) + padding * 2),
          static_cast<std::uint32_t>(std::ceil(rectangle.height) + padding * 2)};
}

// Whether a rectangle's passes use named images.
bool uses_pass_images(const Rectangle& rectangle) {
  return std::ranges::any_of(rectangle.shader_passes,
                             [](const ShaderPass& pass) { return !pass.output.empty() || !pass.inputs.empty(); });
}

// Its image names, in order of first use: their indices in vw_targets.
std::vector<std::string> pass_image_names(const Rectangle& rectangle) {
  std::vector<std::string> names;
  const auto note = [&](const std::string& name) {
    if (!name.empty() && std::ranges::find(names, name) == names.end()) names.push_back(name);
  };
  for (const ShaderPass& pass : rectangle.shader_passes) {
    for (const std::string& input : pass.inputs) note(input);
    note(pass.output);
  }
  return names;
}

struct PushConstants {
  std::array<float, 4> bounds;
  std::array<float, 4> params;
  std::array<float, 4> color;
  std::array<float, 4> color2;
  std::array<float, 4> border_color;
  std::array<float, 4> clip;
  std::array<float, 4> clip_params;
  std::array<float, 4> shader_params;
};

struct RasterPushConstants {
  std::array<float, 4> bounds;
  std::array<float, 4> source_info;
  std::array<float, 4> tint;
  std::array<float, 4> clip;
  std::array<float, 4> params;
  std::array<float, 4> effect;
  std::array<float, 4> colorize;
  std::array<float, 4> source;
};
static_assert(sizeof(RasterPushConstants) <= sizeof(PushConstants), "raster constants outgrow the push range");

}  // namespace

struct FrameBuffer::Storage {
  std::shared_ptr<gpu::Image> image;
  std::uint32_t* mapping = nullptr;
  std::size_t mapped_bytes = 0;

  ~Storage() {
#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
    if (mapping != nullptr) munmap(mapping, mapped_bytes);
#endif
  }
};

struct Renderer::State {
  std::shared_ptr<gpu::Device> gpu = std::make_shared<gpu::Device>();
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  bool shared_memory = false;
  VkQueue queue = VK_NULL_HANDLE;
  std::uint32_t queue_family = 0;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkDescriptorSetLayout descriptor_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  // Built-in pipelines for each colour depth, made on first use.
  std::array<VkPipeline, 3> pipelines{};
  std::array<VkPipeline, 3> raster_pipelines{};
  std::array<VkPipeline, 3> clear_pipelines{};
  // Replaced by a newer version of their file; a frame may still use them.
  std::vector<VkPipeline> retired;
  bool extended_formats = false;
  std::array<bool, 3> accepted_depths{true, false, false};
  struct ShaderPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::filesystem::file_time_type modified;
    std::uint16_t flags = 0;
    // Tells versions of a file apart; 0 for the plain rectangle.
    std::uint64_t revision = 0;
    // False for the plain rectangle pipeline standing in for a broken shader.
    bool owned = true;
  };
  std::array<std::unordered_map<std::string, ShaderPipeline>, 3> custom_pipelines;
  std::uint64_t next_revision = 1;

  struct Submission {
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore finished = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    std::size_t descriptor_room = 0;
    std::shared_ptr<gpu::Buffer> data;
    // What it draws with, kept until the GPU is done.
    std::vector<std::shared_ptr<const void>> keep;
    std::uint64_t serial = 0;
    bool pending = false;
  };
  static constexpr std::size_t most_submissions = 8;
  std::vector<std::unique_ptr<Submission>> submissions;
  std::uint64_t submitted = 0;
  // The compositor waits for the GPU through the DMA-BUF's own fence.
  bool implicit_sync = false;
  // The compositor's wl_buffer.release and DMA-BUF fences can be trusted.
  bool reuse_frames = true;
  VkDeviceSize largest_binding = 0;
  std::unique_ptr<gpu::PixelStore> pixels;
  std::shared_ptr<gpu::Buffer> readback;
  std::array<std::shared_ptr<gpu::Image>, pass_images + 1> pass_image;
  std::vector<std::weak_ptr<FrameChain>> chains;

  VkPipeline make_pipeline(const std::vector<std::uint32_t>& spirv, ColorDepth depth, VkPipelineCreateFlags flags = 0) {
    const std::vector<std::uint32_t> code = retarget(spirv, depth);
    const VkShaderModuleCreateInfo shader_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        nullptr, 0, code.size() * sizeof(std::uint32_t), code.data()};
    VkShaderModule shader = VK_NULL_HANDLE;
    check(vkCreateShaderModule(device, &shader_info, nullptr, &shader), "vkCreateShaderModule");
    const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader, "main", nullptr};
    const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        nullptr, flags, stage, pipeline_layout, VK_NULL_HANDLE, 0};
    VkPipeline created = VK_NULL_HANDLE;
    const VkResult result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
    vkDestroyShaderModule(device, shader, nullptr);
    check(result, "vkCreateComputePipelines");
    return created;
  }

  VkPipeline builtin(std::array<VkPipeline, 3>& built, std::string_view name, ColorDepth depth) {
    VkPipeline& slot = built[depth_index(depth)];
    if (slot == VK_NULL_HANDLE)
      slot = make_pipeline(load_builtin(name).spirv, depth, VK_PIPELINE_CREATE_DISPATCH_BASE_BIT);
    return slot;
  }
  VkPipeline rectangle_builtin(ColorDepth depth) { return builtin(pipelines, "rounded_rect", depth); }
  VkPipeline raster_builtin(ColorDepth depth) { return builtin(raster_pipelines, "raster", depth); }
  VkPipeline clear_builtin(ColorDepth depth) { return builtin(clear_pipelines, "clear", depth); }

  // Whether this GPU can draw into and export the depth's format.
  void require(ColorDepth depth) {
    if (accepted_depths[depth_index(depth)]) return;
    const char* name = depth == ColorDepth::bits10 ? "10-bit" : "16-bit";
    if (!extended_formats)
      throw std::runtime_error(std::string("the GPU cannot draw ") + name +
                               " surfaces (no shaderStorageImageExtendedFormats)");
    VkDrmFormatModifierPropertiesListEXT modifiers{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
                                                   nullptr, 0, nullptr};
    VkFormatProperties2 properties{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &modifiers, {}};
    vkGetPhysicalDeviceFormatProperties2(physical_device, vulkan_format(depth), &properties);
    std::vector<VkDrmFormatModifierPropertiesEXT> list(modifiers.drmFormatModifierCount);
    modifiers.pDrmFormatModifierProperties = list.data();
    vkGetPhysicalDeviceFormatProperties2(physical_device, vulkan_format(depth), &properties);
    for (const auto& entry : list)
      if (entry.drmFormatModifier == 0 && (entry.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0) {
        accepted_depths[depth_index(depth)] = true;
        return;
      }
    throw std::runtime_error(std::string("the GPU cannot write ") + name + " images it can share with the compositor");
  }

  // A custom shader's pipeline and what it reads; rebuilt when the file
  // changes. GLSL source is compiled on first use. A shader that does not
  // load is reported once per version of the file and drawn as a plain
  // rectangle, so a typo while editing does not take the surface down.
  ShaderPipeline rectangle_pipeline(const std::string& path, ColorDepth depth) {
    if (path.empty()) return {rectangle_builtin(depth), {}, 0, 0, false};
    auto& custom = custom_pipelines[depth_index(depth)];
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    const auto found = custom.find(path);
    if (found != custom.end() && (error || found->second.modified == modified))
      return found->second;
    LoadedShader loaded;
    try {
      if (error) throw std::runtime_error("could not open shader " + path);
      loaded = load_or_compile(path, modified);
    } catch (const std::exception& failure) {
      std::cerr << "vw: " << failure.what() << '\n';
      if (found != custom.end() && found->second.owned)
        retired.push_back(found->second.pipeline);
      custom[path] = ShaderPipeline{rectangle_builtin(depth), modified, 0, 0, false};
      return custom[path];
    }
    const VkPipeline created = make_pipeline(loaded.spirv, depth);
    if (found != custom.end() && found->second.owned)
      retired.push_back(found->second.pipeline);
    custom[path] = ShaderPipeline{created, modified, loaded.flags, next_revision++, true};
    return custom[path];
  }

  void destroy_retired() {
    if (retired.empty()) return;
    vkDeviceWaitIdle(device);
    for (VkPipeline old : std::exchange(retired, {})) vkDestroyPipeline(device, old, nullptr);
  }

  // The last submission that is done, with every one before it.
  std::uint64_t completed() const {
    std::uint64_t oldest = submitted + 1;
    for (const auto& submission : submissions)
      if (submission->pending) oldest = std::min(oldest, submission->serial);
    return oldest - 1;
  }

  void reclaim() {
    for (const auto& submission : submissions) {
      if (!submission->pending || vkGetFenceStatus(device, submission->fence) != VK_SUCCESS) continue;
      submission->pending = false;
      submission->keep.clear();
    }
  }

  Submission& begin() {
    reclaim();
    for (const auto& submission : submissions)
      if (!submission->pending) return *submission;
    if (submissions.size() >= most_submissions) {
      Submission& oldest = **std::ranges::min_element(submissions, {}, [](const auto& entry) { return entry->serial; });
      check(vkWaitForFences(device, 1, &oldest.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
      reclaim();
      return oldest;
    }
    Submission& added = *submissions.emplace_back(std::make_unique<Submission>());
    const VkCommandBufferAllocateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                                   command_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    const VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    const VkExportSemaphoreCreateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr,
                                                  VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    const VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &export_info, 0};
    try {
      check(vkAllocateCommandBuffers(device, &command_info, &added.command), "vkAllocateCommandBuffers");
      check(vkCreateFence(device, &fence_info, nullptr, &added.fence), "vkCreateFence");
      if (implicit_sync)
        check(vkCreateSemaphore(device, &semaphore_info, nullptr, &added.finished), "vkCreateSemaphore");
    } catch (...) {
      destroy(added);
      submissions.pop_back();
      throw;
    }
    return added;
  }

  void destroy(Submission& submission) {
    if (submission.command != VK_NULL_HANDLE) vkFreeCommandBuffers(device, command_pool, 1, &submission.command);
    if (submission.fence != VK_NULL_HANDLE) vkDestroyFence(device, submission.fence, nullptr);
    if (submission.finished != VK_NULL_HANDLE) vkDestroySemaphore(device, submission.finished, nullptr);
    if (submission.descriptors != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, submission.descriptors, nullptr);
  }

  std::vector<VkDescriptorSet> descriptor_sets(Submission& submission, std::size_t count) {
    if (submission.descriptor_room < count) {
      if (submission.descriptors != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, submission.descriptors, nullptr);
      submission.descriptors = VK_NULL_HANDLE;
      submission.descriptor_room = 0;
      const auto room = static_cast<std::uint32_t>(std::bit_ceil(std::max<std::size_t>(count, 4)));
      const std::array<VkDescriptorPoolSize, 2> sizes{{
          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, room * (pass_images + 3)}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, room * 2}}};
      const VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, room,
                                            sizes.size(), sizes.data()};
      check(vkCreateDescriptorPool(device, &info, nullptr, &submission.descriptors), "vkCreateDescriptorPool");
      submission.descriptor_room = room;
    } else {
      check(vkResetDescriptorPool(device, submission.descriptors, 0), "vkResetDescriptorPool");
    }
    const std::vector<VkDescriptorSetLayout> layouts(count, descriptor_layout);
    const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
        submission.descriptors, static_cast<std::uint32_t>(count), layouts.data()};
    std::vector<VkDescriptorSet> sets(count);
    check(vkAllocateDescriptorSets(device, &info, sets.data()), "vkAllocateDescriptorSets");
    return sets;
  }

  // Returns once the frame may be shown: at once when the DMA-BUF carries the
  // fence, otherwise when the GPU is done with it.
  void submit(Submission& submission, int frame_fd) {
    check(vkResetFences(device, 1, &submission.fence), "vkResetFences");
    const bool signal = implicit_sync && submission.finished != VK_NULL_HANDLE;
    const VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &submission.command,
                            signal ? 1U : 0U, signal ? &submission.finished : nullptr};
    check(vkQueueSubmit(queue, 1, &info, submission.fence), "vkQueueSubmit");
    submission.serial = ++submitted;
    submission.pending = true;
    if (signal && attach_fence(submission.finished, frame_fd)) return;
    check(vkWaitForFences(device, 1, &submission.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
  }

  bool attach_fence(VkSemaphore finished, int frame_fd) {
    const auto get_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR"));
    const VkSemaphoreGetFdInfoKHR info{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, finished,
                                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    int fence = -1;
    bool attached = get_fd != nullptr && get_fd(device, &info, &fence) == VK_SUCCESS;
    if (attached && fence >= 0) {
      dma_buf_import_sync_file request{DMA_BUF_SYNC_WRITE, fence};
      int result = 0;
      do result = ioctl(frame_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &request);
      while (result != 0 && (errno == EINTR || errno == EAGAIN));
      attached = result == 0;
      close(fence);
    }
    if (!attached) {
      implicit_sync = false;
      std::cerr << "vw: DMA-BUF fences are unavailable; waiting for each frame instead\n";
    }
    return attached;
  }

  bool fit_pass_images(std::uint32_t width, std::uint32_t height) {
    if (pass_image.back() && pass_image.back()->width >= width && pass_image.back()->height >= height) return false;
    if (pass_image.back()) {
      width = std::max(width, pass_image.back()->width);
      height = std::max(height, pass_image.back()->height);
    }
    std::array<std::shared_ptr<gpu::Image>, pass_images + 1> made;
    for (auto& image : made)
      image = gpu::make_image(gpu, width, height, VK_FORMAT_R32G32B32A32_SFLOAT,
                              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT, false, "pass");
    pass_image = std::move(made);
    return true;
  }

  Frame make_frame(std::uint32_t width, std::uint32_t height, ColorDepth depth) const {
    auto frame = std::make_shared<FrameBuffer>();
    frame->storage = std::make_shared<FrameBuffer::Storage>();
    frame->width = width;
    frame->height = height;
    frame->drm_format = drm_format(depth);
    frame->shared_memory = shared_memory;
#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
    if (shared_memory) {
      frame->stride = width * 4;
      const std::size_t bytes = std::size_t{frame->stride} * height;
      frame->fd = memfd_create("vw-frame", MFD_CLOEXEC);
      if (frame->fd < 0 || ftruncate(frame->fd, static_cast<off_t>(bytes)) != 0)
        throw std::runtime_error("could not allocate wl_shm frame");
      void* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, frame->fd, 0);
      if (mapping == MAP_FAILED) throw std::runtime_error("could not map wl_shm frame");
      frame->storage->mapping = static_cast<std::uint32_t*>(mapping);
      frame->storage->mapped_bytes = bytes;
      return frame;
    }
#endif
    const auto get_modifier = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    const auto get_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
    if (get_modifier == nullptr || get_fd == nullptr)
      throw std::runtime_error("Vulkan DMA-BUF export functions are unavailable");
    const auto image = gpu::make_image(gpu, width, height, vulkan_format(depth),
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true, "frame");
    frame->storage->image = image;
    VkImageDrmFormatModifierPropertiesEXT modifier{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT, nullptr, 0};
    check(get_modifier(device, image->handle, &modifier), "vkGetImageDrmFormatModifierPropertiesEXT");
    const VkImageSubresource subresource{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(device, image->handle, &subresource, &layout);
    const VkMemoryGetFdInfoKHR fd_info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, image->memory,
                                       VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    check(get_fd(device, &fd_info, &frame->fd), "vkGetMemoryFdKHR");
    frame->stride = static_cast<std::uint32_t>(layout.rowPitch);
    frame->modifier = modifier.drmFormatModifier;
    return frame;
  }

  // VW_SYNC: "implicit" leaves waiting for the GPU to the DMA-BUF's fence,
  // "fence" waits here. Unset, NVIDIA's own driver, which has no such fences,
  // gets "fence" and a new buffer for every frame.
  void choose_sync(bool exports_sync_files) {
    const char* configured = std::getenv("VW_SYNC");
    const std::string_view wanted = configured != nullptr ? configured : "";
    if (!wanted.empty() && wanted != "implicit" && wanted != "fence")
      throw std::runtime_error("VW_SYNC must be implicit or fence");
    if (shared_memory) return;
    VkPhysicalDeviceDriverProperties driver{};
    driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver, {}};
    if (has_extension(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME)) vkGetPhysicalDeviceProperties2(physical_device, &properties);
    reuse_frames = wanted == "implicit" || driver.driverID != VK_DRIVER_ID_NVIDIA_PROPRIETARY;
    implicit_sync = exports_sync_files && reuse_frames && wanted != "fence";
  }

  bool has_extension(std::string_view name) const {
    std::uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> extensions(count);
    if (vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, extensions.data()) != VK_SUCCESS)
      return false;
    extensions.resize(count);
    return std::ranges::any_of(extensions, [&](const auto& extension) { return name == extension.extensionName; });
  }

  bool can_export_sync_files() const {
    if (shared_memory || !has_extension(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) return false;
    const VkPhysicalDeviceExternalSemaphoreInfo info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
                                                     nullptr, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VkExternalSemaphoreProperties properties{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES, nullptr, 0, 0, 0};
    vkGetPhysicalDeviceExternalSemaphoreProperties(physical_device, &info, &properties);
    return (properties.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
  }

  State() {
    const VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "vw", 1,
                                        "vw", 1, VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0,
                                              &application, 0, nullptr, 0, nullptr};
    check(vkCreateInstance(&instance_info, nullptr, &gpu->instance), "vkCreateInstance");
    const VkInstance instance = gpu->instance;

    std::uint32_t physical_count = 0;
    check(vkEnumeratePhysicalDevices(instance, &physical_count, nullptr),
          "vkEnumeratePhysicalDevices");
    if (physical_count == 0) throw std::runtime_error("no Vulkan device found");
    std::vector<VkPhysicalDevice> physical_devices(physical_count);
    check(vkEnumeratePhysicalDevices(instance, &physical_count, physical_devices.data()),
          "vkEnumeratePhysicalDevices");
    physical_devices.resize(physical_count);
    const auto chosen = choose_device(physical_devices);
    physical_device = chosen.device;
    queue_family = chosen.queue;
    std::cerr << "vw: Vulkan device: " << chosen.properties.deviceName
              << (chosen.compositor_match ? " (compositor DRM match)" : "") << '\n';
    if (physical_device == VK_NULL_HANDLE) throw std::runtime_error("no Vulkan compute queue found");

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical_device, &properties);
    largest_binding = properties.limits.maxStorageBufferRange;
#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
    shared_memory = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    if (shared_memory)
      std::cerr << "vw: " << properties.deviceName << " (wl_shm presentation)\n";
#endif

    constexpr float priority = 1.0F;
    const VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr,
                                              0, queue_family, 1, &priority};
    std::vector<const char*> extensions;
    if (!shared_memory) extensions.assign(dmabuf_extensions.begin(), dmabuf_extensions.end());
    const bool exports_sync_files = can_export_sync_files();
    if (exports_sync_files) extensions.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    choose_sync(exports_sync_files);
    // Deeper surfaces write rgb10_a2 and rgba16 storage images.
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physical_device, &supported);
    VkPhysicalDeviceFeatures enabled{};
    enabled.shaderStorageImageExtendedFormats = supported.shaderStorageImageExtendedFormats;
    extended_formats = supported.shaderStorageImageExtendedFormats == VK_TRUE;
    const VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1,
                                          &queue_info, 0, nullptr,
                                          static_cast<std::uint32_t>(extensions.size()), extensions.data(), &enabled};
    check(vkCreateDevice(physical_device, &device_info, nullptr, &gpu->handle), "vkCreateDevice");
    device = gpu->handle;
    gpu->physical = physical_device;
    vkGetPhysicalDeviceMemoryProperties(physical_device, &gpu->memory);
    pixels = std::make_unique<gpu::PixelStore>(gpu, largest_binding);
    vkGetDeviceQueue(device, queue_family, 0, &queue);

    const VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                             VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                             queue_family};
    check(vkCreateCommandPool(device, &pool_info, nullptr, &command_pool),
          "vkCreateCommandPool");

    // 3 and 4: shader passes' named images, and the one a pass writes.
    // 5: text and image pixels, for the raster shader.
    const std::array<VkDescriptorSetLayoutBinding, 6> bindings{{
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, pass_images, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}}};
    const VkDescriptorSetLayoutCreateInfo descriptor_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, bindings.size(),
        bindings.data()};
    check(vkCreateDescriptorSetLayout(device, &descriptor_info, nullptr, &descriptor_layout),
          "vkCreateDescriptorSetLayout");

    const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                         sizeof(PushConstants)};
    const VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                  nullptr, 0, 1, &descriptor_layout, 1,
                                                  &push_range};
    check(vkCreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout),
          "vkCreatePipelineLayout");

    rectangle_builtin(ColorDepth::bits8);
    raster_builtin(ColorDepth::bits8);
  }

  ~State() {
    if (device != VK_NULL_HANDLE) vkDeviceWaitIdle(device);
    for (const auto& submission : submissions) destroy(*submission);
    submissions.clear();
    for (VkPipeline old : retired) vkDestroyPipeline(device, old, nullptr);
    for (const auto& custom : custom_pipelines)
      for (const auto& [path, entry] : custom)
        if (entry.owned) vkDestroyPipeline(device, entry.pipeline, nullptr);
    for (VkPipeline built : pipelines)
      if (built != VK_NULL_HANDLE) vkDestroyPipeline(device, built, nullptr);
    for (VkPipeline built : raster_pipelines)
      if (built != VK_NULL_HANDLE) vkDestroyPipeline(device, built, nullptr);
    for (VkPipeline built : clear_pipelines)
      if (built != VK_NULL_HANDLE) vkDestroyPipeline(device, built, nullptr);
    if (pipeline_layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    if (descriptor_layout != VK_NULL_HANDLE)
      vkDestroyDescriptorSetLayout(device, descriptor_layout, nullptr);
    if (command_pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, command_pool, nullptr);
  }
};

Renderer::Renderer() : state_(new State) {}
Renderer::~Renderer() { delete state_; }

bool Renderer::uses_shared_memory() const noexcept { return state_->shared_memory; }

FrameBuffer::~FrameBuffer() {
  if (fd >= 0) close(fd);
}

class FrameChain {
 public:
  std::vector<Frame> frames;
  // The one drawn last, and the one the compositor shows.
  Frame newest;
  Frame current;
  // Partial frames are drawn here, then copied where they changed.
  std::shared_ptr<gpu::Image> scratch;
  std::shared_ptr<gpu::Image> backdrop;
  std::chrono::steady_clock::time_point drawn_at{};
  bool trimmed = true;
};

namespace {

constexpr std::size_t most_frames = 4;
constexpr std::chrono::seconds trim_after{2};

// Whether everything the GPU does with a DMA-BUF, in any process, is done.
bool idle(int fd) {
  pollfd state{fd, POLLOUT, 0};
  return poll(&state, 1, 0) == 1 && (state.revents & POLLOUT) != 0;
}

std::int32_t pixel(float value) { return static_cast<std::int32_t>(std::clamp(value, -1.0e6F, 1.0e6F)); }

Box box_at(float x, float y, float width, float height) {
  const std::int32_t left = pixel(std::floor(x)), top = pixel(std::floor(y));
  return {left, top, left + pixel(std::ceil(width)), top + pixel(std::ceil(height))};
}

Box common(const Box& a, const Box& b) {
  return {std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1)};
}

// What a clip lets through, its soft edge included; everything without one.
Box clip_box(const std::array<float, 4>& clip, const Box& surface) {
  if (!(clip[2] > 0.0F) || !(clip[3] > 0.0F)) return surface;
  return {pixel(std::floor(clip[0])) - 1, pixel(std::floor(clip[1])) - 1, pixel(std::ceil(clip[0] + clip[2])) + 1,
          pixel(std::ceil(clip[1] + clip[3])) + 1};
}

template <typename Constants>
void digest_words(Digest& digest, const Constants& constants) {
  for (const std::uint32_t word : std::bit_cast<std::array<std::uint32_t, sizeof(Constants) / 4>>(constants))
    digest.add(word);
}

struct Step {
  VkPipeline pipeline = VK_NULL_HANDLE;
  bool reads_backdrop = false;
  // Draws exactly the rectangle's pixels, so any part of it can be drawn.
  bool builtin = false;
  std::ptrdiff_t pass = -1;
  int output = -1;
};

struct RectanglePlan {
  std::vector<Step> steps;
  std::vector<std::string> images;
  PushConstants constants{};
  Box whole;
  std::size_t item = 0;
  std::vector<std::size_t> rasters;
};

struct RasterPlan {
  gpu::PixelStore::Stored pixels;
  RasterPushConstants constants{};
  Box whole;
  std::size_t item = 0;
};

}  // namespace

std::shared_ptr<FrameChain> Renderer::make_chain() const {
  auto chain = std::make_shared<FrameChain>();
  std::erase_if(state_->chains, [](const auto& known) { return known.expired(); });
  state_->chains.push_back(chain);
  return chain;
}

Frame Renderer::render(const Scene& scene, FrameChain& chain) const {
  State& state = *state_;
  const VkDevice device = state.device;
  const ColorDepth depth = state.shared_memory ? ColorDepth::bits8 : scene.color_depth;
  const std::uint64_t frame_bytes = std::uint64_t(scene.width) * scene.height * 4;
  if (state.shared_memory && (frame_bytes == 0 || frame_bytes > std::numeric_limits<std::int32_t>::max()))
    throw std::runtime_error("wl_shm frame exceeds supported size");
  state.require(depth);
  state.reclaim();
  state.destroy_retired();
  state.pixels->collect(state.completed(), detail::cache_counters().gpu.limit);
  chain.drawn_at = std::chrono::steady_clock::now();
  chain.trimmed = false;

  const VkFormat format = vulkan_format(depth);
  const VkPipeline raster_pipeline = state.raster_builtin(depth);
  const float time = shader_time();
  const std::uint64_t serial = state.submitted + 1;

  // What every rectangle and raster draws, and where.
  auto contents = std::make_shared<Contents>();
  contents->width = scene.width;
  contents->height = scene.height;
  contents->items.reserve(scene.rectangles.size() + scene.rasters.size());
  const Box surface = contents->bounds();
  std::vector<RectanglePlan> plans(scene.rectangles.size());
  std::vector<RasterPlan> raster_plans(scene.rasters.size());
  for (std::size_t index = 0; index < scene.rasters.size(); ++index)
    plans.at(scene.rasters[index].carrier).rasters.push_back(index);

  const auto plan_rectangle = [&](const Rectangle& rectangle, RectanglePlan& plan, Contents::Item& item) {
    const auto shader = state.rectangle_pipeline(rectangle.shader, depth);
    const bool custom = shader.owned || !rectangle.shader_passes.empty();
    plan.whole = box_at(rectangle.x, rectangle.y, rectangle.width, rectangle.height);
    if (custom) {
      const std::int32_t padding = pixel(std::ceil(rectangle.target_padding));
      item.box = common(surface, {plan.whole.x0 - padding, plan.whole.y0 - padding, plan.whole.x1 + padding,
                                  plan.whole.y1 + padding});
    } else {
      item.box = common(common(surface, plan.whole), clip_box(rectangle.clip, surface));
    }
    if (item.box.empty()) {
      item.box = {};
      return;
    }
    if (uses_pass_images(rectangle)) plan.images = pass_image_names(rectangle);
    std::uint16_t flags = shader.flags;
    Digest digest;
    digest.add(shader.revision);
    plan.steps.push_back({shader.pipeline, (shader.flags & vws::reads_backdrop) != 0, !shader.owned, -1, -1});
    for (std::size_t pass = 0; pass < rectangle.shader_passes.size(); ++pass) {
      const ShaderPass& wanted = rectangle.shader_passes[pass];
      const auto loaded = state.rectangle_pipeline(wanted.shader, depth);
      // A pass that failed to load is left out rather than filling again.
      if (!loaded.owned) continue;
      const int image = wanted.output.empty()
          ? -1 : static_cast<int>(std::ranges::find(plan.images, wanted.output) - plan.images.begin());
      plan.steps.push_back({loaded.pipeline, (loaded.flags & vws::reads_backdrop) != 0, false,
                            static_cast<std::ptrdiff_t>(pass), image});
      flags |= loaded.flags;
      digest.add(loaded.revision);
      digest.add(std::span<const float>(wanted.params));
      digest.add(std::span<const float>(wanted.data));
      digest.add(std::string_view(wanted.output));
      digest.add(static_cast<std::uint64_t>(wanted.inputs.size()));
      for (const std::string& input : wanted.inputs) digest.add(std::string_view(input));
    }
    contents->backdrop = contents->backdrop || (flags & vws::reads_backdrop) != 0;

    std::array<float, 4> shader_params = rectangle.shader_params;
    if (rectangle.shader.empty())
      for (std::size_t corner = 0; corner < 4; ++corner)
        shader_params[corner] = rectangle.corner_radii[corner] < 0.0F ? rectangle.radius : rectangle.corner_radii[corner];
    plan.constants = {{rectangle.x, rectangle.y, rectangle.width, rectangle.height},
                      {rectangle.radius, rectangle.border_width, static_cast<float>(rectangle.gradient),
                       rectangle.exact_coverage ? 1.0F : 0.0F},
                      rectangle.color, rectangle.color2, rectangle.border_color, rectangle.clip,
                      {rectangle.clip_radius, 0.0F, static_cast<float>(rectangle.shader_data.size()), 0.0F},
                      shader_params};
    digest_words(digest, plan.constants);
    digest.add(rectangle.target_padding);
    if (!rectangle.shader.empty()) digest.add(std::span<const float>(rectangle.shader_data));
    if ((flags & vws::animated) != 0) digest.add(time);
    plan.constants.clip_params[3] = time;
    item.digest = digest.value();
  };

  const auto plan_raster = [&](const Raster& raster, const Rectangle& carrier, RasterPlan& plan,
                               Contents::Item& item) {
    // Text between pixels uses its copy rasterized at that offset.
    float x = carrier.x, y = carrier.y;
    int quarter_x = 0, quarter_y = 0;
    if (raster.shifted) {
      const auto place = [](float& value) {
        const float whole = std::floor(value);
        const int quarter = static_cast<int>(std::lround((value - whole) * 4.0F));
        value = quarter == 4 ? whole + 1.0F : whole;
        return quarter == 4 ? 0 : quarter;
      };
      quarter_x = place(x);
      quarter_y = place(y);
    } else if (raster.pixel_snap) {
      x = std::round(x);
      y = std::round(y);
    }
    plan.whole = box_at(x, y, carrier.width, carrier.height);
    item.box = common(common(surface, plan.whole), clip_box(carrier.clip, surface));
    const bool deep = raster.rgba16 && !raster.shifted;
    const Pixels pixels = quarter_x != 0 || quarter_y != 0 ? shifted_text(*raster.shifted, quarter_x, quarter_y)
                                                           : raster.rgba;
    if (item.box.empty() || (deep ? raster.rgba16->empty() : !pixels || pixels->empty())) {
      item.box = {};
      return;
    }
    plan.pixels = deep ? state.pixels->upload(raster.rgba16, raster.rgba16->data(), raster.rgba16->size() * 2, serial)
                       : state.pixels->upload(pixels, pixels->data(), pixels->size(), serial);
    plan.constants = {
        {x, y, carrier.width, carrier.height},
        {0.0F, static_cast<float>(raster.width), static_cast<float>(raster.height), raster.use_tint ? 1.0F : 0.0F},
        carrier.color, carrier.clip,
        {carrier.radius, carrier.clip_radius, carrier.color[3], deep ? 2.0F : raster.alpha_mask ? 1.0F : 0.0F},
        {raster.effect.saturation, raster.effect.hue_rotate * 3.14159265F / 180.0F, raster.effect.colorize_amount,
         static_cast<float>(raster.mask.size() / 2)},
        {raster.effect.colorize[0], raster.effect.colorize[1], raster.effect.colorize[2], 0.0F},
        raster.source};
    Digest digest;
    digest.add(plan.pixels.id);
    digest_words(digest, plan.constants);
    digest.add(std::span<const float>(raster.mask));
    item.digest = digest.value();
    // Buffer offsets travel as their bits: floats would round past 2^24.
    plan.constants.source_info[0] = std::bit_cast<float>(plan.pixels.offset);
  };

  for (std::size_t index = 0; index < scene.rectangles.size(); ++index) {
    const Rectangle& rectangle = scene.rectangles[index];
    RectanglePlan& plan = plans[index];
    plan.item = contents->items.size();
    contents->items.emplace_back();
    if (rectangle.visible) plan_rectangle(rectangle, plan, contents->items.back());
    // Text and images draw right after the rectangle that carries them, which
    // is usually invisible itself, so a later panel covers earlier text.
    for (const std::size_t raster : plan.rasters) {
      raster_plans[raster].item = contents->items.size();
      contents->items.emplace_back();
      if (rectangle.raster_visible)
        plan_raster(scene.rasters[raster], rectangle, raster_plans[raster], contents->items.back());
    }
  }

  const auto fits = [&](const Frame& frame) {
    return frame->width == scene.width && frame->height == scene.height && frame->drm_format == drm_format(depth);
  };
  if (chain.newest && fits(chain.newest) && changed_boxes(*chain.newest->contents, *contents).empty())
    return chain.newest;

  // A buffer the compositor and the GPU are done with, best the latest one.
  std::erase_if(chain.frames, [&](const Frame& frame) {
    return frame != chain.current && !frame->busy && (!fits(frame) || !state.reuse_frames);
  });
  Frame frame;
  std::vector<Box> damage{surface};
  for (auto candidate = chain.frames.rbegin(); candidate != chain.frames.rend(); ++candidate) {
    if (*candidate == chain.current || (*candidate)->busy || !fits(*candidate) || !state.reuse_frames ||
        (!state.shared_memory && !idle((*candidate)->fd)))
      continue;
    frame = *candidate;
    chain.frames.erase(std::next(candidate).base());
    break;
  }
  if (frame) {
    damage = changed_boxes(*frame->contents, *contents);
    if (damage.empty()) {
      chain.frames.push_back(frame);
      chain.newest = frame;
      return frame;
    }
    if (chain.newest == frame) chain.newest.reset();
  } else {
    frame = state.make_frame(scene.width, scene.height, depth);
  }
  std::int64_t damaged = 0;
  for (const Box& box : damage) damaged += std::int64_t{box.x1 - box.x0} * (box.y1 - box.y0);
  const bool whole = damaged * 4 > std::int64_t{surface.x1} * surface.y1 * 3;
  if (whole) damage.assign(1, surface);
  const bool direct = whole && !state.shared_memory;

  const auto touched = [&](std::size_t item) {
    const Box& box = contents->items[item].box;
    return std::ranges::any_of(damage, [&](const Box& changed) { return !common(changed, box).empty(); });
  };

  constexpr VkImageUsageFlags drawn_usage =
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  const auto surface_image = [&](std::shared_ptr<gpu::Image>& image, const char* what) {
    if (!image || image->width != scene.width || image->height != scene.height || image->format != format)
      image = gpu::make_image(state.gpu, scene.width, scene.height, format, drawn_usage, false, what);
  };
  if (!direct) surface_image(chain.scratch, "scratch");
  if (contents->backdrop) surface_image(chain.backdrop, "backdrop");
  const std::shared_ptr<gpu::Image> target = direct ? frame->storage->image : chain.scratch;

  // The named images are shared by every rectangle in turn: as large as
  // the largest needs.
  bool uses_passes = false;
  std::array<std::uint32_t, 2> pass_size{1, 1};
  for (std::size_t index = 0; index < plans.size(); ++index) {
    if (plans[index].images.empty() || !touched(plans[index].item)) continue;
    uses_passes = true;
    const auto extent = pass_extent(scene.rectangles[index]);
    pass_size = {std::max(pass_size[0], extent[0]), std::max(pass_size[1], extent[1])};
  }
  const bool new_pass_images = state.fit_pass_images(pass_size[0], pass_size[1]);
  const auto& pass_image = state.pass_image;

  // Shader data, pass geometry and image masks, in one buffer.
  std::vector<std::uint32_t> words;
  const auto append = [&words](std::span<const float> values) {
    const auto offset = static_cast<std::uint32_t>(words.size());
    for (const float value : values) words.push_back(std::bit_cast<std::uint32_t>(value));
    return offset;
  };
  std::vector<std::vector<std::uint32_t>> pass_offsets(plans.size());
  for (std::size_t index = 0; index < plans.size(); ++index) {
    RectanglePlan& plan = plans[index];
    if (plan.steps.empty() || !touched(plan.item)) continue;
    const Rectangle& rectangle = scene.rectangles[index];
    if (!rectangle.shader.empty() && !rectangle.shader_data.empty())
      plan.constants.clip_params[1] = static_cast<float>(append(rectangle.shader_data));
    for (const ShaderPass& pass : rectangle.shader_passes) {
      pass_offsets[index].push_back(append(pass.data));
      if (plan.images.empty()) continue;
      // After its data: padding, image size, input count, input images
      // (shader.glsl's vw_pass_word).
      const auto extent = pass_extent(rectangle);
      append(std::array{std::ceil(rectangle.target_padding), static_cast<float>(extent[0]),
                        static_cast<float>(extent[1]), static_cast<float>(pass.inputs.size())});
      for (const std::string& input : pass.inputs)
        append(std::array{static_cast<float>(std::ranges::find(plan.images, input) - plan.images.begin())});
    }
  }
  for (std::size_t index = 0; index < scene.rasters.size(); ++index)
    if (!scene.rasters[index].mask.empty())
      raster_plans[index].constants.colorize[3] = std::bit_cast<float>(append(scene.rasters[index].mask));
  if (words.empty()) words.push_back(0);

  State::Submission& submission = state.begin();
  const VkCommandBuffer command = submission.command;
  const VkDeviceSize data_bytes = words.size() * sizeof(std::uint32_t);
  if (data_bytes > state.largest_binding) throw std::runtime_error("shader data is too large for the GPU");
  constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  if (!submission.data || submission.data->size < data_bytes)
    submission.data = gpu::make_buffer(state.gpu, std::bit_ceil(std::max<VkDeviceSize>(data_bytes, 4096)),
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, {host}, "shader data");
  std::memcpy(submission.data->mapping, words.data(), data_bytes);

  // One descriptor set for each block of raster pixels, and one without.
  std::vector<const gpu::PixelStore::Block*> blocks{nullptr};
  for (const RasterPlan& plan : raster_plans)
    if (plan.pixels.block != nullptr && touched(plan.item) && std::ranges::find(blocks, plan.pixels.block) == blocks.end())
      blocks.push_back(plan.pixels.block);
  const std::vector<VkDescriptorSet> sets = state.descriptor_sets(submission, blocks.size());
  const VkImageView backdrop_view = contents->backdrop ? chain.backdrop->view : target->view;
  for (std::size_t index = 0; index < sets.size(); ++index) {
    const VkDescriptorImageInfo target_info{VK_NULL_HANDLE, target->view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo backdrop_info{VK_NULL_HANDLE, backdrop_view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkDescriptorImageInfo, pass_images> pass_info{};
    for (std::size_t image = 0; image < pass_images; ++image)
      pass_info[image] = {VK_NULL_HANDLE, pass_image[image]->view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo output_info{VK_NULL_HANDLE, pass_image[pass_images]->view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo data_info{submission.data->handle, 0, data_bytes};
    const VkDescriptorBufferInfo pixel_info{
        blocks[index] == nullptr ? submission.data->handle : blocks[index]->buffer->handle, 0,
        blocks[index] == nullptr ? data_bytes : VkDeviceSize{blocks[index]->words} * 4};
    const auto images = [&](std::uint32_t binding, std::uint32_t count, const VkDescriptorImageInfo* info) {
      return VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[index], binding, 0, count,
                                  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, info, nullptr, nullptr};
    };
    const auto buffer = [&](std::uint32_t binding, const VkDescriptorBufferInfo* info) {
      return VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[index], binding, 0, 1,
                                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, info, nullptr};
    };
    const std::array writes{images(0, 1, &target_info),   buffer(1, &data_info),
                            images(2, 1, &backdrop_info), images(3, pass_images, pass_info.data()),
                            images(4, 1, &output_info),   buffer(5, &pixel_info)};
    vkUpdateDescriptorSets(device, writes.size(), writes.data(), 0, nullptr);
  }

  const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                       VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
  gpu::check(vkBeginCommandBuffer(command, &begin), "vkBeginCommandBuffer");

  struct Use {
    VkPipelineStageFlags stage;
    VkAccessFlags access;
    VkImageLayout layout;
  };
  // Images are shared by consecutive frames: a first use waits for the last.
  constexpr Use undefined{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
  constexpr Use shader{VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_IMAGE_LAYOUT_GENERAL};
  constexpr Use copied_from{VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
  constexpr Use copied_to{VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL};
  const auto barrier = [command](const gpu::Image& image, const Use& before, const Use& after,
                                 std::uint32_t from = VK_QUEUE_FAMILY_IGNORED,
                                 std::uint32_t to = VK_QUEUE_FAMILY_IGNORED) {
    const VkImageMemoryBarrier info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, before.access, after.access,
        before.layout, after.layout, from, to, image.handle, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(command, before.stage, after.stage, 0, 0, nullptr, 0, nullptr, 1, &info);
  };
  const auto clear = [command](const gpu::Image& image) {
    const VkClearColorValue transparent{{0.0F, 0.0F, 0.0F, 0.0F}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(command, image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &range);
  };
  const auto region = [](const Box& box) {
    const VkOffset3D offset{box.x0, box.y0, 0};
    return VkImageCopy{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, offset, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, offset,
                       {static_cast<std::uint32_t>(box.x1 - box.x0), static_cast<std::uint32_t>(box.y1 - box.y0), 1}};
  };
  const auto copy = [command](const gpu::Image& from, const gpu::Image& to, std::span<const VkImageCopy> regions) {
    vkCmdCopyImage(command, from.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.handle,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<std::uint32_t>(regions.size()), regions.data());
  };
  const auto push = [&](const auto& constants) {
    vkCmdPushConstants(command, state.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
  };
  const auto bind = [&](const gpu::PixelStore::Block* block) {
    const auto set = static_cast<std::size_t>(std::ranges::find(blocks, block) - blocks.begin());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipeline_layout, 0, 1, &sets[set], 0,
                            nullptr);
  };
  const auto groups = [](std::int32_t pixels) { return static_cast<std::uint32_t>((pixels + 7) / 8); };
  // The workgroups of `whole` that reach the damaged parts of `box`.
  const auto dispatch_damaged = [&](const Box& all, const Box& box) {
    for (const Box& changed : damage) {
      const Box part = common(changed, box);
      if (part.empty()) continue;
      const auto left = static_cast<std::uint32_t>((part.x0 - all.x0) / 8);
      const auto top = static_cast<std::uint32_t>((part.y0 - all.y0) / 8);
      vkCmdDispatchBase(command, left, top, 0, groups(part.x1 - all.x0) - left, groups(part.y1 - all.y0) - top, 1);
    }
  };

  bind(nullptr);
  if (whole) {
    barrier(*target, undefined, copied_to);
    clear(*target);
    barrier(*target, copied_to, shader);
  } else {
    barrier(*target, undefined, shader);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, state.clear_builtin(depth));
    for (const Box& box : damage) {
      push(box);
      vkCmdDispatch(command, groups(box.x1 - box.x0), groups(box.y1 - box.y0), 1);
    }
    barrier(*target, shader, shader);
  }
  if (uses_passes || new_pass_images)
    for (const auto& image : pass_image) {
      barrier(*image, undefined, copied_to);
      clear(*image);
      barrier(*image, copied_to, shader);
    }

  bool backdrop_ready = false;
  for (std::size_t index = 0; index < plans.size(); ++index) {
    const RectanglePlan& plan = plans[index];
    const Rectangle& rectangle = scene.rectangles[index];
    if (!plan.steps.empty() && touched(plan.item)) {
      for (const Step& step : plan.steps) {
        if (step.reads_backdrop) {
          barrier(*target, shader, copied_from);
          barrier(*chain.backdrop, backdrop_ready ? shader : undefined, copied_to);
          copy(*target, *chain.backdrop, std::array{region(surface)});
          barrier(*target, copied_from, shader);
          barrier(*chain.backdrop, copied_to, shader);
          backdrop_ready = true;
        }
        PushConstants constants = plan.constants;
        if (step.pass >= 0) {
          const auto pass = static_cast<std::size_t>(step.pass);
          constants.shader_params = rectangle.shader_passes[pass].params;
          constants.clip_params[1] = static_cast<float>(pass_offsets[index][pass]);
          constants.clip_params[2] = static_cast<float>(rectangle.shader_passes[pass].data.size());
        }
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, step.pipeline);
        push(constants);
        if (step.output >= 0) {
          const auto extent = pass_extent(rectangle);
          vkCmdDispatch(command, (extent[0] + 7) / 8, (extent[1] + 7) / 8, 1);
          const gpu::Image& output = *pass_image[pass_images];
          const gpu::Image& named = *pass_image[static_cast<std::size_t>(step.output)];
          barrier(output, shader, copied_from);
          barrier(named, shader, copied_to);
          copy(output, named,
               std::array{region({0, 0, static_cast<std::int32_t>(extent[0]), static_cast<std::int32_t>(extent[1])})});
          barrier(output, copied_from, shader);
          barrier(named, copied_to, shader);
          continue;
        }
        if (step.builtin)
          dispatch_damaged(plan.whole, contents->items[plan.item].box);
        else
          vkCmdDispatch(command, groups(plan.whole.x1 - plan.whole.x0), groups(plan.whole.y1 - plan.whole.y0), 1);
        barrier(*target, shader, shader);
      }
    }
    for (const std::size_t raster : plan.rasters) {
      const RasterPlan& drawn = raster_plans[raster];
      if (drawn.pixels.block == nullptr || !touched(drawn.item)) continue;
      bind(drawn.pixels.block);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, raster_pipeline);
      push(drawn.constants);
      dispatch_damaged(drawn.whole, contents->items[drawn.item].box);
      barrier(*target, shader, shader);
      bind(nullptr);
    }
  }

  const Use shown{VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, VK_IMAGE_LAYOUT_GENERAL};
  if (state.shared_memory) {
    if (!state.readback || state.readback->size < frame_bytes)
      state.readback = gpu::make_buffer(state.gpu, frame_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                        {host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, host}, "wl_shm");
    std::vector<VkBufferImageCopy> regions;
    for (const Box& box : damage)
      regions.push_back({(VkDeviceSize{scene.width} * static_cast<std::uint32_t>(box.y0) +
                          static_cast<std::uint32_t>(box.x0)) * 4,
                         scene.width, scene.height, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {box.x0, box.y0, 0},
                         region(box).extent});
    barrier(*target, shader, copied_from);
    vkCmdCopyImageToBuffer(command, target->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, state.readback->handle,
                           static_cast<std::uint32_t>(regions.size()), regions.data());
    const VkBufferMemoryBarrier read{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_HOST_READ_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, state.readback->handle, 0,
        VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &read,
                         0, nullptr);
  } else if (direct) {
    barrier(*target, shader, shown, state.queue_family, VK_QUEUE_FAMILY_EXTERNAL);
  } else {
    const gpu::Image& image = *frame->storage->image;
    std::vector<VkImageCopy> regions;
    for (const Box& box : damage) regions.push_back(region(box));
    barrier(*target, shader, copied_from);
    if (frame->contents)
      barrier(image, {VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_IMAGE_LAYOUT_GENERAL}, copied_to,
              VK_QUEUE_FAMILY_EXTERNAL, state.queue_family);
    else
      barrier(image, undefined, copied_to);
    copy(*target, image, regions);
    barrier(image, copied_to, shown, state.queue_family, VK_QUEUE_FAMILY_EXTERNAL);
  }
  gpu::check(vkEndCommandBuffer(command), "vkEndCommandBuffer");

  submission.keep.assign({frame->storage, target});
  if (contents->backdrop) submission.keep.push_back(chain.backdrop);
  submission.keep.insert(submission.keep.end(), pass_image.begin(), pass_image.end());
  state.submit(submission, frame->fd);

#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
  if (state.shared_memory) {
    const auto* source = static_cast<const std::uint32_t*>(state.readback->mapping);
    for (const Box& box : damage)
      for (std::int32_t y = box.y0; y < box.y1; ++y)
        for (std::int32_t x = box.x0; x < box.x1; ++x) {
          const std::size_t at = static_cast<std::size_t>(y) * scene.width + static_cast<std::size_t>(x);
          const std::uint32_t abgr = source[at];
          frame->storage->mapping[at] = (abgr & 0xFF00FF00U) | (abgr & 0xFFU) << 16U | (abgr >> 16U & 0xFFU);
        }
  }
#endif

  frame->contents = std::move(contents);
  if (chain.frames.size() >= most_frames) {
    const auto spare = std::ranges::find_if(chain.frames, [&](const Frame& old) { return old != chain.current; });
    if (spare != chain.frames.end()) chain.frames.erase(spare);
  }
  chain.frames.push_back(frame);
  chain.newest = frame;
  return frame;
}

std::vector<Box> Renderer::commit(FrameChain& chain, const Frame& frame) {
  std::vector<Box> damage = chain.current ? changed_boxes(*chain.current->contents, *frame->contents)
                                          : std::vector<Box>{frame->contents->bounds()};
  // Without any damage the compositor may never send the next frame callback.
  if (damage.empty()) damage.push_back({0, 0, 1, 1});
  frame->busy = true;
  chain.current = frame;
  return damage;
}

std::optional<std::chrono::steady_clock::time_point> Renderer::trim_due() const {
  std::optional<std::chrono::steady_clock::time_point> due;
  for (const auto& known : state_->chains)
    if (const auto chain = known.lock(); chain && !chain->trimmed)
      due = due ? std::min(*due, chain->drawn_at + trim_after) : chain->drawn_at + trim_after;
  return due;
}

void Renderer::trim(std::chrono::steady_clock::time_point now) const {
  bool resting = true;
  bool any = false;
  for (const auto& known : state_->chains) {
    const auto chain = known.lock();
    if (!chain || chain->trimmed) continue;
    if (now < chain->drawn_at + trim_after) {
      resting = false;
      continue;
    }
    std::erase_if(chain->frames, [&](const Frame& frame) {
      return frame != chain->current && frame != chain->newest && !frame->busy;
    });
    chain->scratch.reset();
    chain->backdrop.reset();
    chain->trimmed = true;
    any = true;
  }
  if (!any || !resting) return;
  state_->reclaim();
  state_->pixels->collect(state_->completed(), detail::cache_counters().gpu.limit);
  state_->pixels->drop_empty_blocks(0);
  for (auto& image : state_->pass_image) image.reset();
  for (const auto& submission : state_->submissions)
    if (!submission->pending) submission->data.reset();
}

}  // namespace vw
