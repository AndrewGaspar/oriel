// Copyright 2019-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan client side glue to compositor implementation.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup comp_client
 */

#include "vk/vk_compositor_flags.h"

#include "util/u_misc.h"
#include "util/u_handles.h"
#include "util/u_trace_marker.h"
#include "util/u_debug.h"
#include "util/u_time.h"
#include "os/os_time.h"

#include "comp_vk_client.h"
#include "vk/vk_image_allocator.h"


// Prefixed with OXR since the only user right now is the OpenXR state tracker.
DEBUG_GET_ONCE_LOG_OPTION(vulkan_log, "OXR_VULKAN_LOG", U_LOGGING_INFO)

//! How long to wait for the app's GPU before giving up on a barrier.
#define BARRIER_TIMEOUT_NS (1000 * (uint64_t)U_TIME_1MS_IN_NS)

/*!
 * Down-cast helper.
 *
 * @private @memberof client_vk_swapchain
 */
static inline struct client_vk_swapchain *
client_vk_swapchain(struct xrt_swapchain *xsc)
{
	return (struct client_vk_swapchain *)xsc;
}

/*!
 * Helper to get the native swapchain.
 */
static inline struct xrt_swapchain *
to_native_swapchain(struct xrt_swapchain *xsc)
{
	return &client_vk_swapchain(xsc)->xscn->base;
}

/*!
 * Down-cast helper.
 *
 * @private @memberof client_vk_compositor
 */
static inline struct client_vk_compositor *
client_vk_compositor(struct xrt_compositor *xc)
{
	return (struct client_vk_compositor *)xc;
}

/*!
 * Helper to get the native swapchain.
 */
static inline struct xrt_compositor *
to_native_compositor(struct xrt_compositor *xc)
{
	return &client_vk_compositor(xc)->xcn->base;
}


/*
 *
 * Transition helpers.
 *
 */

static VkResult
wait_for_fences(struct client_vk_compositor *c, uint32_t count, const VkFence *fences)
{
	struct vk_bundle *vk = &c->vk;

	VkResult ret = vk->vkWaitForFences(vk->device, count, fences, VK_TRUE, c->gpu_stuck ? 0 : BARRIER_TIMEOUT_NS);
	c->gpu_stuck = ret == VK_TIMEOUT;

	return ret;
}

static xrt_result_t
submit_image_barrier(struct client_vk_swapchain *sc, VkCommandBuffer cmd_buffer, VkFence *fence)
{
	COMP_TRACE_MARKER();

	struct client_vk_compositor *c = sc->c;
	struct vk_bundle *vk = &c->vk;
	VkResult ret;

	if (*fence == VK_NULL_HANDLE) {
		VkFenceCreateInfo fence_info = {
		    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
		};
		ret = vk->vkCreateFence(vk->device, &fence_info, NULL, fence);
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk, "vkCreateFence: %s", vk_result_string(ret));
			*fence = VK_NULL_HANDLE;
			return XRT_ERROR_VULKAN;
		}
	} else {
		// The image has been around since then, so this doesn't wait in practice.
		ret = wait_for_fences(c, 1, fence);
		if (ret == VK_SUCCESS) {
			ret = vk->vkResetFences(vk->device, 1, fence);
		}
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk, "Waiting for the image's last barrier: %s", vk_result_string(ret));
			return XRT_ERROR_FAILED_TO_SUBMIT_VULKAN_COMMANDS;
		}
	}

	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd_buffer,
	};

	// The fence is for destroying the swapchain, nobody waits for it here.
	ret = vk_cmd_pool_submit(vk, &c->pool, 1, &submit_info, *fence);
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vk_cmd_pool_submit: %s %u", vk_result_string(ret), ret);
		// Nothing will ever signal it now.
		vk->vkDestroyFence(vk->device, *fence, NULL);
		*fence = VK_NULL_HANDLE;
		return XRT_ERROR_FAILED_TO_SUBMIT_VULKAN_COMMANDS;
	}

	return XRT_SUCCESS;
}


/*
 *
 * Semaphore helpers.
 *
 */

#ifdef VK_KHR_timeline_semaphore
static xrt_result_t
setup_semaphore(struct client_vk_compositor *c)
{
	xrt_graphics_sync_handle_t handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	struct xrt_compositor_semaphore *xcsem = NULL;
	struct vk_bundle *vk = &c->vk;
	xrt_result_t xret;
	VkResult ret;

	xret = xrt_comp_create_semaphore(&c->xcn->base, &handle, &xcsem);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Failed to create semaphore!");
		return xret;
	}

	VkSemaphore semaphore = VK_NULL_HANDLE;
	ret = vk_create_timeline_semaphore_from_native(vk, handle, &semaphore);
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vkCreateSemaphore: %s", vk_result_string(ret));
		u_graphics_sync_unref(&handle);
		xrt_compositor_semaphore_reference(&xcsem, NULL);
		return XRT_ERROR_VULKAN;
	}

	VK_NAME_SEMAPHORE(vk, semaphore, "timeline semaphore");

	c->sync.semaphore = semaphore;
	c->sync.xcsem = xcsem; // No need to reference.

	return XRT_SUCCESS;
}
#endif


/*
 *
 * Frame submit helpers.
 *
 */

static bool
submit_handle(struct client_vk_compositor *c, xrt_graphics_sync_handle_t sync_handle, xrt_result_t *out_xret)
{
	// Did we get a ready made handle, assume it's in the command stream and call commit directly.
	if (!xrt_graphics_sync_handle_is_valid(sync_handle)) {
		return false;
	}

	// Commit consumes the sync_handle.
	*out_xret = xrt_comp_layer_commit(&c->xcn->base, sync_handle);
	return true;
}

