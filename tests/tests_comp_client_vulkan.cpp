// Copyright 2022-2024, Collabora, Ltd.
// Copyright 2025-2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Basic Vulkan compositor tests.
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 */


#include "mock/mock_compositor.h"
#include "client/comp_vk_client.h"
#include "xrt/xrt_results.h"
#include <vulkan/vulkan_core.h>

#undef Always
#undef None
#undef Success

#include "catch_amalgamated.hpp"
#include "util/comp_vulkan.h"
#include "util/u_logging.h"
#include "util/u_extension_list.h"
#include "vk/vk_helpers.h"
#include "xrt/xrt_compositor.h"
#include <xrt/xrt_deleters.hpp>

#include <algorithm>
#include <iterator>
#include <memory>
#include <iostream>

using unique_native_compositor =
    std::unique_ptr<xrt_compositor_native,
                    xrt::deleters::ptr_ptr_deleter<xrt_compositor_native, &xrt_comp_native_destroy>>;

// clang-format off
#define COMP_INSTANCE_EXTENSIONS_COMMON                         \
	VK_EXT_DEBUG_REPORT_EXTENSION_NAME,                     \
	VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,      \
	VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,     \
	VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,  \
	VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, \
	VK_KHR_SURFACE_EXTENSION_NAME
// clang-format on

static const char *instance_extensions_common[] = {
    COMP_INSTANCE_EXTENSIONS_COMMON,
};
static const char *required_device_extensions[] = {
    VK_KHR_SWAPCHAIN_EXTENSION_NAME,                 //
    VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,      //
    VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,            //
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,           //
    VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,        //
    VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, //

// Platform version of "external_memory"
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,

#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_AHARDWAREBUFFER)
    VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
    VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
    VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,

#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
    VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,

#else
#error "Need port!"
#endif

// Platform version of "external_fence" and "external_semaphore"
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD) // Optional

#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
    VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME,

#else
#error "Need port!"
#endif
};


using unique_string_list =
    std::unique_ptr<u_extension_list, xrt::deleters::ptr_ptr_deleter<u_extension_list, &u_extension_list_destroy>>;

static void
xrt_comp_vk_destroy(struct xrt_compositor_vk **ptr_xcvk)
{
	if (!ptr_xcvk) {
		return;
	}
	xrt_compositor *xc = &(*ptr_xcvk)->base;
	xrt_comp_destroy(&xc);
}

using unique_compositor_vk =
    std::unique_ptr<struct xrt_compositor_vk,
                    xrt::deleters::ptr_ptr_deleter<struct xrt_compositor_vk, &xrt_comp_vk_destroy>>;

static bool
has_swapchain_format(const struct xrt_compositor *xc, int64_t format)
{
	for (uint32_t i = 0; i < xc->info.format_count; ++i) {
		if (xc->info.formats[i] == format) {
			return true;
		}
	}

	return false;
}

struct native_create_test_state
{
	bool called{};
	xrt_swapchain_create_info info{};
};

