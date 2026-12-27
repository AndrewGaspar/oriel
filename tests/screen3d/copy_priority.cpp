// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  How long a copy from the game's GPU to the screen's takes beside a game, by queue and priority.
 *
 * Both eyes are copied from tiled images of the first GPU into linear dma-bufs of the second one, once per period,
 * from a process of its own. The time is measured from the submit until the copy's fence is signalled, and by the
 * GPU's own timestamps around the copy.
 *
 *   copy_priority SRC DST WIDTH HEIGHT PERIOD_US FRAMES QUEUE:PRIORITY...
 *
 * SRC and DST are parts of device names, WIDTH and HEIGHT are per eye, QUEUE is graphics, compute or transfer and
 * PRIORITY is default, medium, high or realtime.
 */

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <time.h>
#include <vector>

#define CHECK(CALL)                                                                                                    \
	do {                                                                                                           \
		const VkResult RET = CALL;                                                                             \
		if (RET != VK_SUCCESS) {                                                                               \
			std::printf("%s: %d\n", #CALL, RET);                                                           \
			std::exit(1);                                                                                  \
		}                                                                                                      \
	} while (false)

namespace {

constexpr VkFormat FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
constexpr uint64_t LINEAR = 0;

int64_t
now_ns()
{
	timespec ts{};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

struct Gpu
{
	VkPhysicalDevice phys = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties props{};
	VkPhysicalDeviceMemoryProperties memory{};

	uint32_t
	type(uint32_t bits, VkMemoryPropertyFlags wanted) const
	{
		for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
			if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
				return i;
			}
		}
		return wanted != 0 ? type(bits, 0) : UINT32_MAX;
	}
};

Gpu
find(VkInstance instance, const char *name)
{
	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);
	std::vector<VkPhysicalDevice> all(count);
	vkEnumeratePhysicalDevices(instance, &count, all.data());
	for (VkPhysicalDevice phys : all) {
		Gpu gpu{phys, {}, {}};
		vkGetPhysicalDeviceProperties(phys, &gpu.props);
		vkGetPhysicalDeviceMemoryProperties(phys, &gpu.memory);
		if (std::strstr(gpu.props.deviceName, name) != nullptr) {
			return gpu;
		}
	}
	std::printf("no GPU named %s\n", name);
	std::exit(1);
}

VkQueueFlags
family_kind(const std::string &queue)
{
	return queue == "graphics"  ? VK_QUEUE_GRAPHICS_BIT
	       : queue == "compute" ? VK_QUEUE_COMPUTE_BIT
	                            : VK_QUEUE_TRANSFER_BIT;
}

//! The most specialised family that can do it.
uint32_t
find_family(const Gpu &gpu, const std::string &queue)
{
	uint32_t count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(gpu.phys, &count, nullptr);
	std::vector<VkQueueFamilyProperties> families(count);
	vkGetPhysicalDeviceQueueFamilyProperties(gpu.phys, &count, families.data());
	uint32_t best = UINT32_MAX;
	int best_bits = 99;
	for (uint32_t i = 0; i < count; i++) {
		const VkQueueFlags flags = families[i].queueFlags & 7; // Graphics, compute, transfer.
		if ((flags & family_kind(queue)) != 0 && __builtin_popcount(flags) < best_bits &&
		    families[i].timestampValidBits != 0) {
			best = i;
			best_bits = __builtin_popcount(flags);
		}
	}
	return best;
}

VkResult
make_device(const Gpu &gpu, uint32_t family, const std::string &priority, VkDevice *out)
{
	const float one = 1.0f;
	VkDeviceQueueGlobalPriorityCreateInfoKHR global{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR,
	                                                nullptr,
	                                                priority == "realtime" ? VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR
	                                                : priority == "high"   ? VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR
	                                                                       : VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR};
	const VkDeviceQueueCreateInfo queue{
	    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, priority == "default" ? nullptr : &global, 0, family, 1, &one};
	std::vector<const char *> extensions = {
	    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
	    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
	    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
	    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
	};
	if (priority != "default") {
		extensions.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
	}
	VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	info.queueCreateInfoCount = 1;
	info.pQueueCreateInfos = &queue;
	info.enabledExtensionCount = (uint32_t)extensions.size();
	info.ppEnabledExtensionNames = extensions.data();
	return vkCreateDevice(gpu.phys, &info, nullptr, out);
}

VkImageCreateInfo
image_info(VkExtent2D size, VkImageTiling tiling, VkImageUsageFlags usage, const void *next)
{
	return {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	        next,
	        0,
	        VK_IMAGE_TYPE_2D,
	        FORMAT,
	        {size.width, size.height, 1},
	        1,
	        1,
	        VK_SAMPLE_COUNT_1_BIT,
	        tiling,
	        usage,
	        VK_SHARING_MODE_EXCLUSIVE,
	        0,
	        nullptr,
	        VK_IMAGE_LAYOUT_UNDEFINED};
}

