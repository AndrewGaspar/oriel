// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Brings the images of apps on another GPU over to the compositor's.
 * @ingroup comp_util
 */

#include "util/u_handles.h"
#include "util/u_misc.h"
#include "util/u_trace_marker.h"

#include "vk/vk_cmd.h"
#include "vk/vk_compositor_flags.h"
#include "vk/vk_helpers.h"

#include "comp_relay.h"

//! A copy takes some milliseconds, after this the GPU is gone.
#define COPY_TIMEOUT_NS (2 * (uint64_t)U_TIME_1S_IN_NS)

static const char *const device_extensions[] = {
    VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,             //
    VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,      //
    VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,            //
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,         //
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,           //
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,        //
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,        //
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,     //
    VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, //
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,         //
    VK_KHR_MAINTENANCE_1_EXTENSION_NAME,             //
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,  //
    VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,        //
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,   //
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, //
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,      //
};


/*
 *
 * Device.
 *
 */

static bool
has_extensions(struct vk_bundle *comp_vk, VkPhysicalDevice phys)
{
	VkExtensionProperties *props = NULL;
	uint32_t count = 0;
	VkResult ret = vk_enumerate_physical_device_extension_properties(comp_vk, phys, NULL, &count, &props);
	if (ret != VK_SUCCESS) {
		return false;
	}

	bool all = true;
	for (size_t i = 0; i < ARRAY_SIZE(device_extensions); i++) {
		bool found = false;
		for (uint32_t k = 0; k < count && !found; k++) {
			found = strcmp(props[k].extensionName, device_extensions[i]) == 0;
		}
		if (!found) {
			VK_WARN(comp_vk, "The apps' GPU lacks %s", device_extensions[i]);
			all = false;
		}
	}

	free(props);

	return all;
}

//! A family that can copy and nothing else, those are the units that work beside the graphics queue.
static bool
find_transfer_family(struct vk_bundle *comp_vk, VkPhysicalDevice phys, bool any_queue, uint32_t *out_family)
{
	VkQueueFamilyProperties props[32];
	uint32_t count = ARRAY_SIZE(props);
	comp_vk->vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, props);

	const VkQueueFlags ignored = VK_QUEUE_TRANSFER_BIT | VK_QUEUE_SPARSE_BINDING_BIT | VK_QUEUE_PROTECTED_BIT;
	for (uint32_t i = 0; i < count; i++) {
		if ((props[i].queueFlags & VK_QUEUE_TRANSFER_BIT) != 0 && (props[i].queueFlags & ~ignored) == 0) {
			*out_family = i;
			return true;
		}
	}

	// The first one is for graphics everywhere, which can also copy.
	*out_family = 0;
	return any_queue;
}

static VkResult
create_device(struct vk_bundle *comp_vk, VkPhysicalDevice phys, uint32_t family, VkDevice *out_device)
{
	const float priority = 1.0f;
	const VkDeviceQueueCreateInfo queue_info = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
	    .queueFamilyIndex = family,
	    .queueCount = 1,
	    .pQueuePriorities = &priority,
	};
	VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timeline = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR,
	    .timelineSemaphore = VK_TRUE,
	};
	const VkDeviceCreateInfo info = {
	    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
	    .pNext = &timeline,
	    .queueCreateInfoCount = 1,
	    .pQueueCreateInfos = &queue_info,
	    .enabledExtensionCount = ARRAY_SIZE(device_extensions),
	    .ppEnabledExtensionNames = device_extensions,
	};

	return comp_vk->vkCreateDevice(phys, &info, NULL, out_device);
}

