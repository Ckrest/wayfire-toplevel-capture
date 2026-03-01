# wayfire-toplevel-capture

Wayfire plugin implementing the `ext_foreign_toplevel_image_capture_source_manager_v1` protocol for per-window screen capture.

## What it does

Enables individual window capture in Wayfire, so screen sharing tools can capture specific windows instead of the entire screen. Used by:

- **xdg-desktop-portal-wlr** — window-specific screen sharing in browsers, Discord, etc.
- **OBS Studio** — per-window capture sources
- **Thumbnail generators** — live window previews

## Prerequisites

- [Wayfire](https://github.com/WayfireWM/wayfire) built from source (0.9.x+)
- wlroots 0.19+
- wf-config
- wayland-protocols (for `ext-image-capture-source-v1` staging protocol)
- meson + ninja

## Building

```bash
PKG_CONFIG_PATH=$HOME/.local/wayfire/lib/x86_64-linux-gnu/pkgconfig \
    meson setup build
cd build
ninja
ninja install
```

Adjust `PKG_CONFIG_PATH` to match your Wayfire install prefix.

## Enabling

Add to `~/.config/wayfire.ini`:

```ini
[core]
plugins = ... ext-toplevel-image-capture ...
```

Restart Wayfire or reload plugins.

## How it works

1. Client obtains an `ext_foreign_toplevel_handle_v1` from the foreign-toplevel-list protocol
2. Client calls `create_source` on this manager with that handle
3. The plugin creates a capture source tied to the specific view (window)
4. wlroots handles capture sessions/frames via `ext_image_copy_capture_v1`
5. The plugin provides frame data from view snapshots on each output commit

Features:
- DMA-BUF support (LINEAR modifier for GPU compatibility)
- SHM fallback (ARGB8888/XRGB8888)
- Cursor compositing when requested
- Output migration (window moves between monitors)
- Watchdog timer for output stall recovery

## ext-toplevel.cpp data-pointer patch

For reliable window identification when multiple windows share the same app_id and title, this plugin reads `handle->data` set by `ext-toplevel.cpp`. Without this patch, the plugin falls back to matching by app_id + title (which can be ambiguous).

The patch adds one line to `ext-toplevel.cpp` in Wayfire's `plugins/protocols/`:
```cpp
handle->data = view.get();
```

## License

MIT
