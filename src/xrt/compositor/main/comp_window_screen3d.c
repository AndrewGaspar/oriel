// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shows both views side by side in a window of the desktop, for a 3D screen.
 *
 * The desktop's compositor weaves the picture into the screen, all it needs is a window that is tagged as side by side
 * stereo. The window is a guest there: it takes no input, so that clicks and keys reach the game below, and it never
 * waits for the desktop. That is why this doesn't use a Vulkan swapchain, which blocks when the window is hidden.
 *
 * @ingroup comp_main
 */

#include "os/os_time.h"

#include "util/u_debug.h"
#include "util/u_handles.h"
#include "util/u_misc.h"
#include "util/u_pacing.h"
#include "util/u_time.h"

#include "vk/vk_image_allocator.h"

#include "main/comp_window.h"

#include "linux-dmabuf-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-tag-v1-client-protocol.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

DEBUG_GET_ONCE_OPTION(app_id, "SCREEN3D_APP_ID", "oriel-screen3d")
DEBUG_GET_ONCE_OPTION(tag, "SCREEN3D_TAG", "stereo:sbs")
DEBUG_GET_ONCE_OPTION(frame_log, "SCREEN3D_FRAME_LOG", NULL)
DEBUG_GET_ONCE_FLOAT_OPTION(comp_time_ms, "SCREEN3D_COMP_TIME_MS", 6.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(margin_ms, "SCREEN3D_MARGIN_MS", 4.0f)

//! One on the screen, one waiting for it, one to draw to, and one because the desktop is free to be late.
#define BUFFER_COUNT 4

//! Reports of older pictures are of no interest.
#define REPORT_COUNT 16

//! The desktop draws a visible window much more often than this.
#define HIDDEN_NS (100 * U_TIME_1MS_IN_NS)

//! How often to try to reach a desktop that isn't there.
#define RECONNECT_NS U_TIME_1S_IN_NS

//! The size of the window if the desktop has no opinion, it should have a rule for it.
#define DEFAULT_WIDTH 1280
#define DEFAULT_HEIGHT 720

//! Further monitors are ignored, all that is lost is their refresh rate.
#define OUTPUT_COUNT 16

//! DRM_FORMAT_XRGB8888 and DRM_FORMAT_XBGR8888, libdrm isn't needed for anything else.
#define FOURCC_XRGB8888 0x34325258
#define FOURCC_XBGR8888 0x34324258


/*
 *
 * Structs.
 *
 */

struct screen3d_target;

struct buffer
{
	struct screen3d_target *st;
	struct wl_buffer *wl;

	//! The desktop may be reading it.
	bool busy;
};

//! A monitor, unused if @p wl is NULL.
struct output
{
	struct wl_output *wl;
	uint32_t name;

	//! Of its mode, the real one is longer while it waits for a picture with a variable rate.
	int64_t refresh_ns;
};

/*!
 * A picture that the desktop will tell us about.
 */
struct report
{
	struct screen3d_target *st;
	struct wp_presentation_feedback *feedback;

	int64_t frame_id;
	int64_t commit_ns;

	//! What time the app made the picture for, changes with every new picture.
	int64_t picture_ns;

	//! Of the monitor that it was shown on.
	int64_t mode_refresh_ns;
};

/*!
 * @implements comp_target
 */
struct screen3d_target
{
	struct comp_target base;

	struct u_pacing_compositor *upc;

	//! The desktop, all NULL if there is no connection.
	struct
	{
		struct wl_display *display;
		struct wl_registry *registry;
		struct wl_compositor *compositor;
		struct xdg_wm_base *wm_base;
		struct wp_viewporter *viewporter;
		struct zwp_linux_dmabuf_v1 *dmabuf;
		struct wp_presentation *presentation;
		struct xdg_toplevel_tag_manager_v1 *tag_manager;
		struct output outputs[OUTPUT_COUNT];
	} wl;

	struct
	{
		struct wl_surface *surface;
		struct wp_viewport *viewport;
		struct xdg_surface *xdg_surface;
		struct xdg_toplevel *xdg_toplevel;

		//! Pending until the desktop draws the window.
		struct wl_callback *frame;
		int64_t commit_ns;

		int32_t width, height;
		bool configured;
	} window;

	int64_t next_connect_ns;
	bool complained;

	//! Monotonic, or the reports are of no use.
	bool usable_clock;

	struct report reports[REPORT_COUNT];

	/*!
	 * The Vulkan side, outlives the connection.
	 */
	struct vk_image_collection vkic;
	xrt_graphics_buffer_handle_t handles[BUFFER_COUNT];
	struct comp_target_image images[BUFFER_COUNT];
	struct buffer buffers[BUFFER_COUNT];

	char title[128];

	FILE *frame_log;
};


/*
 *
 * Buffers.
 *
 */

static void
buffer_release(void *data, struct wl_buffer *wl_buffer)
{
	struct buffer *buf = (struct buffer *)data;
	buf->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void
destroy_buffers(struct screen3d_target *st)
{
	for (uint32_t i = 0; i < BUFFER_COUNT; i++) {
		if (st->buffers[i].wl != NULL) {
			wl_buffer_destroy(st->buffers[i].wl);
		}
		U_ZERO(&st->buffers[i]);
	}
}

static bool
have_buffers(const struct screen3d_target *st)
{
	return st->buffers[0].wl != NULL;
}

//! Tell the desktop about our images, needs both.
static void
create_buffers(struct screen3d_target *st)
{
	if (st->base.images == NULL || st->wl.dmabuf == NULL || have_buffers(st)) {
		return;
	}

	const uint32_t fourcc =
	    st->base.format == VK_FORMAT_B8G8R8A8_UNORM || st->base.format == VK_FORMAT_B8G8R8A8_SRGB ? FOURCC_XRGB8888
	                                                                                              : FOURCC_XBGR8888;

	for (uint32_t i = 0; i < BUFFER_COUNT; i++) {
		const struct vk_image *image = &st->vkic.images[i];
		struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(st->wl.dmabuf);

		for (uint32_t plane = 0; plane < image->plane_count; plane++) {
			zwp_linux_buffer_params_v1_add(                     //
			    params,                                         //
			    st->handles[i],                                 //
			    plane,                                          //
			    (uint32_t)image->plane_layouts[plane].offset,   //
			    (uint32_t)image->plane_layouts[plane].rowPitch, //
			    (uint32_t)(image->drm_format_modifier >> 32),   //
			    (uint32_t)(image->drm_format_modifier & 0xffffffff));
		}

		struct buffer *buf = &st->buffers[i];
		buf->st = st;
		buf->wl = zwp_linux_buffer_params_v1_create_immed(params, (int32_t)st->base.width,
		                                                  (int32_t)st->base.height, fourcc, 0);
		wl_buffer_add_listener(buf->wl, &buffer_listener, buf);
		zwp_linux_buffer_params_v1_destroy(params);
	}
}

static bool
find_free_buffer(const struct screen3d_target *st, uint32_t *out_index)
{
	for (uint32_t i = 0; have_buffers(st) && i < BUFFER_COUNT; i++) {
		if (!st->buffers[i].busy) {
			*out_index = i;
			return true;
		}
	}

	return false;
}


/*
 *
 * Reports.
 *
 */

static void
finish_report(struct report *r, int64_t presented_ns, int64_t refresh_ns)
{
	struct screen3d_target *st = r->st;

	if (st->frame_log != NULL) {
		fprintf(st->frame_log, "%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 ",%" PRIi64 "\n", r->frame_id,
		        r->picture_ns, r->commit_ns, presented_ns, refresh_ns);
	}

	wp_presentation_feedback_destroy(r->feedback);
	U_ZERO(r);
}

static void
feedback_sync_output(void *data, struct wp_presentation_feedback *feedback, struct wl_output *output)
{
	struct report *r = (struct report *)data;

	for (uint32_t i = 0; i < OUTPUT_COUNT; i++) {
		if (r->st->wl.outputs[i].wl == output) {
			r->mode_refresh_ns = r->st->wl.outputs[i].refresh_ns;
		}
	}
}

static void
feedback_presented(void *data,
                   struct wp_presentation_feedback *feedback,
                   uint32_t tv_sec_hi,
                   uint32_t tv_sec_lo,
                   uint32_t tv_nsec,
                   uint32_t refresh_ns,
                   uint32_t seq_hi,
                   uint32_t seq_lo,
                   uint32_t flags)
{
	struct report *r = (struct report *)data;
	struct screen3d_target *st = r->st;

	const int64_t seconds = (int64_t)(((uint64_t)tv_sec_hi << 32) | tv_sec_lo);
	const int64_t presented_ns = seconds * U_TIME_1S_IN_NS + tv_nsec;

	// Zero if the desktop can't tell: the rate is variable, or there is no real monitor.
	const int64_t period_ns = refresh_ns != 0 ? refresh_ns : r->mode_refresh_ns;

	if (st->usable_clock) {
		u_pc_screen_presented(st->upc, r->frame_id, presented_ns, period_ns);
	}

	finish_report(r, presented_ns, period_ns);
}

static void
feedback_discarded(void *data, struct wp_presentation_feedback *feedback)
{
	finish_report((struct report *)data, 0, 0);
}

static const struct wp_presentation_feedback_listener feedback_listener = {
    .sync_output = feedback_sync_output,
    .presented = feedback_presented,
    .discarded = feedback_discarded,
};

static void
request_report(struct screen3d_target *st, int64_t frame_id, int64_t commit_ns)
{
	if (st->wl.presentation == NULL) {
		return;
	}

	struct report *r = &st->reports[frame_id % REPORT_COUNT];
	if (r->feedback != NULL) {
		finish_report(r, 0, 0); // The desktop forgot about it.
	}

	const struct comp_layer_accum *accum = &st->base.c->base.layer_accum;

	r->st = st;
	r->frame_id = frame_id;
	r->commit_ns = commit_ns;
	r->picture_ns = accum->layer_count > 0 ? accum->layers[0].data.timestamp : 0;
	r->feedback = wp_presentation_feedback(st->wl.presentation, st->window.surface);
	wp_presentation_feedback_add_listener(r->feedback, &feedback_listener, r);
}

static void
destroy_reports(struct screen3d_target *st)
{
	for (uint32_t i = 0; i < REPORT_COUNT; i++) {
		if (st->reports[i].feedback != NULL) {
			finish_report(&st->reports[i], 0, 0);
		}
	}
}

static void
presentation_clock_id(void *data, struct wp_presentation *presentation, uint32_t clock_id)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

	st->usable_clock = clock_id == CLOCK_MONOTONIC;
	if (!st->usable_clock) {
		COMP_WARN(st->base.c, "The desktop doesn't use the monotonic clock (%u), pictures may be uneven",
		          clock_id);
	}
}

static const struct wp_presentation_listener presentation_listener = {
    .clock_id = presentation_clock_id,
};


/*
 *
 * Window.
 *
 */

static void
frame_done(void *data, struct wl_callback *callback, uint32_t time_ms)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

	wl_callback_destroy(callback);
	st->window.frame = NULL;
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

static void
xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

	// The size goes along with the next picture.
	xdg_surface_ack_configure(xdg_surface, serial);
	wp_viewport_set_destination(st->window.viewport, st->window.width, st->window.height);
	st->window.configured = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void
xdg_toplevel_configure(
    void *data, struct xdg_toplevel *xdg_toplevel, int32_t width, int32_t height, struct wl_array *states)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

	if (width > 0 && height > 0) {
		st->window.width = width;
		st->window.height = height;
	}
}