struct comp_relay *
comp_relay_create(struct vk_bundle *comp_vk, int gpu_index, bool any_queue)
{
	VkPhysicalDevice *all = NULL;
	uint32_t count = 0;
	VkResult ret = vk_enumerate_physical_devices(comp_vk, &count, &all);
	if (ret != VK_SUCCESS || gpu_index < 0 || (uint32_t)gpu_index >= count) {
		free(all);
		return NULL;
	}
	VkPhysicalDevice phys = all[gpu_index];
	free(all);

	uint32_t family = 0;
	if (!has_extensions(comp_vk, phys) || !find_transfer_family(comp_vk, phys, any_queue, &family)) {
		VK_WARN(comp_vk, "The apps' GPU can't copy beside its other work, apps render into our memory instead");
		return NULL;
	}

	VkDevice device = VK_NULL_HANDLE;
	ret = create_device(comp_vk, phys, family, &device);
	if (ret != VK_SUCCESS) {
		VK_ERROR(comp_vk, "vkCreateDevice: %s", vk_result_string(ret));
		return NULL;
	}

	struct comp_relay *relay = U_TYPED_CALLOC(struct comp_relay);
	struct vk_bundle *vk = &relay->vk;
	ret = vk_init_from_given(           //
	    vk,                             // vk_bundle
	    comp_vk->vkGetInstanceProcAddr, // vkGetInstanceProcAddr
	    comp_vk->instance,              // instance
	    phys,                           // physical_device
	    device,                         // device
	    family,                         // queue_family_index
	    0,                              // queue_index
	    true,                           // external_fence_fd_enabled
	    true,                           // external_semaphore_fd_enabled
	    true,                           // timeline_semaphore_enabled
	    true,                           // image_format_list_enabled
	    true,                           // dma_buf_modifier_enabled
	    false,                          // debug_utils_enabled
	    comp_vk->log_level);            // log_level
	if (ret != VK_SUCCESS) {
		VK_ERROR(comp_vk, "vk_init_from_given: %s", vk_result_string(ret));
		goto err_free;
	}

	ret = vk_init_mutex(vk);
	if (ret != VK_SUCCESS) {
		goto err_device;
	}

	ret = vk_cmd_pool_init(vk, &relay->pool, 0);
	if (ret != VK_SUCCESS) {
		goto err_mutex;
	}

	VK_INFO(comp_vk, "Copying the images of apps on their GPU, with queue family %u", family);

	return relay;

err_mutex:
	vk_deinit_mutex(vk);
err_device:
	vk->vkDestroyDevice(device, NULL);
err_free:
	free(relay);
	return NULL;
}

void
comp_relay_destroy(struct comp_relay **relay_ptr)
{
	struct comp_relay *relay = *relay_ptr;
	if (relay == NULL) {
		return;
	}

	struct vk_bundle *vk = &relay->vk;
	vk->vkDeviceWaitIdle(vk->device);
	vk_cmd_pool_destroy(vk, &relay->pool);
	vk->vkDestroyDevice(vk->device, NULL);
	vk_deinit_mutex(vk);

	free(relay);
	*relay_ptr = NULL;
}


/*
 *
 * Images.
 *
 */

//! See the compositor's images through the eyes of the app's GPU.
static VkResult
import_shared(struct comp_relay_images *cri, struct vk_bundle *comp_vk, struct vk_image_collection *vkic)
{
	struct xrt_image_native natives[XRT_MAX_SWAPCHAIN_IMAGES] = XRT_STRUCT_INIT;
	xrt_graphics_buffer_handle_t handles[XRT_MAX_SWAPCHAIN_IMAGES];

	VkResult ret = vk_ic_get_handles(comp_vk, vkic, ARRAY_SIZE(handles), handles);
	if (ret != VK_SUCCESS) {
		return ret;
	}

	for (uint32_t i = 0; i < vkic->image_count; i++) {
		const struct vk_image *image = &vkic->images[i];

		natives[i].handle = handles[i];
		natives[i].size = image->size;
		natives[i].use_dedicated_allocation = image->use_dedicated_allocation;
		natives[i].drm_format_modifier = image->drm_format_modifier;
		natives[i].plane_count = image->plane_count;
		for (uint32_t p = 0; p < image->plane_count && p < XRT_MAX_IMAGE_PLANES; p++) {
			natives[i].planes[p].offset = image->plane_layouts[p].offset;
			natives[i].planes[p].size = image->plane_layouts[p].size;
			natives[i].planes[p].row_pitch = image->plane_layouts[p].rowPitch;
			natives[i].planes[p].array_pitch = image->plane_layouts[p].arrayPitch;
		}
	}

	struct xrt_swapchain_create_info info = vkic->info;
	info.bits = XRT_SWAPCHAIN_USAGE_TRANSFER_DST;

	ret = vk_ic_from_natives(&cri->relay->vk, &info, natives, vkic->image_count, &cri->shared);

	// Are the ones that are left, after a failure or not.
	for (uint32_t i = 0; i < vkic->image_count; i++) {
		if (xrt_graphics_buffer_is_valid(natives[i].handle)) {
			u_graphics_buffer_unref(&natives[i].handle);
		}
	}

	return ret;
}

