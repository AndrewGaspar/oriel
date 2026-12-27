// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Brings the images of apps on another GPU over to the compositor's.
 * @ingroup comp_util
 */

#pragma once

#include "xrt/xrt_compositor.h"

#include "vk/vk_cmd_pool.h"
#include "vk/vk_image_allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * A device of our own on the GPU that apps render with.
 *
 * Without it such an app renders right into memory of the compositor's GPU, which is slow and takes the time of its
 * graphics queue. With it the app's images are ordinary ones on its own GPU, and we copy each finished one with the
 * transfer queue. That is a unit of its own in the GPU, so the copy doesn't wait for what the app does next.
 *
 * @ingroup comp_util
 */
struct comp_relay
{
	struct vk_bundle vk;
};

/*!
 * The images of one swapchain.
 *
 * @ingroup comp_util
 */
struct comp_relay_images
{
	struct comp_relay *relay;

	//! Of its own, a shared one would keep the memory of the most swapchains that there ever were.
	struct vk_cmd_pool pool;

	//! The app's.
	struct vk_image_collection app;

	//! The compositor's, as seen by the app's GPU. Empty if nothing is to be copied, for depth.
	struct vk_image_collection shared;

	VkCommandBuffer cmds[XRT_MAX_SWAPCHAIN_IMAGES];
	VkFence fence;

	//! A copy took too long, the fence can't be used for another one before that is done.
	bool unfinished;

	//! Has the app released the image since it was last copied?
	bool changed[XRT_MAX_SWAPCHAIN_IMAGES];
};

/*!
 * Returns NULL, and says why in the log, if the GPU can't do it.
 *
 * @param comp_vk   The compositor's device, its instance is used and has to live longer.
 * @param gpu_index The apps' GPU.
 * @param any_queue Make do with a queue that isn't only for copying, so that tests can run on any GPU.
 *
 * @public @memberof comp_relay
 */
struct comp_relay *
comp_relay_create(struct vk_bundle *comp_vk, int gpu_index, bool any_queue);

/*!
 * All images have to be destroyed before.
 *
 * @public @memberof comp_relay
 */
void
comp_relay_destroy(struct comp_relay **relay_ptr);

/*!
 * Create the images for a swapchain on both sides.
 *
 * @param relay         The relay.
 * @param comp_vk       The compositor's device.
 * @param info          What the app wants.
 * @param image_count   Number of images.
 * @param[out] out_vkic The compositor's images, destroy them after the relay's.
 * @param[out] out_cri  The relay's.
 *
 * @public @memberof comp_relay
 */
XRT_CHECK_RESULT VkResult
comp_relay_images_create(struct comp_relay *relay,
                         struct vk_bundle *comp_vk,
                         const struct xrt_swapchain_create_info *info,
                         uint32_t image_count,
                         struct vk_image_collection *out_vkic,
                         struct comp_relay_images **out_cri);

/*!
 * Copy an image if it has changed, and wait for that. The app's GPU has to be done with it.
 *
 * @public @memberof comp_relay_images
 */
XRT_CHECK_RESULT VkResult
comp_relay_images_copy(struct comp_relay_images *cri, uint32_t index);

//! @public @memberof comp_relay_images
void
comp_relay_images_destroy(struct comp_relay_images **cri_ptr);

#ifdef __cplusplus
}
#endif
