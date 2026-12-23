#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "vw/outputs.hpp"
#include "vw/scene.hpp"
#include "vw/ui.hpp"

namespace vw {

// Anything that can rebuild a scene on demand. The Wayland loop rebuilds
// after input, on its refresh interval, and whenever an event source fires.
class SceneSource {
 public:
  struct EventSource {
    int fd = -1;
    // Drains the fd; returns true when the scene should be rebuilt.
    std::function<bool()> drain;
  };

  virtual ~SceneSource() = default;
  virtual Scene build() = 0;
  virtual std::vector<EventSource> event_sources() { return {}; }
  // Directory to watch for edits, and which changed file names matter.
  virtual std::optional<std::filesystem::path> watch_directory() const { return std::nullopt; }
  virtual bool affects(std::string_view /*file_name*/) const { return false; }
  // Whether this surface alone should rebuild, asked once each time the loop
  // wakes; true once for each request.
  virtual bool take_invalid() { return false; }
};

// Connects to the compositor, renders and runs the event loop until the
// surface closes or SIGINT/SIGTERM arrives. Throws on fatal errors.
void run(SceneSource& source);

// Surfaces built by C++ functions, all driven by one event loop.
//
//   int main() {
//     vw::App app;
//     app.surface([](vw::Ui& ui) { /* bar */ })
//        .surface([](vw::Ui& ui) { if (state.launcher_open) /* launcher */; });
//     app.on_event(vw::hyprland::event_fd(), vw::hyprland::drain_events);
//     return app.run();
//   }
//
// Every surface rebuilds after input on any of them and when an event source
// fires; each also rebuilds on its own refresh_interval (SurfaceProps,
// ToplevelProps), so a static surface can opt out of periodic work. A build that draws nothing leaves its
// surface unmapped until a later build draws something again, which is how
// popups, launchers, lock screens and windows come and go.
class App : public SceneSource {
 public:
  using BuildFunction = std::function<void(Ui&)>;
  using OutputBuildFunction = std::function<void(Ui&, const Output&)>;

  App();
  // A single-surface app.
  explicit App(BuildFunction build);
  ~App() override;

  App& surface(BuildFunction build);
  // A named surface, for on_event and invalidate to address. Several may
  // share a name.
  App& surface(std::string name, BuildFunction build);

  // One surface per monitor, each built for its output and shown on it, so
  // a bar knows its monitor's size from the first frame:
  //
  //   app.per_output([](vw::Ui& ui, const vw::Output& output) {
  //     … lay out for output.width …
  //     ui.surface({.width = 0, .height = 32, .anchor = vw::anchor::top});
  //   });
  //
  // Monitors plugged in later get their own; a removed one's surface goes.
  // SurfaceProps::output defaults to the output being built. Up to `most`
  // monitors at once.
  App& per_output(OutputBuildFunction build, std::size_t most = 8);
  // The name stands for the surfaces of every monitor.
  App& per_output(std::string name, OutputBuildFunction build, std::size_t most = 8);

  // Rebuild whenever fd becomes readable and drain() returns true. A
  // negative fd (an unavailable service) is ignored.
  App& on_event(int fd, std::function<bool()> drain);
  // The same, but only the surfaces with these names rebuild. run() fails
  // when a name belongs to no surface.
  App& on_event(int fd, std::function<bool()> drain, std::vector<std::string> surfaces);

  // Rebuilds the surfaces called `name` the next time the loop runs, waking
  // it. Callable from any thread once every surface is added. False when no
  // surface has the name.
  bool invalidate(std::string_view name);

  // Builds the first surface; useful for checking a scene without Wayland.
  Scene build() override;
  std::vector<EventSource> event_sources() override;

  // Runs until closed. Returns EXIT_SUCCESS, or prints the error and returns
  // EXIT_FAILURE.
  int run();

 private:
  class Surface;
  class Outputs;
  std::vector<std::unique_ptr<Surface>> surfaces_;
  std::vector<std::shared_ptr<Outputs>> output_groups_;
  std::vector<EventSource> events_;
  std::vector<std::string> addressed_;
  int wake_ = -1;
  bool watching_outputs_ = false;
};

}  // namespace vw
