#include "vw/app.hpp"
#include "internal.hpp"
#include "vw/image.hpp"
#include "vw/animation.hpp"
#include "vw/process.hpp"
#include "vw/renderer.hpp"
#include "vw/wayland.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace vw {

void run(SceneSource& source) {
  Renderer renderer;
  SceneSource* const surfaces[] = {&source};
  run_surfaces(source, surfaces, renderer);
}

class App::Surface : public SceneSource {
 public:
  // `output` names the output a layer surface goes on unless it names one.
  explicit Surface(std::string name, BuildFunction build, std::function<std::string()> output = {})
      : name_(std::move(name)), build_(std::move(build)), output_(std::move(output)) {
    if (!build_) throw std::invalid_argument("vw::App surfaces require a build function");
  }

  Scene build() override {
    begin_animation_frame();
    Scene scene;
    Ui ui(scene);
    struct Reset { ~Reset() { detail::set_current_output(std::nullopt); } } reset;
    build_(ui);
    if (scene.rectangles.empty() && !scene.toplevel && !scene.session_lock) {
      scene.mapped = false;
      (void)animations_active();
      return scene;
    }
    ui.finish();
    if (output_ && scene.output.empty() && !scene.toplevel && !scene.session_lock) scene.output = output_();
    scene.animating = animations_active();
    return scene;
  }

  const std::string& name() const { return name_; }
  void invalidate() { invalid_ = true; }
  bool take_invalid() override { return invalid_.exchange(false); }

 private:
  std::string name_;
  std::atomic<bool> invalid_{false};
  BuildFunction build_;
  std::function<std::string()> output_;
};

// Which output each per_output surface is for. A monitor keeps its slot while
// it stays connected, so plugging one in or out leaves the others' surfaces be.
class App::Outputs {
 public:
  explicit Outputs(std::size_t slots) : names_(slots) {}

  std::optional<Output> at(std::size_t slot) {
    const std::vector<Output> current = outputs();
    const auto connected = [&](const std::string& name) {
      return std::ranges::any_of(current, [&](const Output& output) { return output.name == name; });
    };
    for (std::string& name : names_)
      if (!name.empty() && !connected(name)) name.clear();
    for (const Output& output : current) {
      if (std::ranges::find(names_, output.name) != names_.end()) continue;
      const auto free = std::ranges::find(names_, std::string());
      if (free != names_.end()) *free = output.name;
    }
    for (const Output& output : current)
      if (output.name == names_[slot]) return output;
    return std::nullopt;
  }

  std::string name(std::size_t slot) const { return names_[slot]; }

 private:
  std::vector<std::string> names_;
};

App::App() : wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (wake_ < 0) throw std::runtime_error("could not create the invalidation event");
  // Only wakes the loop, which then asks each surface.
  on_event(wake_, [this] {
    std::uint64_t count = 0;
    const ssize_t _ = read(wake_, &count, sizeof(count));
    return false;
  });
  on_event(poll_event_fd(), drain_poll_events);
  // Images decoded in the background (ImageProps::async, preload_image).
  on_event(image_event_fd(), drain_image_events);
}

App::App(BuildFunction build) : App() { surface(std::move(build)); }

App::~App() { close(wake_); }

App& App::surface(BuildFunction build) { return surface({}, std::move(build)); }

App& App::surface(std::string name, BuildFunction build) {
  surfaces_.push_back(std::make_unique<Surface>(std::move(name), std::move(build)));
  return *this;
}

App& App::per_output(OutputBuildFunction build, std::size_t most) { return per_output({}, std::move(build), most); }

App& App::per_output(std::string name, OutputBuildFunction build, std::size_t most) {
  if (!build) throw std::invalid_argument("vw::App surfaces require a build function");
  if (most == 0) throw std::invalid_argument("per_output needs room for at least one output");
  auto group = std::make_shared<Outputs>(most);
  output_groups_.push_back(group);
  auto shared = std::make_shared<OutputBuildFunction>(std::move(build));
  for (std::size_t slot = 0; slot < most; ++slot) {
    surfaces_.push_back(std::make_unique<Surface>(
        name, [group, shared, slot](Ui& ui) {
          // No monitor for this slot: it draws nothing and stays unmapped.
          const std::optional<Output> output = group->at(slot);
          if (!output) return;
          // vw::current_output() (and Facet's `screen`) is this monitor.
          detail::set_current_output(output);
          struct Reset { ~Reset() { detail::set_current_output(std::nullopt); } } reset;
          (*shared)(ui, *output);
        },
        [group, slot] { return group->name(slot); }));
  }
  return *this;
}

App& App::on_event(int fd, std::function<bool()> drain) {
  if (!drain) throw std::invalid_argument("event source needs a drain function");
  // Services report -1 when they are unavailable; there is nothing to watch.
  if (fd < 0) return *this;
  events_.push_back({fd, std::move(drain)});
  return *this;
}

App& App::on_event(int fd, std::function<bool()> drain, std::vector<std::string> surfaces) {
  if (!drain) throw std::invalid_argument("event source needs a drain function");
  if (surfaces.empty()) throw std::invalid_argument("event source needs the names of the surfaces it rebuilds");
  addressed_.insert(addressed_.end(), surfaces.begin(), surfaces.end());
  return on_event(fd, [this, drain = std::move(drain), surfaces = std::move(surfaces)] {
    if (drain())
      for (const std::string& name : surfaces) (void)invalidate(name);
    return false;
  });
}

bool App::invalidate(std::string_view name) {
  if (name.empty()) return false;
  bool found = false;
  for (const auto& surface : surfaces_) {
    if (surface->name() != name) continue;
    surface->invalidate();
    found = true;
  }
  const std::uint64_t one = 1;
  if (found) {
    const ssize_t _ = write(wake_, &one, sizeof(one));
  }
  return found;
}

Scene App::build() {
  if (surfaces_.empty()) throw std::logic_error("vw::App has no surfaces");
  return surfaces_.front()->build();
}

std::vector<SceneSource::EventSource> App::event_sources() { return events_; }

int App::run() {
  try {
    if (surfaces_.empty()) throw std::logic_error("vw::App has no surfaces");
    for (const std::string& name : addressed_)
      if (std::ranges::none_of(surfaces_, [&](const auto& surface) { return surface->name() == name; }))
        throw std::invalid_argument("on_event names an unknown surface: " + name);
    // Monitors coming and going rebuild every surface (see vw::outputs()).
    if (!watching_outputs_) {
      watching_outputs_ = true;
      on_event(output_event_fd(), drain_output_events);
    }
    std::vector<SceneSource*> surfaces;
    for (const auto& surface : surfaces_) surfaces.push_back(surface.get());
    Renderer renderer;
    run_surfaces(*this, surfaces, renderer);
  } catch (const std::exception& error) {
    std::cerr << "vw: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}

}  // namespace vw