static void
xdg_toplevel_close(void *data, struct xdg_toplevel *xdg_toplevel)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

	// It is the app's, and lives as long as its session.
	COMP_INFO(st->base.c, "The window doesn't close before the app does");
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    .configure = xdg_toplevel_configure,
    .close = xdg_toplevel_close,
};

static void
wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
	xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void
create_window(struct screen3d_target *st)
{
	st->window.width = DEFAULT_WIDTH;
	st->window.height = DEFAULT_HEIGHT;

	st->window.surface = wl_compositor_create_surface(st->wl.compositor);
	st->window.viewport = wp_viewporter_get_viewport(st->wl.viewporter, st->window.surface);
	st->window.xdg_surface = xdg_wm_base_get_xdg_surface(st->wl.wm_base, st->window.surface);
	xdg_surface_add_listener(st->window.xdg_surface, &xdg_surface_listener, st);
	st->window.xdg_toplevel = xdg_surface_get_toplevel(st->window.xdg_surface);
	xdg_toplevel_add_listener(st->window.xdg_toplevel, &xdg_toplevel_listener, st);
	xdg_toplevel_set_app_id(st->window.xdg_toplevel, debug_get_option_app_id());
	xdg_toplevel_set_title(st->window.xdg_toplevel, st->title);

	const char *tag = debug_get_option_tag();
	if (st->wl.tag_manager != NULL && tag[0] != '\0') {
		xdg_toplevel_tag_manager_v1_set_toplevel_tag(st->wl.tag_manager, st->window.xdg_toplevel, tag);
	}

	// Everything goes to what is below.
	struct wl_region *nothing = wl_compositor_create_region(st->wl.compositor);
	wl_surface_set_input_region(st->window.surface, nothing);
	wl_region_destroy(nothing);

	// Asks for the first configure.
	wl_surface_commit(st->window.surface);
}

