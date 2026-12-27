// Copyright 2018-2024, Collabora, Ltd.
// Copyright 2024-2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Holds Vulkan related functions.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup oxr_main
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_extension_list.h"

#include "vk/vk_helpers.h"

#include "xrt/xrt_gfx_vk.h"

#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_two_call.h"


/*
 *
 * Helpers
 *
 */

#define GET_PROC(INST, NAME) PFN_vk##NAME loaded_##NAME = (PFN_vk##NAME)vulkanGetInstanceProcAddr(INST, "vk" #NAME)

#define UUID_STR_SIZE (XRT_UUID_SIZE * 3 + 1)

static void
snprint_uuid(char *str, size_t size, const xrt_uuid_t *uuid)
{
	for (size_t i = 0, offset = 0; i < ARRAY_SIZE(uuid->data) && offset < size; i++, offset += 3) {
		snprintf(str + offset, size - offset, "%02x ", uuid->data[i]);
	}
}

static void
snprint_luid(char *str, size_t size, xrt_luid_t *luid)
{
	for (size_t i = 0, offset = 0; i < ARRAY_SIZE(luid->data) && offset < size; i++, offset += 3) {
		snprintf(str + offset, size - offset, "%02x ", luid->data[i]);
	}
}

bool
oxr_vk_suggests_cross_device_client(struct oxr_system *sys)
{
	if (sys == NULL || sys->xsysc == NULL) {
		return false;
	}

	/*
	 * The same predicate the device selection above is written against, so
	 * there is exactly one answer to "are these two apart" in the state
	 * tracker. Both UUIDs have to be reported for the question to have an
	 * answer at all: a compositor that fills in neither, or only one, is not
	 * telling us that the client belongs elsewhere -- it is telling us
	 * nothing, and the historical single device behaviour is what it expects.
	 */
	return oxr_system_info_splits_client_device(&sys->xsysc->info);
}


/*
 *
 * Misc functions (to be organized).
 *
 */

XrResult
oxr_vk_get_instance_exts(struct oxr_logger *log,
                         struct oxr_system *sys,
                         uint32_t namesCapacityInput,
                         uint32_t *namesCountOutput,
                         char *namesString)
{
	size_t length = strlen(xrt_gfx_vk_instance_extensions) + 1;

	OXR_TWO_CALL_HELPER(log, namesCapacityInput, namesCountOutput, namesString, length,
	                    xrt_gfx_vk_instance_extensions, XR_SUCCESS);
}

//! Defined further down, next to the Vulkan helpers it asks the client's GPU with.
static const char *
device_extensions_string(struct oxr_logger *log, struct oxr_system *sys);

XrResult
oxr_vk_get_device_exts(struct oxr_logger *log,
                       struct oxr_system *sys,
                       uint32_t namesCapacityInput,
                       uint32_t *namesCountOutput,
                       char *namesString)
{
	const char *extensions = device_extensions_string(log, sys);
	size_t length = strlen(extensions) + 1;

	OXR_TWO_CALL_HELPER(log, namesCapacityInput, namesCountOutput, namesString, length, extensions, XR_SUCCESS);
}

XrResult
oxr_vk_get_requirements(struct oxr_logger *log,
                        struct oxr_system *sys,
                        XrGraphicsRequirementsVulkanKHR *graphicsRequirements)
{
	struct xrt_api_requirements ver;

	xrt_gfx_vk_get_versions(&ver);
	graphicsRequirements->minApiVersionSupported = XR_MAKE_VERSION(ver.min_major, ver.min_minor, ver.min_patch);
	graphicsRequirements->maxApiVersionSupported = XR_MAKE_VERSION(ver.max_major, ver.max_minor, ver.max_patch);

	sys->gotten_requirements = true;

	return XR_SUCCESS;
}

DEBUG_GET_ONCE_LOG_OPTION(compositor_log, "XRT_COMPOSITOR_LOG", U_LOGGING_WARN)

/*!
 * An off switch for naming the cross-device import extensions in the answer to
 * xrGetVulkanDeviceExtensionsKHR, restoring exactly what a runtime answered
 * before they were named there.
 *
 * It exists because a client stack can sit behind a translation layer that
 * cannot carry the names. Under Proton the answer does not reach the
 * application: it is collected once per game launch by a helper process, cached
 * in the registry, and enabled verbatim by DXVK -- and winevulkan then refuses
 * the whole VkDevice for any name outside the set it exposes to Windows code,
 * which VK_EXT_external_memory_dma_buf and VK_EXT_image_drm_format_modifier are
 * outside of. The cost of the truthful answer there is not a failed OpenXR
 * session, it is every Proton title on the machine failing to create a graphics
 * device, whether it uses this runtime or not.
 *
 * The default is the truthful answer, because that is what a client which can
 * act on it needs and because a session that silently cannot render is worse
 * than one that says why. Set to 0 where the answer cannot be delivered.
 */
