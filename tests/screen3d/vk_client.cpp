// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A small Vulkan app that ends badly, to see what that does to the runtime, for test_screen3d.py.
 *
 *     vk_client frames N         draw N frames, print what the swapchain calls cost
 *     vk_client die STAGE        kill itself with SIGKILL there
 *     vk_client lose STAGE       from there on the driver says that the device is lost, then quit in good order
 *     vk_client stuck STAGE      from there on the GPU never gets done as far as fences tell, then quit
 *     vk_client busy             destroy the swapchains while the GPU still draws into them
 *     vk_client fail N           the Nth submit of the runtime in one frame fails. All frames are red but the last,
 *                                which is green and stays for two seconds: it has to be the one on the screen
 *
 *     vk_client again lost       one good session, then 20 more in which the device is lost
 *     vk_client again full       the same, but no memory for images can be had
 *
 * The driver isn't really lost: this program exports its own vkGetInstanceProcAddr, which the runtime then uses because
 * it is loaded later. That also shows if the runtime frees anything that the GPU still uses.
 *
 * Build with -rdynamic.
 */

#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

const std::vector<std::string> STAGES = {"instance", "session", "swapchain", "begin", "wait",  "frame", "acquired",
                                         "waited",   "drawn",   "released",  "ended", "later", "quit"};

std::string mode, stage_wanted;
bool lost = false, stuck = false, full = false, watching = false, mine = false;
int fail_in = 0, failed_submits = 0, freed_in_use = 0, freed = 0;

VkDevice device = VK_NULL_HANDLE;
VkQueue queue = VK_NULL_HANDLE;
std::vector<VkFence> in_flight; // Of the app's own work in what is destroyed now, the runtime's comes after it.

double
now_ms()
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

PFN_vkGetInstanceProcAddr
real_gipa()
{
	static const auto F = (PFN_vkGetInstanceProcAddr)dlsym(RTLD_NEXT, "vkGetInstanceProcAddr");
	return F;
}

PFN_vkGetDeviceProcAddr real_gdpa = nullptr;

template <typename T>
T
real(const char *name)
{
	return (T)real_gdpa(device, name);
}

VkResult
hook_submit(VkQueue q, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
	static const auto F = real<PFN_vkQueueSubmit>("vkQueueSubmit");
	if (lost) {
		return VK_ERROR_DEVICE_LOST;
	}
	if (fail_in > 0 && --fail_in == 0) {
		failed_submits++;
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	}
	return F(q, count, infos, fence);
}

VkResult
hook_wait(VkDevice d, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
	static const auto F = real<PFN_vkWaitForFences>("vkWaitForFences");
	if (lost) {
		return VK_ERROR_DEVICE_LOST;
	}
	if (stuck) {
		usleep((useconds_t)(std::min<uint64_t>(timeout, 5000000000ull) / 1000));
		return VK_TIMEOUT;
	}
	return F(d, count, fences, all, timeout);
}

VkResult
hook_wait_idle(VkDevice d)
{
	static const auto F = real<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
	return lost ? VK_ERROR_DEVICE_LOST : F(d);
}

VkResult
hook_queue_wait_idle(VkQueue q)
{
	static const auto F = real<PFN_vkQueueWaitIdle>("vkQueueWaitIdle");
	return lost ? VK_ERROR_DEVICE_LOST : F(q);
}

//! The runtime is about to free something that was used by commands after the app's last ones.
void
check_freeing()
{
	static const auto STATUS = real<PFN_vkGetFenceStatus>("vkGetFenceStatus");
	if (!watching) {
		return;
	}
	freed++;
	for (VkFence f : in_flight) {
		if (STATUS(device, f) == VK_NOT_READY) {
			freed_in_use++;
			return;
		}
	}
}

void
hook_destroy_image(VkDevice d, VkImage image, const VkAllocationCallbacks *a)
{
	static const auto F = real<PFN_vkDestroyImage>("vkDestroyImage");
	check_freeing();
	F(d, image, a);
}

VkResult
hook_allocate(VkDevice d, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
	static const auto F = real<PFN_vkAllocateMemory>("vkAllocateMemory");
	return full ? VK_ERROR_OUT_OF_DEVICE_MEMORY : F(d, info, a, out);
}

void
hook_free_memory(VkDevice d, VkDeviceMemory memory, const VkAllocationCallbacks *a)
{
	static const auto F = real<PFN_vkFreeMemory>("vkFreeMemory");
	check_freeing();
	F(d, memory, a);
}