static bool
submit_semaphore(struct client_vk_compositor *c, xrt_result_t *out_xret)
{
#ifdef VK_KHR_timeline_semaphore
	if (c->sync.xcsem == NULL) {
		return false;
	}

	struct vk_bundle *vk = &c->vk;
	VkResult ret;

	VkSemaphore semaphores[1] = {
	    c->sync.semaphore,
	};
	uint64_t values[1] = {
	    ++(c->sync.value),
	};

	VkTimelineSemaphoreSubmitInfo semaphore_submit_info = {
	    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
	    .waitSemaphoreValueCount = 0,
	    .pWaitSemaphoreValues = NULL,
	    .signalSemaphoreValueCount = ARRAY_SIZE(values),
	    .pSignalSemaphoreValues = values,
	};
	VkSubmitInfo submit_info = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .pNext = &semaphore_submit_info,
	    .signalSemaphoreCount = ARRAY_SIZE(semaphores),
	    .pSignalSemaphores = semaphores,
	};

	ret = vk->vkQueueSubmit(   //
	    vk->main_queue->queue, // queue
	    1,                     // submitCount
	    &submit_info,          // pSubmits
	    VK_NULL_HANDLE);       // fence
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vkQueueSubmit: %s", vk_result_string(ret));
		*out_xret = XRT_ERROR_VULKAN;
		return true;
	}

	*out_xret = xrt_comp_layer_commit_with_semaphore( //
	    &c->xcn->base,                                // xc
	    c->sync.xcsem,                                // xcsem
	    values[0]);                                   // value

	return true;
#else
	return false;
#endif
}

static bool
submit_fence(struct client_vk_compositor *c, xrt_result_t *out_xret)
{
	xrt_graphics_sync_handle_t sync_handle = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	struct vk_bundle *vk = &c->vk;
	VkResult ret;

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	// Using sync fds currently to match OpenGL extension.
	bool sync_fence = vk->external.fence_sync_fd;
#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	bool sync_fence = vk->external.fence_win32_handle;
#else
#error "Need port to export fence sync handles"
#endif

	if (!sync_fence) {
		return false;
	}

	{
		COMP_TRACE_IDENT(create_and_submit_fence);

		ret = vk_create_and_submit_fence_native(vk, &sync_handle);
		if (ret != VK_SUCCESS) {
			// This is really bad, log again.
			U_LOG_E("Could not create and submit a native fence!");
			*out_xret = XRT_ERROR_VULKAN;
			return true; // If we fail we should still return.
		}
	}

	*out_xret = xrt_comp_layer_commit(&c->xcn->base, sync_handle);
	return true;
}

static bool
submit_fallback(struct client_vk_compositor *c, xrt_result_t *out_xret)
{
	struct vk_bundle *vk = &c->vk;

	{
		COMP_TRACE_IDENT(device_wait_idle);

		// Last course of action fallback.
		vk_queue_lock(vk->main_queue);
		vk->vkQueueWaitIdle(vk->main_queue->queue);
		vk_queue_unlock(vk->main_queue);
	}

	*out_xret = xrt_comp_layer_commit(&c->xcn->base, XRT_GRAPHICS_SYNC_HANDLE_INVALID);
	return true;
}


/*
 *
 * Swapchain function.
 *
 */

/*!
 * Wait until the GPU is done with the images. An app that destroys a swapchain
 * right after its last frame has work in flight, at least our own barriers, and
 * freeing the memory under it can cost the app its device.
 *
 * Fences and not vkQueueWaitIdle: the queue belongs to the app, and nothing
 * says that it is externally synchronized in xrDestroySwapchain.
 *
 * @return False if the GPU may still use them. If the device is lost it doesn't.
 */
static bool
wait_for_barriers(struct client_vk_swapchain *sc)
{
	struct vk_bundle *vk = &sc->c->vk;

	VkFence fences[2 * XRT_MAX_SWAPCHAIN_IMAGES];
	uint32_t count = 0;
	for (uint32_t i = 0; i < sc->base.base.image_count; i++) {
		if (sc->acquire_fences[i] != VK_NULL_HANDLE) {
			fences[count++] = sc->acquire_fences[i];
		}
		if (sc->release_fences[i] != VK_NULL_HANDLE) {
			fences[count++] = sc->release_fences[i];
		}
	}

	if (count > 0) {
		int64_t before_ns = os_monotonic_get_ns();
		VkResult ret = wait_for_fences(sc->c, count, fences);
		if (ret != VK_SUCCESS) {
			VK_WARN(vk, "The GPU isn't done with a swapchain that is destroyed: %s", vk_result_string(ret));
		}
		if (ret == VK_TIMEOUT) {
			return false;
		}
		VK_DEBUG(vk, "Waited %.2f ms for the GPU before destroying a swapchain",
		         time_ns_to_ms_f(os_monotonic_get_ns() - before_ns));
	}

	for (uint32_t i = 0; i < count; i++) {
		vk->vkDestroyFence(vk->device, fences[i], NULL);
	}

	return true;
}

static void
client_vk_swapchain_destroy(struct xrt_swapchain *xsc)
{
	COMP_TRACE_MARKER();

	struct client_vk_swapchain *sc = client_vk_swapchain(xsc);
	struct client_vk_compositor *c = sc->c;
	struct vk_bundle *vk = &c->vk;

	if (!wait_for_barriers(sc)) {
		c->leaked = true;
		xrt_swapchain_native_reference(&sc->xscn, NULL);
		free(sc);
		return;
	}

	vk_cmd_pool_lock(&c->pool);
	for (uint32_t i = 0; i < sc->base.base.image_count; i++) {
		if (sc->acquire[i] != VK_NULL_HANDLE) {
			vk->vkFreeCommandBuffers(vk->device, c->pool.pool, 1, &sc->acquire[i]);
			sc->acquire[i] = VK_NULL_HANDLE;
		}
		if (sc->release[i] != VK_NULL_HANDLE) {
			vk->vkFreeCommandBuffers(vk->device, c->pool.pool, 1, &sc->release[i]);
			sc->release[i] = VK_NULL_HANDLE;
		}
	}
	vk_cmd_pool_unlock(&c->pool);

	for (uint32_t i = 0; i < sc->base.base.image_count; i++) {
		if (sc->base.images[i] != VK_NULL_HANDLE) {
			vk->vkDestroyImage(vk->device, sc->base.images[i], NULL);
			sc->base.images[i] = VK_NULL_HANDLE;
		}

		if (sc->mems[i] != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, sc->mems[i], NULL);
			sc->mems[i] = VK_NULL_HANDLE;
		}
	}

	// Drop our reference, does NULL checking.
	xrt_swapchain_native_reference(&sc->xscn, NULL);

	free(sc);
}

static xrt_result_t
client_vk_swapchain_acquire_image(struct xrt_swapchain *xsc, uint32_t *out_index)
{
	COMP_TRACE_MARKER();

	struct client_vk_swapchain *sc = client_vk_swapchain(xsc);
	xrt_result_t xret;
	uint32_t index = 0;

	// Pipe down call into native swapchain.
	xret = xrt_swapchain_acquire_image(&sc->xscn->base, &index);
	if (xret != XRT_SUCCESS) {
		return xret;
	}

	// Finally done.
	*out_index = index;

	return XRT_SUCCESS;
}