DEBUG_GET_ONCE_BOOL_OPTION(cross_device_client_extensions, "XRT_CROSS_DEVICE_CLIENT_EXTENSIONS", true)

//! @todo extension lists are duplicated as long strings in comp_vk_glue.c
static const char *required_vk_instance_extensions[] = {
    VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,      //
    VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,     //
    VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,  //
    VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, //
};

static const char *optional_vk_instance_extensions[] = {
#if defined(VK_EXT_debug_utils)
    VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
#endif
};

// The device extensions do vary by platform, but in a very regular way.
// This should match the list in comp_compositor, except it shouldn't include
// VK_KHR_SWAPCHAIN_EXTENSION_NAME
static const char *required_vk_device_extensions[] = {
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

static const char *optional_device_extensions[] = {
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,

#elif defined(XRT_GRAPHICS_SYNC_HANDLE_IS_WIN32_HANDLE) // Not optional

#else
#error "Need port!"
#endif

#ifdef VK_KHR_image_format_list
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
#endif
/*
 * What importing a swapchain image allocated on another device needs used to be
 * listed here too. It is now @ref oxr_vk_cross_device_extensions, appended
 * below by the same rule -- enabled where the device supports it -- so that the
 * device this runtime builds and the answer it gives a client that builds its
 * own are one list rather than two that can drift apart.
 */
#ifdef VK_KHR_timeline_semaphore
    VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
#else
    NULL, // avoid zero sized array with UB
#endif
};

static bool
vk_check_extension(VkExtensionProperties *props, uint32_t prop_count, const char *ext)
{
	for (uint32_t i = 0; i < prop_count; i++) {
		if (strcmp(props[i].extensionName, ext) == 0) {
			return true;
		}
	}

	return false;
}

static XrResult
vk_get_instance_ext_props(struct oxr_logger *log,
                          PFN_vkGetInstanceProcAddr vulkanGetInstanceProcAddr,
                          VkExtensionProperties **out_props,
                          uint32_t *out_prop_count)
{
	GET_PROC(VK_NULL_HANDLE, EnumerateInstanceExtensionProperties);

	if (!loaded_EnumerateInstanceExtensionProperties) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to get vkEnumerateInstanceExtensionProperties function pointer.");
	}

	uint32_t prop_count = 0;
	VkResult res = loaded_EnumerateInstanceExtensionProperties(NULL, &prop_count, NULL);
	if (res != VK_SUCCESS) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to enumerate instance extension properties count (%d)", res);
	}


	VkExtensionProperties *props = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, prop_count);

	res = loaded_EnumerateInstanceExtensionProperties(NULL, &prop_count, props);
	if (res != VK_SUCCESS) {
		free(props);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to enumerate instance extension properties (%d)", res);
	}

	*out_props = props;
	*out_prop_count = prop_count;

	return XR_SUCCESS;
}