void
hook_free_commands(VkDevice d, VkCommandPool pool, uint32_t count, const VkCommandBuffer *buffers)
{
	static const auto F = real<PFN_vkFreeCommandBuffers>("vkFreeCommandBuffers");
	check_freeing();
	F(d, pool, count, buffers);
}

void
hook_destroy_pool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks *a)
{
	static const auto F = real<PFN_vkDestroyCommandPool>("vkDestroyCommandPool");
	check_freeing();
	F(d, pool, a);
}

PFN_vkVoidFunction
hooked(const char *name)
{
	const struct
	{
		const char *name;
		PFN_vkVoidFunction f;
	} HOOKS[] = {
	    {"vkQueueSubmit", (PFN_vkVoidFunction)hook_submit},
	    {"vkWaitForFences", (PFN_vkVoidFunction)hook_wait},
	    {"vkDeviceWaitIdle", (PFN_vkVoidFunction)hook_wait_idle},
	    {"vkQueueWaitIdle", (PFN_vkVoidFunction)hook_queue_wait_idle},
	    {"vkDestroyImage", (PFN_vkVoidFunction)hook_destroy_image},
	    {"vkAllocateMemory", (PFN_vkVoidFunction)hook_allocate},
	    {"vkFreeMemory", (PFN_vkVoidFunction)hook_free_memory},
	    {"vkFreeCommandBuffers", (PFN_vkVoidFunction)hook_free_commands},
	    {"vkDestroyCommandPool", (PFN_vkVoidFunction)hook_destroy_pool},
	};
	for (const auto &h : HOOKS) {
		if (strcmp(h.name, name) == 0) {
			return h.f;
		}
	}
	return nullptr;
}

PFN_vkVoidFunction
runtime_gdpa(VkDevice d, const char *name)
{
	const auto H = hooked(name);
	return H != nullptr && d == device ? H : real_gdpa(d, name);
}

} // namespace

extern "C" __attribute__((visibility("default"))) PFN_vkVoidFunction
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	if (strcmp(name, "vkGetDeviceProcAddr") == 0 && instance != VK_NULL_HANDLE) {
		real_gdpa = (PFN_vkGetDeviceProcAddr)real_gipa()(instance, name);
		return mine ? (PFN_vkVoidFunction)real_gdpa : (PFN_vkVoidFunction)runtime_gdpa;
	}
	return real_gipa()(instance, name);
}

namespace {

void
need(bool ok, const char *what, long long code = 0)
{
	if (!ok) {
		printf("failed,%s,%lld\n", what, code);
		fflush(stdout);
		_exit(3);
	}
}

//! Results that a lost device explains are fine.
void
expect(XrResult res, const char *what)
{
	if (XR_FAILED(res)) {
		printf("error,%s,%d\n", what, res);
		need(lost || stuck || full || mode == "fail", what, res);
	}
}

void
stage(const char *name)
{
	if (stage_wanted != name) {
		return;
	}
	printf("stage,%s\n", name);
	fflush(stdout);
	if (mode == "die") {
		kill(getpid(), SIGKILL);
	}
	lost = mode == "lose";
	stuck = mode == "stuck";
}

template <typename T>
T
xr(XrInstance instance, const char *name)
{
	PFN_xrVoidFunction f = nullptr;
	need(xrGetInstanceProcAddr(instance, name, &f) == XR_SUCCESS, name);
	return (T)f;
}

struct App
{
	XrInstance instance = XR_NULL_HANDLE;
	XrSystemId system = 0;
	XrSession session = XR_NULL_HANDLE;
	XrSpace space = XR_NULL_HANDLE;
	VkInstance vk = VK_NULL_HANDLE;
	VkPhysicalDevice physical = VK_NULL_HANDLE;
	VkCommandPool pool = VK_NULL_HANDLE;

	struct Chain
	{
		XrSwapchain xr = XR_NULL_HANDLE;
		std::vector<XrSwapchainImageVulkanKHR> images;
		std::vector<VkCommandBuffer> commands;
		VkFence fence = VK_NULL_HANDLE; // Of the last frame.
	};
	std::vector<Chain> chains;
	std::vector<double> costs;
	int clears = 1;
	bool green = false;