static xrt_result_t
client_vk_swapchain_wait_image(struct xrt_swapchain *xsc, int64_t timeout_ns, uint32_t index)
{
	COMP_TRACE_MARKER();

	// Pipe down call into native swapchain.
	return xrt_swapchain_wait_image(to_native_swapchain(xsc), timeout_ns, index);
}

static xrt_result_t
client_vk_swapchain_barrier_image(struct xrt_swapchain *xsc, enum xrt_barrier_direction direction, uint32_t index)
{
	COMP_TRACE_MARKER();

	struct client_vk_swapchain *sc = client_vk_swapchain(xsc);
	VkCommandBuffer cmd_buffer = VK_NULL_HANDLE;
	VkFence *fence = NULL;

	switch (direction) {
	case XRT_BARRIER_TO_APP:
		cmd_buffer = sc->acquire[index];
		fence = &sc->acquire_fences[index];
		break;
	case XRT_BARRIER_TO_COMP:
		cmd_buffer = sc->release[index];
		fence = &sc->release_fences[index];
		break;
	default: assert(false);
	}

	return submit_image_barrier(sc, cmd_buffer, fence);
}

static xrt_result_t
client_vk_swapchain_release_image(struct xrt_swapchain *xsc, uint32_t index)
{
	COMP_TRACE_MARKER();

	// Pipe down call into native swapchain.
	return xrt_swapchain_release_image(to_native_swapchain(xsc), index);
}

static xrt_result_t
client_vk_compositor_passthrough_create(struct xrt_compositor *xc, const struct xrt_passthrough_create_info *info)
{
	struct client_vk_compositor *c = client_vk_compositor(xc);

	// Pipe down call into native compositor.
	return xrt_comp_create_passthrough(&c->xcn->base, info);
}

static xrt_result_t
client_vk_compositor_passthrough_layer_create(struct xrt_compositor *xc,
                                              const struct xrt_passthrough_layer_create_info *info)
{
	struct client_vk_compositor *c = client_vk_compositor(xc);

	// Pipe down call into native compositor.
	return xrt_comp_create_passthrough_layer(&c->xcn->base, info);
}

static xrt_result_t
client_vk_compositor_passthrough_destroy(struct xrt_compositor *xc)
{
	struct client_vk_compositor *c = client_vk_compositor(xc);

	// Pipe down call into native compositor.
	return xrt_comp_destroy_passthrough(&c->xcn->base);
}

/*
 *
 * Compositor functions.
 *
 */

static void
client_vk_compositor_destroy(struct xrt_compositor *xc)
{
	COMP_TRACE_MARKER();

	struct client_vk_compositor *c = client_vk_compositor(xc);
	struct vk_bundle *vk = &c->vk;

	if (c->sync.semaphore != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, c->sync.semaphore, NULL);
		c->sync.semaphore = VK_NULL_HANDLE;
	}
	xrt_compositor_semaphore_reference(&c->sync.xcsem, NULL);

	// Now safe to free the pool, unless the GPU is stuck in one of its command buffers.
	if (!c->leaked) {
		vk_cmd_pool_destroy(vk, &c->pool);
	}

	vk_deinit_mutex(vk);

	free(c);
}

static xrt_result_t
client_vk_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	COMP_TRACE_MARKER();

	// Pipe down call into native compositor.
	return xrt_comp_begin_session(to_native_compositor(xc), info);
}

static xrt_result_t
client_vk_compositor_end_session(struct xrt_compositor *xc)
{
	COMP_TRACE_MARKER();

	// Pipe down call into native compositor.
	return xrt_comp_end_session(to_native_compositor(xc));
}

static xrt_result_t
client_vk_compositor_wait_frame(struct xrt_compositor *xc,
                                int64_t *out_frame_id,
                                int64_t *predicted_display_time,
                                int64_t *predicted_display_period)
{
	COMP_TRACE_MARKER();

	// Pipe down call into native compositor.
	return xrt_comp_wait_frame(    //
	    to_native_compositor(xc),  //
	    out_frame_id,              //
	    predicted_display_time,    //
	    predicted_display_period); //
}

static xrt_result_t
client_vk_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	// Pipe down call into native compositor.
	return xrt_comp_begin_frame(to_native_compositor(xc), frame_id);
}

static xrt_result_t
client_vk_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	// Pipe down call into native compositor.
	return xrt_comp_discard_frame(to_native_compositor(xc), frame_id);
}

static xrt_result_t
client_vk_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	COMP_TRACE_MARKER();

	return xrt_comp_layer_begin(to_native_compositor(xc), data);
}

static xrt_result_t
client_vk_compositor_layer_projection(struct xrt_compositor *xc,
                                      struct xrt_device *xdev,
                                      struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                      const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;
	struct xrt_swapchain *xscn[XRT_MAX_VIEWS];

	assert(data->type == XRT_LAYER_PROJECTION);
	for (uint32_t i = 0; i < data->view_count; ++i) {
		xscn[i] = &client_vk_swapchain(xsc[i])->xscn->base;
	}

	xcn = to_native_compositor(xc);

	return xrt_comp_layer_projection(xcn, xdev, xscn, data);
}


static xrt_result_t
client_vk_compositor_layer_stereo_projection_depth(struct xrt_compositor *xc,
                                                   struct xrt_device *xdev,
                                                   struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                                   struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                                   const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;

	struct xrt_swapchain *xscn[XRT_MAX_VIEWS];
	struct xrt_swapchain *d_xscn[XRT_MAX_VIEWS];

	assert(data->type == XRT_LAYER_PROJECTION_DEPTH);

	xcn = to_native_compositor(xc);
	bool client_local_depth = false;
	for (uint32_t i = 0; i < data->view_count; ++i) {
		xscn[i] = to_native_swapchain(xsc[i]);
		d_xscn[i] = to_native_swapchain(d_xsc[i]);
		client_local_depth |= client_vk_swapchain(d_xsc[i])->client_local_depth;
	}

	if (client_local_depth) {
		/*
		 * The application has rendered a valid local depth image, but the
		 * native compositor cannot import it and does not implement depth
		 * reprojection. Submit the colour projection explicitly instead of
		 * handing the server a bookkeeping image and pretending it is depth.
		 * The projection views are a common prefix of both union arms, but
		 * chroma_key is not: copy both explicitly before changing the type.
		 */
		struct xrt_layer_data projection = *data;
		projection.type = XRT_LAYER_PROJECTION;
		for (uint32_t i = 0; i < data->view_count; ++i) {
			projection.proj.v[i] = data->depth.v[i];
		}
		projection.proj.chroma_key = data->depth.chroma_key;
		return xrt_comp_layer_projection(xcn, xdev, xscn, &projection);
	}

	return xrt_comp_layer_projection_depth(xcn, xdev, xscn, d_xscn, data);
}