XrResult
oxr_vk_create_vulkan_instance(struct oxr_logger *log,
                              struct oxr_system *sys,
                              const XrVulkanInstanceCreateInfoKHR *createInfo,
                              VkInstance *vulkanInstance,
                              VkResult *vulkanResult)
{

	PFN_vkGetInstanceProcAddr vulkanGetInstanceProcAddr = createInfo->pfnGetInstanceProcAddr;
	GET_PROC(NULL, CreateInstance);

	if (!loaded_CreateInstance) {
		//! @todo: clarify in spec
		*vulkanResult = VK_ERROR_INITIALIZATION_FAILED;
		return XR_SUCCESS;
	}

	VkExtensionProperties *props = NULL;
	uint32_t prop_count = 0;
	XrResult res = vk_get_instance_ext_props(log, createInfo->pfnGetInstanceProcAddr, &props, &prop_count);
	if (res != XR_SUCCESS) {
		return res;
	}

	struct u_extension_list_builder *instance_ext_builder = u_extension_list_builder_create_from_array(
	    required_vk_instance_extensions, ARRAY_SIZE(required_vk_instance_extensions));

#if defined(VK_EXT_debug_utils)
	bool debug_utils_enabled = false;
#endif

	for (uint32_t i = 0; i < ARRAY_SIZE(optional_vk_instance_extensions); i++) {

		if (optional_vk_instance_extensions[i] == NULL ||
		    !vk_check_extension(props, prop_count, optional_vk_instance_extensions[i])) {
			continue;
		}

		u_extension_list_builder_append_unique(instance_ext_builder, optional_vk_instance_extensions[i]);

#if defined(VK_EXT_debug_utils)
		if (strcmp(optional_vk_instance_extensions[i], VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
			debug_utils_enabled = true;
		}
#endif
	}

	for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; i++) {
		u_extension_list_builder_append_unique(instance_ext_builder,
		                                       createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
	}

	struct u_extension_list *instance_ext_list = u_extension_list_builder_build(&instance_ext_builder);

	VkInstanceCreateInfo modified_info = *createInfo->vulkanCreateInfo;
	modified_info.ppEnabledExtensionNames = u_extension_list_get_data(instance_ext_list);
	modified_info.enabledExtensionCount = u_extension_list_get_size(instance_ext_list);

	*vulkanResult = loaded_CreateInstance(&modified_info, createInfo->vulkanAllocator, vulkanInstance);


	// Logging
	{
		struct oxr_sink_logger slog = {0};

		oxr_slog(&slog, "Creation of VkInstance:");
		oxr_slog(&slog, "\n\tresult: %s", vk_result_string(*vulkanResult));
		oxr_slog(&slog, "\n\tvulkanInstance: 0x%" PRIx64, (uint64_t)(intptr_t)*vulkanInstance);
		oxr_slog(&slog, "\n\textensions:");
		for (uint32_t i = 0; i < modified_info.enabledExtensionCount; i++) {
			oxr_slog(&slog, "\n\t\t%s", modified_info.ppEnabledExtensionNames[i]);
		}

		oxr_log_slog(log, &slog);
	}

#if defined(VK_EXT_debug_utils)
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.debug_utils_enabled = debug_utils_enabled;
	}
#endif

	u_extension_list_destroy(&instance_ext_list);

	return XR_SUCCESS;
}

static XrResult
vk_get_device_ext_props(struct oxr_logger *log,
                        VkInstance vulkanInstance,
                        PFN_vkGetInstanceProcAddr vulkanGetInstanceProcAddr,
                        VkPhysicalDevice physical_device,
                        VkExtensionProperties **out_props,
                        uint32_t *out_prop_count)
{
	GET_PROC(vulkanInstance, EnumerateDeviceExtensionProperties);

	if (!loaded_EnumerateDeviceExtensionProperties) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to get vkEnumerateDeviceExtensionProperties function pointer");
	}

	uint32_t prop_count = 0;
	VkResult res = loaded_EnumerateDeviceExtensionProperties(physical_device, NULL, &prop_count, NULL);
	if (res != VK_SUCCESS) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Failed to enumerate device extension properties count (%d)", res);
	}


	VkExtensionProperties *props = U_TYPED_ARRAY_CALLOC(VkExtensionProperties, prop_count);

	res = loaded_EnumerateDeviceExtensionProperties(physical_device, NULL, &prop_count, props);
	if (res != VK_SUCCESS) {
		free(props);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to enumerate device extension properties (%d)",
		                 res);
	}

	*out_props = props;
	*out_prop_count = prop_count;

	return XR_SUCCESS;
}


/*
 *
 * What a cross device client is told it has to enable.
 *
 */

/*!
 * Fill @p out_supported with which of @ref oxr_vk_cross_device_extensions the
 * suggested physical device supports.
 *
 * @return false when there was nothing to ask. No client has called
 * xrGetVulkanGraphicsDeviceKHR yet, so the runtime holds no handle to the device
 * it is about to make demands of; @p out_supported is then all true, because the
 * demands are real either way. An application that cannot meet them cannot
 * render on this runtime at all, and being told which name it could not enable
 * by its own vkCreateDevice beats being told by a swapchain three calls later.
 */
static bool
probe_cross_device_extension_support(struct oxr_logger *log, struct oxr_system *sys, bool *out_supported)
{
	assert(oxr_vk_cross_device_extension_count <= OXR_VK_CROSS_DEVICE_EXTENSION_MAX);

	for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
		out_supported[i] = true;
	}

	if (sys->suggested_vulkan_physical_device == VK_NULL_HANDLE ||
	    sys->suggested_vulkan_physical_device_instance == VK_NULL_HANDLE ||
	    sys->suggested_vulkan_physical_device_gipa == NULL) {
		return false;
	}

	VkExtensionProperties *props = NULL;
	uint32_t prop_count = 0;
	XrResult res = vk_get_device_ext_props(log, sys->suggested_vulkan_physical_device_instance,
	                                       sys->suggested_vulkan_physical_device_gipa,
	                                       sys->suggested_vulkan_physical_device, &props, &prop_count);
	if (res != XR_SUCCESS) {
		return false;
	}

	for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
		out_supported[i] = vk_check_extension(props, prop_count, oxr_vk_cross_device_extensions[i]);
	}

	free(props);

	return true;
}

