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
