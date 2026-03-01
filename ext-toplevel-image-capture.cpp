/**
 * ext-toplevel-image-capture.cpp
 *
 * Implements ext_foreign_toplevel_image_capture_source_manager_v1 protocol
 * for capturing individual windows (toplevels) in Wayfire.
 *
 * This enables window-specific screen sharing via xdg-desktop-portal-wlr.
 *
 * Protocol flow:
 * 1. Client gets ext_foreign_toplevel_handle_v1 from ext-foreign-toplevel-list
 * 2. Client calls create_source on this manager with the handle
 * 3. We create a capture source tied to the view
 * 4. wlroots handles sessions/frames via ext_image_copy_capture_v1
 * 5. Our copy_frame callback provides the actual frame data
 */

#include "wayfire/core.hpp"
#include "wayfire/debug.hpp"
#include "wayfire/render.hpp"
#include "wayfire/signal-definitions.hpp"
#include "wayfire/output.hpp"
#include "wayfire/output-layout.hpp"
#include "wayfire/view.hpp"
#include "wayfire/util.hpp"
#include <memory>
#include <map>
#include <ctime>
#include <wayfire/plugin.hpp>
#include <wayfire/nonstd/wlroots-full.hpp>
#include <wayfire/toplevel-view.hpp>

// Protocol headers - must be wrapped in extern "C" for proper C linkage
extern "C" {
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_output.h>
#include "ext-image-capture-source-v1-protocol.h"
}
#include <drm_fourcc.h>
#include <sys/stat.h>

#define TOPLEVEL_IMAGE_SOURCE_MANAGER_V1_VERSION 1

/**
 * Per-source metrics for diagnostics
 */
struct capture_metrics_t {
    uint64_t frames_captured = 0;
    uint64_t frames_copied = 0;
    uint64_t frames_failed = 0;
    uint64_t constraint_updates = 0;
    uint64_t created_at_ns = 0;
    uint64_t last_frame_ns = 0;
};

/**
 * Capture source for a single toplevel (window)
 */
struct toplevel_image_capture_source {
    struct wlr_ext_image_capture_source_v1 base;

    wayfire_toplevel_view view;
    wf::output_t *output;
    wf::auxilliary_buffer_t snapshot_buffer;

    size_t num_started;

    // Presentation time of the last captured frame
    struct timespec last_frame_time;

    // Metrics for diagnostics
    capture_metrics_t metrics;

    // Track whether cursor should be painted onto captures (paint_cursors option)
    bool paint_cursors = false;

    // wlroots signal listener for output commit
    struct wl_listener output_commit;

    // wlroots signal listener for output destroy (CRITICAL: must disconnect before wlr_output_finish assertions)
    struct wl_listener output_destroy;

    // Watchdog timer for output stall recovery (300ms, repeating)
    wf::wl_timer<true> watchdog_timer;
    uint64_t last_commit_ns = 0;

    // Signal connections
    wf::signal::connection_t<wf::view_unmapped_signal> on_view_unmapped;
    wf::signal::connection_t<wf::output_removed_signal> on_output_removed;
    wf::signal::connection_t<wf::view_set_output_signal> on_view_set_output;
};

/**
 * Manager that creates capture sources from toplevel handles
 */
struct toplevel_image_capture_source_manager {
    struct wl_global *global;
    struct wl_listener display_destroy;

    // Map from toplevel handle to capture source
    std::map<wlr_ext_foreign_toplevel_handle_v1*, std::unique_ptr<toplevel_image_capture_source>> sources;
};

// Forward declarations
static void toplevel_source_destroy(toplevel_image_capture_source *source);
static void composite_cursor_if_needed(toplevel_image_capture_source *source);
static void source_handle_output_commit(struct wl_listener *listener, void *data);
static void source_handle_output_destroy(struct wl_listener *listener, void *data);
static void source_update_constraints(toplevel_image_capture_source *source);
static void source_migrate_output(toplevel_image_capture_source *source, wf::output_t *new_output);

// Helper to get monotonic time in nanoseconds
static uint64_t get_monotonic_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

