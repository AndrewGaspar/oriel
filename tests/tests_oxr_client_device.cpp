// Copyright 2026, Andrew Gaspar
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Which GPU a client is pointed at, per query.
 * @author Andrew Gaspar <andrew.gaspar@outlook.com>
 * @ingroup tests
 */

#include "catch_amalgamated.hpp"

#include <xrt/xrt_compositor.h>
#include <xrt/xrt_defines.h>

#include <oxr/oxr_objects.h>

#include <cstring>
#include <string>


namespace {

constexpr uint8_t kCompositorByte = 0xa1; // stands in for the iGPU the compositor renders on
constexpr uint8_t kClientByte = 0xd2;     // stands in for the dGPU a "client-gpu" key names

xrt_uuid_t
uuid_of(uint8_t byte)
{
	xrt_uuid_t uuid = {};
	std::memset(uuid.data, byte, XRT_UUID_SIZE);
	return uuid;
}

//! A cross-device runtime: the two UUIDs are reported and differ.
xrt_system_compositor_info
split_info()
{
	xrt_system_compositor_info info = {};
	info.compositor_vk_deviceUUID = uuid_of(kCompositorByte);
	info.client_vk_deviceUUID = uuid_of(kClientByte);
	return info;
}

//! The ordinary runtime: one device, published in both fields.
xrt_system_compositor_info
same_device_info()
{
	xrt_system_compositor_info info = {};
	info.compositor_vk_deviceUUID = uuid_of(kCompositorByte);
	info.client_vk_deviceUUID = uuid_of(kCompositorByte);
	return info;
}

bool
is(const xrt_uuid_t *answer, uint8_t byte)
{
	const xrt_uuid_t expected = uuid_of(byte);
	return std::memcmp(answer->data, expected.data, XRT_UUID_SIZE) == 0;
}

} // namespace


TEST_CASE("oxr_client_device_selection")
{
	SECTION("the Vulkan query is answered with the suggested client GPU")
	{
		// Byte for byte what stock Monado answers, on every runtime and for
		// every client. xrizer asserts on exactly this; it must not move.
		const xrt_system_compositor_info info = split_info();

		CHECK(is(oxr_select_vk_client_device_uuid(&info), kClientByte));
	}

	SECTION("the EGL query is answered with the compositor's GPU")
	{
		// An EGL client renders through the GL client compositor and imports the
		// compositor's swapchain images by an opaque fd, valid on the exporting
		// device and no other. There is no second device it could be given.
		const xrt_system_compositor_info info = split_info();

		CHECK(is(oxr_select_gl_client_device_uuid(&info), kCompositorByte));
	}

	SECTION("neither answer depends on anything but the two published UUIDs")
	{
		/*
		 * The load-bearing property, and the reason both selectors take an
		 * xrt_system_compositor_info and nothing else. Deciding from the
		 * instance's enabled extension set was tried and is undecidable: a
		 * desktop compositor that binds EGL also enables XR_KHR_vulkan_enable2
		 * to ask which GPU the runtime uses, and a translation layer that binds
		 * Vulkan also enables XR_KHR_opengl_enable because it cannot know the
		 * game's graphics API until the first submit. The sets are symmetric;
		 * only the query itself says which question is being asked.
		 *
		 * A signature cannot be asserted on, so what is checked here is the
		 * consequence: each query is a pure function of the info, so asking it
		 * twice about the same runtime cannot answer differently.
		 */
		const xrt_system_compositor_info info = split_info();

		CHECK(oxr_select_vk_client_device_uuid(&info) == oxr_select_vk_client_device_uuid(&info));
		CHECK(oxr_select_gl_client_device_uuid(&info) == oxr_select_gl_client_device_uuid(&info));
		CHECK(oxr_select_vk_client_device_uuid(&info) != oxr_select_gl_client_device_uuid(&info));
	}

	SECTION("with one device the two queries answer the same")
	{
		// The default path: nothing here may change what a same-device runtime
		// hands out, whichever query is asking.
		const xrt_system_compositor_info info = same_device_info();

		CHECK(is(oxr_select_vk_client_device_uuid(&info), kCompositorByte));
		CHECK(is(oxr_select_gl_client_device_uuid(&info), kCompositorByte));
		CHECK_FALSE(oxr_system_info_splits_client_device(&info));
	}

	SECTION("a compositor that reports no device of its own is not second-guessed")
	{
		// Legacy compositors filled in only the client suggestion. Answering the
		// EGL query with a zeroed UUID would match no device at all.
		xrt_system_compositor_info info = {};
		info.client_vk_deviceUUID = uuid_of(kClientByte);

		CHECK(is(oxr_select_gl_client_device_uuid(&info), kClientByte));
		CHECK(is(oxr_select_vk_client_device_uuid(&info), kClientByte));
		CHECK_FALSE(oxr_system_info_splits_client_device(&info));
	}

	SECTION("a split is only reported when both devices are named and differ")
	{
		// The predicate the identity checks in oxr_session.c and
		// oxr_api_system.c relax on, and the one both "these are apart" log
		// lines are gated on -- so a runtime that says nothing stays silent.
		xrt_system_compositor_info compositor_only = {};
		compositor_only.compositor_vk_deviceUUID = uuid_of(kCompositorByte);

		xrt_system_compositor_info client_only = {};
		client_only.client_vk_deviceUUID = uuid_of(kClientByte);

		const xrt_system_compositor_info nothing = {};
		const xrt_system_compositor_info split = split_info();

		CHECK(oxr_system_info_splits_client_device(&split));
		CHECK_FALSE(oxr_system_info_splits_client_device(&compositor_only));
		CHECK_FALSE(oxr_system_info_splits_client_device(&client_only));
		CHECK_FALSE(oxr_system_info_splits_client_device(&nothing));
	}
}