	void
	init()
	{
		const char *EXT[] = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
		XrInstanceCreateInfo info = {XR_TYPE_INSTANCE_CREATE_INFO};
		strcpy(info.applicationInfo.applicationName, "Oriel vk_client");
		info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
		info.enabledExtensionCount = 1;
		info.enabledExtensionNames = EXT;
		XrResult res = xrCreateInstance(&info, &instance);
		need(res == XR_SUCCESS, "xrCreateInstance", res);
		stage("instance");

		const XrSystemGetInfo get = {XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
		need(xrGetSystem(instance, &get, &system) == XR_SUCCESS, "xrGetSystem");

		XrGraphicsRequirementsVulkan2KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
		xr<PFN_xrGetVulkanGraphicsRequirements2KHR>(instance, "xrGetVulkanGraphicsRequirements2KHR")(
		    instance, system, &req);

		const VkApplicationInfo APP = {
		    VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "vk_client", 0, nullptr, 0, VK_API_VERSION_1_2};
		VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
		ici.pApplicationInfo = &APP;
		XrVulkanInstanceCreateInfoKHR xici = {
		    XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR, nullptr, system, 0, real_gipa(), &ici, nullptr};
		VkResult vkres = VK_SUCCESS;
		res = xr<PFN_xrCreateVulkanInstanceKHR>(instance, "xrCreateVulkanInstanceKHR")(instance, &xici, &vk,
		                                                                               &vkres);
		need(res == XR_SUCCESS && vkres == VK_SUCCESS, "xrCreateVulkanInstanceKHR", res);

		const XrVulkanGraphicsDeviceGetInfoKHR DGI = {XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR, nullptr,
		                                              system, vk};
		xr<PFN_xrGetVulkanGraphicsDevice2KHR>(instance, "xrGetVulkanGraphicsDevice2KHR")(instance, &DGI,
		                                                                                 &physical);

		const float PRIORITY = 1;
		const VkDeviceQueueCreateInfo QCI = {
		    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &PRIORITY};
		VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		dci.queueCreateInfoCount = 1;
		dci.pQueueCreateInfos = &QCI;
		const XrVulkanDeviceCreateInfoKHR XDCI = {
		    XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR, nullptr, system, 0, real_gipa(), physical, &dci, nullptr};
		res = xr<PFN_xrCreateVulkanDeviceKHR>(instance, "xrCreateVulkanDeviceKHR")(instance, &XDCI, &device,
		                                                                           &vkres);
		need(res == XR_SUCCESS && vkres == VK_SUCCESS, "xrCreateVulkanDeviceKHR", res);
		mine = true;
		vkGetInstanceProcAddr(vk, "vkGetDeviceProcAddr");
		mine = false;
		vkGetDeviceQueue(device, 0, 0, &queue);

		const VkCommandPoolCreateInfo PCI = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
		                                     VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
		vkCreateCommandPool(device, &PCI, nullptr, &pool);
	}

	bool
	open_session()
	{
		const XrGraphicsBindingVulkan2KHR BINDING = {
		    XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR, nullptr, vk, physical, device, 0, 0};
		const XrSessionCreateInfo SCI = {XR_TYPE_SESSION_CREATE_INFO, &BINDING, 0, system};
		const XrResult RES = xrCreateSession(instance, &SCI, &session);
		expect(RES, "xrCreateSession");
		if (XR_FAILED(RES)) {
			return false;
		}
		stage("session");

		const XrReferenceSpaceCreateInfo RSCI = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
		                                         nullptr,
		                                         XR_REFERENCE_SPACE_TYPE_LOCAL,
		                                         {{0, 0, 0, 1}, {0, 0, 0}}};
		need(xrCreateReferenceSpace(session, &RSCI, &space) == XR_SUCCESS, "xrCreateReferenceSpace");
		return true;
	}

