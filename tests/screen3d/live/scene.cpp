// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Something to look at on a 3D screen, for live.py.
 *
 *     scene scene    things in front of, on and behind the glass
 *     scene chart    a chart that lies exactly on the glass
 *
 * Draws until SIGTERM or SIGINT, or until the runtime is gone. The shaders are from make_shaders.py.
 */

#include <cstdint>
#include "scene_frag.h"
#include "scene_vert.h"

#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_ORIELX_fixed_screen.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

volatile std::sig_atomic_t stopped = 0;

void
need(bool ok, const char *what, long long code = 0)
{
	if (!ok) {
		printf("failed,%s,%lld\n", what, code);
		fflush(stdout);
		_Exit(3);
	}
}

void
xr_ok(XrResult res, const char *what)
{
	need(XR_SUCCEEDED(res), what, res);
}

void
vk_ok(VkResult res, const char *what)
{
	need(res == VK_SUCCESS, what, res);
}

template <typename T>
T
xr(XrInstance instance, const char *name)
{
	PFN_xrVoidFunction f = nullptr;
	xr_ok(xrGetInstanceProcAddr(instance, name, &f), name);
	return (T)f;
}

//! As in scene.frag.
struct Push
{
	float eye[4];
	float fov[4];
	float size[4];
	int32_t what[4];
};

struct Eye
{
	XrSwapchain xr = XR_NULL_HANDLE;
	uint32_t width = 0, height = 0;
	std::vector<XrSwapchainImageVulkanKHR> images;
	std::vector<VkImageView> views;
	std::vector<VkFramebuffer> framebuffers;
	std::vector<VkCommandBuffer> commands;
	std::vector<VkFence> fences;
};

struct App
{
	XrInstance instance = XR_NULL_HANDLE;
	XrSystemId system = 0;
	XrSession session = XR_NULL_HANDLE;
	XrSpace space = XR_NULL_HANDLE;
	VkInstance vk = VK_NULL_HANDLE;
	VkPhysicalDevice physical = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	uint32_t family = 0;
	VkCommandPool pool = VK_NULL_HANDLE;
	VkRenderPass pass = VK_NULL_HANDLE;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	VkPipeline pipeline = VK_NULL_HANDLE;
	std::array<Eye, 2> eyes;
	XrTime first = 0;
	bool running = false, over = false;
	int what = 0;

	void
	init_device()
	{
		const char *EXT[] = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, XR_ORIELX_FIXED_SCREEN_EXTENSION_NAME};
		XrInstanceCreateInfo info = {XR_TYPE_INSTANCE_CREATE_INFO};
		strcpy(info.applicationInfo.applicationName, "Oriel 3D screen scene");
		info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
		info.enabledExtensionCount = 2;
		info.enabledExtensionNames = EXT;
		xr_ok(xrCreateInstance(&info, &instance), "xrCreateInstance");
		const XrSystemGetInfo GET = {XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
		xr_ok(xrGetSystem(instance, &GET, &system), "xrGetSystem");
		XrGraphicsRequirementsVulkan2KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
		xr<PFN_xrGetVulkanGraphicsRequirements2KHR>(instance, "xrGetVulkanGraphicsRequirements2KHR")(
		    instance, system, &req);

		const VkApplicationInfo APP = {
		    VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "scene", 0, nullptr, 0, VK_API_VERSION_1_2};
		VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
		ici.pApplicationInfo = &APP;
		const XrVulkanInstanceCreateInfoKHR XICI = {
		    XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR, nullptr, system, 0, vkGetInstanceProcAddr, &ici, nullptr};
		VkResult res = VK_SUCCESS;
		xr_ok(xr<PFN_xrCreateVulkanInstanceKHR>(instance, "xrCreateVulkanInstanceKHR")(instance, &XICI, &vk,
		                                                                               &res),
		      "xrCreateVulkanInstanceKHR");
		vk_ok(res, "vkCreateInstance");

		const XrVulkanGraphicsDeviceGetInfoKHR DGI = {XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR, nullptr,
		                                              system, vk};
		xr_ok(xr<PFN_xrGetVulkanGraphicsDevice2KHR>(instance, "xrGetVulkanGraphicsDevice2KHR")(instance, &DGI,
		                                                                                       &physical),
		      "xrGetVulkanGraphicsDevice2KHR");
		VkPhysicalDeviceProperties props = {};
		vkGetPhysicalDeviceProperties(physical, &props);
		printf("gpu,%s\n", props.deviceName);

		uint32_t count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
		std::vector<VkQueueFamilyProperties> families(count);
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
		while (family < count && (families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
			family++;
		}
		need(family < count, "a graphics queue");

		const float PRIORITY = 1;
		const VkDeviceQueueCreateInfo QCI = {
		    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &PRIORITY};
		VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		dci.queueCreateInfoCount = 1;
		dci.pQueueCreateInfos = &QCI;
		const XrVulkanDeviceCreateInfoKHR XDCI = {XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR,
		                                          nullptr,
		                                          system,
		                                          0,
		                                          vkGetInstanceProcAddr,
		                                          physical,
		                                          &dci,
		                                          nullptr};
		xr_ok(xr<PFN_xrCreateVulkanDeviceKHR>(instance, "xrCreateVulkanDeviceKHR")(instance, &XDCI, &device,
		                                                                           &res),
		      "xrCreateVulkanDeviceKHR");
		vk_ok(res, "vkCreateDevice");
		vkGetDeviceQueue(device, family, 0, &queue);
		const VkCommandPoolCreateInfo PCI = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
		                                     VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
		vk_ok(vkCreateCommandPool(device, &PCI, nullptr, &pool), "vkCreateCommandPool");
	}

	VkShaderModule
	shader(const uint32_t *code, size_t size)
	{
		const VkShaderModuleCreateInfo INFO = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, size,
		                                       code};
		VkShaderModule module = VK_NULL_HANDLE;
		vk_ok(vkCreateShaderModule(device, &INFO, nullptr, &module), "vkCreateShaderModule");
		return module;
	}