static void
destroy_window(struct screen3d_target *st)
{
	if (st->window.frame != NULL) {
		wl_callback_destroy(st->window.frame);
	}
	if (st->window.xdg_toplevel != NULL) {
		xdg_toplevel_destroy(st->window.xdg_toplevel);
	}
	if (st->window.xdg_surface != NULL) {
		xdg_surface_destroy(st->window.xdg_surface);
	}
	if (st->window.viewport != NULL) {
		wp_viewport_destroy(st->window.viewport);
	}
	if (st->window.surface != NULL) {
		wl_surface_destroy(st->window.surface);
	}

	U_ZERO(&st->window);
}


/*
 *
 * Connection.
 *
 */

static void
output_geometry(void *data,
                struct wl_output *wl_output,
                int32_t x,
                int32_t y,
                int32_t physical_width,
                int32_t physical_height,
                int32_t subpixel,
                const char *make,
                const char *model,
                int32_t transform)
{}

static void
output_mode(void *data, struct wl_output *wl_output, uint32_t flags, int32_t width, int32_t height, int32_t refresh_mhz)
{
	struct output *o = (struct output *)data;
	if ((flags & WL_OUTPUT_MODE_CURRENT) != 0 && refresh_mhz > 0) {
		o->refresh_ns = (int64_t)U_TIME_1S_IN_NS * 1000 / refresh_mhz;
	}
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
};