static VkResult
record_copy(struct comp_relay_images *cri, uint32_t index)
{
	struct vk_bundle *vk = &cri->relay->vk;
	const struct xrt_swapchain_create_info *info = &cri->app.info;
	const uint32_t ours = vk->main_queue->family_index;
	VkImage src = cri->app.images[index].handle;
	VkImage dst = cri->shared.images[index].handle;

	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkResult ret = vk_cmd_pool_create_and_begin_cmd_buffer_locked(vk, &cri->relay->pool, 0, &cmd);
	if (ret != VK_SUCCESS) {
		return ret;
	}

	const uint32_t layer_count = info->array_size * info->face_count;
	const VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = layer_count,
	};
	const VkImageMemoryBarrier before[2] = {
	    {
	        // The other half of the release in the app's process, see client_vk_swapchain_create.
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
	        .dstQueueFamilyIndex = ours,
	        .image = src,
	        .subresourceRange = range,
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = dst,
	        .subresourceRange = range,
	    },
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, ARRAY_SIZE(before), before);

	const VkImageSubresourceLayers layers = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .layerCount = layer_count,
	};
	const VkImageCopy region = {
	    .srcSubresource = layers,
	    .dstSubresource = layers,
	    .extent = {info->width, info->height, 1},
	};
	vk->vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
	                   &region);

	// The other half is in chl_acquire_cross_device_images.
	const VkImageMemoryBarrier after = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .srcQueueFamilyIndex = ours,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
	    .image = dst,
	    .subresourceRange = range,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
	                         0, NULL, 1, &after);

	cri->cmds[index] = cmd;

	return vk->vkEndCommandBuffer(cmd);
}

static VkResult
create_copies(struct comp_relay_images *cri)
{
	struct vk_bundle *vk = &cri->relay->vk;

	const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkResult ret = vk->vkCreateFence(vk->device, &fence_info, NULL, &cri->fence);

	vk_cmd_pool_lock(&cri->relay->pool);
	for (uint32_t i = 0; ret == VK_SUCCESS && i < cri->shared.image_count; i++) {
		ret = record_copy(cri, i);
	}
	vk_cmd_pool_unlock(&cri->relay->pool);

	return ret;
}

VkResult
comp_relay_images_create(struct comp_relay *relay,
                         struct vk_bundle *comp_vk,
                         const struct xrt_swapchain_create_info *info,
                         uint32_t image_count,
                         struct vk_image_collection *out_vkic,
                         struct comp_relay_images **out_cri)
{
	struct comp_relay_images *cri = U_TYPED_CALLOC(struct comp_relay_images);
	cri->relay = relay;

	VkResult ret = vk_ic_allocate(&relay->vk, info, image_count, &cri->app);
	if (ret != VK_SUCCESS) {
		free(cri);
		return ret;
	}

	struct xrt_swapchain_create_info comp_info = *info;
	comp_info.mip_count = 1; // The compositor only looks at the first.