static xrt_result_t
client_vk_compositor_layer_quad(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc,
                                const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;
	struct xrt_swapchain *xscfb;

	assert(data->type == XRT_LAYER_QUAD);

	xcn = to_native_compositor(xc);
	xscfb = to_native_swapchain(xsc);

	return xrt_comp_layer_quad(xcn, xdev, xscfb, data);
}

static xrt_result_t
client_vk_compositor_layer_cube(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc,
                                const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;
	struct xrt_swapchain *xscfb;

	assert(data->type == XRT_LAYER_CUBE);

	xcn = to_native_compositor(xc);
	xscfb = to_native_swapchain(xsc);

	return xrt_comp_layer_cube(xcn, xdev, xscfb, data);
}

static xrt_result_t
client_vk_compositor_layer_cylinder(struct xrt_compositor *xc,
                                    struct xrt_device *xdev,
                                    struct xrt_swapchain *xsc,
                                    const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;
	struct xrt_swapchain *xscfb;

	assert(data->type == XRT_LAYER_CYLINDER);

	xcn = to_native_compositor(xc);
	xscfb = to_native_swapchain(xsc);

	return xrt_comp_layer_cylinder(xcn, xdev, xscfb, data);
}

static xrt_result_t
client_vk_compositor_layer_equirect1(struct xrt_compositor *xc,
                                     struct xrt_device *xdev,
                                     struct xrt_swapchain *xsc,
                                     const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;
	struct xrt_swapchain *xscfb;

	assert(data->type == XRT_LAYER_EQUIRECT1);

	xcn = to_native_compositor(xc);
	xscfb = to_native_swapchain(xsc);

	return xrt_comp_layer_equirect1(xcn, xdev, xscfb, data);
}

static xrt_result_t
client_vk_compositor_layer_equirect2(struct xrt_compositor *xc,
                                     struct xrt_device *xdev,
                                     struct xrt_swapchain *xsc,
                                     const struct xrt_layer_data *data)
{
	struct xrt_compositor *xcn;
	struct xrt_swapchain *xscfb;

	assert(data->type == XRT_LAYER_EQUIRECT2);

	xcn = to_native_compositor(xc);
	xscfb = to_native_swapchain(xsc);

	return xrt_comp_layer_equirect2(xcn, xdev, xscfb, data);
}

static xrt_result_t
client_vk_compositor_layer_passthrough(struct xrt_compositor *xc,
                                       struct xrt_device *xdev,
                                       const struct xrt_layer_data *data)
{
	struct client_vk_compositor *c = client_vk_compositor(xc);

	assert(data->type == XRT_LAYER_PASSTHROUGH);

	return xrt_comp_layer_passthrough(&c->xcn->base, xdev, data);
}

static xrt_result_t
client_vk_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	COMP_TRACE_MARKER();

	struct client_vk_compositor *c = client_vk_compositor(xc);

	if (c->renderdoc_enabled) {
		struct vk_bundle *vk = &c->vk;
		VkResult ret = vk_cmd_pool_submit_cmd_buffer(vk, &c->pool, c->dcb);
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk, "vk_cmd_pool_submit_cmd_buffer: %s %u", vk_result_string(ret), ret);
			return XRT_ERROR_FAILED_TO_SUBMIT_VULKAN_COMMANDS;
		}
	}

	xrt_result_t xret = XRT_SUCCESS;
	if (submit_handle(c, sync_handle, &xret)) {
		return xret;
	} else if (submit_semaphore(c, &xret)) {
		return xret;
	} else if (submit_fence(c, &xret)) {
		return xret;
	} else if (submit_fallback(c, &xret)) {
		return xret;
	} else {
		// Really bad state.
		return XRT_ERROR_VULKAN;
	}
}

/*
 * D32S8 cannot be exported by RADV as a linear dma-buf on the AMD compositor
 * device used by the cross-GPU setup. Keep that depth swapchain local to the
 * Vulkan client instead. The native compositor only needs an ordinary tiny
 * swapchain to retain its existing, well-tested image availability state
 * machine: WiVRn does not consume projection depth in either rendering path.
 */
#define CLIENT_LOCAL_DEPTH_FORMAT VK_FORMAT_D32_SFLOAT_S8_UINT
#define CLIENT_LOCAL_DEPTH_BACKING_FORMAT VK_FORMAT_R8G8B8A8_UNORM

enum xrt_swapchain_usage_bits
client_vk_local_depth_required_usage(void)
{
	return XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL | XRT_SWAPCHAIN_USAGE_SAMPLED | XRT_SWAPCHAIN_USAGE_TRANSFER_SRC |
	       XRT_SWAPCHAIN_USAGE_TRANSFER_DST | XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT;
}

bool
client_vk_is_local_depth_format_supported(struct vk_bundle *vk)
{
	return vk_csci_is_local_image_format_supported(vk, CLIENT_LOCAL_DEPTH_FORMAT, 0,
	                                               client_vk_local_depth_required_usage());
}

void
client_vk_prepare_local_depth_create_info(const struct xrt_swapchain_create_info *info,
                                          const struct xrt_swapchain_create_properties *xsccp,
                                          struct xrt_swapchain_create_info *out_info)
{
	*out_info = *info;
	out_info->bits |= xsccp->extra_bits | XRT_SWAPCHAIN_USAGE_TRANSFER_SRC | XRT_SWAPCHAIN_USAGE_TRANSFER_DST;
}

static bool
is_client_local_depth(const struct client_vk_compositor *c, const struct xrt_swapchain_create_info *info)
{
	return c->client_local_depth_supported && info->format == CLIENT_LOCAL_DEPTH_FORMAT &&
	       (info->bits & XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL) != 0 &&
	       (info->create & XRT_SWAPCHAIN_CREATE_PROTECTED_CONTENT) == 0;
}