static void
add_output(struct screen3d_target *st, struct wl_registry *registry, uint32_t name)
{
	for (uint32_t i = 0; i < OUTPUT_COUNT; i++) {
		struct output *o = &st->wl.outputs[i];
		if (o->wl == NULL) {
			*o = (struct output){
			    .wl = wl_registry_bind(registry, name, &wl_output_interface, 1),
			    .name = name,
			};
			wl_output_add_listener(o->wl, &output_listener, o);
			return;
		}
	}
}

static void
registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

#define BIND(FIELD, INTERFACE, VERSION)                                                                                \
	if (strcmp(interface, INTERFACE.name) == 0 && version >= (VERSION)) {                                          \
		st->wl.FIELD = wl_registry_bind(registry, name, &INTERFACE, VERSION);                                  \
	}

	BIND(compositor, wl_compositor_interface, 4)
	BIND(wm_base, xdg_wm_base_interface, 1)
	BIND(viewporter, wp_viewporter_interface, 1)
	BIND(dmabuf, zwp_linux_dmabuf_v1_interface, 3)
	BIND(presentation, wp_presentation_interface, 1)
	BIND(tag_manager, xdg_toplevel_tag_manager_v1_interface, 1)
#undef BIND

	if (strcmp(interface, wl_output_interface.name) == 0) {
		add_output(st, registry, name);
	}
}