/*!
 * What `xrGetVulkanDeviceExtensionsKHR` answers with.
 *
 * On every runtime that renders its clients on the compositor's own device this
 * is the static list and nothing else -- byte for byte what stock Monado
 * answers, for every client. The list is handed to applications verbatim as
 * "extensions you must enable", so a name in it that some driver lacks is a
 * failed vkCreateDevice in a client that never wanted any of this, which is why
 * the dma-buf import extensions were kept out of it when this series began.
 *
 * Where the runtime does point clients at a GPU of their own, that reasoning
 * inverts. Such a client has to import the compositor's swapchain images as
 * dma-bufs; without the extensions that import needs, xrCreateSwapchain fails
 * and there is no session. They are genuinely required of it, so they are
 * genuinely part of the answer -- and only of the answer given on that runtime,
 * to which the "client that never wanted this" does not exist.
 */
static const char *
device_extensions_string(struct oxr_logger *log, struct oxr_system *sys)
{
	if (sys == NULL || sys->xsysc == NULL || !oxr_system_info_splits_client_device(&sys->xsysc->info)) {
		return xrt_gfx_vk_device_extensions;
	}

	if (!debug_get_bool_option_cross_device_client_extensions()) {
		oxr_warn(log,
		         "This runtime renders clients on a GPU of their own, but "
		         "XRT_CROSS_DEVICE_CLIENT_EXTENSIONS=0 is answering as though it did not. A client that "
		         "builds its own VkDevice from this list will be refused at xrCreateSwapchain unless "
		         "something else enables %s and %s on it.",
		         VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
		         VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
		return xrt_gfx_vk_device_extensions;
	}

	// Answered once; see the field's comment for why it must not be rebuilt.
	if (sys->vk.cross_device_extensions[0] != '\0') {
		return sys->vk.cross_device_extensions;
	}

	bool supported[OXR_VK_CROSS_DEVICE_EXTENSION_MAX] = {0};
	const bool verified = probe_cross_device_extension_support(log, sys, supported);

	size_t written = oxr_vk_append_cross_device_extensions(xrt_gfx_vk_device_extensions,    //
	                                                       verified ? supported : NULL,     //
	                                                       sys->vk.cross_device_extensions, //
	                                                       ARRAY_SIZE(sys->vk.cross_device_extensions));
	if (written == 0) {
		oxr_warn(log,
		         "The device extension list a cross device client needs does not fit in %zu bytes. "
		         "Answering with the list every client gets, which will fail at xrCreateSwapchain.",
		         ARRAY_SIZE(sys->vk.cross_device_extensions));
		return xrt_gfx_vk_device_extensions;
	}

	// Logging
	{
		struct oxr_sink_logger slog = {0};

		oxr_slog(&slog,
		         "Asked which device extensions a Vulkan application must enable, and this runtime renders "
		         "clients on a GPU of their own. Importing this compositor's swapchain images there is a "
		         "dma-buf import with an explicit DRM format modifier, released back across a queue family "
		         "ownership transfer to VK_QUEUE_FAMILY_FOREIGN_EXT, so what those need is part of the "
		         "answer. Names the list already carries are not repeated.");

		for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
			oxr_slog(&slog, "\n\t%s: %s", oxr_vk_cross_device_extensions[i],
			         supported[i] ? "required" : "NOT required, the suggested GPU does not support it");
		}

		if (!verified) {
			oxr_slog(&slog,
			         "\n\tNo client has asked which GPU to render on yet, so the suggested GPU could "
			         "not be asked what it supports and every name is listed. An application that "
			         "cannot enable one will be told which by its own vkCreateDevice.");
		}

		oxr_slog(&slog, "\n\tanswering with: %s", sys->vk.cross_device_extensions);

		oxr_log_slog(log, &slog);
	}

	return sys->vk.cross_device_extensions;
}


static XrResult
vk_get_device_features(struct oxr_logger *log,
                       VkInstance vulkanInstance,
                       PFN_vkGetInstanceProcAddr vulkanGetInstanceProcAddr,
                       VkPhysicalDevice physical_device,
                       VkPhysicalDeviceFeatures2KHR *physical_device_features)
{
	GET_PROC(vulkanInstance, GetPhysicalDeviceFeatures2KHR);

	if (!loaded_GetPhysicalDeviceFeatures2KHR) {
		oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Failed to get vkGetPhysicalDeviceFeatures2KHR fp");
	}

	loaded_GetPhysicalDeviceFeatures2KHR( //
	    physical_device,                  // physicalDevice
	    physical_device_features);        // pFeatures

	return XR_SUCCESS;
}