// ============================================================================
// Capture Source Interface Implementation
// ============================================================================

static void toplevel_source_start(struct wlr_ext_image_capture_source_v1 *base,
        bool with_cursors) {
    auto *source = reinterpret_cast<toplevel_image_capture_source*>(base);
    source->num_started++;

    if (source->num_started > 1) {
        LOGD("[toplevel-capture] session start (count=", source->num_started, ")");
        return;
    }

    // Store paint_cursors preference on first session start
    source->paint_cursors = with_cursors;

    if (source->view) {
        LOGI("[toplevel-capture] capture started: ", source->view->get_title(),
             " (", source->base.width, "x", source->base.height, ")",
             with_cursors ? " [paint_cursors]" : "");
    }

    // Start watchdog when first session activates
    if (source->num_started == 1) {
        source->last_commit_ns = get_monotonic_ns();
        source->watchdog_timer.set_timeout(300, [source] () -> bool {
            if (source->num_started == 0 || !source->view) {
                return false; // Stop watchdog
            }

            uint64_t now = get_monotonic_ns();
            uint64_t stale_threshold = 300ULL * 1000000ULL; // 300ms in ns

            if (source->output && (now - source->last_commit_ns) < stale_threshold) {
                return true; // Output healthy, keep watching
            }

            // Output stall detected — emit fallback frame
            LOGW("[toplevel-capture] output stall detected for ",
                 source->view->get_title(), " — serving fallback frame");

            // Try to recover output if it went away
            if (!source->output) {
                auto *new_output = source->view->get_output();
                if (new_output) {
                    source_migrate_output(source, new_output);
                }
            }

            // Take fresh snapshot (uses compositor renderer, not output-dependent)
            source->view->take_snapshot(source->snapshot_buffer);
            composite_cursor_if_needed(source);

            wlr_buffer *buffer = source->snapshot_buffer.get_buffer();
            if (buffer) {
                if (source->base.width != (uint32_t)buffer->width ||
                    source->base.height != (uint32_t)buffer->height) {
                    source->base.width = buffer->width;
                    source->base.height = buffer->height;
                    wl_signal_emit_mutable(&source->base.events.constraints_update, nullptr);
                }
                pixman_region32_t damage;
                pixman_region32_init_rect(&damage, 0, 0, buffer->width, buffer->height);
                wlr_ext_image_capture_source_v1_frame_event ev = { .damage = &damage };
                wl_signal_emit_mutable(&source->base.events.frame, &ev);
                pixman_region32_fini(&damage);
            } else {
                // No buffer — emit empty frame so pending copy_frame can fail properly
                pixman_region32_t empty;
                pixman_region32_init(&empty);
                wlr_ext_image_capture_source_v1_frame_event ev = { .damage = &empty };
                wl_signal_emit_mutable(&source->base.events.frame, &ev);
                pixman_region32_fini(&empty);
            }

            return true; // Keep watching
        });
    }
}

static void toplevel_source_stop(struct wlr_ext_image_capture_source_v1 *base) {
    auto *source = reinterpret_cast<toplevel_image_capture_source*>(base);

    if (source->num_started == 0) {
        return;
    }

    source->num_started--;
    if (source->num_started > 0) {
        LOGD("[toplevel-capture] session stop (count=", source->num_started, ")");
        return;
    }

    // Reset paint_cursors when fully stopped
    source->paint_cursors = false;

    if (source->view) {
        LOGI("[toplevel-capture] capture stopped: ", source->view->get_title(),
             " (", source->metrics.frames_captured, " captured, ",
             source->metrics.frames_copied, " copied, ",
             source->metrics.frames_failed, " failed)");
    }

    if (source->num_started == 0) {
        source->watchdog_timer.disconnect();
    }
}