static struct xrt_swapchain_create_info
make_client_local_depth_backing_info(const struct xrt_swapchain_create_info *info)
{
	struct xrt_swapchain_create_info backing = XRT_STRUCT_INIT;
	backing.create = info->create & XRT_SWAPCHAIN_CREATE_STATIC_IMAGE;
	backing.bits = XRT_SWAPCHAIN_USAGE_SAMPLED;
	backing.format = CLIENT_LOCAL_DEPTH_BACKING_FORMAT;
	backing.sample_count = 1;
	backing.width = 1;
	backing.height = 1;
	backing.face_count = 1;
	backing.array_size = 1;
	backing.mip_count = 1;
	return backing;
}

static bool
native_compositor_has_format(const struct client_vk_compositor *c, VkFormat format)
{
	for (uint32_t i = 0; i < c->xcn->base.info.format_count; i++) {
		if (c->xcn->base.info.formats[i] == format) {
			return true;
		}
	}
	return false;
}

static bool
client_local_depth_supported(struct client_vk_compositor *c)
{
	return c->cross_device && native_compositor_has_format(c, CLIENT_LOCAL_DEPTH_BACKING_FORMAT) &&
	       client_vk_is_local_depth_format_supported(&c->vk);
}

static xrt_result_t
client_vk_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                                     const struct xrt_swapchain_create_info *info,
                                                     struct xrt_swapchain_create_properties *xsccp)
{
	struct client_vk_compositor *c = client_vk_compositor(xc);
	if (!is_client_local_depth(c, info)) {
		return xrt_comp_get_swapchain_create_properties(to_native_compositor(xc), info, xsccp);
	}

	const struct xrt_swapchain_create_info backing = make_client_local_depth_backing_info(info);
	return xrt_comp_get_swapchain_create_properties(to_native_compositor(xc), &backing, xsccp);
}

static xrt_result_t
client_vk_swapchain_create(struct xrt_compositor *xc,
                           const struct xrt_swapchain_create_info *info,
                           struct xrt_swapchain **out_xsc)
{
	COMP_TRACE_MARKER();

	struct client_vk_compositor *c = client_vk_compositor(xc);
	struct vk_bundle *vk = &c->vk;
	VkResult ret;
	xrt_result_t xret;
	const bool client_local_depth = is_client_local_depth(c, info);
	struct xrt_swapchain_create_info backing_info = make_client_local_depth_backing_info(info);

	struct xrt_swapchain_create_properties xsccp = XRT_STRUCT_INIT;
	xret =
	    xrt_comp_get_swapchain_create_properties(&c->xcn->base, client_local_depth ? &backing_info : info, &xsccp);
	if (xret != XRT_SUCCESS) {
		VK_ERROR(vk, "Failed to get create properties: %u", xret);
		return xret;
	}

	// Update the create info.
	struct xrt_swapchain_create_info xinfo;
	if (client_local_depth) {
		/*
		 * DXVK's Vulkan-image D3D11 wrapper exposes transfers as an
		 * implementation capability even when OpenXR did not request them.
		 * Allocate the borrowed image with the same usage superset DXVK records.
		 */
		client_vk_prepare_local_depth_create_info(info, &xsccp, &xinfo);
	} else {
		xinfo = *info;
		xinfo.bits |= xsccp.extra_bits;
	}

	/*
	 * Tell the allocator, which lives on the compositor's device, that
	 * these images have to be importable by ours.
	 */
	xinfo.cross_device = c->cross_device;
	const struct xrt_swapchain_create_info *native_info = client_local_depth ? &backing_info : &xinfo;