TEST_CASE("client_compositor", "[.][needgpu]")
{
	xrt_compositor_native *xcn = mock_create_native_compositor();
	struct mock_compositor *mc = mock_compositor(&(xcn->base));

	// every backend needs at least the common extensions
	unique_string_list required_instance_ext_list{
	    u_extension_list_create_from_array(instance_extensions_common, ARRAY_SIZE(instance_extensions_common))};

	unique_string_list optional_instance_ext_list{u_extension_list_create()};

	unique_string_list required_device_extension_list{
	    u_extension_list_create_from_array(required_device_extensions, ARRAY_SIZE(required_device_extensions))};

	unique_string_list optional_device_extension_list{u_extension_list_create()};

	comp_vulkan_arguments args{VK_MAKE_VERSION(1, 0, 0),
	                           vkGetInstanceProcAddr,
	                           required_instance_ext_list.get(),
	                           optional_instance_ext_list.get(),
	                           required_device_extension_list.get(),
	                           optional_device_extension_list.get(),
	                           U_LOGGING_TRACE,
	                           false /* only_compute_queue */,
	                           true /*timeline_semaphore*/,
	                           -1,
	                           -1};
	vk_bundle vk_bundle_storage{};
	vk_bundle *vk = &vk_bundle_storage;
	comp_vulkan_results results{};
	REQUIRE(comp_vulkan_init_bundle(vk, &args, &results));
	struct xrt_compositor_vk *xcvk = xrt_gfx_vk_provider_create( //
	    xcn,                                                     //
	    vk->instance,                                            //
	    vkGetInstanceProcAddr,                                   //
	    vk->physical_device,                                     //
	    NULL,                                                    // compositor_deviceUUID
	    vk->device,
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)          //
	    vk->external.fence_sync_fd,              //
	    vk->external.binary_semaphore_sync_fd,   //
	    vk->external.timeline_semaphore_sync_fd, //
#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	    vk->external.fence_win32_handle,              //
	    vk->external.binary_semaphore_win32_handle,   //
	    vk->external.timeline_semaphore_win32_handle, //
#else
#error "Need port for fence sync handles checkers"
#endif
	    vk->has_KHR_image_format_list, // image_format_list_enabled
	    false,                         // dma_buf_modifier_enabled
	    false,                         // debug_utils_enabled
	    false,                         // renderdoc_enabled
	    vk->main_queue->family_index,  //
	    vk->main_queue->index);
	struct xrt_compositor *xc = &xcvk->base;

	SECTION("CreateSwapchain calls native create")
	{
		native_create_test_state state{};
		mc->userdata = &state;
		mc->compositor_hooks.get_swapchain_create_properties =
		    [](struct mock_compositor *mc, const struct xrt_swapchain_create_info *info,
		       struct xrt_swapchain_create_properties *xsccp) {
			    xsccp->image_count = 3;
			    xsccp->extra_bits = XRT_SWAPCHAIN_USAGE_TRANSFER_DST;
			    return XRT_SUCCESS;
		    };
		mc->compositor_hooks.create_swapchain =
		    [](struct mock_compositor *mc, struct mock_compositor_swapchain *mcsc,
		       const struct xrt_swapchain_create_info *info, struct xrt_swapchain **out_xsc) {
			    auto &state = *static_cast<native_create_test_state *>(mc->userdata);
			    state.called = true;
			    state.info = *info;
			    return XRT_SUCCESS;
		    };
		xrt_swapchain_create_info xsci{};
		xsci.format = VK_FORMAT_B8G8R8A8_SRGB;
		xsci.bits = (xrt_swapchain_usage_bits)(XRT_SWAPCHAIN_USAGE_COLOR | XRT_SWAPCHAIN_USAGE_SAMPLED);
		xsci.sample_count = 1;
		xsci.width = 800;
		xsci.height = 600;
		xsci.face_count = 1;
		xsci.array_size = 1;
		xsci.mip_count = 1;

		struct xrt_swapchain *xsc = nullptr;
		// This will fail because the mock compositor doesn't actually create images for Vulkan to import, but
		// it will get far enough to trigger our hook and update the flag.
		xrt_comp_create_swapchain(xc, &xsci, &xsc);
		CHECK(state.called);
		CHECK((state.info.bits & XRT_SWAPCHAIN_USAGE_TRANSFER_DST) != 0);
		xrt_swapchain_reference(&xsc, nullptr);
	}

	xrt_comp_destroy(&xc);

	vk_deinit_mutex(vk);

	xrt_comp_native_destroy(&xcn);
}

struct client_local_depth_test_state
{
	xrt_swapchain_create_info get_properties_info{};
	xrt_swapchain_create_info create_info{};
	xrt_swapchain *native_swapchain{};
	uint32_t get_properties_calls{};
	uint32_t create_calls{};
	uint32_t acquire_calls{};
	uint32_t wait_calls{};
	uint32_t release_calls{};
	uint32_t projection_calls{};
	uint32_t projection_depth_calls{};
	uint32_t image_index{1};
	xrt_layer_type submitted_type{};
	float submitted_chroma_curve{};
};

TEST_CASE("client-local D32S8 create contract", "[comp_client]")
{
	const auto required = client_vk_local_depth_required_usage();
	CHECK((required & XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL) != 0);
	CHECK((required & XRT_SWAPCHAIN_USAGE_SAMPLED) != 0);
	CHECK((required & XRT_SWAPCHAIN_USAGE_TRANSFER_SRC) != 0);
	CHECK((required & XRT_SWAPCHAIN_USAGE_TRANSFER_DST) != 0);
	CHECK((required & XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT) != 0);

	xrt_swapchain_create_info input{};
	input.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
	input.bits = (xrt_swapchain_usage_bits)(XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL | XRT_SWAPCHAIN_USAGE_SAMPLED |
	                                        XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT);
	xrt_swapchain_create_properties properties{};
	properties.extra_bits = XRT_SWAPCHAIN_USAGE_INPUT_ATTACHMENT;
	xrt_swapchain_create_info output{};
	client_vk_prepare_local_depth_create_info(&input, &properties, &output);

	CHECK(output.format == input.format);
	CHECK((output.bits & input.bits) == input.bits);
	CHECK((output.bits & XRT_SWAPCHAIN_USAGE_TRANSFER_SRC) != 0);
	CHECK((output.bits & XRT_SWAPCHAIN_USAGE_TRANSFER_DST) != 0);
	CHECK((output.bits & properties.extra_bits) == properties.extra_bits);
}