	void
	init_pipeline()
	{
		VkAttachmentDescription image = {};
		image.format = VK_FORMAT_R8G8B8A8_SRGB;
		image.samples = VK_SAMPLE_COUNT_1_BIT;
		image.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		image.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		image.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		image.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		image.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		const VkAttachmentReference REF = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
		VkSubpassDescription sub = {};
		sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		sub.colorAttachmentCount = 1;
		sub.pColorAttachments = &REF;
		VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
		rpci.attachmentCount = 1;
		rpci.pAttachments = &image;
		rpci.subpassCount = 1;
		rpci.pSubpasses = &sub;
		vk_ok(vkCreateRenderPass(device, &rpci, nullptr, &pass), "vkCreateRenderPass");

		const VkPushConstantRange RANGE = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
		VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		plci.pushConstantRangeCount = 1;
		plci.pPushConstantRanges = &RANGE;
		vk_ok(vkCreatePipelineLayout(device, &plci, nullptr, &layout), "vkCreatePipelineLayout");

		VkPipelineShaderStageCreateInfo stages[2] = {};
		const VkShaderModule MODULES[2] = {shader(scene_vert, sizeof(scene_vert)),
		                                   shader(scene_frag, sizeof(scene_frag))};
		for (int i = 0; i < 2; i++) {
			stages[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
			stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
			stages[i].module = MODULES[i];
			stages[i].pName = "main";
		}
		const VkPipelineVertexInputStateCreateInfo VERTEX = {
		    VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
		VkPipelineInputAssemblyStateCreateInfo assembly = {
		    VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
		assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
		viewport.viewportCount = viewport.scissorCount = 1;
		VkPipelineRasterizationStateCreateInfo raster = {
		    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
		raster.lineWidth = 1;
		VkPipelineMultisampleStateCreateInfo samples = {
		    VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
		samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkPipelineColorBlendAttachmentState attachment = {};
		attachment.colorWriteMask = 0xF;
		VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
		blend.attachmentCount = 1;
		blend.pAttachments = &attachment;
		const VkDynamicState DYNAMIC[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
		VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
		dynamic.dynamicStateCount = 2;
		dynamic.pDynamicStates = DYNAMIC;

		VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
		info.stageCount = 2;
		info.pStages = stages;
		info.pVertexInputState = &VERTEX;
		info.pInputAssemblyState = &assembly;
		info.pViewportState = &viewport;
		info.pRasterizationState = &raster;
		info.pMultisampleState = &samples;
		info.pColorBlendState = &blend;
		info.pDynamicState = &dynamic;
		info.layout = layout;
		info.renderPass = pass;
		vk_ok(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
		      "vkCreateGraphicsPipelines");
	}

	void
	init_session()
	{
		const XrGraphicsBindingVulkan2KHR BINDING = {
		    XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR, nullptr, vk, physical, device, family, 0};
		const XrSessionCreateInfo SCI = {XR_TYPE_SESSION_CREATE_INFO, &BINDING, 0, system};
		xr_ok(xrCreateSession(instance, &SCI, &session), "xrCreateSession");
		const XrReferenceSpaceCreateInfo RSCI = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
		                                         nullptr,
		                                         XR_REFERENCE_SPACE_TYPE_LOCAL,
		                                         {{0, 0, 0, 1}, {0, 0, 0}}};
		xr_ok(xrCreateReferenceSpace(session, &RSCI, &space), "xrCreateReferenceSpace");

		XrViewConfigurationView config[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW},
		                                     {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
		uint32_t count = 0;
		xr_ok(xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
		                                        &count, config),
		      "xrEnumerateViewConfigurationViews");
		for (size_t i = 0; i < 2; i++) {
			init_eye(eyes[i], config[i].recommendedImageRectWidth, config[i].recommendedImageRectHeight);
		}
		printf("size,%u,%u\n", eyes[0].width, eyes[0].height);
	}

	void
	init_eye(Eye &e, uint32_t width, uint32_t height)
	{
		e.width = width;
		e.height = height;
		XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
		info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
		info.format = VK_FORMAT_R8G8B8A8_SRGB;
		info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
		info.width = width;
		info.height = height;
		xr_ok(xrCreateSwapchain(session, &info, &e.xr), "xrCreateSwapchain");

		uint32_t count = 0;
		xr_ok(xrEnumerateSwapchainImages(e.xr, 0, &count, nullptr), "xrEnumerateSwapchainImages");
		e.images.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
		xr_ok(xrEnumerateSwapchainImages(e.xr, count, &count, (XrSwapchainImageBaseHeader *)e.images.data()),
		      "xrEnumerateSwapchainImages");
		e.views.resize(count);
		e.framebuffers.resize(count);
		e.commands.resize(count);
		e.fences.resize(count);
		const VkCommandBufferAllocateInfo CBAI = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
		                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, count};
		vk_ok(vkAllocateCommandBuffers(device, &CBAI, e.commands.data()), "vkAllocateCommandBuffers");
		for (uint32_t i = 0; i < count; i++) {
			VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
			ivci.image = e.images[i].image;
			ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
			ivci.format = VK_FORMAT_R8G8B8A8_SRGB;
			ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			vk_ok(vkCreateImageView(device, &ivci, nullptr, &e.views[i]), "vkCreateImageView");
			VkFramebufferCreateInfo fbci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
			fbci.renderPass = pass;
			fbci.attachmentCount = 1;
			fbci.pAttachments = &e.views[i];
			fbci.width = width;
			fbci.height = height;
			fbci.layers = 1;
			vk_ok(vkCreateFramebuffer(device, &fbci, nullptr, &e.framebuffers[i]), "vkCreateFramebuffer");
			const VkFenceCreateInfo FCI = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr,
			                               VK_FENCE_CREATE_SIGNALED_BIT};
			vk_ok(vkCreateFence(device, &FCI, nullptr, &e.fences[i]), "vkCreateFence");
		}
	}

	void
	draw(Eye &e, const Push &push)
	{
		uint32_t index = 0;
		xr_ok(xrAcquireSwapchainImage(e.xr, nullptr, &index), "xrAcquireSwapchainImage");
		const XrSwapchainImageWaitInfo WAIT = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr,
		                                       XR_INFINITE_DURATION};
		xr_ok(xrWaitSwapchainImage(e.xr, &WAIT), "xrWaitSwapchainImage");
		vk_ok(vkWaitForFences(device, 1, &e.fences[index], VK_TRUE, UINT64_MAX), "vkWaitForFences");
		vkResetFences(device, 1, &e.fences[index]);

		VkCommandBuffer cmd = e.commands[index];
		const VkCommandBufferBeginInfo BEGIN = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
		                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
		vkBeginCommandBuffer(cmd, &BEGIN);
		VkRenderPassBeginInfo rpbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
		rpbi.renderPass = pass;
		rpbi.framebuffer = e.framebuffers[index];
		rpbi.renderArea.extent = {e.width, e.height};
		vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		const VkViewport VIEWPORT = {0, 0, (float)e.width, (float)e.height, 0, 1};
		vkCmdSetViewport(cmd, 0, 1, &VIEWPORT);
		vkCmdSetScissor(cmd, 0, 1, &rpbi.renderArea);
		vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
		vkCmdDraw(cmd, 3, 1, 0, 0);
		vkCmdEndRenderPass(cmd);
		vk_ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
		VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cmd;
		vk_ok(vkQueueSubmit(queue, 1, &submit, e.fences[index]), "vkQueueSubmit");
		xr_ok(xrReleaseSwapchainImage(e.xr, nullptr), "xrReleaseSwapchainImage");
	}

	void
	poll()
	{
		XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
		XrResult res = XR_SUCCESS;
		while ((res = xrPollEvent(instance, &event)) == XR_SUCCESS) {
			const auto *STATE = (const XrEventDataSessionStateChanged *)&event;
			if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
				over = true;
			} else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
				if (STATE->state == XR_SESSION_STATE_READY) {
					const XrSessionBeginInfo BEGIN = {XR_TYPE_SESSION_BEGIN_INFO, nullptr,
					                                  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
					xr_ok(xrBeginSession(session, &BEGIN), "xrBeginSession");
					running = true;
				} else if (STATE->state == XR_SESSION_STATE_STOPPING) {
					xrEndSession(session);
					running = false;
				} else if (STATE->state == XR_SESSION_STATE_EXITING ||
				           STATE->state == XR_SESSION_STATE_LOSS_PENDING) {
					over = true;
				}
			}
			event = {XR_TYPE_EVENT_DATA_BUFFER};
		}
		xr_ok(res, "xrPollEvent");
	}

	void
	frame()
	{
		XrFrameState state = {XR_TYPE_FRAME_STATE};
		xr_ok(xrWaitFrame(session, nullptr, &state), "xrWaitFrame");
		xr_ok(xrBeginFrame(session, nullptr), "xrBeginFrame");

		XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
		XrViewFixedScreenORIELX screen = {XR_TYPE_VIEW_FIXED_SCREEN_ORIELX};
		XrViewState vs = {XR_TYPE_VIEW_STATE, &screen};
		const XrViewLocateInfo LOCATE = {XR_TYPE_VIEW_LOCATE_INFO, nullptr,
		                                 XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, state.predictedDisplayTime,
		                                 space};
		uint32_t count = 0;
		xr_ok(xrLocateViews(session, &LOCATE, &vs, 2, &count, views), "xrLocateViews");
		need(screen.isFixedScreen == XR_TRUE, "a fixed screen");

		if (first == 0) {
			first = state.predictedDisplayTime;
		}
		// The app's world may have another scale than the real one, the shader has the real one.
		const float SCALE = screen.physicalSize.height / screen.size.height;
		XrCompositionLayerProjectionView projection[2] = {};
		for (size_t i = 0; i < 2; i++) {
			const XrVector3f &AT = views[i].pose.position, &GLASS = screen.pose.position;
			const XrFovf &FOV = views[i].fov;
			const Push PUSH = {
			    {(AT.x - GLASS.x) * SCALE, (AT.y - GLASS.y) * SCALE, (AT.z - GLASS.z) * SCALE, (float)i},
			    {std::tan(FOV.angleLeft), std::tan(FOV.angleRight), std::tan(FOV.angleUp),
			     std::tan(FOV.angleDown)},
			    {screen.physicalSize.width / 2, screen.physicalSize.height / 2,
			     (float)((double)((state.predictedDisplayTime - first) % 60000000000) / 1e9),
			     screen.physicalSize.width / (float)eyes[i].width},
			    {what, (int32_t)screen.isViewerTracked, eyes[i].width > 1920 ? 2 : 4, 0},
			};
			draw(eyes[i], PUSH);
			projection[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
			                 nullptr,
			                 views[i].pose,
			                 views[i].fov,
			                 {eyes[i].xr, {{0, 0}, {(int32_t)eyes[i].width, (int32_t)eyes[i].height}}, 0}};
		}
		const XrCompositionLayerProjection LAYER = {
		    XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, space, 2, projection};
		const auto *HEADER = (const XrCompositionLayerBaseHeader *)&LAYER;
		const XrFrameEndInfo END = {XR_TYPE_FRAME_END_INFO,           nullptr, state.predictedDisplayTime,
		                            XR_ENVIRONMENT_BLEND_MODE_OPAQUE, 1,       &HEADER};
		xr_ok(xrEndFrame(session, &END), "xrEndFrame");
	}

	void
	quit()
	{
		vkDeviceWaitIdle(device);
		for (Eye &e : eyes) {
			xrDestroySwapchain(e.xr);
		}
		xrDestroySession(session);
		xrDestroyInstance(instance);
	}
};

} // namespace

int
main(int argc, char **argv)
{
	const std::string WHAT = argc > 1 ? argv[1] : "scene";
	if (WHAT != "scene" && WHAT != "chart") {
		fprintf(stderr, "usage: %s scene|chart\n", argv[0]);
		return 2;
	}
	std::signal(SIGTERM, [](int) { stopped = 1; });
	std::signal(SIGINT, [](int) { stopped = 1; });

	App app;
	app.what = WHAT == "chart" ? 1 : 0;
	app.init_device();
	app.init_pipeline();
	app.init_session();

	int frames = 0;
	for (int waited = 0; stopped == 0 && !app.over;) {
		app.poll();
		if (app.running) {
			app.frame();
			if (++frames == 1) {
				printf("begun\n");
				fflush(stdout);
			}
			continue;
		}
		const timespec PAUSE = {0, 10000000};
		nanosleep(&PAUSE, nullptr);
		need(frames > 0 || ++waited < 1000, "the session began");
	}

	printf("end,%d\n", frames);
	app.quit();
	return 0;
}