VkDeviceMemory
allocate(const Gpu &gpu, VkDevice device, VkImage image, uint32_t type_bits, const void *next)
{
	VkMemoryRequirements needs{};
	vkGetImageMemoryRequirements(device, image, &needs);
	const VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, next, image,
	                                              VK_NULL_HANDLE};
	const VkMemoryAllocateInfo info{
	    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &dedicated, needs.size,
	    gpu.type(needs.memoryTypeBits & type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
	VkDeviceMemory memory = VK_NULL_HANDLE;
	CHECK(vkAllocateMemory(device, &info, nullptr, &memory));
	CHECK(vkBindImageMemory(device, image, memory, 0));
	return memory;
}

struct Exported
{
	int fd;
	VkSubresourceLayout layout;
};

Exported
make_exported(const Gpu &gpu, VkDevice device, VkExtent2D size)
{
	const VkImageDrmFormatModifierListCreateInfoEXT modifiers{
	    VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, nullptr, 1, &LINEAR};
	const VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifiers,
	                                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
	const VkImageCreateInfo info =
	    image_info(size, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, VK_IMAGE_USAGE_SAMPLED_BIT, &external);
	VkImage image = VK_NULL_HANDLE;
	CHECK(vkCreateImage(device, &info, nullptr, &image));
	const VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr,
	                                          VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
	const VkDeviceMemory memory = allocate(gpu, device, image, UINT32_MAX, &exported);

	Exported out{-1, {}};
	const VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
	vkGetImageSubresourceLayout(device, image, &sub, &out.layout);
	const auto get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR");
	const VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, memory,
	                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
	CHECK(get_fd(device, &get, &out.fd));
	return out;
}

VkImage
import(const Gpu &gpu, VkDevice device, VkExtent2D size, const Exported &exported)
{
	VkSubresourceLayout layout = exported.layout;
	layout.size = layout.arrayPitch = layout.depthPitch = 0;
	const VkImageDrmFormatModifierExplicitCreateInfoEXT modifier{
	    VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, nullptr, LINEAR, 1, &layout};
	const VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifier,
	                                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
	const VkImageCreateInfo info =
	    image_info(size, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, VK_IMAGE_USAGE_TRANSFER_DST_BIT, &external);
	VkImage image = VK_NULL_HANDLE;
	CHECK(vkCreateImage(device, &info, nullptr, &image));
	const auto fd_props = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR");
	VkMemoryFdPropertiesKHR props{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
	CHECK(fd_props(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, exported.fd, &props));
	const VkImportMemoryFdInfoKHR in{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr,
	                                 VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, exported.fd};
	allocate(gpu, device, image, props.memoryTypeBits, &in);
	return image;
}

void
say(const char *what, std::vector<double> &ms)
{
	std::sort(ms.begin(), ms.end());
	const auto at = [&](double p) { return ms[std::min(ms.size() - 1, (size_t)(p * (double)ms.size()))]; };
	std::printf("  %s %.1f / %.1f / %.1f / %.1f", what, at(0.5), at(0.95), at(0.99), ms.back());
}

void
run(const Gpu &src,
    const Gpu &dst,
    VkDevice dst_device,
    VkExtent2D size,
    int64_t period,
    int frames,
    const std::string &config)
{
	const std::string queue_name = config.substr(0, config.find(':')),
	                  priority = config.substr(config.find(':') + 1);
	std::printf("%-20s", config.c_str());
	const uint32_t family = find_family(src, queue_name);
	VkDevice device = VK_NULL_HANDLE;
	const VkResult ret =
	    family == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT : make_device(src, family, priority, &device);
	if (ret != VK_SUCCESS) {
		std::printf("  not available: %s (%d)\n",
		            ret == VK_ERROR_NOT_PERMITTED_KHR ? "VK_ERROR_NOT_PERMITTED" : "", ret);
		return;
	}
	VkQueue queue = VK_NULL_HANDLE;
	vkGetDeviceQueue(device, family, 0, &queue);

	std::array<VkImage, 2> from{}, to{};
	for (int eye = 0; eye < 2; eye++) {
		const VkImageCreateInfo info =
		    image_info(size, VK_IMAGE_TILING_OPTIMAL,
		               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
		                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
		               nullptr);
		CHECK(vkCreateImage(device, &info, nullptr, &from[eye]));
		allocate(src, device, from[eye], UINT32_MAX, nullptr);
		to[eye] = import(src, device, size, make_exported(dst, dst_device, size));
	}

	VkCommandPool pool = VK_NULL_HANDLE;
	const VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, family};
	CHECK(vkCreateCommandPool(device, &pool_info, nullptr, &pool));
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	const VkCommandBufferAllocateInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
	                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
	CHECK(vkAllocateCommandBuffers(device, &cmd_info, &cmd));
	VkQueryPool queries = VK_NULL_HANDLE;
	const VkQueryPoolCreateInfo query_info{
	    VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
	CHECK(vkCreateQueryPool(device, &query_info, nullptr, &queries));
	VkFence fence = VK_NULL_HANDLE;
	const VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
	CHECK(vkCreateFence(device, &fence_info, nullptr, &fence));

	const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
	CHECK(vkBeginCommandBuffer(cmd, &begin));
	vkCmdResetQueryPool(cmd, queries, 0, 2);
	vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
	const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	for (int eye = 0; eye < 2; eye++) {
		const VkImageMemoryBarrier before[2] = {
		    {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_READ_BIT,
		     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
		     VK_QUEUE_FAMILY_IGNORED, from[eye], all},
		    {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
		     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
		     VK_QUEUE_FAMILY_IGNORED, to[eye], all}};
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
		                     nullptr, 0, nullptr, 2, before);
		const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		                         {},
		                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		                         {},
		                         {size.width, size.height, 1}};
		vkCmdCopyImage(cmd, from[eye], VK_IMAGE_LAYOUT_GENERAL, to[eye], VK_IMAGE_LAYOUT_GENERAL, 1, &region);
		const VkImageMemoryBarrier after{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		                                 nullptr,
		                                 VK_ACCESS_TRANSFER_WRITE_BIT,
		                                 0,
		                                 VK_IMAGE_LAYOUT_GENERAL,
		                                 VK_IMAGE_LAYOUT_GENERAL,
		                                 family,
		                                 VK_QUEUE_FAMILY_FOREIGN_EXT,
		                                 to[eye],
		                                 all};
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
		                     nullptr, 0, nullptr, 1, &after);
	}
	vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
	CHECK(vkEndCommandBuffer(cmd));

	std::vector<double> total, gpu;
	int missed = 0;
	int64_t next = now_ns() + period;
	for (int i = 0; i < frames; i++) {
		const timespec wake{next / 1000000000, next % 1000000000};
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &wake, nullptr);
		const int64_t start = now_ns();
		const VkSubmitInfo submit{
		    VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
		CHECK(vkQueueSubmit(queue, 1, &submit, fence));
		CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 2000000000));
		const int64_t done = now_ns();
		CHECK(vkResetFences(device, 1, &fence));
		std::array<uint64_t, 2> ticks{};
		CHECK(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(ticks), ticks.data(), 8,
		                            VK_QUERY_RESULT_64_BIT));
		if (i >= 30) { // Clocks go up first.
			total.push_back((double)(done - start) / 1e6);
			gpu.push_back((double)(ticks[1] - ticks[0]) * src.props.limits.timestampPeriod / 1e6);
			missed += done - start > period;
		}
		next += period;
		if (next < done) {
			next += (done - next) / period * period + period;
		}
	}
	say("submit to done, ms", total);
	say(" | on the GPU", gpu);
	std::printf(" | later than a period: %d of %zu\n", missed, total.size());
	std::fflush(stdout);
	vkDeviceWaitIdle(device);
	vkDestroyDevice(device, nullptr); // With all that is in it, this is only a test.
}

} // namespace

