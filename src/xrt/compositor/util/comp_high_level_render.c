// Copyright 2019-2024, Collabora, Ltd.
// Copyright 2024-2025, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Higher level interface for rendering a frame.
 * @author Jakob Bornecrantz <tbornecrantz@nvidia.com>
 * @author Christoph Haag <christoph.haag@collabora.com>
 * @author Fernando Velazquez Innella <finnella@magicleap.com>
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @ingroup comp_util
 */

#include "vk/vk_compositor_flags.h"

#include "comp_high_level_render.h"
#include "comp_layer_accum.h"
#include "comp_swapchain.h"


/*
 *
 * Images from another GPU
 *
 */

//! Images that already have a barrier, the same one can be used by any number of layers.
struct cross_device_images
{
	VkImage handles[XRT_MAX_LAYERS * XRT_MAX_VIEWS];
	uint32_t count;
};

static void
transfer_cross_device_image(struct vk_bundle *vk,
                            VkCommandBuffer cmd,
                            VkPipelineStageFlags sample_stage,
                            bool acquire,
                            struct xrt_swapchain *xsc,
                            uint32_t image_index,
                            struct cross_device_images *done)
{
	const struct comp_swapchain *sc = (const struct comp_swapchain *)xsc;
	if (sc == NULL || !sc->vkic.info.cross_device || image_index >= sc->vkic.image_count) {
		return;
	}

	VkImage image = sc->vkic.images[image_index].handle;
	for (uint32_t i = 0; i < done->count; i++) {
		if (done->handles[i] == image) {
			return;
		}
	}
	assert(done->count < ARRAY_SIZE(done->handles));
	done->handles[done->count++] = image;

	const VkFormat format = (VkFormat)sc->vkic.info.format;
	const uint32_t ours = vk->main_queue->family_index;
	const uint32_t foreign =
	    vk->has_EXT_queue_family_foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;

	// Same layouts as in the client's release, both halves of a transfer have to name the same two.
	const VkImageLayout client_layout =
	    sc->relay != NULL ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : vk_csci_get_barrier_optimal_layout(format);
	const VkImageLayout sample_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	const VkImageMemoryBarrier barrier = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = acquire ? VK_ACCESS_SHADER_READ_BIT : 0,
	    .oldLayout = acquire ? client_layout : sample_layout,
	    .newLayout = acquire ? sample_layout : client_layout,
	    .srcQueueFamilyIndex = acquire ? foreign : ours,
	    .dstQueueFamilyIndex = acquire ? ours : foreign,
	    .image = image,
	    .subresourceRange =
	        {
	            .aspectMask = vk_csci_get_barrier_aspect_mask(format),
	            .baseMipLevel = 0,
	            .levelCount = VK_REMAINING_MIP_LEVELS,
	            .baseArrayLayer = 0,
	            .layerCount = VK_REMAINING_ARRAY_LAYERS,
	        },
	};

	vk->vkCmdPipelineBarrier(                                          //
	    cmd,                                                           // commandBuffer
	    acquire ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : sample_stage,    // srcStageMask
	    acquire ? sample_stage : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, // dstStageMask
	    0,                                                             // dependencyFlags
	    0,                                                             // memoryBarrierCount
	    NULL,                                                          // pMemoryBarriers
	    0,                                                             // bufferMemoryBarrierCount
	    NULL,                                                          // pBufferMemoryBarriers
	    1,                                                             // imageMemoryBarrierCount
	    &barrier);                                                     // pImageMemoryBarriers
}

static void
transfer_cross_device_images(struct vk_bundle *vk,
                             VkCommandBuffer cmd,
                             VkPipelineStageFlags sample_stage,
                             bool acquire,
                             const struct comp_layer *layers,
                             uint32_t layer_count)
{
	struct cross_device_images done;
	done.count = 0;

#define TRANSFER(XSC, SUB) transfer_cross_device_image(vk, cmd, sample_stage, acquire, XSC, (SUB).image_index, &done)

	for (uint32_t i = 0; i < layer_count; i++) {
		const struct comp_layer *layer = &layers[i];
		const struct xrt_layer_data *data = &layer->data;

		switch (data->type) {
		case XRT_LAYER_PROJECTION:
			for (uint32_t v = 0; v < data->view_count; v++) {
				TRANSFER(comp_layer_get_swapchain(layer, v), data->proj.v[v].sub);
			}
			break;
		case XRT_LAYER_PROJECTION_DEPTH:
			// The depth images are not read.
			for (uint32_t v = 0; v < data->view_count; v++) {
				TRANSFER(comp_layer_get_swapchain(layer, v), data->depth.v[v].sub);
			}
			break;
		case XRT_LAYER_QUAD: TRANSFER(comp_layer_get_swapchain(layer, 0), data->quad.sub); break;
		case XRT_LAYER_CYLINDER: TRANSFER(comp_layer_get_swapchain(layer, 0), data->cylinder.sub); break;
		case XRT_LAYER_EQUIRECT2: TRANSFER(comp_layer_get_swapchain(layer, 0), data->equirect2.sub); break;
		default: break; // Not drawn by the pipelines either.
		}
	}

#undef TRANSFER
}