static void
registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	struct screen3d_target *st = (struct screen3d_target *)data;

	for (uint32_t i = 0; i < OUTPUT_COUNT; i++) {
		struct output *o = &st->wl.outputs[i];
		if (o->wl != NULL && o->name == name) {
			wl_output_destroy(o->wl);
			U_ZERO(o);
		}
	}
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void
disconnect(struct screen3d_target *st)
{
	destroy_reports(st);
	destroy_buffers(st);
	destroy_window(st);

	for (uint32_t i = 0; i < OUTPUT_COUNT; i++) {
		if (st->wl.outputs[i].wl != NULL) {
			wl_output_destroy(st->wl.outputs[i].wl);
		}
	}

#define DESTROY(FIELD, FUNC)                                                                                           \
	if (st->wl.FIELD != NULL) {                                                                                    \
		FUNC(st->wl.FIELD);                                                                                    \
	}

	DESTROY(tag_manager, xdg_toplevel_tag_manager_v1_destroy)
	DESTROY(presentation, wp_presentation_destroy)
	DESTROY(dmabuf, zwp_linux_dmabuf_v1_destroy)
	DESTROY(viewporter, wp_viewporter_destroy)
	DESTROY(wm_base, xdg_wm_base_destroy)
	DESTROY(compositor, wl_compositor_destroy)
	DESTROY(registry, wl_registry_destroy)
	DESTROY(display, wl_display_disconnect)
#undef DESTROY

	U_ZERO(&st->wl);
	st->usable_clock = false;
}

static const char *
try_connect(struct screen3d_target *st)
{
	st->wl.display = wl_display_connect(NULL);
	if (st->wl.display == NULL) {
		return "no Wayland compositor, is WAYLAND_DISPLAY set for the service?";
	}

	st->wl.registry = wl_display_get_registry(st->wl.display);
	wl_registry_add_listener(st->wl.registry, &registry_listener, st);
	if (wl_display_roundtrip(st->wl.display) < 0) {
		return "the Wayland compositor doesn't answer";
	}

	if (st->wl.compositor == NULL || st->wl.wm_base == NULL || st->wl.viewporter == NULL || st->wl.dmabuf == NULL) {
		return "the Wayland compositor lacks one of xdg_wm_base, wp_viewporter and zwp_linux_dmabuf_v1";
	}

	xdg_wm_base_add_listener(st->wl.wm_base, &wm_base_listener, st);
	if (st->wl.presentation != NULL) {
		wp_presentation_add_listener(st->wl.presentation, &presentation_listener, st);
	} else {
		COMP_WARN(st->base.c, "The desktop has no wp_presentation, pictures may be uneven");
	}
	if (st->wl.tag_manager == NULL) {
		COMP_WARN(st->base.c, "The desktop has no xdg_toplevel_tag_manager_v1, it needs a rule to show 3D");
	}

	return NULL;
}

static void
connect_if_needed(struct screen3d_target *st)
{
	const int64_t now_ns = os_monotonic_get_ns();
	if (st->wl.display != NULL || now_ns < st->next_connect_ns) {
		return;
	}

	const char *error = try_connect(st);
	if (error != NULL) {
		disconnect(st);
		st->next_connect_ns = now_ns + RECONNECT_NS;
		// Once is enough, this goes on for as long as the app runs.
		if (!st->complained) {
			COMP_ERROR(st->base.c, "Can't show anything: %s", error);
			st->complained = true;
		}
		return;
	}

	st->complained = false;
	create_window(st);
	create_buffers(st);
	wl_display_flush(st->wl.display);
}

//! Handles what the desktop has sent, without waiting for more.
static void
dispatch(struct screen3d_target *st)
{
	struct wl_display *display = st->wl.display;
	if (display == NULL) {
		return;
	}

	while (wl_display_prepare_read(display) != 0) {
		wl_display_dispatch_pending(display);
	}
	wl_display_flush(display);

	struct pollfd pfd = {.fd = wl_display_get_fd(display), .events = POLLIN};
	if (poll(&pfd, 1, 0) > 0) {
		wl_display_read_events(display);
	} else {
		wl_display_cancel_read(display);
	}
	wl_display_dispatch_pending(display);

	const int error = wl_display_get_error(display);
	if (error != 0) {
		COMP_ERROR(st->base.c, "Lost the desktop: %s", strerror(error));
		disconnect(st);
		st->next_connect_ns = os_monotonic_get_ns() + RECONNECT_NS;
	}
}