	if (xinfo.cross_device && !client_local_depth) {
		/*
		 * Ask our own device whether it could import what is about to be
		 * allocated, before anything is allocated. The compositor's
		 * device is not the binding constraint here: it is generally the
		 * more permissive of the two, and it is the import that fails.
		 *
		 * The array size is the term that matters in practice. Drivers
		 * apply far tighter array limits to explicit-modifier images than
		 * to ordinary ones -- one layer, on at least one driver in wide
		 * use -- so a multiview swapchain simply cannot cross a device
		 * boundary there. There is no quiet way out of that: the choice
		 * of allocation is made once, for the whole swapchain, by the
		 * device that does not have the problem, and an opaque
		 * same-device image would be unimportable here for every layer
		 * count including one. So it is refused, in the call the
		 * application made, with a reason.
		 */
		ret = vk_check_dma_buf_import_support(vk, (VkFormat)xinfo.format, xinfo.bits, VK_DMA_BUF_MOD_LINEAR,
		                                      xinfo.array_size);
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk,
			         "Cannot create a %ux%u %s swapchain of %u array layer(s) that this device and the "
			         "compositor's can share; see the preceding message for which property could not be "
			         "met",
			         xinfo.width, xinfo.height, vk_format_string((VkFormat)xinfo.format), xinfo.array_size);
			return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
		}
	}

	struct xrt_swapchain_native *xscn = NULL; // Has to be NULL.
	xret = xrt_comp_native_create_swapchain(c->xcn, native_info, &xscn);

	if (xret != XRT_SUCCESS) {
		return xret;
	}
	assert(xscn != NULL);

	struct xrt_swapchain *xsc = &xscn->base;

	VkAccessFlags barrier_access_mask = vk_csci_get_barrier_access_mask(xinfo.bits);

	VkImageLayout barrier_optimal_layout = vk_csci_get_barrier_optimal_layout(xinfo.format);
	assert(barrier_optimal_layout != VK_IMAGE_LAYOUT_UNDEFINED);

	VkImageAspectFlags barrier_aspect_mask = vk_csci_get_barrier_aspect_mask(xinfo.format);
	assert(barrier_aspect_mask != 0);

	struct client_vk_swapchain *sc = U_TYPED_CALLOC(struct client_vk_swapchain);
	sc->base.base.destroy = client_vk_swapchain_destroy;
	sc->base.base.acquire_image = client_vk_swapchain_acquire_image;
	sc->base.base.wait_image = client_vk_swapchain_wait_image;
	sc->base.base.barrier_image = client_vk_swapchain_barrier_image;
	sc->base.base.release_image = client_vk_swapchain_release_image;
	sc->base.base.reference.count = 1;
	sc->base.base.image_count = xsc->image_count; // Fetch the number of images from the native swapchain.
	sc->c = c;
	sc->xscn = xscn;
	sc->client_local_depth = client_local_depth;

	if (client_local_depth) {
		struct vk_image_collection local_images = XRT_STRUCT_INIT;
		xinfo.cross_device = false;
		ret = vk_ic_allocate_local(vk, &xinfo, xsc->image_count, &local_images);
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk, "Failed to allocate the client-local %ux%u %s depth swapchain: %s", xinfo.width,
			         xinfo.height, vk_format_string((VkFormat)xinfo.format), vk_result_string(ret));
			xrt_swapchain_native_reference(&sc->xscn, NULL);
			free(sc);
			return XRT_ERROR_SWAPCHAIN_FLAG_VALID_BUT_UNSUPPORTED;
		}

		for (uint32_t i = 0; i < xsc->image_count; i++) {
			sc->base.images[i] = local_images.images[i].handle;
			sc->mems[i] = local_images.images[i].memory;
			local_images.images[i].handle = VK_NULL_HANDLE;
			local_images.images[i].memory = VK_NULL_HANDLE;
		}
		vk_ic_destroy(vk, &local_images);

		VK_WARN(vk,
		        "Using client-local %s images because the compositor GPU cannot export this depth format; "
		        "projection depth will be accepted but omitted from compositor submission because WiVRn does "
		        "not perform depth reprojection",
		        vk_format_string((VkFormat)xinfo.format));
	} else {
		for (uint32_t i = 0; i < xsc->image_count; i++) {
			ret = vk_create_image_from_native(vk, &xinfo, &xscn->images[i], &sc->base.images[i],
			                                  &sc->mems[i]);

			if (ret != VK_SUCCESS) {
				return XRT_ERROR_VULKAN;
			}

			VK_NAME_IMAGE(vk, sc->base.images[i], "vk_image_collection image");
			VK_NAME_DEVICE_MEMORY(vk, sc->mems[i], "vk_image_collection device_memory");
		}
	}

	vk_cmd_pool_lock(&c->pool);
	const VkCommandBufferUsageFlags flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;

	// Prerecord command buffers for swapchain image ownership/layout transitions
	for (uint32_t i = 0; i < xsc->image_count; i++) {
		ret = vk_cmd_pool_create_and_begin_cmd_buffer_locked(vk, &c->pool, flags, &sc->acquire[i]);
		if (ret != VK_SUCCESS) {
			vk_cmd_pool_unlock(&c->pool);
			return XRT_ERROR_VULKAN;
		}
		VK_NAME_COMMAND_BUFFER(vk, sc->acquire[i], "client_vk_swapchain acquire command buffer");
		ret = vk_cmd_pool_create_and_begin_cmd_buffer_locked(vk, &c->pool, flags, &sc->release[i]);
		if (ret != VK_SUCCESS) {
			vk_cmd_pool_unlock(&c->pool);
			return XRT_ERROR_VULKAN;
		}
		VK_NAME_COMMAND_BUFFER(vk, sc->release[i], "client_vk_swapchain release command buffer");

		VkImageSubresourceRange subresource_range = {
		    .aspectMask = barrier_aspect_mask,
		    .baseMipLevel = 0,
		    .levelCount = VK_REMAINING_MIP_LEVELS,
		    .baseArrayLayer = 0,
		    .layerCount = VK_REMAINING_ARRAY_LAYERS,
		};

		VkImageMemoryBarrier acquire = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = barrier_access_mask,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = barrier_optimal_layout,
		    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .image = sc->base.images[i],
		    .subresourceRange = subresource_range,
		};

		VkImageMemoryBarrier release = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = barrier_access_mask,
		    .dstAccessMask = 0,
		    .oldLayout = barrier_optimal_layout,
		    .newLayout = client_local_depth ? barrier_optimal_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .srcQueueFamilyIndex = client_local_depth ? VK_QUEUE_FAMILY_IGNORED : vk->main_queue->family_index,
		    /*
		     * Who is being handed the image.
		     *
		     * VK_QUEUE_FAMILY_EXTERNAL says "another queue family outside
		     * this instance, on an implementation compatible with mine",
		     * which lets a driver leave the image in a private layout the
		     * peer is assumed to understand. On the same device that is
		     * true and harmless -- and, since nothing acquires it, it has
		     * never had to be true.
		     *
		     * Across a device boundary it is not true: the compositor's
		     * driver is another vendor's. VK_QUEUE_FAMILY_FOREIGN_EXT is
		     * the transfer that says so, and obliges this driver to leave
		     * the memory in the state the modifier advertises rather than
		     * one only it can read. The compositor performs the matching
		     * acquire; both halves name the same two layouts, as a queue
		     * family ownership transfer with a layout change requires.
		     */
		    .dstQueueFamilyIndex =
		        client_local_depth ? VK_QUEUE_FAMILY_IGNORED
		                           : (c->cross_device ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL),
		    .image = sc->base.images[i],
		    .subresourceRange = subresource_range,
		};

		//! @todo less conservative pipeline stage masks based on usage
		vk->vkCmdPipelineBarrier(               //
		    sc->acquire[i],                     // commandBuffer
		    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,  // srcStageMask
		    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, // dstStageMask
		    0,                                  // dependencyFlags
		    0,                                  // memoryBarrierCount
		    NULL,                               // pMemoryBarriers
		    0,                                  // bufferMemoryBarrierCount
		    NULL,                               // pBufferMemoryBarriers
		    1,                                  // imageMemoryBarrierCount
		    &acquire);                          // pImageMemoryBarriers

		vk->vkCmdPipelineBarrier(                 //
		    sc->release[i],                       // commandBuffer
		    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,   // srcStageMask
		    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, // dstStageMask
		    0,                                    // dependencyFlags
		    0,                                    // memoryBarrierCount
		    NULL,                                 // pMemoryBarriers
		    0,                                    // bufferMemoryBarrierCount
		    NULL,                                 // pBufferMemoryBarriers
		    1,                                    // imageMemoryBarrierCount
		    &release);                            // pImageMemoryBarriers

		ret = vk->vkEndCommandBuffer(sc->acquire[i]);
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk, "vkEndCommandBuffer: %s", vk_result_string(ret));
			vk_cmd_pool_unlock(&c->pool);
			return XRT_ERROR_VULKAN;
		}
		ret = vk->vkEndCommandBuffer(sc->release[i]);
		if (ret != VK_SUCCESS) {
			VK_ERROR(vk, "vkEndCommandBuffer: %s", vk_result_string(ret));
			vk_cmd_pool_unlock(&c->pool);
			return XRT_ERROR_VULKAN;
		}
	}
	vk_cmd_pool_unlock(&c->pool);


	*out_xsc = &sc->base.base;

	return XRT_SUCCESS;
}

