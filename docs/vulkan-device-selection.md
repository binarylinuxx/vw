# Vulkan device selection

VW prefers the hardware Vulkan device matching Wayland DMA-BUF v4 default
feedback when available. It accepts both primary and render DRM node IDs and
otherwise uses the first device able to export a linear RGBA DMA-BUF.
Set `VW_DEVICE` to a zero-based Vulkan enumeration index or a unique
case-sensitive device name substring to override the preference. A CPU device
can only be chosen if the software fallback was enabled at build time.

## Waiting for the GPU

`VW_SYNC` chooses who waits for a frame to finish drawing:

- `implicit`: the compositor, through a fence attached to the DMA-BUF. VW does
  not block. Needs Linux 6.0 and a driver that exports sync files; without
  them VW falls back to `fence`.
- `fence`: VW, before it commits the frame.

Unset, VW uses `implicit`, except on NVIDIA's proprietary driver, which has no
such fences: there it uses `fence` and a new buffer for every frame.