TEST_CASE("cross-device client-local D32S8", "[.][needgpu]")
{
	unique_string_list required_instance_ext_list{
	    u_extension_list_create_from_array(instance_extensions_common, ARRAY_SIZE(instance_extensions_common))};
	unique_string_list optional_instance_ext_list{u_extension_list_create()};
	unique_string_list required_device_extension_list{
	    u_extension_list_create_from_array(required_device_extensions, ARRAY_SIZE(required_device_extensions))};
	unique_string_list optional_device_extension_list{u_extension_list_create()};

	comp_vulkan_arguments args{VK_MAKE_VERSION(1, 0, 0),
	                           vkGetInstanceProcAddr,
	                           required_instance_ext_list.get(),
	                           optional_instance_ext_list.get(),
	                           required_device_extension_list.get(),
	                           optional_device_extension_list.get(),
	                           U_LOGGING_TRACE,
	                           false /* only_compute_queue */,
	                           true /*timeline_semaphore*/,
	                           -1,
	                           -1};
	vk_bundle vk_bundle_storage{};
	vk_bundle *vk = &vk_bundle_storage;
	comp_vulkan_results results{};
	REQUIRE(comp_vulkan_init_bundle(vk, &args, &results));
	CHECK_FALSE(vk_csci_is_format_supported(vk, VK_FORMAT_R8G8B8A8_UNORM, (xrt_swapchain_create_flags)0,
	                                        (xrt_swapchain_usage_bits)0));
	CHECK_FALSE(vk_csci_is_local_image_format_supported(vk, VK_FORMAT_R8G8B8A8_UNORM, (xrt_swapchain_create_flags)0,
	                                                    (xrt_swapchain_usage_bits)0));
	CHECK(client_vk_is_local_depth_format_supported(vk));

	VkPhysicalDeviceIDProperties id_props{};
	id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
	VkPhysicalDeviceProperties2 props{};
	props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	props.pNext = &id_props;
	vk->vkGetPhysicalDeviceProperties2(vk->physical_device, &props);
	xrt_uuid_t other_device_uuid{};
	std::copy(std::begin(id_props.deviceUUID), std::end(id_props.deviceUUID), std::begin(other_device_uuid.data));
	other_device_uuid.data[0] ^= 0xff;

	xrt_compositor_native *xcn = mock_create_native_compositor();
	xcn->base.info.formats[0] = VK_FORMAT_R8G8B8A8_UNORM;
	xcn->base.info.format_count = 1;
	struct mock_compositor *mc = mock_compositor(&(xcn->base));
	client_local_depth_test_state state{};
	mc->userdata = &state;
	mc->compositor_hooks.get_swapchain_create_properties = [](struct mock_compositor *mc,
	                                                          const struct xrt_swapchain_create_info *info,
	                                                          struct xrt_swapchain_create_properties *xsccp) {
		auto &state = *static_cast<client_local_depth_test_state *>(mc->userdata);
		state.get_properties_calls++;
		state.get_properties_info = *info;
		xsccp->image_count = 3;
		return XRT_SUCCESS;
	};
	mc->compositor_hooks.create_swapchain = [](struct mock_compositor *mc, struct mock_compositor_swapchain *mcsc,
	                                           const struct xrt_swapchain_create_info *info,
	                                           struct xrt_swapchain **out_xsc) {
		auto &state = *static_cast<client_local_depth_test_state *>(mc->userdata);
		state.create_calls++;
		state.create_info = *info;
		state.native_swapchain = *out_xsc;
		return XRT_SUCCESS;
	};
	mc->swapchain_hooks.acquire_image = [](struct mock_compositor *mc, struct mock_compositor_swapchain *mcsc,
	                                       uint32_t *out_index) {
		auto &state = *static_cast<client_local_depth_test_state *>(mc->userdata);
		state.acquire_calls++;
		*out_index = state.image_index;
		return XRT_SUCCESS;
	};
	mc->swapchain_hooks.wait_image = [](struct mock_compositor *mc, struct mock_compositor_swapchain *mcsc,
	                                    uint64_t timeout_ns, uint32_t index) {
		auto &state = *static_cast<client_local_depth_test_state *>(mc->userdata);
		state.wait_calls++;
		return index == state.image_index ? XRT_SUCCESS : XRT_ERROR_NO_IMAGE_AVAILABLE;
	};
	mc->swapchain_hooks.release_image = [](struct mock_compositor *mc, struct mock_compositor_swapchain *mcsc,
	                                       uint32_t index) {
		auto &state = *static_cast<client_local_depth_test_state *>(mc->userdata);
		state.release_calls++;
		return index == state.image_index ? XRT_SUCCESS : XRT_ERROR_NO_IMAGE_AVAILABLE;
	};
	xcn->base.layer_projection = [](struct xrt_compositor *xc, struct xrt_device *xdev,
	                                struct xrt_swapchain *xsc[XRT_MAX_VIEWS], const struct xrt_layer_data *data) {
		auto &state = *static_cast<client_local_depth_test_state *>(mock_compositor(xc)->userdata);
		state.projection_calls++;
		state.submitted_type = data->type;
		state.submitted_chroma_curve = data->proj.chroma_key.curve;
		return xsc[0] == state.native_swapchain && xsc[1] == state.native_swapchain
		           ? XRT_SUCCESS
		           : XRT_ERROR_NO_IMAGE_AVAILABLE;
	};
	xcn->base.layer_projection_depth =
	    [](struct xrt_compositor *xc, struct xrt_device *xdev, struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
	       struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS], const struct xrt_layer_data *data) {
		    auto &state = *static_cast<client_local_depth_test_state *>(mock_compositor(xc)->userdata);
		    state.projection_depth_calls++;
		    return XRT_SUCCESS;
	    };

	struct xrt_compositor_vk *xcvk = xrt_gfx_vk_provider_create( //
	    xcn,                                                     //
	    vk->instance,                                            //
	    vkGetInstanceProcAddr,                                   //
	    vk->physical_device,                                     //
	    &other_device_uuid,                                      // compositor_deviceUUID
	    vk->device,
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)          //
	    vk->external.fence_sync_fd,              //
	    vk->external.binary_semaphore_sync_fd,   //
	    vk->external.timeline_semaphore_sync_fd, //