void
chl_acquire_cross_device_images(struct vk_bundle *vk,
                                VkCommandBuffer cmd,
                                VkPipelineStageFlags sample_stage,
                                const struct comp_layer *layers,
                                uint32_t layer_count)
{
	transfer_cross_device_images(vk, cmd, sample_stage, true, layers, layer_count);
}

void
chl_release_cross_device_images(struct vk_bundle *vk,
                                VkCommandBuffer cmd,
                                VkPipelineStageFlags sample_stage,
                                const struct comp_layer *layers,
                                uint32_t layer_count)
{
	transfer_cross_device_images(vk, cmd, sample_stage, false, layers, layer_count);
}


/*
 *
 * Common
 *
 */

void
chl_frame_state_init(struct chl_frame_state *frame_state,
                     struct render_resources *rr,
                     uint32_t view_count,
                     bool do_timewarp,
                     bool fast_path,
                     struct chl_scratch *scratch)
{
	assert(rr != NULL);
	assert(rr->vk != NULL);
	assert(view_count <= rr->view_count);

	U_ZERO(frame_state);
	frame_state->view_count = view_count;
	frame_state->scratch = scratch;

	comp_render_initial_init( //
	    &frame_state->data,   // data
	    fast_path,            // fast_path
	    do_timewarp);         // do_timewarp

	chl_scratch_state_init_and_get(&frame_state->scratch_state, scratch);
}

void
chl_frame_state_fini(struct chl_frame_state *frame_state)
{
	if (frame_state->scratch == NULL) {
		return;
	}

	chl_scratch_state_discard_or_done(&frame_state->scratch_state, frame_state->scratch);

	U_ZERO(frame_state);
}


/*
 *
 * Graphics
 *
 */

void
chl_frame_state_gfx_set_views(struct chl_frame_state *frame_state,
                              const struct xrt_pose world_poses_scanout_begin[XRT_MAX_VIEWS],
                              const struct xrt_pose world_poses_scanout_end[XRT_MAX_VIEWS],
                              const struct xrt_pose eye_poses[XRT_MAX_VIEWS],
                              const struct xrt_fov fovs[XRT_MAX_VIEWS],
                              uint32_t layer_count)
{
	for (uint32_t i = 0; i < frame_state->view_count; i++) {
		// Which image of the scratch images for this view are we using.
		uint32_t scratch_index = frame_state->scratch_state.views[i].index;

		// The set of scratch images we are using for this view.
		struct comp_scratch_single_images *scratch_view = &frame_state->scratch->views[i].cssi;

		// The render target resources for the scratch images.
		struct render_gfx_target_resources *rsci_rtr = &frame_state->scratch->views[i].targets[scratch_index];

		// Scratch color image.
		struct render_scratch_color_image *rsci = &scratch_view->images[scratch_index];

		// Use the whole scratch image.
		struct render_viewport_data layer_viewport_data = {
		    .x = 0,
		    .y = 0,
		    .w = scratch_view->info.width,
		    .h = scratch_view->info.height,
		};

		comp_render_gfx_add_squash_view(   //
		    &frame_state->data,            //
		    &world_poses_scanout_begin[i], //
		    &world_poses_scanout_end[i],   //
		    &eye_poses[i],                 //
		    &fovs[i],                      //
		    rsci->image,                   // squash_image
		    rsci_rtr,                      // squash_rtr
		    &layer_viewport_data);         // squash_viewport_data

		if (layer_count == 0) {
			frame_state->scratch_state.views[i].used = false;
		} else {
			frame_state->scratch_state.views[i].used = !frame_state->data.fast_path;
		}
	}
}