static inline VkBaseInStructure const *
vk_find_struct_in_chain(const VkBaseInStructure *base, VkStructureType type)
{
	while (base != NULL) {
		if (base->sType == type) {
			return base;
		}
		base = base->pNext;
	}
	return NULL;
}

#ifdef VK_KHR_timeline_semaphore
/*!
 * Finds the app's timelineSemaphore value in whichever feature struct carries
 * it. A valid chain holds at most one of the two (VUID-VkDeviceCreateInfo-pNext-02830).
 */
static bool
find_app_timeline_semaphore_feature(const VkDeviceCreateInfo *info, VkBool32 *out_enabled)
{
	const VkBaseInStructure *base = (const VkBaseInStructure *)info;

	const VkBaseInStructure *found =
	    vk_find_struct_in_chain(base, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
	if (found != NULL) {
		*out_enabled = ((const VkPhysicalDeviceTimelineSemaphoreFeatures *)found)->timelineSemaphore;
		return true;
	}

#ifdef VK_VERSION_1_2
	found = vk_find_struct_in_chain(base, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
	if (found != NULL) {
		*out_enabled = ((const VkPhysicalDeviceVulkan12Features *)found)->timelineSemaphore;
		return true;
	}
#endif

	return false;
}
#endif

XrResult
oxr_vk_create_vulkan_device(struct oxr_logger *log,
                            struct oxr_system *sys,
                            const XrVulkanDeviceCreateInfoKHR *createInfo,
                            VkDevice *vulkanDevice,
                            VkResult *vulkanResult)
{
	XrResult res;

	PFN_vkGetInstanceProcAddr vulkanGetInstanceProcAddr = createInfo->pfnGetInstanceProcAddr;
	GET_PROC(sys->vulkan_enable2_instance, CreateDevice);

	if (!loaded_CreateDevice) {
		//! @todo: clarify in spec
		*vulkanResult = VK_ERROR_INITIALIZATION_FAILED;
		return XR_SUCCESS;
	}

	VkPhysicalDevice physical_device = createInfo->vulkanPhysicalDevice;

	struct u_extension_list_builder *device_extension_builder = u_extension_list_builder_create_from_array(
	    required_vk_device_extensions, ARRAY_SIZE(required_vk_device_extensions));

	for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; i++) {
		u_extension_list_builder_append_unique(device_extension_builder,
		                                       createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
	}



	VkExtensionProperties *props = NULL;
	uint32_t prop_count = 0;
	res = vk_get_device_ext_props(log, sys->vulkan_enable2_instance, createInfo->pfnGetInstanceProcAddr,
	                              physical_device, &props, &prop_count);
	if (res != XR_SUCCESS) {
		return res;
	}

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	bool external_fence_fd_enabled = false;
	bool external_semaphore_fd_enabled = false;
#endif
	bool image_format_list_enabled = false;

	for (uint32_t i = 0; i < ARRAY_SIZE(optional_device_extensions); i++) {
		// Empty list or a not supported extension.
		if (optional_device_extensions[i] == NULL ||
		    !vk_check_extension(props, prop_count, optional_device_extensions[i])) {
			continue;
		}

		u_extension_list_builder_append_unique(device_extension_builder, optional_device_extensions[i]);

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
		if (strcmp(optional_device_extensions[i], VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME) == 0) {
			external_fence_fd_enabled = true;
		}
		if (strcmp(optional_device_extensions[i], VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) == 0) {
			external_semaphore_fd_enabled = true;
		}
#endif

		if (strcmp(optional_device_extensions[i], VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) == 0) {
			image_format_list_enabled = true;
		}
	}

	/*
	 * The same extensions xrGetVulkanDeviceExtensionsKHR names for a client
	 * that builds its own device, enabled by the same rule on the one this
	 * call builds -- where the device supports it, and never otherwise,
	 * because an unconditional addition to a required list is a failed
	 * vkCreateDevice for a client that wanted none of this.
	 *
	 * Not gated on the runtime actually splitting the two devices, which is
	 * how it has behaved since the extensions were first requested here: the
	 * runtime owns this device, enabling something supported costs nothing,
	 * and a client that ends up cross device without having asked is then
	 * still able to render.
	 */
	if (oxr_vk_suggests_cross_device_client(sys)) {
		struct oxr_sink_logger slog = {0};

		oxr_slog(&slog,
		         "This runtime renders clients on a GPU of their own, so the device being built here has "
		         "to import the compositor's swapchain images as dma-bufs:");

		for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
			const char *ext = oxr_vk_cross_device_extensions[i];
			const bool supported = vk_check_extension(props, prop_count, ext);

			if (supported) {
				u_extension_list_builder_append_unique(device_extension_builder, ext);
			}

			oxr_slog(&slog, "\n\t%s: %s", ext,
			         supported ? "enabled" : "NOT enabled, this GPU does not support it");
		}

		oxr_log_slog(log, &slog);
	} else {
		for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
			const char *ext = oxr_vk_cross_device_extensions[i];

			if (vk_check_extension(props, prop_count, ext)) {
				u_extension_list_builder_append_unique(device_extension_builder, ext);
			}
		}
	}

	free(props);

	struct u_extension_list *device_extension_list = u_extension_list_builder_build(&device_extension_builder);

	VkPhysicalDeviceFeatures2KHR physical_device_features = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2_KHR,
	    .pNext = NULL,
	};