/*!
 * Is this client's Vulkan device a different device than the compositor's?
 *
 * Answered from the two deviceUUIDs rather than from anything the caller
 * believes, because the whole point is that a mismatch changes which external
 * handle types are even legal: OPAQUE_FD memory and OPAQUE_FD semaphores are
 * specified to be importable only where deviceUUID and driverUUID match, and a
 * failed cross-vendor OPAQUE_FD import has been observed to leave the
 * importing device in a degraded state. So the identity is established up
 * front and the doomed negotiation is never attempted.
 */
static bool
determine_cross_device(struct client_vk_compositor *c, const xrt_uuid_t *compositor_deviceUUID)
{
	struct vk_bundle *vk = &c->vk;

	if (compositor_deviceUUID == NULL) {
		// Caller does not know, keep the historical behaviour.
		return false;
	}

	/*
	 * Nothing read xrt_system_compositor_info::compositor_vk_deviceUUID
	 * before this, so a compositor that never filled it in would look like
	 * a device that differs from every client and quietly move all of them
	 * onto the cross device paths. An all zero UUID means "not set".
	 */
	const xrt_uuid_t zero_uuid = XRT_STRUCT_INIT;
	if (memcmp(compositor_deviceUUID->data, zero_uuid.data, XRT_UUID_SIZE) == 0) {
		VK_WARN(vk, "The compositor did not report a device UUID, assuming the client is on the same device");
		return false;
	}

	VkPhysicalDeviceIDProperties id_props = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
	};
	VkPhysicalDeviceProperties2 props = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
	    .pNext = &id_props,
	};

	vk->vkGetPhysicalDeviceProperties2(vk->physical_device, &props);

	if (memcmp(id_props.deviceUUID, compositor_deviceUUID->data, XRT_UUID_SIZE) == 0) {
		return false;
	}

	VK_INFO(vk, "Client and compositor are on different Vulkan devices, using cross device swapchains");

	return true;
}