void
chl_frame_state_gfx_set_target(struct chl_frame_state *frame_state,
                               struct render_gfx_target_resources *target_rtr,
                               const struct render_viewport_data target_viewport_datas[XRT_MAX_VIEWS],
                               const render_scissor_data_t target_scissor_datas[XRT_MAX_VIEWS],
                               const struct xrt_matrix_2x2 vertex_rots[XRT_MAX_VIEWS])
{
	// Add the target info.
	comp_render_gfx_add_target(&frame_state->data, target_rtr);

	for (uint32_t i = 0; i < frame_state->view_count; i++) {
		// Which image of the scratch images for this view are we using.
		uint32_t scratch_index = frame_state->scratch_state.views[i].index;

		// The set of scratch images we are using for this view.
		struct comp_scratch_single_images *scratch_view = &frame_state->scratch->views[i].cssi;

		// Scratch image covers the whole image.
		struct xrt_normalized_rect layer_norm_rect = {.x = 0.0f, .y = 0.0f, .w = 1.0f, .h = 1.0f};

		VkImageView sample_view = comp_scratch_single_images_get_sample_view(scratch_view, scratch_index);

		comp_render_gfx_add_target_view( //
		    &frame_state->data,          //
		    sample_view,                 // squash_as_src_sample_view
		    &layer_norm_rect,            // squash_as_src_norm_rect
		    &vertex_rots[i],             // target_vertex_rot
		    &target_viewport_datas[i],   // target_viewport_data
		    &target_scissor_datas[i]);   // target_scissor_data
	}
}


/*
 *
 * Compute
 *
 */

void
chl_frame_state_cs_set_views(struct chl_frame_state *frame_state,
                             const struct xrt_pose world_poses_scanout_begin[XRT_MAX_VIEWS],
                             const struct xrt_pose world_poses_scanout_end[XRT_MAX_VIEWS],
                             const struct xrt_pose eye_poses[XRT_MAX_VIEWS],
                             const struct xrt_fov fovs[XRT_MAX_VIEWS],
                             uint32_t layer_count)
{
	for (uint32_t i = 0; i < frame_state->view_count; i++) {
		// Which image of the scratch images for this view are we using.
		uint32_t scratch_index = frame_state->scratch_state.views[i].index;

		// The set of scratch images we are using for this view.
		struct comp_scratch_single_images *scratch_view = &frame_state->scratch->views[i].cssi;

		// Scratch color image.
		struct render_scratch_color_image *rsci = &scratch_view->images[scratch_index];

		// Use the whole scratch image.
		struct render_viewport_data layer_viewport_data = {
		    .x = 0,
		    .y = 0,
		    .w = scratch_view->info.width,
		    .h = scratch_view->info.height,
		};

		VkImageView storage_view = comp_scratch_single_images_get_storage_view(scratch_view, scratch_index);

		comp_render_cs_add_squash_view(    //
		    &frame_state->data,            //
		    &world_poses_scanout_begin[i], //
		    &world_poses_scanout_end[i],   //
		    &eye_poses[i],                 //
		    &fovs[i],                      //
		    rsci->image,                   // squash_image
		    storage_view,                  // squash_storage_view
		    &layer_viewport_data);         // squash_viewport_data

		if (layer_count == 0) {
			frame_state->scratch_state.views[i].used = false;
		} else {
			frame_state->scratch_state.views[i].used = !frame_state->data.fast_path;
		}
	}
}

void
chl_frame_state_cs_set_target(struct chl_frame_state *frame_state,
                              VkImage target_image,
                              VkImageView target_storage_view,
                              VkImageLayout target_final_layout,
                              const struct render_viewport_data views[XRT_MAX_VIEWS])
{
	// Add the target info.
	comp_render_cs_add_target( //
	    &frame_state->data,    // data
	    target_image,          // target_image
	    target_storage_view,   // target_unorm_view
	    target_final_layout);  // target_final_layout

	for (uint32_t i = 0; i < frame_state->view_count; i++) {
		// Which image of the scratch images for this view are we using.
		uint32_t scratch_index = frame_state->scratch_state.views[i].index;

		// The set of scratch images we are using for this view.
		struct comp_scratch_single_images *scratch_view = &frame_state->scratch->views[i].cssi;

		// Scratch image covers the whole image.
		struct xrt_normalized_rect layer_norm_rect = {.x = 0.0f, .y = 0.0f, .w = 1.0f, .h = 1.0f};

		VkImageView sample_view = comp_scratch_single_images_get_sample_view(scratch_view, scratch_index);

		comp_render_cs_add_target_view( //
		    &frame_state->data,         //
		    sample_view,                // squash_as_src_sample_view
		    &layer_norm_rect,           // squash_as_src_norm_rect
		    &views[i],                  // target_viewport_data
		    &views[i]);                 // target_scissor_data
	}
}