	bool
	add_swapchain(uint32_t width, uint32_t height)
	{
		Chain &c = chains.emplace_back();
		XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
		info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
		info.format = VK_FORMAT_R8G8B8A8_SRGB;
		info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
		info.width = width;
		info.height = height;
		const XrResult RES = xrCreateSwapchain(session, &info, &c.xr);
		expect(RES, "xrCreateSwapchain");
		if (XR_FAILED(RES)) {
			chains.pop_back();
			return false;
		}

		uint32_t count = 0;
		xrEnumerateSwapchainImages(c.xr, 0, &count, nullptr);
		c.images.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
		xrEnumerateSwapchainImages(c.xr, count, &count, (XrSwapchainImageBaseHeader *)c.images.data());
		c.commands.resize(count);
		const VkCommandBufferAllocateInfo CBAI = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
		                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, count};
		vkAllocateCommandBuffers(device, &CBAI, c.commands.data());
		const VkFenceCreateInfo FCI = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr,
		                               VK_FENCE_CREATE_SIGNALED_BIT};
		vkCreateFence(device, &FCI, nullptr, &c.fence);
		return true;
	}

	//! Clears the image often enough to take a while.
	void
	draw(Chain &c, uint32_t index)
	{
		VkCommandBuffer cmd = c.commands[index];
		const VkImage IMAGE = c.images[index].image;
		const VkCommandBufferBeginInfo BEGIN = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
		                                        VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
		vkBeginCommandBuffer(cmd, &BEGIN);
		VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = IMAGE;
		barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
		                     nullptr, 0, nullptr, 1, &barrier);
		for (int i = 0; i < clears; i++) {
			const VkClearColorValue COLOR = {{green ? 0.F : 1.F, green ? 1.F : 0.F, 0, 1}};
			vkCmdClearColorImage(cmd, IMAGE, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &COLOR, 1,
			                     &barrier.subresourceRange);
			const VkMemoryBarrier WRITES = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
			                                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
			                     &WRITES, 0, nullptr, 0, nullptr);
		}
		std::swap(barrier.oldLayout, barrier.newLayout);
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = 0;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
		                     nullptr, 0, nullptr, 1, &barrier);
		vkEndCommandBuffer(cmd);

		VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cmd;
		vkQueueSubmit(queue, 1, &submit, c.fence);
	}

	void
	begin()
	{
		for (int i = 0; i < 200; i++) {
			XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
			while (xrPollEvent(instance, &event) == XR_SUCCESS) {
				const auto *STATE = (const XrEventDataSessionStateChanged *)&event;
				if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED &&
				    STATE->state == XR_SESSION_STATE_READY) {
					const XrSessionBeginInfo BEGIN = {XR_TYPE_SESSION_BEGIN_INFO, nullptr,
					                                  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
					expect(xrBeginSession(session, &BEGIN), "xrBeginSession");
					return;
				}
				event = {XR_TYPE_EVENT_DATA_BUFFER};
			}
			usleep(10000);
		}
		need(false, "no session state READY");
	}

	void
	frame(bool stages)
	{
		const auto AT = [&](const char *name) {
			if (stages) {
				stage(name);
			}
		};
		XrFrameState state = {XR_TYPE_FRAME_STATE};
		expect(xrWaitFrame(session, nullptr, &state), "xrWaitFrame");
		AT("wait");
		expect(xrBeginFrame(session, nullptr), "xrBeginFrame");
		AT("frame");

		bool complete = true;
		double cost = 0;
		for (Chain &c : chains) {
			uint32_t index = 0;
			double from = now_ms();
			XrResult res = xrAcquireSwapchainImage(c.xr, nullptr, &index);
			cost += now_ms() - from;
			expect(res, "xrAcquireSwapchainImage");
			if (XR_FAILED(res)) {
				complete = false;
				continue;
			}
			AT("acquired");
			const XrSwapchainImageWaitInfo WAIT = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, 1000000000};
			from = now_ms();
			res = xrWaitSwapchainImage(c.xr, &WAIT);
			cost += now_ms() - from;
			expect(res, "xrWaitSwapchainImage");
			AT("waited");
			if (!lost) {
				// One frame at a time, so its commands can be recorded again.
				vkWaitForFences(device, 1, &c.fence, VK_TRUE, UINT64_MAX);
				vkResetFences(device, 1, &c.fence);
				draw(c, index);
			}
			AT("drawn");
			from = now_ms();
			res = xrReleaseSwapchainImage(c.xr, nullptr);
			cost += now_ms() - from;
			expect(res, "xrReleaseSwapchainImage");
			if (XR_FAILED(res) && !lost && !stuck) {
				// An error changes nothing, so an app may try again.
				res = xrReleaseSwapchainImage(c.xr, nullptr);
				need(res == XR_SUCCESS, "the second xrReleaseSwapchainImage", res);
			}
			complete = complete && XR_SUCCEEDED(res);
			AT("released");
		}
		costs.push_back(cost / (double)chains.size());

		XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
		XrViewState vs = {XR_TYPE_VIEW_STATE};
		const XrViewLocateInfo LOCATE = {XR_TYPE_VIEW_LOCATE_INFO, nullptr,
		                                 XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, state.predictedDisplayTime,
		                                 space};
		uint32_t count = 0;
		expect(xrLocateViews(session, &LOCATE, &vs, 2, &count, views), "xrLocateViews");
		XrCompositionLayerProjectionView eyes[2] = {};
		for (int i = 0; i < 2; i++) {
			eyes[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
			           nullptr,
			           views[i].pose,
			           views[i].fov,
			           {chains[(size_t)i].xr, {{0, 0}, {256, 256}}, 0}};
		}
		const XrCompositionLayerProjection LAYER = {
		    XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, space, 2, eyes};
		const auto *HEADER = (const XrCompositionLayerBaseHeader *)&LAYER;
		const XrFrameEndInfo END = {XR_TYPE_FRAME_END_INFO,     nullptr,
		                            state.predictedDisplayTime, XR_ENVIRONMENT_BLEND_MODE_OPAQUE,
		                            complete ? 1U : 0U,         &HEADER};
		expect(xrEndFrame(session, &END), "xrEndFrame");
		AT("ended");
	}

	//! In the order that an app would, without waiting for the GPU.
	void
	quit()
	{
		watching = true;
		const double FROM = now_ms();
		for (Chain &c : chains) {
			in_flight = {c.fence};
			xrDestroySwapchain(c.xr);
		}
		in_flight.clear();
		for (const Chain &c : chains) {
			in_flight.push_back(c.fence);
		}
		const double CHAINS = now_ms();
		xrDestroySession(session);
		const double SESSION = now_ms();
		watching = false;
		printf("quit,%.1f,%.1f,freed,%d,in use,%d\n", CHAINS - FROM, SESSION - CHAINS, freed, freed_in_use);
		fflush(stdout);
		chains.clear();
	}
};

} // namespace