#if defined(XRT_HAVE_VULKAN)

namespace {

/*!
 * Stands in for `xrt_gfx_vk_device_extensions`, the list every client is handed.
 * Not the real one: reaching it would pull the whole Vulkan client compositor
 * into this test to check a property that is about text. It is shaped like the
 * real one where that matters -- it already names VK_KHR_external_memory_fd, as
 * the real one does on any platform where a swapchain image is a file
 * descriptor, which is the only platform a cross device swapchain exists on.
 */
constexpr const char *kBase =
    "VK_KHR_dedicated_allocation VK_KHR_external_memory "
    "VK_KHR_external_memory_fd VK_KHR_image_format_list";

std::string
appended(const char *base, const bool *supported = nullptr)
{
	char out[OXR_VK_DEVICE_EXTENSIONS_STRING_SIZE] = {};

	const size_t written = oxr_vk_append_cross_device_extensions(base, supported, out, sizeof(out));

	REQUIRE(written == std::strlen(out) + 1);
	return out;
}

//! Does @p list name @p ext as a whole word?
bool
names(const std::string &list, const char *ext)
{
	const std::string padded = " " + list + " ";
	return padded.find(std::string(" ") + ext + " ") != std::string::npos;
}

} // namespace


TEST_CASE("oxr_vk_cross_device_extensions")
{
	SECTION("the list is exactly what importing a shared swapchain image needs")
	{
		/*
		 * Pinned because each name is load bearing and none is decorative:
		 * the fd the image travels on, what that fd is and what layout it is
		 * in, and the queue family transfer that hands it back. Adding to
		 * this list adds a hard requirement to every cross device client, so
		 * it should not happen without changing this line.
		 */
		REQUIRE(oxr_vk_cross_device_extension_count == 4);
		CHECK(std::string(oxr_vk_cross_device_extensions[0]) == VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
		CHECK(std::string(oxr_vk_cross_device_extensions[1]) == VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
		CHECK(std::string(oxr_vk_cross_device_extensions[2]) ==
		      VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
		CHECK(std::string(oxr_vk_cross_device_extensions[3]) == VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
		CHECK(oxr_vk_cross_device_extensions[oxr_vk_cross_device_extension_count] == nullptr);
	}

	SECTION("what a one-device runtime answers survives inside what a split one answers")
	{
		/*
		 * The property that makes this safe to ship. A split runtime's answer
		 * begins with the unsplit answer, byte for byte, so nothing a client
		 * used to be told has been taken away or reordered -- the difference
		 * is only what follows. The unsplit answer itself never reaches this
		 * function at all; oxr_vk_get_device_exts returns the static string
		 * without building anything, which the split predicate above decides.
		 */
		const std::string result = appended(kBase);

		CHECK(result.rfind(kBase, 0) == 0);
		CHECK(result.size() > std::strlen(kBase));
	}

	SECTION("every name the import needs is in the answer")
	{
		const std::string result = appended(kBase);

		for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
			CHECK(names(result, oxr_vk_cross_device_extensions[i]));
		}
	}

	SECTION("a name the list already carries is not repeated")
	{
		// VK_KHR_external_memory_fd is in kBase, as it is in the real list.
		const std::string result = appended(kBase);

		size_t occurrences = 0;
		for (size_t at = result.find(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME); at != std::string::npos;
		     at = result.find(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, at + 1)) {
			occurrences++;
		}

		CHECK(occurrences == 1);
	}

	SECTION("a name is matched whole, not as a substring")
	{
		/*
		 * VK_KHR_external_memory is a prefix of VK_KHR_external_memory_fd and
		 * a different extension. A list naming only the short one is not
		 * naming the long one, and a substring search would decide it was.
		 */
		const std::string result = appended("VK_KHR_external_memory");

		CHECK(names(result, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME));
		CHECK(names(result, "VK_KHR_external_memory"));
	}

	SECTION("only what the client's GPU supports is demanded of it")
	{
		/*
		 * The list is handed to an application as "extensions you must
		 * enable", and it enables them without asking: a name in it that the
		 * device lacks is a failed vkCreateDevice, inside a translation layer
		 * that has no way to explain itself. So the runtime asks the device
		 * first, and what it cannot do is not demanded of it -- the session
		 * then fails later at xrCreateSwapchain, naming the property.
		 */
		bool supported[OXR_VK_CROSS_DEVICE_EXTENSION_MAX] = {};
		supported[0] = true;  // external_memory_fd
		supported[1] = true;  // external_memory_dma_buf
		supported[2] = false; // image_drm_format_modifier
		supported[3] = false; // queue_family_foreign

		const std::string result = appended(kBase, supported);

		CHECK(names(result, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME));
		CHECK_FALSE(names(result, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME));
		CHECK_FALSE(names(result, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME));
		CHECK(result.rfind(kBase, 0) == 0);
	}

	SECTION("supporting nothing answers exactly what a one-device runtime answers")
	{
		const bool supported[OXR_VK_CROSS_DEVICE_EXTENSION_MAX] = {};

		CHECK(appended(kBase, supported) == kBase);
	}

	SECTION("no answer at all is treated as every name supported")
	{
		/*
		 * The unverified case: no client has called xrGetVulkanGraphicsDeviceKHR
		 * yet, so the runtime holds no handle to ask the suggested device
		 * anything. The requirements are real either way, and a client told
		 * about one it cannot enable learns which from its own vkCreateDevice.
		 */
		bool all[OXR_VK_CROSS_DEVICE_EXTENSION_MAX] = {};
		for (size_t i = 0; i < oxr_vk_cross_device_extension_count; i++) {
			all[i] = true;
		}

		CHECK(appended(kBase, nullptr) == appended(kBase, all));
	}

	SECTION("an answer that does not fit is refused rather than truncated")
	{
		// Half a name is a name no loader knows, and would fail vkCreateDevice
		// with nothing to go on.
		char out[OXR_VK_DEVICE_EXTENSIONS_STRING_SIZE] = {};

		// Not even the base fits.
		CHECK(oxr_vk_append_cross_device_extensions(kBase, nullptr, out, 8) == 0);
		CHECK(out[0] == '\0');

		// The base fits exactly, and not one name more.
		CHECK(oxr_vk_append_cross_device_extensions(kBase, nullptr, out, std::strlen(kBase) + 1) == 0);
		CHECK(out[0] == '\0');
	}

	SECTION("an empty base gets no leading separator")
	{
		const std::string result = appended("");

		CHECK(result[0] != ' ');
		CHECK(names(result, oxr_vk_cross_device_extensions[0]));
	}
}

#endif // XRT_HAVE_VULKAN