/*
 *
 * Target members.
 *
 */

static inline struct screen3d_target *
screen3d_target(struct comp_target *ct)
{
	return (struct screen3d_target *)ct;
}

static bool
target_init_pre_vulkan(struct comp_target *ct)
{
	// An app may start before the desktop is there, or outlive it.
	connect_if_needed(screen3d_target(ct));
	return true;
}

static bool
target_init_post_vulkan(struct comp_target *ct, uint32_t preferred_width, uint32_t preferred_height)
{
	return true;
}

/*!
 * Whether a picture can be handed over right now. If not the app goes on at the same rate, only nothing is drawn.
 */
static bool
target_check_ready(struct comp_target *ct)
{
	struct screen3d_target *st = screen3d_target(ct);

	connect_if_needed(st);
	dispatch(st);

	if (!st->window.configured) {
		return false;
	}

	// The desktop didn't draw the last picture and will ask for one when it draws the window again.
	if (st->window.frame != NULL && os_monotonic_get_ns() - st->window.commit_ns > HIDDEN_NS) {
		return false;
	}

	uint32_t index;
	return st->base.images == NULL || find_free_buffer(st, &index);
}

static void
destroy_images(struct screen3d_target *st)
{
	struct vk_bundle *vk = &st->base.c->base.vk;

	destroy_buffers(st);

	for (uint32_t i = 0; i < BUFFER_COUNT; i++) {
		if (st->images[i].view != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, st->images[i].view, NULL);
		}
		u_graphics_buffer_unref(&st->handles[i]);
	}
	if (st->vkic.image_count > 0) {
		vk_ic_destroy(vk, &st->vkic);
	}

	U_ZERO(&st->vkic);
	U_ZERO_ARRAY(st->images);
	st->base.images = NULL;
	st->base.image_count = 0;
}

static bool
pick_format(const struct comp_target_create_images_info *create_info, VkFormat *out_format)
{
	for (uint32_t i = 0; i < create_info->format_count; i++) {
		switch (create_info->formats[i]) {
		case VK_FORMAT_B8G8R8A8_UNORM:
		case VK_FORMAT_B8G8R8A8_SRGB:
		case VK_FORMAT_R8G8B8A8_UNORM:
		case VK_FORMAT_R8G8B8A8_SRGB: *out_format = create_info->formats[i]; return true;
		default: break;
		}
	}

	return false;
}

static void
target_create_images(struct comp_target *ct,
                     const struct comp_target_create_images_info *create_info,
                     struct vk_bundle_queue *present_queue)
{
	struct screen3d_target *st = screen3d_target(ct);
	struct vk_bundle *vk = &ct->c->base.vk;

	destroy_images(st);

	if (!pick_format(create_info, &ct->format)) {
		COMP_ERROR(ct->c, "None of the formats can go into a window");
		return;
	}