int
main(int argc, char **argv)
{
	mode = argc > 1 ? argv[1] : "frames";
	const std::string ARG = argc > 2 ? argv[2] : "";
	if (mode == "die" || mode == "lose" || mode == "stuck") {
		need(std::find(STAGES.begin(), STAGES.end(), ARG) != STAGES.end(), "unknown stage");
		stage_wanted = ARG;
	}
	const char *CHAINS = getenv("VKC_SWAPCHAINS");

	App app;
	app.init();
	need(app.open_session(), "no session");
	for (int i = 0; i < (CHAINS != nullptr ? atoi(CHAINS) : 2); i++) {
		app.add_swapchain(mode == "busy" ? 2048 : 256, mode == "busy" ? 2048 : 256);
	}
	stage("swapchain");
	app.begin();
	stage("begin");

	const int COUNT = mode == "frames" ? atoi(ARG.c_str()) : 8;
	for (int i = 0; i < COUNT; i++) {
		if (i == 5) {
			stage("later");
		}
		fail_in = mode == "fail" && i == 4 ? atoi(ARG.c_str()) : 0;
		app.green = i == COUNT - 1;
		app.clears = mode == "busy" && i == COUNT - 1 ? 400 : 1;
		app.frame(i == 4);
	}
	if (mode == "fail") {
		printf("fail,%d\n", failed_submits);
		fflush(stdout);
		sleep(2);
	}
	stage("quit");

	std::vector<double> c(app.costs.begin() + std::min<long>(5, (long)app.costs.size()), app.costs.end());
	std::sort(c.begin(), c.end());
	if (!c.empty()) {
		printf("cost,%zu,p50,%.4f,p95,%.4f,p99,%.4f,max,%.4f,ms per swapchain and frame\n", c.size(),
		       c[c.size() / 2], c[c.size() * 95 / 100], c[c.size() * 99 / 100], c.back());
	}
	app.quit();

	for (int i = 0; mode == "again" && i < 20; i++) {
		lost = ARG == "lost";
		full = ARG == "full";
		if (!app.open_session()) {
			continue;
		}
		if (app.add_swapchain(256, 256) && app.add_swapchain(256, 256)) {
			app.begin();
			for (int k = 0; k < 3; k++) {
				app.frame(false);
			}
		}
		app.quit();
	}
	xrDestroyInstance(app.instance);
	printf("end\n");
	return 0;
}