int
main(int argc, char **argv)
{
	if (argc < 8) {
		std::printf("copy_priority SRC DST WIDTH HEIGHT PERIOD_US FRAMES QUEUE:PRIORITY...\n");
		return 2;
	}
	const VkApplicationInfo app{
	    VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "copy_priority", 0, nullptr, 0, VK_API_VERSION_1_3};
	const VkInstanceCreateInfo info{
	    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
	VkInstance instance = VK_NULL_HANDLE;
	CHECK(vkCreateInstance(&info, nullptr, &instance));

	const Gpu src = find(instance, argv[1]), dst = find(instance, argv[2]);
	const VkExtent2D size{(uint32_t)std::atoi(argv[3]), (uint32_t)std::atoi(argv[4])};
	std::printf("%s to %s, %ux%u per eye, every %s us; median / p95 / p99 / max\n", src.props.deviceName,
	            dst.props.deviceName, size.width, size.height, argv[5]);
	VkDevice dst_device = VK_NULL_HANDLE;
	CHECK(make_device(dst, find_family(dst, "graphics"), "default", &dst_device));
	for (int i = 7; i < argc; i++) {
		run(src, dst, dst_device, size, (int64_t)std::atoi(argv[5]) * 1000, std::atoi(argv[6]), argv[i]);
	}
	return 0;
}