struct client_vk_compositor *
client_vk_compositor_create(struct xrt_compositor_native *xcn,
                            VkInstance instance,
                            PFN_vkGetInstanceProcAddr getProc,
                            VkPhysicalDevice physicalDevice,
                            const xrt_uuid_t *compositor_deviceUUID,
                            VkDevice device,
                            bool external_fence_fd_enabled,
                            bool external_semaphore_fd_enabled,
                            bool timeline_semaphore_enabled,
                            bool image_format_list_enabled,
                            bool dma_buf_modifier_enabled,
                            bool debug_utils_enabled,
                            bool renderdoc_enabled,
                            uint32_t queueFamilyIndex,
                            uint32_t queueIndex)
{
	COMP_TRACE_MARKER();

	xrt_result_t xret;
	VkResult ret;
	struct client_vk_compositor *c = U_TYPED_CALLOC(struct client_vk_compositor);

	c->base.get_swapchain_create_properties = client_vk_compositor_get_swapchain_create_properties;
	c->base.create_swapchain = client_vk_swapchain_create;
	c->base.create_passthrough = client_vk_compositor_passthrough_create;
	c->base.create_passthrough_layer = client_vk_compositor_passthrough_layer_create;
	c->base.destroy_passthrough = client_vk_compositor_passthrough_destroy;
	c->base.begin_session = client_vk_compositor_begin_session;
	c->base.end_session = client_vk_compositor_end_session;
	c->base.wait_frame = client_vk_compositor_wait_frame;
	c->base.begin_frame = client_vk_compositor_begin_frame;
	c->base.discard_frame = client_vk_compositor_discard_frame;
	c->base.layer_begin = client_vk_compositor_layer_begin;
	c->base.layer_projection = client_vk_compositor_layer_projection;
	c->base.layer_projection_depth = client_vk_compositor_layer_stereo_projection_depth;
	c->base.layer_quad = client_vk_compositor_layer_quad;
	c->base.layer_cube = client_vk_compositor_layer_cube;
	c->base.layer_cylinder = client_vk_compositor_layer_cylinder;
	c->base.layer_equirect1 = client_vk_compositor_layer_equirect1;
	c->base.layer_equirect2 = client_vk_compositor_layer_equirect2;
	c->base.layer_passthrough = client_vk_compositor_layer_passthrough;
	c->base.layer_commit = client_vk_compositor_layer_commit;
	c->base.destroy = client_vk_compositor_destroy;

	c->xcn = xcn;
	// passthrough our formats from the native compositor to the client
	for (uint32_t i = 0; i < xcn->base.info.format_count; i++) {
		c->base.info.formats[i] = xcn->base.info.formats[i];
	}

	c->base.info.format_count = xcn->base.info.format_count;
	c->renderdoc_enabled = renderdoc_enabled;

	// Default to info.
	enum u_logging_level log_level = debug_get_log_option_vulkan_log();

	ret = vk_init_from_given(          //
	    &c->vk,                        // vk_bundle
	    getProc,                       // vkGetInstanceProcAddr
	    instance,                      // instance
	    physicalDevice,                // physical_device
	    device,                        // device
	    queueFamilyIndex,              // queue_family_index
	    queueIndex,                    // queue_index
	    external_fence_fd_enabled,     // external_fence_fd_enabled
	    external_semaphore_fd_enabled, // external_semaphore_fd_enabled
	    timeline_semaphore_enabled,    // timeline_semaphore_enabled
	    image_format_list_enabled,     // image_format_list_enabled
	    dma_buf_modifier_enabled,      // dma_buf_modifier_enabled
	    debug_utils_enabled,           // debug_utils_enabled
	    log_level);                    // log_level
	if (ret != VK_SUCCESS) {
		goto err_free;
	}

	ret = vk_init_mutex(&c->vk);
	if (ret != VK_SUCCESS) {
		goto err_free;
	}

	c->cross_device = determine_cross_device(c, compositor_deviceUUID);
	c->client_local_depth_supported = client_local_depth_supported(c);
	if (c->client_local_depth_supported) {
		bool already_listed = false;
		for (uint32_t i = 0; i < c->base.info.format_count; i++) {
			already_listed |= c->base.info.formats[i] == CLIENT_LOCAL_DEPTH_FORMAT;
		}

		if (!already_listed && c->base.info.format_count < XRT_MAX_SWAPCHAIN_FORMATS) {
			c->base.info.formats[c->base.info.format_count++] = CLIENT_LOCAL_DEPTH_FORMAT;
			VK_INFO((&c->vk), "Advertising %s through the cross-device client-local depth path",
			        vk_format_string(CLIENT_LOCAL_DEPTH_FORMAT));
		} else if (!already_listed) {
			VK_WARN((&c->vk),
			        "Cannot advertise %s through the client-local depth path: the swapchain format list is "
			        "full",
			        vk_format_string(CLIENT_LOCAL_DEPTH_FORMAT));
		}
	}

	ret = vk_cmd_pool_init(&c->vk, &c->pool, 0);
	if (ret != VK_SUCCESS) {
		goto err_mutex;
	}

	VK_NAME_COMMAND_POOL(&c->vk, c->pool.pool, "client_vk_compositor command pool");

#ifdef VK_KHR_timeline_semaphore
	/*
	 * The per frame client to compositor sync has four fallbacks and this is
	 * the second of them: a timeline semaphore the compositor creates and
	 * this client imports through an OPAQUE_FD handle. OPAQUE_FD semaphores
	 * are specified to be importable only where deviceUUID and driverUUID
	 * match the exporter's, so on a client that renders on another device
	 * the import is guaranteed to fail — and failing it is not free. A
	 * failed cross-vendor OPAQUE_FD semaphore import has been measured to
	 * leave the importing device unable to allocate images in device local
	 * memory for the rest of that VkDevice's life, silently relocating every
	 * later allocation into system memory. So the negotiation is not tried
	 * and caught: device identity is settled first and the doomed attempt is
	 * never made.
	 *
	 * The next fallback, submit_fence, exports a SYNC_FD fence, which the
	 * spec places no device restriction on and which genuinely orders work
	 * between two vendors' GPUs. It is what a cross-device client wants
	 * anyway, and the compositor's wait is host side regardless.
	 */
	if (c->cross_device) {
		VK_INFO((&c->vk),
		        "Client renders on another device: skipping the OPAQUE_FD timeline semaphore and using the "
		        "sync_fd fence path");

		if (!c->vk.external.fence_sync_fd) {
			VK_WARN((&c->vk),
			        "This device cannot export sync_fd fences either, per frame sync will fall back to "
			        "vkQueueWaitIdle");
		}
	} else if (vk_can_import_and_export_timeline_semaphore(&c->vk)) {
		xret = setup_semaphore(c);
		if (xret == XRT_ERROR_IPC_FAILURE) {
			/*
			 * The connection to the compositor is gone, which the
			 * semaphore is only the messenger for. Nothing later
			 * will work either, so fail here where it is legible.
			 */
			VK_ERROR((&c->vk), "Lost the compositor connection while setting up the timeline semaphore");
			goto err_pool;
		} else if (xret != XRT_SUCCESS) {
			/*
			 * Not fatal. setup_semaphore leaves c->sync.xcsem NULL
			 * when it fails, so submit_semaphore declines and the
			 * fence path takes over. Aborting compositor creation
			 * here instead would turn a degraded sync path into a
			 * failed session.
			 */
			VK_WARN((&c->vk), "Could not set up the timeline semaphore, using the fence path instead");
		}
	}
#endif

	// Get max texture size.
	{
		struct vk_bundle *vk = &c->vk;
		VkPhysicalDeviceProperties pdp;
		vk->vkGetPhysicalDeviceProperties(vk->physical_device, &pdp);
		c->base.info.max_texture_size = pdp.limits.maxImageDimension2D;
	}

	if (!c->renderdoc_enabled) {
		return c;
	}

	struct vk_bundle *vk = &c->vk;
	if (!vk->has_EXT_debug_utils) {
		c->renderdoc_enabled = false;
		return c;
	}

	// Create a no-op VkCommandBuffer and submit it to the VkQueue, just for inserting a debug label into
	// RenderDoc for triggering the capture.
	ret = vk_cmd_pool_create_begin_insert_label_and_end_cmd_buffer_locked(
	    vk, &c->pool, "vr-marker,frame_end,type,application", &c->dcb);
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vk_cmd_pool_create_insert_debug_label_and_end_cmd_buffer: %s", vk_result_string(ret));
		goto err_pool;
	}

	return c;

err_pool:
	vk_cmd_pool_destroy(&c->vk, &c->pool);
err_mutex:
	vk_deinit_mutex(&c->vk);
err_free:
	free(c);

	return NULL;
}

xrt_result_t
client_vk_compositor_blit_to_swapchain(struct client_vk_compositor *c,
                                       struct xrt_swapchain *xsc,
                                       const struct vk_cmd_first_mip_image *src_image,
                                       const struct vk_cmd_blit_image_params *src_params,
                                       uint32_t dst_index,
                                       const struct vk_cmd_blit_image_params *dst_params)
{
	COMP_TRACE_MARKER();

	struct client_vk_swapchain *sc = client_vk_swapchain(xsc);
	struct vk_bundle *vk = &c->vk;
	VkCommandBuffer cmd_buffer = VK_NULL_HANDLE;
	VkResult ret;

	vk_cmd_pool_lock(&c->pool);

	ret = vk_cmd_pool_create_and_begin_cmd_buffer_locked(vk, &c->pool, 0, &cmd_buffer);
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vk_cmd_pool_create_and_begin_cmd_buffer_locked: %s", vk_result_string(ret));
		vk_cmd_pool_unlock(&c->pool);
		return XRT_ERROR_VULKAN;
	}

	struct vk_cmd_image_transfer_info blit_info = {
	    .src =
	        {
	            .params = *src_params,
	            .fm_image = *src_image,
	        },
	    .dst =
	        {
	            .params = *dst_params,
	            .fm_image =
	                {
	                    .base_array_layer = 0,
	                    .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
	                    .image = sc->base.images[dst_index],
	                },
	        },
	};

	vk_cmd_blit_image_locked(vk, cmd_buffer, &blit_info);

	ret = vk_cmd_pool_end_submit_wait_and_free_cmd_buffer_locked(vk, &c->pool, cmd_buffer);
	vk_cmd_pool_unlock(&c->pool);

	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vk_cmd_pool_end_submit_wait_and_free_cmd_buffer_locked: %s", vk_result_string(ret));
		return XRT_ERROR_VULKAN;
	}

	return XRT_SUCCESS;
}
