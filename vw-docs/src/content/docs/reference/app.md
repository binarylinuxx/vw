---
title: App and the loop
description: vw::App owns the surfaces, the event sources and the loop. vw/vw.hpp includes the whole public API.
---

```cpp
#include <vw/vw.hpp>

int main() {
  vw::App app;
  app.surface(build_bar)
     .surface(build_launcher)
     .on_event(vw::hyprland::event_fd(), vw::hyprland::drain_events);
  return app.run();
}
```

## vw::App

| Member | Meaning |
| --- | --- |
| `App()` / `App(build)` | an empty app, or one with a single surface |
| `surface(build)` | adds a surface built by `void(vw::Ui&)`; chainable |
| `surface(name, build)` | the same, with a name `on_event` and `invalidate` can address; several surfaces may share one |
| `per_output(build, most = 8)` | one surface per monitor, built by `void(vw::Ui&, const vw::Output&)` and shown on that monitor; see [one bar per monitor](/guides/shells/#one-bar-per-monitor) |
| `per_output(name, build, most = 8)` | the same, one name for the surfaces of every monitor |
| `on_event(fd, drain)` | rebuilds every surface when `fd` is readable and `drain()` returns true; negative fds are ignored |
| `on_event(fd, drain, names)` | the same, but only the named surfaces rebuild; `run()` fails on a name no surface has |
| `invalidate(name)` | rebuilds the named surfaces the next time the loop runs, from any thread; false when no surface has the name |
| `run()` | runs until closed; returns `EXIT_SUCCESS`, or prints the error and returns `EXIT_FAILURE` |
| `build()` | builds the first surface once — check a scene without Wayland |

## When a surface rebuilds

| Trigger | Which surfaces |
| --- | --- |
| input on a surface | that one at once, the rest before the loop sleeps |
| an event source fired | all of them, or the ones it names |
| `invalidate(name)` | the ones with that name |
| a monitor was plugged in, removed or changed mode | all of them |
| its `refresh_interval` elapsed (default 1 s) | only that one |
| a frame callback while animating | only that one |
| SIGHUP | all of them |

SIGINT and SIGTERM end `run()` cleanly.

## One event, one surface

Name the surfaces an event concerns and the others are left alone:

```cpp
app.surface("bar", build_bar)
   .surface("launcher", build_launcher)
   .on_event(vw::upower::event_fd(), vw::upower::drain_events, {"bar"});
```

## Cache limits

vw keeps rasterized text, glyphs, decoded and fitted images, canvases and their GPU copies between frames. `vw::set_cache_limits` sets how many bytes each may hold, and `vw::cache_usage()` returns what they hold now:

```cpp
vw::set_cache_limits({.images = 32 << 20, .gpu = 64 << 20});
```

| `vw::CacheSizes` field | Default | Holds |
| --- | --- | --- |
| `text` | 32 MiB | rasterized text |
| `glyphs` | 4 MiB | single glyphs, shared by every text that contains them |
| `images` | 64 MiB | decoded files |
| `fitted` | 64 MiB | images cropped and scaled to their drawn size |
| `canvas` | 64 MiB | canvas widgets, script state included |
| `gpu` | 128 MiB | text and image pixels in GPU buffers |

What was used longest ago goes first. `fitted` and `canvas` never drop what a surface still shows, so they can exceed their limit while it is on screen.

## Lower level

`vw::SceneSource` is the interface the loop drives: `build()` returns a `vw::Scene`, `event_sources()` lists fds, and `watch_directory()`/`affects(name)` let a source rebuild on file edits, for hot reload. `vw::run(source)` runs one. Most programs never need it.

## Host state

Functions in `vw/host.hpp` describe the surface being built:

| Function | Returns |
| --- | --- |
| `vw::surface_size()` | the configured size of the layer surface being built, `{0, 0}` before the first configure |
| `vw::toplevel_size()` | the window's configured size |
| `vw::lock_surface_context()` | width, height and output name of the lock surface being built |
| `vw::session_locked()`, `vw::session_authentication_failed()` | lock state |
| `vw::focus_grab_state()` | whether zwwm's focus grab is available and active |

## Outputs

`vw/outputs.hpp` lists the monitors. Sizes are logical: what a full-width layer surface on that monitor measures, the units vw draws in.

| Function | Returns |
| --- | --- |
| `vw::outputs()` | every connected `vw::Output`, in the compositor's order |
| `vw::output(name)` | the one called `name`, or `std::nullopt` |
| `vw::current_output()` | the monitor of the surface being built: its own in `per_output`, else the first; Facet's `screen` |
| `vw::output_event_fd()`, `vw::drain_output_events()` | the change source; `App::run()` already watches it |

| `vw::Output` field | Meaning |
| --- | --- |
| `name` | the connector: `DP-1`, `eDP-1`, `HDMI-A-1` |
| `description` | usually make and model |
| `x`, `y` | logical position in the layout |
| `width`, `height` | logical size |
| `pixel_width`, `pixel_height` | the current mode |
| `scale` | pixels per logical unit, fractional scales included |
| `refresh` | mHz: `60000` is 60 Hz |