	enum xrt_swapchain_usage_bits bits = 0;
	if ((create_info->image_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0) {
		bits |= XRT_SWAPCHAIN_USAGE_UNORDERED_ACCESS;
	}
	if ((create_info->image_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0) {
		bits |= XRT_SWAPCHAIN_USAGE_COLOR;
	}
	if ((create_info->image_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0) {
		bits |= XRT_SWAPCHAIN_USAGE_TRANSFER_SRC;
	}

	const struct xrt_swapchain_create_info info = {
	    .bits = bits,
	    .format = ct->format,
	    .sample_count = 1,
	    .width = create_info->extent.width,
	    .height = create_info->extent.height,
	    .face_count = 1,
	    .array_size = 1,
	    .mip_count = 1,
	    // Makes them linear dma-bufs, which any compositor can read.
	    .cross_device = true,
	};

	VkResult ret = vk_ic_allocate(vk, &info, BUFFER_COUNT, &st->vkic);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vk_ic_allocate: %s", vk_result_string(ret));
		U_ZERO(&st->vkic);
		return;
	}

	ret = vk_ic_get_handles(vk, &st->vkic, BUFFER_COUNT, st->handles);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vk_ic_get_handles: %s", vk_result_string(ret));
		destroy_images(st);
		return;
	}

	const VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	for (uint32_t i = 0; i < BUFFER_COUNT; i++) {
		st->images[i].handle = st->vkic.images[i].handle;
		ret = vk_create_view(vk, st->images[i].handle, VK_IMAGE_VIEW_TYPE_2D, ct->format, range,
		                     &st->images[i].view);
		if (ret != VK_SUCCESS) {
			COMP_ERROR(ct->c, "vk_create_view: %s", vk_result_string(ret));
			destroy_images(st);
			return;
		}
	}

	ct->width = info.width;
	ct->height = info.height;
	ct->final_layout = VK_IMAGE_LAYOUT_GENERAL;
	ct->images = st->images;
	ct->image_count = BUFFER_COUNT;

	create_buffers(st);
}

static bool
target_has_images(struct comp_target *ct)
{
	return ct->images != NULL;
}

static VkResult
target_acquire(struct comp_target *ct, uint32_t *out_index)
{
	// The compositor asks check_ready first, on the same thread.
	return find_free_buffer(screen3d_target(ct), out_index) ? VK_SUCCESS : VK_NOT_READY;
}

static VkResult
target_present(struct comp_target *ct,
               struct vk_bundle_queue *present_queue,
               uint32_t index,
               uint64_t timeline_semaphore_value,
               int64_t desired_present_time_ns,
               int64_t present_slop_ns)
{
	struct screen3d_target *st = screen3d_target(ct);
	struct vk_bundle *vk = &ct->c->base.vk;

	// Only finished pictures leave, so the desktop never waits for us. The compositor is idle here anyway.
	vk_queue_lock(present_queue);
	VkResult ret = vk->vkQueueWaitIdle(present_queue->queue);
	vk_queue_unlock(present_queue);
	if (ret != VK_SUCCESS) {
		return ret;
	}

	// The connection may have been lost since the picture was started.
	if (st->window.surface == NULL || !have_buffers(st)) {
		return VK_SUCCESS;
	}

	const int64_t now_ns = os_monotonic_get_ns();

	request_report(st, ct->c->frame.rendering.id, now_ns);
	if (st->window.frame == NULL) {
		st->window.frame = wl_surface_frame(st->window.surface);
		wl_callback_add_listener(st->window.frame, &frame_listener, st);
		st->window.commit_ns = now_ns;
	}

	wl_surface_attach(st->window.surface, st->buffers[index].wl, 0, 0);
	wl_surface_damage_buffer(st->window.surface, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(st->window.surface);
	wl_display_flush(st->wl.display);

	st->buffers[index].busy = true;

	return VK_SUCCESS;
}

static VkResult
target_wait_for_present(struct comp_target *ct, time_duration_ns timeout_ns)
{
	return VK_SUCCESS; // The reports tell the pacer all it needs.
}

static void
target_flush(struct comp_target *ct)
{
	dispatch(screen3d_target(ct));
}

static void
target_calc_frame_pacing(struct comp_target *ct,
                         int64_t *out_frame_id,
                         int64_t *out_wake_up_time_ns,
                         int64_t *out_desired_present_time_ns,
                         int64_t *out_present_slop_ns,
                         int64_t *out_predicted_display_time_ns)
{
	struct screen3d_target *st = screen3d_target(ct);
	int64_t min_display_period_ns = 0;

	// Also when hidden or without a connection, the app keeps its rate. Apps are told this period.
	u_pc_predict(st->upc,                       //
	             os_monotonic_get_ns(),         //
	             out_frame_id,                  //
	             out_wake_up_time_ns,           //
	             out_desired_present_time_ns,   //
	             out_present_slop_ns,           //
	             out_predicted_display_time_ns, //
	             &ct->c->frame_interval_ns,     //
	             &min_display_period_ns);       //
}

static void
target_mark_timing_point(struct comp_target *ct, enum comp_target_timing_point point, int64_t frame_id, int64_t when_ns)
{
	// The pacer doesn't use them.
}

static VkResult
target_update_timings(struct comp_target *ct)
{
	dispatch(screen3d_target(ct));
	return VK_SUCCESS;
}

static void
target_info_gpu(struct comp_target *ct, int64_t frame_id, int64_t gpu_start_ns, int64_t gpu_end_ns, int64_t when_ns)
{
	u_pc_info_gpu(screen3d_target(ct)->upc, frame_id, gpu_start_ns, gpu_end_ns, when_ns);
}

static VkResult
target_queue_supports_present(struct comp_target *ct, struct vk_bundle_queue *queue, VkBool32 *out_supported)
{
	*out_supported = VK_TRUE;
	return VK_SUCCESS;
}

static bool
target_is_shared_presentable_image(struct comp_target *ct)
{
	return false;
}

static void
target_set_title(struct comp_target *ct, const char *title)
{
	struct screen3d_target *st = screen3d_target(ct);

	snprintf(st->title, sizeof(st->title), "%s", title);
	if (st->window.xdg_toplevel != NULL) {
		xdg_toplevel_set_title(st->window.xdg_toplevel, st->title);
	}
}

static void
target_destroy(struct comp_target *ct)
{
	struct screen3d_target *st = screen3d_target(ct);

	destroy_images(st);
	disconnect(st);
	u_pc_destroy(&st->upc);

	if (st->frame_log != NULL) {
		fclose(st->frame_log);
	}

	free(st);
}


/*
 *
 * Factory.
 *
 */

static bool
factory_detect(const struct comp_target_factory *ctf, struct comp_compositor *c)
{
	return c->xdev->hmd->fixed_screen.active;
}

static bool
factory_create_target(const struct comp_target_factory *ctf, struct comp_compositor *c, struct comp_target **out_ct)
{
	struct screen3d_target *st = U_TYPED_CALLOC(struct screen3d_target);

	st->base.name = "screen3d";
	st->base.init_pre_vulkan = target_init_pre_vulkan;
	st->base.init_post_vulkan = target_init_post_vulkan;
	st->base.check_ready = target_check_ready;
	st->base.create_images = target_create_images;
	st->base.has_images = target_has_images;
	st->base.acquire = target_acquire;
	st->base.present = target_present;
	st->base.wait_for_present = target_wait_for_present;
	st->base.flush = target_flush;
	st->base.calc_frame_pacing = target_calc_frame_pacing;
	st->base.mark_timing_point = target_mark_timing_point;
	st->base.update_timings = target_update_timings;
	st->base.info_gpu = target_info_gpu;
	st->base.set_title = target_set_title;
	st->base.queue_supports_present = target_queue_supports_present;
	st->base.is_shared_presentable_image = target_is_shared_presentable_image;
	st->base.destroy = target_destroy;
	st->base.wait_for_present_supported = true;
	st->base.c = c;
	snprintf(st->title, sizeof(st->title), "3D screen");

	for (uint32_t i = 0; i < BUFFER_COUNT; i++) {
		st->handles[i] = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	}

	xrt_result_t xret = u_pc_screen_create(                     //
	    c->settings.nominal_frame_interval_ns,                  //
	    time_ms_f_to_ns(debug_get_float_option_comp_time_ms()), //
	    time_ms_f_to_ns(debug_get_float_option_margin_ms()),    //
	    &st->upc);                                              //
	if (xret != XRT_SUCCESS) {
		free(st);
		return false;
	}

	const char *frame_log = debug_get_option_frame_log();
	if (frame_log != NULL) {
		// One file for all sessions of this service, a line per picture that was handed over.
		st->frame_log = fopen(frame_log, "a");
		if (st->frame_log != NULL) {
			fprintf(st->frame_log, "frame,picture_ns,commit_ns,presented_ns,refresh_ns\n");
		}
	}

	*out_ct = &st->base;

	return true;
}

static const char *optional_device_extensions[] = {
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
    VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
};

const struct comp_target_factory comp_target_factory_screen3d = {
    .name = "Window for a 3D screen",
    .identifier = "screen3d",
    .requires_vulkan_for_create = false,
    .is_deferred = true, // No window without an app.
    .required_instance_version = 0,
    .required_instance_extensions = NULL,
    .required_instance_extension_count = 0,
    .optional_device_extensions = optional_device_extensions,
    .optional_device_extension_count = ARRAY_SIZE(optional_device_extensions),
    .detect = factory_detect,
    .create_target = factory_create_target,
};
