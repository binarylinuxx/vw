#include "role.hpp"
#include "vw/app.hpp"

#include <wayland-zwayland-client.hpp>

#include <stdexcept>

namespace vw::roles {

using namespace zwayland;

Kind kind(const Scene& scene) {
  if (scene.session_lock) return Kind::lock;
  if (scene.toplevel) return Kind::toplevel;
  return Kind::layer;
}

std::unique_ptr<Role> make_role(const Scene& scene, WaylandWidget& widget) {
  switch (kind(scene)) {
    case Kind::lock: return make_lock_role(widget);
    case Kind::toplevel: return make_toplevel_role(widget);
    case Kind::layer: break;
  }
  return make_layer_role(widget);
}

client::Display& Role::display() const { return *widget_.display_; }
client::Proxy& Role::registry() const { return *widget_.registry_; }
client::Proxy& Role::compositor() const { return *widget_.compositor_; }
client::Proxy*& Role::surface() const { return widget_.surface_; }
Scene& Role::scene() const { return widget_.scene_; }
const Frame& Role::frame() const { return widget_.frame_; }
FrameChain& Role::chain() const { return *widget_.chain_; }
std::uint32_t Role::width() const { return widget_.width_; }
std::uint32_t Role::height() const { return widget_.height_; }

void Role::set_configured_size(std::uint32_t width, std::uint32_t height) const {
  widget_.configured_width_ = width;
  widget_.configured_height_ = height;
}

std::uint32_t Role::configured_width() const { return widget_.configured_width_; }
std::uint32_t Role::configured_height() const { return widget_.configured_height_; }
bool Role::configured() const { return widget_.configured_; }
void Role::mark_configured() const { widget_.configured_ = true; }
bool Role::can_render() const { return widget_.renderer_ != nullptr && widget_.source_ != nullptr; }
Scene Role::build() const { return widget_.source_->build(); }
Frame Role::render(const Scene& scene, FrameChain& chain) const {
  return widget_.renderer_->render(scene, chain);
}
std::shared_ptr<FrameChain> Role::make_chain() const { return widget_.renderer_->make_chain(); }
void Role::rebuild(bool input) const { widget_.refresh_scene(input); }

void Role::create_surface() const {
  const std::uint32_t id = generated::wl_compositor_create_surface(display(), compositor().id);
  widget_.surface_ = display().find_proxy(id);
  if (widget_.surface_ == nullptr) throw std::runtime_error("could not create wl_surface");
  set_input_region();
}

void Role::set_input_region() const { widget_.configure_surface_input(widget_.scene_); }

void Role::commit_frame(client::Proxy& surface, FrameChain& chain, const Frame& frame) const {
  client::Proxy* buffer = widget_.buffer_for(frame);
  generated::wl_surface_attach(display(), surface.id, buffer, 0, 0);
  for (const Box& box : Renderer::commit(chain, frame))
    generated::wl_surface_damage_buffer(display(), surface.id, box.x0, box.y0, box.x1 - box.x0, box.y1 - box.y0);
  if (widget_.wants_frame()) widget_.add_frame_callback(surface.id);
  generated::wl_surface_commit(display(), surface.id);
  widget_.drop_buffers();
}

void Role::close() const { widget_.closed_ = true; }

void Role::reset_pointer() const {
  widget_.hovered_ = -1;
  widget_.pressed_ = -1;
}

void Role::start_focus_grab() const { widget_.create_focus_grab(); }
void Role::update_focus_grab() const { widget_.update_focus_grab(); }

void Role::flush(const char* what) const {
  if (!display().flush())
    throw std::runtime_error(display().has_error() ? display().error_message() : what);
}

}  // namespace vw::roles