	const bool depth = (vk_csci_get_barrier_aspect_mask((VkFormat)info->format) & VK_IMAGE_ASPECT_COLOR_BIT) == 0;
	if (depth) {
		// Nothing reads it, and the two GPUs may have no depth format in common. This only is to have an image.
		comp_info.format = VK_FORMAT_R8G8B8A8_UNORM;
		comp_info.format_count = 0;
		comp_info.bits = XRT_SWAPCHAIN_USAGE_SAMPLED;
		comp_info.width = 1;
		comp_info.height = 1;
		ret = vk_ic_allocate_local(comp_vk, &comp_info, image_count, out_vkic);
	} else {
		comp_info.cross_device = true;
		comp_info.bits = XRT_SWAPCHAIN_USAGE_SAMPLED | XRT_SWAPCHAIN_USAGE_TRANSFER_DST |
		                 (info->bits & XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT);
		ret = vk_ic_allocate(comp_vk, &comp_info, image_count, out_vkic);
	}
	if (ret != VK_SUCCESS) {
		goto err_images;
	}

	if (!depth) {
		ret = import_shared(cri, comp_vk, out_vkic);
		if (ret == VK_SUCCESS) {
			ret = create_copies(cri);
		}
		if (ret != VK_SUCCESS) {
			VK_ERROR(comp_vk, "Can't share a %ux%u %s swapchain with %u layer(s) between the two GPUs: %s",
			         info->width, info->height, vk_format_string((VkFormat)info->format), info->array_size,
			         vk_result_string(ret));
			vk_ic_destroy(comp_vk, out_vkic);
			goto err_images;
		}
	}

	*out_cri = cri;

	return VK_SUCCESS;

err_images:
	comp_relay_images_destroy(&cri);
	return ret;
}

VkResult
comp_relay_images_copy(struct comp_relay_images *cri, uint32_t index)
{
	COMP_TRACE_MARKER();

	if (!cri->changed[index]) {
		return VK_SUCCESS;
	}
	cri->changed[index] = false;

	if (cri->shared.image_count == 0) {
		return VK_SUCCESS;
	}

	struct vk_bundle *vk = &cri->relay->vk;

	if (cri->unfinished) {
		VkResult last = vk->vkWaitForFences(vk->device, 1, &cri->fence, VK_TRUE, 0);
		if (last != VK_SUCCESS) {
			return last;
		}
		vk->vkResetFences(vk->device, 1, &cri->fence);
		cri->unfinished = false;
	}

	const VkSubmitInfo submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cri->cmds[index],
	};
	VkResult ret = vk_cmd_pool_submit(vk, &cri->relay->pool, 1, &submit, cri->fence);
	if (ret != VK_SUCCESS) {
		return ret;
	}

	ret = vk->vkWaitForFences(vk->device, 1, &cri->fence, VK_TRUE, COPY_TIMEOUT_NS);
	if (ret != VK_SUCCESS) {
		cri->unfinished = true;
		VK_ERROR(vk, "vkWaitForFences: %s", vk_result_string(ret));
		return ret;
	}

	return vk->vkResetFences(vk->device, 1, &cri->fence);
}

void
comp_relay_images_destroy(struct comp_relay_images **cri_ptr)
{
	struct comp_relay_images *cri = *cri_ptr;
	if (cri == NULL) {
		return;
	}

	struct vk_bundle *vk = &cri->relay->vk;

	// Every copy was waited for, unless that failed.
	vk_cmd_pool_lock(&cri->relay->pool);
	vk_queue_lock(vk->main_queue);
	vk->vkDeviceWaitIdle(vk->device);
	vk_queue_unlock(vk->main_queue);
	for (uint32_t i = 0; i < ARRAY_SIZE(cri->cmds); i++) {
		if (cri->cmds[i] != VK_NULL_HANDLE) {
			vk->vkFreeCommandBuffers(vk->device, cri->relay->pool.pool, 1, &cri->cmds[i]);
		}
	}
	vk_cmd_pool_unlock(&cri->relay->pool);

	if (cri->fence != VK_NULL_HANDLE) {
		vk->vkDestroyFence(vk->device, cri->fence, NULL);
	}
	vk_ic_destroy(vk, &cri->shared);
	vk_ic_destroy(vk, &cri->app);

	free(cri);
	*cri_ptr = NULL;
}