#ifdef VK_KHR_timeline_semaphore
	VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timeline_semaphore_info = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR,
	    .pNext = NULL,
	    .timelineSemaphore = VK_FALSE,
	};

	if (u_extension_list_contains(device_extension_list, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
		physical_device_features.pNext = &timeline_semaphore_info;
	}
#endif

	res = vk_get_device_features(log, sys->vulkan_enable2_instance, createInfo->pfnGetInstanceProcAddr,
	                             physical_device, &physical_device_features);
	if (res != XR_SUCCESS) {
		return res;
	}


	VkDeviceCreateInfo modified_info = *createInfo->vulkanCreateInfo;
	modified_info.ppEnabledExtensionNames = u_extension_list_get_data(device_extension_list);
	modified_info.enabledExtensionCount = u_extension_list_get_size(device_extension_list);

#ifdef VK_KHR_timeline_semaphore
	VkPhysicalDeviceTimelineSemaphoreFeatures timeline_semaphore = {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
	    .pNext = NULL,
	    .timelineSemaphore = timeline_semaphore_info.timelineSemaphore,
	};

	if (timeline_semaphore_info.timelineSemaphore) {
		VkBool32 app_enabled = VK_FALSE;
		if (!find_app_timeline_semaphore_feature(&modified_info, &app_enabled)) {
			// Insert struct at the front of the chain
			// Have to cast away const.
			timeline_semaphore.pNext = (void *)modified_info.pNext;
			modified_info.pNext = &timeline_semaphore;
		} else if (!app_enabled) {
			oxr_warn(log, "Application set timelineSemaphore to VK_FALSE, falling back to fences");
			timeline_semaphore_info.timelineSemaphore = VK_FALSE;
		}
		// Otherwise the application has already enabled them.
	}
#endif

	*vulkanResult = loaded_CreateDevice(physical_device, &modified_info, createInfo->vulkanAllocator, vulkanDevice);


	// Logging
	{
		struct oxr_sink_logger slog = {0};

		oxr_slog(&slog, "Creation of VkDevice:");
		oxr_slog(&slog, "\n\tresult: %s", vk_result_string(*vulkanResult));
		oxr_slog(&slog, "\n\tvulkanDevice: 0x%" PRIx64, (uint64_t)(intptr_t)*vulkanDevice);
		oxr_slog(&slog, "\n\tvulkanInstance: 0x%" PRIx64, (uint64_t)(intptr_t)sys->vulkan_enable2_instance);
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
		oxr_slog(&slog, "\n\texternal_fence_fd: %s", external_fence_fd_enabled ? "true" : "false");
		oxr_slog(&slog, "\n\texternal_semaphore_fd: %s", external_semaphore_fd_enabled ? "true" : "false");
#endif
#ifdef VK_KHR_timeline_semaphore
		oxr_slog(&slog, "\n\ttimelineSemaphore: %s",
		         timeline_semaphore_info.timelineSemaphore ? "true" : "false");
#endif
		oxr_slog(&slog, "\n\textensions:");
		for (uint32_t i = 0; i < modified_info.enabledExtensionCount; i++) {
			oxr_slog(&slog, "\n\t\t%s", modified_info.ppEnabledExtensionNames[i]);
		}

		oxr_log_slog(log, &slog);
	}

#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.external_fence_fd_enabled = external_fence_fd_enabled;
		sys->vk.external_semaphore_fd_enabled = external_semaphore_fd_enabled;
	}
