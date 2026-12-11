#include "vw/image.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    auto pattern = (std::filesystem::temp_directory_path() / "vw-image-cache-XXXXXX").string();
    auto* result = mkdtemp(pattern.data());
    if (!result) throw std::runtime_error("mkdtemp");
    path = result;
  }
  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
};

void ppm(const std::filesystem::path& path, int width, int height, unsigned char red) {
  std::ofstream out(path, std::ios::binary);
  out << "P6\n" << width << " " << height << "\n255\n";
  std::vector<char> row(static_cast<std::size_t>(width) * 3);
  for (std::size_t x = 0; x < row.size(); x += 3) row[x] = static_cast<char>(red);
  for (int y = 0; y < height; ++y) out.write(row.data(), row.size());
  require(static_cast<bool>(out), "failed to generate test image");
}
}  // namespace

int main() try {
  // Avoid writing to anyone's regular persistent cache while testing.
  unsetenv("VW_IMAGE_CACHE");
  TempDir temporary;
  const auto path = temporary.path / "panorama.ppm";
  ppm(path, 1024, 288, 200);

  auto thumb = vw::load_image(path, 176, 110);
  require(thumb && thumb->width == 176 && thumb->height == 50, "unexpected bounded bitmap");
  auto natural = vw::load_image(path);
  require(natural && natural->width == 1024 && natural->height == 288, "thumbnail poisoned the native cache");
  vw::Scene s;
  (void)vw::add_image(s, path, 176, 110, {}, vw::ImageFit::cover);
  require(s.rasters.size() == 1 && s.rasters[0].width == 176 && s.rasters[0].height == 110,
          "cover cropped from an undersized contain bitmap");

  const auto async_path = temporary.path / "async.ppm";
  ppm(async_path, 1200, 800, 170);
  vw::Scene loading;
  const vw::ImageLoad async{.async = true, .animated = true};
  require(!vw::add_image(loading, async_path, 175, 95, {}, vw::ImageFit::cover, async),
          "fresh async load did not defer");
  pollfd wait{vw::image_event_fd(), POLLIN, 0};
  require(poll(&wait, 1, 10000) == 1 && vw::drain_image_events(), "async image worker did not notify");
  vw::Scene ready, resized;
  require(vw::add_image(ready, async_path, 175, 95, {}, vw::ImageFit::cover, async),
          "async image never became ready");
  require(vw::add_image(resized, async_path, 182, 101, {}, vw::ImageFit::cover, async),
          "nearby resize unexpectedly queued another decode");
  require(ready.rasters[0].rgba == resized.rasters[0].rgba, "nearby resize did not reuse pixels");

  auto old_stamp = std::filesystem::last_write_time(path);
  ppm(path, 1024, 288, 90);
  std::filesystem::last_write_time(path, old_stamp + std::chrono::seconds(2));
  auto changed = vw::load_image(path);
  require(changed && (changed->rgba->front() & 255) == 90, "source replacement returned stale pixels");

  // Six 8 MiB pixels + their mip levels exceed the 64 MiB retained budget
  // once the original entries above are included; allow one extra for margin.
  std::vector<std::filesystem::path> paths;
  for (int i = 0; i < 7; ++i) {
    auto p = temporary.path / (std::to_string(i) + ".ppm");
    ppm(p, 2048, 1024, static_cast<unsigned char>(i));
    require(vw::load_image(p).has_value(), "large image failed to load");
    paths.push_back(std::move(p));
  }
  require(!vw::image_ready(paths.front()), "byte budget did not evict the oldest decoded image");
  require(vw::image_ready(paths.back()), "recent decoded image was not retained");
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