#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	    vk->external.fence_win32_handle,              //
	    vk->external.binary_semaphore_win32_handle,   //
	    vk->external.timeline_semaphore_win32_handle, //
#else
#error "Need port for fence sync handles checkers"
#endif
	    vk->has_KHR_image_format_list, // image_format_list_enabled
	    false,                         // dma_buf_modifier_enabled
	    false,                         // debug_utils_enabled
	    false,                         // renderdoc_enabled
	    vk->main_queue->family_index,  //
	    vk->main_queue->index);
	REQUIRE(xcvk != nullptr);
	struct xrt_compositor *xc = &xcvk->base;
	REQUIRE(has_swapchain_format(xc, VK_FORMAT_D32_SFLOAT_S8_UINT));

	xrt_swapchain_create_info xsci{};
	xsci.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
	xsci.bits = (xrt_swapchain_usage_bits)(XRT_SWAPCHAIN_USAGE_DEPTH_STENCIL | XRT_SWAPCHAIN_USAGE_SAMPLED |
	                                       XRT_SWAPCHAIN_USAGE_MUTABLE_FORMAT);
	xsci.sample_count = 1;
	xsci.width = 64;
	xsci.height = 64;
	xsci.face_count = 1;
	xsci.array_size = 1;
	xsci.mip_count = 1;

	xrt_swapchain_create_properties xsccp{};
	REQUIRE(xrt_comp_get_swapchain_create_properties(xc, &xsci, &xsccp) == XRT_SUCCESS);
	CHECK(xsccp.image_count == 3);
	CHECK(state.get_properties_info.format == VK_FORMAT_R8G8B8A8_UNORM);
	CHECK(state.get_properties_info.bits == XRT_SWAPCHAIN_USAGE_SAMPLED);
	CHECK(state.get_properties_info.width == 1);
	CHECK(state.get_properties_info.height == 1);

	struct xrt_swapchain *xsc = nullptr;
	REQUIRE(xrt_comp_create_swapchain(xc, &xsci, &xsc) == XRT_SUCCESS);
	REQUIRE(xsc != nullptr);
	CHECK(state.create_calls == 1);
	CHECK(state.create_info.format == VK_FORMAT_R8G8B8A8_UNORM);
	CHECK(state.create_info.bits == XRT_SWAPCHAIN_USAGE_SAMPLED);
	CHECK(state.create_info.width == 1);
	CHECK(state.create_info.height == 1);
	CHECK(xsc->image_count == 3);
	auto *client_swapchain = reinterpret_cast<client_vk_swapchain *>(xsc);
	CHECK(client_swapchain->client_local_depth);
	for (uint32_t i = 0; i < xsc->image_count; ++i) {
		CHECK(client_swapchain->base.images[i] != VK_NULL_HANDLE);
		CHECK(client_swapchain->mems[i] != VK_NULL_HANDLE);
	}

	uint32_t image_index = UINT32_MAX;
	REQUIRE(xrt_swapchain_acquire_image(xsc, &image_index) == XRT_SUCCESS);
	CHECK(image_index == state.image_index);
	REQUIRE(xrt_swapchain_wait_image(xsc, 1000000, image_index) == XRT_SUCCESS);
	REQUIRE(xrt_swapchain_barrier_image(xsc, XRT_BARRIER_TO_APP, image_index) == XRT_SUCCESS);
	REQUIRE(xrt_swapchain_barrier_image(xsc, XRT_BARRIER_TO_COMP, image_index) == XRT_SUCCESS);
	REQUIRE(xrt_swapchain_release_image(xsc, image_index) == XRT_SUCCESS);
	CHECK(state.acquire_calls == 1);
	CHECK(state.wait_calls == 1);
	CHECK(state.release_calls == 1);

	xrt_layer_data layer{};
	layer.type = XRT_LAYER_PROJECTION_DEPTH;
	layer.view_count = 2;
	layer.depth.chroma_key.curve = 17.25f;
	struct xrt_swapchain *color_swapchains[XRT_MAX_VIEWS] = {xsc, xsc};
	struct xrt_swapchain *depth_swapchains[XRT_MAX_VIEWS] = {xsc, xsc};
	struct xrt_device xdev{};
	REQUIRE(xrt_comp_layer_projection_depth(xc, &xdev, color_swapchains, depth_swapchains, &layer) == XRT_SUCCESS);
	CHECK(state.projection_calls == 1);
	CHECK(state.projection_depth_calls == 0);
	CHECK(state.submitted_type == XRT_LAYER_PROJECTION);
	CHECK(state.submitted_chroma_curve == 17.25f);

	vk->vkQueueWaitIdle(vk->main_queue->queue);
	xrt_swapchain_reference(&xsc, nullptr);
	xrt_comp_destroy(&xc);
	xrt_comp_native_destroy(&xcn);

	// A cross-device client without a usable native backing format must not advertise the special path.
	xcn = mock_create_native_compositor();
	xcvk = xrt_gfx_vk_provider_create( //
	    xcn,                           //
	    vk->instance,                  //
	    vkGetInstanceProcAddr,         //
	    vk->physical_device,           //
	    &other_device_uuid,            // compositor_deviceUUID
	    vk->device,
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)          //
	    vk->external.fence_sync_fd,              //
	    vk->external.binary_semaphore_sync_fd,   //
	    vk->external.timeline_semaphore_sync_fd, //
#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE)
	    vk->external.fence_win32_handle,              //
	    vk->external.binary_semaphore_win32_handle,   //
	    vk->external.timeline_semaphore_win32_handle, //
#else
#error "Need port for fence sync handles checkers"
#endif
	    vk->has_KHR_image_format_list, // image_format_list_enabled
	    false,                         // dma_buf_modifier_enabled
	    false,                         // debug_utils_enabled
	    false,                         // renderdoc_enabled
	    vk->main_queue->family_index,  //
	    vk->main_queue->index);
	REQUIRE(xcvk != nullptr);
	xc = &xcvk->base;
	CHECK_FALSE(has_swapchain_format(xc, VK_FORMAT_D32_SFLOAT_S8_UINT));
	xrt_comp_destroy(&xc);
	xrt_comp_native_destroy(&xcn);

	vk_deinit_mutex(vk);
}