#endif

#ifdef VK_KHR_timeline_semaphore
	// Have timeline semaphores added and as such enabled.
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.timeline_semaphore_enabled = timeline_semaphore_info.timelineSemaphore;
		U_LOG_D("timeline semaphores enabled: %d", timeline_semaphore_info.timelineSemaphore);
	}
#endif

#ifdef VK_KHR_image_format_list
	if (*vulkanResult == VK_SUCCESS) {
		sys->vk.image_format_list_enabled = image_format_list_enabled;
	}
#endif

	u_extension_list_destroy(&device_extension_list);

	return XR_SUCCESS;
}


XrResult
oxr_vk_get_physical_device(struct oxr_logger *log,
                           struct oxr_instance *inst,
                           struct oxr_system *sys,
                           VkInstance vulkanInstance,
                           PFN_vkGetInstanceProcAddr vulkanGetInstanceProcAddr,
                           VkPhysicalDevice *vkPhysicalDevice)
{
	GET_PROC(vulkanInstance, EnumeratePhysicalDevices);
	GET_PROC(vulkanInstance, GetPhysicalDeviceProperties2KHR);

	VkResult vk_ret;
	uint32_t count;

	if (sys->xsysc == NULL) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, " sys->xsysc == NULL");
	}

	vk_ret = loaded_EnumeratePhysicalDevices(vulkanInstance, &count, NULL);
	if (vk_ret != VK_SUCCESS) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Call to vkEnumeratePhysicalDevices returned %u",
		                 vk_ret);
	}
	if (count == 0) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Call to vkEnumeratePhysicalDevices returned zero VkPhysicalDevices");
	}

	VkPhysicalDevice *phys = U_TYPED_ARRAY_CALLOC(VkPhysicalDevice, count);
	vk_ret = loaded_EnumeratePhysicalDevices(vulkanInstance, &count, phys);
	if (vk_ret != VK_SUCCESS) {
		free(phys);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Call to vkEnumeratePhysicalDevices returned %u",
		                 vk_ret);
	}
	if (count == 0) {
		free(phys);
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
		                 "Call to vkEnumeratePhysicalDevices returned zero VkPhysicalDevices");
	}

	/*
	 * The question this entry point asks is "which device should a Vulkan
	 * application render on", so it is answered with the suggestion, and
	 * never with anything derived from what else the instance enabled. See
	 * the device selection group in oxr_objects.h for why the enabled
	 * extension set cannot tell us what a client is going to bind.
	 */
	const xrt_uuid_t *suggested_uuid = oxr_system_get_vk_client_device_uuid(sys);

	char suggested_uuid_str[UUID_STR_SIZE] = {0};
	snprint_uuid(suggested_uuid_str, ARRAY_SIZE(suggested_uuid_str), suggested_uuid);

	/*
	 * Where the two are apart, say so and name both. A caller that wanted
	 * the other one -- a desktop compositor checking which GPU the runtime
	 * composites on, say -- is asking the wrong entry point and this is the
	 * line that tells it so; xrGetSystemEGLDeviceMND is the one that answers
	 * with the compositor's device.
	 */
	if (oxr_system_info_splits_client_device(&sys->xsysc->info)) {
		char compositor_uuid_str[UUID_STR_SIZE] = {0};
		snprint_uuid(compositor_uuid_str, ARRAY_SIZE(compositor_uuid_str),
		             &sys->xsysc->info.compositor_vk_deviceUUID);
		oxr_log(log,
		        "Asked which GPU a Vulkan application should render on, and this runtime renders "
		        "clients on a GPU of their own.\n\tanswered (suggested to Vulkan clients): "
		        "%s\n\tthe compositor's own GPU, as xrGetSystemEGLDeviceMND would answer: %s",
		        suggested_uuid_str, compositor_uuid_str);
	}

	/*
	 * Every device this instance can see, accumulated so that not finding
	 * the suggested one can say what it did find instead. Without it the
	 * only clue is a UUID that matched nothing.
	 */
	char enumerated[1024] = {0};
	size_t enumerated_used = 0;

	enum u_logging_level log_level = debug_get_log_option_compositor_log();
	int gpu_index = -1;
	for (uint32_t i = 0; i < count; i++) {
		VkPhysicalDeviceIDProperties pdidp = {
		    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
		};

		VkPhysicalDeviceProperties2 pdp2 = {
		    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		    .pNext = &pdidp,
		};

		loaded_GetPhysicalDeviceProperties2KHR(phys[i], &pdp2);

		// These should always be true
		static_assert(VK_UUID_SIZE == XRT_UUID_SIZE, "uuid sizes mismatch");
		static_assert(ARRAY_SIZE(pdidp.deviceUUID) == XRT_UUID_SIZE, "array size mismatch");

		char buffer[UUID_STR_SIZE] = {0};
		snprint_uuid(buffer, ARRAY_SIZE(buffer), (xrt_uuid_t *)pdidp.deviceUUID);

		const size_t enumerated_left = ARRAY_SIZE(enumerated) - enumerated_used;
		if (enumerated_left > 1) {
			int written = snprintf(enumerated + enumerated_used, enumerated_left,
			                       "\n\t#%u: %s\n\t    uuid: %s", i, pdp2.properties.deviceName, buffer);
			// snprintf reports what it would have written, so clamp.
			if (written > 0) {
				enumerated_used +=
				    ((size_t)written < enumerated_left) ? (size_t)written : enumerated_left - 1;
			}
		}

		if (log_level <= U_LOGGING_DEBUG) {
			oxr_log(log, "GPU: #%d, uuid: %s", i, buffer);
			if (pdidp.deviceLUIDValid == VK_TRUE) {
				snprint_luid(buffer, ARRAY_SIZE(buffer), (xrt_luid_t *)pdidp.deviceLUID);
				oxr_log(log, "  LUID: %s", buffer);
			}
		}

		if (memcmp(pdidp.deviceUUID, suggested_uuid->data, XRT_UUID_SIZE) == 0) {
			gpu_index = i;
			if (log_level <= U_LOGGING_DEBUG) {
				oxr_log(log, "Using GPU #%d with uuid %s suggested by runtime", gpu_index, buffer);
			}
			break;
		}
	}

	if (gpu_index == -1) {
		/*
		 * Falling back to device 0 and only whispering about it is how a
		 * misconfiguration turns into a bug report about vkAllocateMemory.
		 * The application goes on to build its device on whatever happened
		 * to be first, binds it, and fails much later and somewhere else.
		 *
		 * When the runtime is deliberately pointing the client at a
		 * different GPU than the compositor's, not finding that GPU is a
		 * configuration error and nothing good follows from guessing: the
		 * client silently renders on the wrong device, which is the exact
		 * outcome the configuration existed to prevent. Say so and stop.
		 *
		 * Otherwise keep the fallback -- some setups legitimately cannot
		 * see the compositor's device -- but make it loud and name every
		 * device that was actually enumerated.
		 */
		if (oxr_vk_suggests_cross_device_client(sys)) {
			free(phys);
			return oxr_error(log, XR_ERROR_RUNTIME_FAILURE,
			                 "The runtime is configured to render clients on a different GPU than the "
			                 "compositor, but the suggested GPU is not among the %u device(s) this "
			                 "VkInstance can see. Check the client-GPU configuration, and any ICD "
			                 "filtering (VK_DRIVER_FILES / VK_ICD_FILENAMES) applied to this "
			                 "process.\n\tsuggested uuid: %s\n\tenumerated:%s",
			                 count, suggested_uuid_str, enumerated);
		}

		oxr_warn(log,
		         "Did not find the runtime suggested GPU among the %u device(s) this VkInstance can see, "
		         "falling back to GPU 0. Rendering will happen on a device the compositor did not ask "
		         "for.\n\tsuggested uuid: %s\n\tenumerated:%s",
		         count, suggested_uuid_str, enumerated);
		gpu_index = 0;
	}

	*vkPhysicalDevice = phys[gpu_index];

	// vulkan_enable2 needs the physical device in xrCreateVulkanDeviceKHR
	if (inst->extensions.KHR_vulkan_enable2) {
		sys->vulkan_enable2_instance = vulkanInstance;
	}
	sys->suggested_vulkan_physical_device = *vkPhysicalDevice;

	/*
	 * Keep the way back to that device. xrGetVulkanDeviceExtensionsKHR takes
	 * no Vulkan arguments at all, so this call is the runtime's only chance
	 * to be handed something it can ask the suggested device a question
	 * with -- and on a cross device runtime the answer to that one has to
	 * name what importing the compositor's swapchain images needs, which is
	 * worth checking the device can do before demanding it.
	 */
	sys->suggested_vulkan_physical_device_instance = vulkanInstance;
	sys->suggested_vulkan_physical_device_gipa = vulkanGetInstanceProcAddr;

	if (log_level <= U_LOGGING_DEBUG) {
		oxr_log(log, "Suggesting vulkan physical device %p", (void *)*vkPhysicalDevice);
	}

	free(phys);

	return XR_SUCCESS;
}
