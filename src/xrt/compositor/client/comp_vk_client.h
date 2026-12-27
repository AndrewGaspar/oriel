// Copyright 2019-2024, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vulkan client side glue to compositor header.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup comp_client
 */

#pragma once

#include "vk/vk_helpers.h"
#include "vk/vk_cmd_pool.h"
#include "xrt/xrt_gfx_vk.h"

#ifdef __cplusplus
extern "C" {
#endif


/*
 *
 * Structs
 *
 */

struct client_vk_compositor;

/*!
 * Wraps the real compositor swapchain providing a Vulkan based interface.
 *
 * Almost a one to one mapping to a OpenXR swapchain.
 *
 * @ingroup comp_client
 * @implements xrt_swapchain_vk
 */
struct client_vk_swapchain
{
	struct xrt_swapchain_vk base;

	//! Owning reference to the backing native swapchain.
	struct xrt_swapchain_native *xscn;

	//! Non-owning reference to our parent compositor.
	struct client_vk_compositor *c;

	/*!
	 * The application-visible images live only on the client's Vulkan device.
	 *
	 * Used for depth formats which cannot be represented by the dma-buf path
	 * shared with a compositor on another GPU. The native swapchain remains as
	 * a tiny bookkeeping swapchain for image availability; its images are never
	 * exposed to the application or submitted as depth.
	 */
	bool client_local_depth;

	// Memory
	VkDeviceMemory mems[XRT_MAX_SWAPCHAIN_IMAGES];

	// Prerecorded swapchain image ownership/layout transition barriers
	VkCommandBuffer acquire[XRT_MAX_SWAPCHAIN_IMAGES];
	VkCommandBuffer release[XRT_MAX_SWAPCHAIN_IMAGES];

	/*!
	 * Signaled when the last submit of the barrier above is done, and so
	 * everything that the app submitted before it. Created at the first
	 * submit, so a fence that isn't VK_NULL_HANDLE has been submitted.
	 */
	VkFence acquire_fences[XRT_MAX_SWAPCHAIN_IMAGES];
	VkFence release_fences[XRT_MAX_SWAPCHAIN_IMAGES];
};

enum xrt_swapchain_usage_bits
client_vk_local_depth_required_usage(void);

bool
client_vk_is_local_depth_format_supported(struct vk_bundle *vk);

void
client_vk_prepare_local_depth_create_info(const struct xrt_swapchain_create_info *info,
                                          const struct xrt_swapchain_create_properties *xsccp,
                                          struct xrt_swapchain_create_info *out_info);

/*!
 * @class client_vk_compositor
 *
 * Wraps the real compositor providing a Vulkan based interface.
 *
 * @ingroup comp_client
 * @implements xrt_compositor
 */
struct client_vk_compositor
{
	struct xrt_compositor base;

	//! Owning reference to the backing native compositor
	struct xrt_compositor_native *xcn;

	struct
	{
		VkSemaphore semaphore;
		struct xrt_compositor_semaphore *xcsem;
		uint64_t value;
	} sync;

	struct vk_bundle vk;

	struct vk_cmd_pool pool;

	/*!
	 * The GPU didn't get done with a barrier in a long time. Nobody waits that
	 * long again until it does, or an app with many swapchains would appear to
	 * hang when it quits.
	 */
	bool gpu_stuck;

	//! Something that the GPU may still use was not destroyed, it goes with the app's device.
	bool leaked;

	/*!
	 * Does this client render on a different device than the compositor?
	 *
	 * Decided once, from the two deviceUUIDs, at creation time. Drives both
	 * how swapchain images have to be allocated (dma-buf with an explicit
	 * DRM format modifier) and which per frame sync path may be used.
	 */
	bool cross_device;

	//! Can this client use a local D32S8 swapchain with native bookkeeping?
	bool client_local_depth_supported;

	bool renderdoc_enabled;
	VkCommandBuffer dcb;
};


/*
 *
 * Functions and helpers.
 *
 */


/*!
 * Create a new client_vk_compositor.
 *
 * Takes ownership of provided xcn.
 *
 * @public @memberof client_vk_compositor
 * @see xrt_compositor_native
 */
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
                            uint32_t queueIndex);

/*!
 * Blit a Vulkan image to a swapchain image.
 *
 * @public @memberof client_vk_compositor
 * @param c Client compositor to use for blit.
 * @param xsc Swapchain to blit to, must be a client_vk_swapchain.
 * @param src_image Source image to blit from, must be compatible with the swapchain format.
 * @param src_params Blit parameters for the source image.
 * @param dst_index Index of the swapchain image to blit to.
 * @param dst_params Blit parameters for the destination image.
 * @return XRT_SUCCESS on success, XRT_ERROR_VULKAN if a Vulkan error occurred.
 */
xrt_result_t
client_vk_compositor_blit_to_swapchain(struct client_vk_compositor *c,
                                       struct xrt_swapchain *xsc,
                                       const struct vk_cmd_first_mip_image *src_image,
                                       const struct vk_cmd_blit_image_params *src_params,
                                       uint32_t dst_index,
                                       const struct vk_cmd_blit_image_params *dst_params);


#ifdef __cplusplus
}
#endif