static void toplevel_source_schedule_frame(struct wlr_ext_image_capture_source_v1 *base) {
    auto *source = reinterpret_cast<toplevel_image_capture_source*>(base);

    if (!source->view) {
        // View gone — emit frame so copy_frame can properly fail with STOPPED
        pixman_region32_t empty;
        pixman_region32_init(&empty);
        wlr_ext_image_capture_source_v1_frame_event ev = { .damage = &empty };
        wl_signal_emit_mutable(&source->base.events.frame, &ev);
        pixman_region32_fini(&empty);
        return;
    }

    if (!source->output) {
        // Try to recover output
        auto *new_output = source->view->get_output();
        if (new_output) {
            LOGI("[toplevel-capture] schedule_frame: recovering output for ",
                 source->view->get_title());
            source_migrate_output(source, new_output);
        } else {
            pixman_region32_t empty;
            pixman_region32_init(&empty);
            wlr_ext_image_capture_source_v1_frame_event ev = { .damage = &empty };
            wl_signal_emit_mutable(&source->base.events.frame, &ev);
            pixman_region32_fini(&empty);
            return;
        }
    }

    // Request the output to render a new frame
    wlr_output_update_needs_frame(source->output->handle);
}

static void toplevel_source_copy_frame(struct wlr_ext_image_capture_source_v1 *base,
        struct wlr_ext_image_copy_capture_frame_v1 *frame,
        struct wlr_ext_image_capture_source_v1_frame_event *event) {
    auto *source = reinterpret_cast<toplevel_image_capture_source*>(base);

    // Defensive: verify frame is valid
    if (!frame) {
        LOGW("[toplevel-capture] copy_frame: null frame");
        return;
    }

    if (!source->view) {
        source->metrics.frames_failed++;
        wlr_ext_image_copy_capture_frame_v1_fail(frame,
            EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }

    // Defensive: verify view has output (might be detached during resize)
    if (!source->output) {
        source->metrics.frames_failed++;
        LOGD("[toplevel-capture] copy_frame: view has no output");
        wlr_ext_image_copy_capture_frame_v1_fail(frame,
            EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }

    // If called directly (event is NULL, meaning no damage/no prior frame event),
    // we need to take a snapshot now. This happens for the first frame request
    // before any output commits have occurred.
    wlr_buffer *buffer = source->snapshot_buffer.get_buffer();
    if (!buffer || event == nullptr) {
        source->view->take_snapshot(source->snapshot_buffer);
        composite_cursor_if_needed(source);
        buffer = source->snapshot_buffer.get_buffer();
        if (buffer) {
            clock_gettime(CLOCK_MONOTONIC, &source->last_frame_time);
        }
    }

    if (!buffer) {
        source->metrics.frames_failed++;
        LOGW("[toplevel-capture] copy_frame: no buffer available for ",
             source->view->get_title());
        wlr_ext_image_copy_capture_frame_v1_fail(frame,
            EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        return;
    }

    // Copy the snapshot buffer to the client's buffer
    if (wlr_ext_image_copy_capture_frame_v1_copy_buffer(frame,
            buffer, wf::get_core().renderer)) {
        source->metrics.frames_copied++;
        source->metrics.last_frame_ns = get_monotonic_ns();
        wlr_ext_image_copy_capture_frame_v1_ready(frame,
            WL_OUTPUT_TRANSFORM_NORMAL, &source->last_frame_time);
    } else {
        source->metrics.frames_failed++;
        LOGW("[toplevel-capture] copy_frame: buffer copy failed for ",
             source->view->get_title());
        // NOTE: wlr_ext_image_copy_capture_frame_v1_copy_buffer() already calls
        // _fail() internally when it fails (e.g., dimension mismatch during resize).
        // The frame has been destroyed and the client received the 'failed' event.
        // Do NOT call _fail again - that would be a use-after-free.
    }
}

static const struct wlr_ext_image_capture_source_v1_interface toplevel_source_impl = {
    .start = toplevel_source_start,
    .stop = toplevel_source_stop,
    .schedule_frame = toplevel_source_schedule_frame,
    .copy_frame = toplevel_source_copy_frame,
    .get_pointer_cursor = nullptr, // No cursor capture for toplevels
};

// ============================================================================
// Source Management
// ============================================================================

static void source_handle_view_unmapped(toplevel_image_capture_source *source) {
    LOGI("[toplevel-capture] view unmapped, stopping capture");

    source->watchdog_timer.disconnect();

    // Clear view reference before emitting destroy
    source->view = nullptr;

    // Emit destroy signal so clients know the source is gone
    wl_signal_emit_mutable(&source->base.events.destroy, nullptr);
}

/**
 * Handle output destroy - MUST disconnect listeners before wlr_output_finish
 * runs its assertions. This is called from the wlr_output.events.destroy signal.
 */
static void source_handle_output_destroy(struct wl_listener *listener, void *data) {
    toplevel_image_capture_source *source = wl_container_of(listener, source, output_destroy);
    LOGI("[toplevel-capture] output destroyed, cleaning up capture source");

    source->watchdog_timer.disconnect();

    // Disconnect output commit listener BEFORE wlr_output_finish checks assertions
    wl_list_remove(&source->output_commit.link);
    wl_list_init(&source->output_commit.link);

    // Disconnect ourselves
    wl_list_remove(&source->output_destroy.link);
    wl_list_init(&source->output_destroy.link);

    // Clear output reference
    source->output = nullptr;

    // Notify clients that the source is no longer valid
    wl_signal_emit_mutable(&source->base.events.destroy, nullptr);
}

/**
 * Handle Wayfire output removed signal - backup handler at compositor level
 */
static void source_handle_output_removed(toplevel_image_capture_source *source, wf::output_t *removed_output) {
    if (source->output != removed_output) {
        return;
    }

    LOGI("[toplevel-capture] output removed, cleaning up listeners");

    // Disconnect output commit listener
    if (!wl_list_empty(&source->output_commit.link)) {
        wl_list_remove(&source->output_commit.link);
        wl_list_init(&source->output_commit.link);
    }

    // Disconnect output destroy listener
    if (!wl_list_empty(&source->output_destroy.link)) {
        wl_list_remove(&source->output_destroy.link);
        wl_list_init(&source->output_destroy.link);
    }

    // Clear output reference
    source->output = nullptr;
}

/**
 * Composite cursor onto snapshot buffer if paint_cursors enabled
 * and cursor is within view bounds.
 *
 * The cursor compositing works by:
 * 1. Finding visible cursor(s) on the output
 * 2. Checking if cursor position overlaps with view bounding box
 * 3. Rendering the cursor texture onto the snapshot buffer at the
 *    correct relative position
 */
static void composite_cursor_if_needed(toplevel_image_capture_source *source) {
    if (!source->paint_cursors || !source->view || !source->output) {
        return;
    }

    wlr_buffer *buffer = source->snapshot_buffer.get_buffer();
    if (!buffer) {
        return;
    }

    auto view_bbox = source->view->get_bounding_box();
    wlr_output *wlr_out = source->output->handle;
    if (!wlr_out) {
        return;
    }

    struct wlr_output_cursor *cursor;
    wl_list_for_each(cursor, &wlr_out->cursors, link) {
        if (!cursor->enabled || !cursor->visible || !cursor->texture) {
            continue;
        }

        // Cursor position on output (accounting for hotspot)
        int cursor_x = (int)(cursor->x - cursor->hotspot_x);
        int cursor_y = (int)(cursor->y - cursor->hotspot_y);
        wlr_box cursor_box = {cursor_x, cursor_y, (int)cursor->width, (int)cursor->height};

        // Check if cursor intersects with view bounding box
        wlr_box intersection;
        if (!wlr_box_intersection(&intersection, &view_bbox, &cursor_box)) {
            continue;
        }

        // Calculate cursor position relative to the view, scaled to buffer coordinates
        float scale = wlr_out->scale;
        wlr_box dst_box = {
            (int)((cursor_x - view_bbox.x) * scale),
            (int)((cursor_y - view_bbox.y) * scale),
            (int)(cursor->width * scale),
            (int)(cursor->height * scale)
        };

        // Composite cursor onto snapshot buffer
        auto renderer = wf::get_core().renderer;
        wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, buffer, nullptr);
        if (!pass) {
            LOGW("[toplevel-capture] Failed to start cursor render pass");
            return;
        }

        wlr_render_texture_options opts = {
            .texture = cursor->texture,
            .src_box = cursor->src_box,
            .dst_box = dst_box,
            .blend_mode = WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
        };
        wlr_render_pass_add_texture(pass, &opts);

        if (!wlr_render_pass_submit(pass)) {
            LOGW("[toplevel-capture] Failed to submit cursor render pass");
        }

        // Only render the first visible cursor
        break;
    }
}

static void source_handle_output_commit(struct wl_listener *listener, void *data) {
    toplevel_image_capture_source *source = wl_container_of(listener, source, output_commit);
    wlr_output_event_commit *event = static_cast<wlr_output_event_commit*>(data);

    // Track commit time for watchdog stall detection
    source->last_commit_ns = get_monotonic_ns();

    // Defensive: verify event and state are valid
    if (!event || !event->state) {
        LOGW("[toplevel-capture] output_commit: null event or state");
        return;
    }

    // Check if output mode or format changed - update constraints
    if (event->state->committed & (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_RENDER_FORMAT)) {
        source_update_constraints(source);
    }

    // Only emit frames if capture is active (someone is watching)
    if (source->num_started == 0 || !source->view) {
        return;
    }

    if (!(event->state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        return;
    }

    // Defensive: check presentation time exists before dereferencing
    if (event->when) {
        source->last_frame_time = *event->when;
    } else {
        // Fallback: use current time if presentation time unavailable
        clock_gettime(CLOCK_MONOTONIC, &source->last_frame_time);
    }

    // Defensive: verify view is still valid before snapshot
    if (!source->view || !source->output) {
        LOGD("[toplevel-capture] output_commit: view or output became invalid");
        return;
    }

    // Take a snapshot of the view
    source->view->take_snapshot(source->snapshot_buffer);

    // Composite cursor onto buffer if requested
    composite_cursor_if_needed(source);

    // Get the buffer from the snapshot
    wlr_buffer *buffer = source->snapshot_buffer.get_buffer();
    if (!buffer) {
        LOGW("[toplevel-capture] snapshot failed for: ", source->view->get_title());
        // IMPORTANT: Still emit frame event so copy_frame is called.
        // copy_frame will retry the snapshot and properly send 'failed' event
        // if it still can't get a buffer. This ensures protocol compliance -
        // clients must always receive either 'ready' or 'failed'.
        pixman_region32_t empty_damage;
        pixman_region32_init(&empty_damage);
        wlr_ext_image_capture_source_v1_frame_event frame_event = {
            .damage = &empty_damage,
        };
        wl_signal_emit_mutable(&source->base.events.frame, &frame_event);
        pixman_region32_fini(&empty_damage);
        return;
    }

    // Track metrics
    source->metrics.frames_captured++;

    // Update source dimensions if needed (view was resized)
    if (source->base.width != (uint32_t)buffer->width ||
        source->base.height != (uint32_t)buffer->height) {
        // Validate buffer dimensions are reasonable before updating
        if (buffer->width <= 0 || buffer->height <= 0 ||
            buffer->width > 16384 || buffer->height > 16384) {
            LOGW("[toplevel-capture] invalid buffer dimensions: ", buffer->width, "x", buffer->height);
            pixman_region32_t empty;
            pixman_region32_init(&empty);
            wlr_ext_image_capture_source_v1_frame_event frame_event = { .damage = &empty };
            wl_signal_emit_mutable(&source->base.events.frame, &frame_event);
            pixman_region32_fini(&empty);
            return;
        }
        source->base.width = buffer->width;
        source->base.height = buffer->height;
        source->metrics.constraint_updates++;
        LOGD("[toplevel-capture] size changed to ", buffer->width, "x", buffer->height);
        wl_signal_emit_mutable(&source->base.events.constraints_update, nullptr);
    }

    // Emit frame event with full damage
    pixman_region32_t full_damage;
    pixman_region32_init_rect(&full_damage, 0, 0, buffer->width, buffer->height);

    wlr_ext_image_capture_source_v1_frame_event frame_event = {
        .damage = &full_damage,
    };

    wl_signal_emit_mutable(&source->base.events.frame, &frame_event);
    pixman_region32_fini(&full_damage);
}

static void source_update_constraints(toplevel_image_capture_source *source) {
    if (!source->view || !source->output) {
        return;
    }

    // Get view dimensions
    auto bbox = source->view->get_bounding_box();
    source->base.width = bbox.width;
    source->base.height = bbox.height;

    // Set SHM formats (always available as fallback)
    if (!source->base.shm_formats) {
        source->base.shm_formats = (uint32_t*)calloc(2, sizeof(uint32_t));
        if (source->base.shm_formats) {
            source->base.shm_formats[0] = DRM_FORMAT_ARGB8888;
            source->base.shm_formats[1] = DRM_FORMAT_XRGB8888;
            source->base.shm_formats_len = 2;
        }
    }

    // Set DMA-BUF formats with LINEAR modifier ONLY
    // This ensures GPU-to-GPU transfer while remaining compatible with all apps.
    // The GPU will blit from NVIDIA BLOCK_LINEAR source to LINEAR destination.
    wlr_renderer *renderer = wf::get_core().renderer;
    int drm_fd = wlr_renderer_get_drm_fd(renderer);

    if (drm_fd >= 0) {
        struct stat dev_stat;
        if (fstat(drm_fd, &dev_stat) == 0) {
            source->base.dmabuf_device = dev_stat.st_rdev;

            // Clear any existing formats and add LINEAR only
            wlr_drm_format_set_finish(&source->base.dmabuf_formats);
            source->base.dmabuf_formats = (struct wlr_drm_format_set){0};

            // Add XRGB8888 and ARGB8888 with LINEAR modifier
            wlr_drm_format_set_add(&source->base.dmabuf_formats,
                DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR);
            wlr_drm_format_set_add(&source->base.dmabuf_formats,
                DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR);
        }
    }

    LOGD("[toplevel-capture] constraints: ", source->base.width, "x", source->base.height,
         " shm=", source->base.shm_formats_len, " dmabuf=", source->base.dmabuf_formats.len);
}

/**
 * Migrate a capture source to a new output (e.g., view moved to another monitor)
 */
static void source_migrate_output(toplevel_image_capture_source *source,
                                   wf::output_t *new_output) {
    if (source->output == new_output) return;

    LOGI("[toplevel-capture] migrating source: ",
         source->output ? source->output->to_string() : "null", " -> ",
         new_output ? new_output->to_string() : "null");

    // Disconnect from old output
    if (!wl_list_empty(&source->output_commit.link)) {
        wl_list_remove(&source->output_commit.link);
        wl_list_init(&source->output_commit.link);
    }
    if (!wl_list_empty(&source->output_destroy.link)) {
        wl_list_remove(&source->output_destroy.link);
        wl_list_init(&source->output_destroy.link);
    }

    source->output = new_output;

    // Connect to new output
    if (new_output && new_output->handle) {
        source->output_commit.notify = source_handle_output_commit;
        wl_signal_add(&new_output->handle->events.commit, &source->output_commit);
        source->output_destroy.notify = source_handle_output_destroy;
        wl_signal_add(&new_output->handle->events.destroy, &source->output_destroy);
    }

    source_update_constraints(source);
    wl_signal_emit_mutable(&source->base.events.constraints_update, nullptr);
}

static toplevel_image_capture_source* create_toplevel_source(
        wayfire_toplevel_view view,
        wlr_ext_foreign_toplevel_handle_v1 *handle) {

    auto source = new toplevel_image_capture_source();

    // Initialize wlroots capture source base
    wlr_ext_image_capture_source_v1_init(&source->base, &toplevel_source_impl);

    source->view = view;
    source->output = view->get_output();
    source->num_started = 0;
    source->metrics.created_at_ns = get_monotonic_ns();
    wl_list_init(&source->output_commit.link);
    wl_list_init(&source->output_destroy.link);

    // Set up view unmapped handler
    source->on_view_unmapped = [source] (wf::view_unmapped_signal *ev) {
        if (wf::toplevel_cast(ev->view) == source->view) {
            source_handle_view_unmapped(source);
        }
    };
    wf::get_core().connect(&source->on_view_unmapped);

    // Set up output removed handler (Wayfire-level signal, backup for output_destroy)
    source->on_output_removed = [source] (wf::output_removed_signal *ev) {
        source_handle_output_removed(source, ev->output);
    };
    wf::get_core().output_layout->connect(&source->on_output_removed);

    // Track view output changes (e.g., window dragged to another monitor)
    source->on_view_set_output = [source] (wf::view_set_output_signal *ev) {
        if (wf::toplevel_cast(ev->view) != source->view) return;
        auto *new_output = source->view->get_output();
        if (new_output) {
            source_migrate_output(source, new_output);
        }
    };
    source->view->connect(&source->on_view_set_output);

    // Connect to output commit and destroy signals via wlroots listeners
    if (source->output && source->output->handle) {
        source->output_commit.notify = source_handle_output_commit;
        wl_signal_add(&source->output->handle->events.commit, &source->output_commit);

        // CRITICAL: Connect to output destroy signal to clean up before wlr_output_finish assertions
        source->output_destroy.notify = source_handle_output_destroy;
        wl_signal_add(&source->output->handle->events.destroy, &source->output_destroy);
    }

    source_update_constraints(source);

    LOGI("[toplevel-capture] created source for: ", view->get_title(),
         " (", source->base.width, "x", source->base.height, ")");

    return source;
}

static void toplevel_source_destroy(toplevel_image_capture_source *source) {
    source->watchdog_timer.disconnect();

    // Remove output commit listener (safe even if already removed)
    if (!wl_list_empty(&source->output_commit.link)) {
        wl_list_remove(&source->output_commit.link);
    }
    // Remove output destroy listener (safe even if already removed)
    if (!wl_list_empty(&source->output_destroy.link)) {
        wl_list_remove(&source->output_destroy.link);
    }
    wlr_ext_image_capture_source_v1_finish(&source->base);
    delete source;
}

// ============================================================================
// Manager Protocol Implementation
// ============================================================================

static toplevel_image_capture_source_manager *g_manager = nullptr;

static void manager_handle_create_source(struct wl_client *client,
        struct wl_resource *manager_resource,
        uint32_t new_id,
        struct wl_resource *toplevel_handle_resource) {

    // Get the toplevel handle from the resource
    auto *handle = wlr_ext_foreign_toplevel_handle_v1_from_resource(toplevel_handle_resource);
    if (!handle) {
        LOGW("[toplevel-capture] create_source: invalid handle");
        wlr_ext_image_capture_source_v1_create_resource(nullptr, client, new_id);
        return;
    }

    // Get the view directly from handle->data (set by ext-toplevel.cpp)
    // This correctly identifies the SPECIFIC view, even when multiple windows
    // have identical app_id and title.
    wayfire_toplevel_view target_view = nullptr;
    if (handle->data) {
        auto *raw_view = static_cast<wf::toplevel_view_interface_t*>(handle->data);
        // Verify it's still valid by finding it in the current view list
        for (auto& view : wf::get_core().get_all_views()) {
            if (view.get() == raw_view) {
                target_view = wf::toplevel_cast(view);
                break;
            }
        }
    }

    // Fallback: search by app_id and title (for handles without data pointer)
    if (!target_view) {
        for (auto& view : wf::get_core().get_all_views()) {
            auto toplevel = wf::toplevel_cast(view);
            if (!toplevel) continue;

            std::string view_app_id = toplevel->get_app_id();
            std::string view_title = toplevel->get_title();

            bool app_id_match = (handle->app_id && view_app_id == handle->app_id) ||
                               (!handle->app_id && view_app_id.empty());
            bool title_match = (handle->title && view_title == handle->title) ||
                              (!handle->title && view_title.empty());

            if (app_id_match && title_match) {
                target_view = toplevel;
                LOGW("[toplevel-capture] fallback: matched by app_id/title for: ",
                     view_app_id, " / ", view_title);
                break;
            }
        }
    }

    if (!target_view) {
        LOGW("[toplevel-capture] no view found for: ",
             handle->app_id ? handle->app_id : "(null)", " / ",
             handle->title ? handle->title : "(null)");
        wlr_ext_image_capture_source_v1_create_resource(nullptr, client, new_id);
        return;
    }

    // Verify view has an output
    if (!target_view->get_output()) {
        LOGW("[toplevel-capture] view has no output: ", target_view->get_title());
        wlr_ext_image_capture_source_v1_create_resource(nullptr, client, new_id);
        return;
    }

    // Check if we already have a source for this handle
    toplevel_image_capture_source *source = nullptr;
    auto it = g_manager->sources.find(handle);
    if (it != g_manager->sources.end()) {
        source = it->second.get();
        LOGD("[toplevel-capture] reusing existing source for: ", target_view->get_title());
        auto *current_output = target_view->get_output();
        if (source->output != current_output && current_output) {
            source_migrate_output(source, current_output);
        }
    } else {
        source = create_toplevel_source(target_view, handle);
        g_manager->sources[handle] = std::unique_ptr<toplevel_image_capture_source>(source);
    }

    // Create the client resource
    if (!wlr_ext_image_capture_source_v1_create_resource(&source->base, client, new_id)) {
        LOGE("[toplevel-capture] failed to create resource for: ", target_view->get_title());
        return;
    }
}

static void manager_handle_destroy(struct wl_client *client,
        struct wl_resource *resource) {
    wl_resource_destroy(resource);
}

static const struct ext_foreign_toplevel_image_capture_source_manager_v1_interface manager_impl = {
    .create_source = manager_handle_create_source,
    .destroy = manager_handle_destroy,
};

static void manager_bind(struct wl_client *client, void *data,
        uint32_t version, uint32_t id) {
    auto *manager = static_cast<toplevel_image_capture_source_manager*>(data);

    struct wl_resource *resource = wl_resource_create(client,
        &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
        version, id);

    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }

    wl_resource_set_implementation(resource, &manager_impl, manager, nullptr);
}

static void manager_handle_display_destroy(struct wl_listener *listener, void *data) {
    // Use global pointer instead of wl_container_of (avoids C++ non-standard-layout issues)
    auto *manager = g_manager;
    if (!manager) return;

    wl_list_remove(&manager->display_destroy.link);
    wl_global_destroy(manager->global);

    // Clean up sources
    manager->sources.clear();

    delete manager;
    g_manager = nullptr;
}

// ============================================================================
// Plugin Interface
// ============================================================================

class wayfire_ext_toplevel_image_capture : public wf::plugin_interface_t
{
  public:
    void init() override
    {
        auto *display = wf::get_core().display;

        g_manager = new toplevel_image_capture_source_manager();

        g_manager->global = wl_global_create(display,
            &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
            TOPLEVEL_IMAGE_SOURCE_MANAGER_V1_VERSION,
            g_manager, manager_bind);

        if (!g_manager->global) {
            LOGE("[toplevel-capture] failed to create protocol global");
            delete g_manager;
            g_manager = nullptr;
            return;
        }

        g_manager->display_destroy.notify = manager_handle_display_destroy;
        wl_display_add_destroy_listener(display, &g_manager->display_destroy);

        LOGI("[toplevel-capture] protocol initialized (version ",
             TOPLEVEL_IMAGE_SOURCE_MANAGER_V1_VERSION, ")");
    }

    void fini() override
    {
        if (g_manager) {
            wl_list_remove(&g_manager->display_destroy.link);
            wl_global_destroy(g_manager->global);
            g_manager->sources.clear();
            delete g_manager;
            g_manager = nullptr;
        }
    }

    bool is_unloadable() override
    {
        return false; // Protocol plugins should not be unloaded
    }
};

DECLARE_WAYFIRE_PLUGIN(wayfire_ext_toplevel_image_capture);
