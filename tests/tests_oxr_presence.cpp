// Copyright 2026, Andrew Gaspar
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Tests for the events of XR_EXT_user_presence, through the API of the runtime.
 * @author Andrew Gaspar
 * @ingroup tests
 */

#include "catch_amalgamated.hpp"

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_openxr_includes.h"

#include "util/u_device.h"
#include "util/u_distortion_mesh.h"

#include "b_space_overseer.h"
#include "b_system.h"

#include "openxr/openxr_loader_negotiation.h"

#include <cstring>
#include <vector>

extern "C" XrResult
xrNegotiateLoaderRuntimeInterface(const XrNegotiateLoaderInfo *loaderInfo, XrNegotiateRuntimeRequest *runtimeRequest);

namespace {

//! What the wear sensor says, and how the device tells.
struct Sensor
{
	bool worn = false;
	bool has_input = true;
	bool has_get_presence = false;
	uint32_t updates = 0;
} sensor;

struct xrt_input *
detect_input(struct xrt_device *xdev)
{
	return &xdev->inputs[1];
}

struct xrt_device *
create_head()
{
	auto flags = (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE);
	struct xrt_device *xdev = U_DEVICE_ALLOCATE(struct xrt_device, flags, 2, 0);

	u_device_populate_function_pointers(
	    xdev,
	    [](struct xrt_device *, enum xrt_input_name, int64_t, struct xrt_space_relation *out_relation) {
		    *out_relation = XRT_STRUCT_INIT;
		    return XRT_SUCCESS;
	    },
	    [](struct xrt_device *xdev) { u_device_free(xdev); });

	// Only shows up in the input once updated, like in a client of the service.
	xdev->update_inputs = [](struct xrt_device *xdev) {
		sensor.updates++;
		detect_input(xdev)->value.boolean = sensor.worn;
		return XRT_SUCCESS;
	};
	if (sensor.has_get_presence) {
		xdev->get_presence = [](struct xrt_device *, bool *out_presence) {
			*out_presence = sensor.worn;
			return XRT_SUCCESS;
		};
	}

	xdev->name = XRT_DEVICE_GENERIC_HMD;
	xdev->device_type = XRT_DEVICE_TYPE_HMD;
	xdev->inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;
	xdev->inputs[1].name = sensor.has_input ? XRT_INPUT_GENERIC_HEAD_DETECT : XRT_INPUT_GENERIC_STAGE_SPACE_POSE;
	xdev->supported.presence = true;
	xdev->hmd->view_count = 2;
	xdev->hmd->blend_modes[0] = XRT_BLEND_MODE_OPAQUE;
	xdev->hmd->blend_mode_count = 1;
	snprintf(xdev->str, sizeof(xdev->str), "Head with a wear sensor");

	return xdev;
}

struct xrt_system_compositor *
create_system_compositor()
{
	auto *xsysc = new xrt_system_compositor{};
	xsysc->info.view_type_count = 1;
	xsysc->info.view_types[0] = XRT_VIEW_TYPE_STEREO;
	xsysc->info.max_layers = XRT_MAX_LAYERS;
	xsysc->info.supported_blend_modes[0] = XRT_BLEND_MODE_OPAQUE;
	xsysc->info.supported_blend_mode_count = 1;
	xsysc->get_view_config = [](struct xrt_system_compositor *, enum xrt_view_type view_type,
	                            struct xrt_view_config *out_view_config) {
		*out_view_config = XRT_STRUCT_INIT;
		out_view_config->view_type = view_type;
		out_view_config->view_count = 2;
		return XRT_SUCCESS;
	};
	xsysc->destroy = [](struct xrt_system_compositor *xsysc) { delete xsysc; };
	return xsysc;
}

} // namespace

//! Stands in for the one of the targets, a system with nothing but the head device.
extern "C" xrt_result_t
xrt_instance_create(struct xrt_instance_info *ii, struct xrt_instance **out_xinst)
{
	auto *xinst = new xrt_instance{};
	if (ii != nullptr) {
		xinst->instance_info = *ii;
	}
	xinst->is_system_available = [](struct xrt_instance *, bool *out_available) {
		*out_available = true;
		return XRT_SUCCESS;
	};
	xinst->create_system = [](struct xrt_instance *, struct xrt_system **out_xsys,
	                          struct xrt_system_devices **out_xsysd, struct xrt_space_overseer **out_xso,
	                          struct xrt_system_compositor **out_xsysc) {
		struct b_system *bsys = b_system_create();
		struct xrt_device *head = create_head();

		auto *xsysd = new xrt_system_devices{};
		xsysd->static_xdevs[xsysd->static_xdev_count++] = head;
		xsysd->static_roles.head = head;
		xsysd->get_roles = [](struct xrt_system_devices *, struct xrt_system_roles *out_roles) {
			*out_roles = XRT_SYSTEM_ROLES_INIT;
			return XRT_SUCCESS;
		};
		xsysd->destroy = [](struct xrt_system_devices *xsysd) {
			xrt_device_destroy(&xsysd->static_xdevs[0]);
			delete xsysd;
		};

		struct b_space_overseer *bso = b_space_overseer_create(&bsys->broadcast);
		struct xrt_pose offset = XRT_POSE_IDENTITY;
		b_space_overseer_legacy_setup(bso, &head, 1, head, &offset, false, false);

		b_system_fill_properties(bsys, head->str);
		*out_xsysc = create_system_compositor();
		b_system_set_system_compositor(bsys, *out_xsysc);

		*out_xsys = &bsys->base;
		*out_xsysd = xsysd;
		*out_xso = (struct xrt_space_overseer *)bso;
		return XRT_SUCCESS;
	};
	xinst->destroy = [](struct xrt_instance *xinst) { delete xinst; };

	*out_xinst = xinst;
	return XRT_SUCCESS;
}

namespace {

//! An application with a headless session.
struct App
{
	PFN_xrGetInstanceProcAddr getInstanceProcAddr = nullptr;
	XrInstance instance = XR_NULL_HANDLE;
	XrSession session = XR_NULL_HANDLE;

	template <typename T>
	T
	fn(const char *name)
	{
		PFN_xrVoidFunction ptr = nullptr;
		REQUIRE(getInstanceProcAddr(instance, name, &ptr) == XR_SUCCESS);
		return reinterpret_cast<T>(ptr);
	}

	explicit App(bool enable_presence = true)
	{
		XrNegotiateLoaderInfo info = {};
		info.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
		info.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
		info.structSize = sizeof(info);
		info.minInterfaceVersion = 1;
		info.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
		info.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
		info.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
		XrNegotiateRuntimeRequest request = {};
		request.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
		request.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
		request.structSize = sizeof(request);
		REQUIRE(xrNegotiateLoaderRuntimeInterface(&info, &request) == XR_SUCCESS);
		getInstanceProcAddr = request.getInstanceProcAddr;

		const char *extensions[] = {XR_MND_HEADLESS_EXTENSION_NAME, XR_EXT_USER_PRESENCE_EXTENSION_NAME};
		XrInstanceCreateInfo ici = {XR_TYPE_INSTANCE_CREATE_INFO};
		strcpy(ici.applicationInfo.applicationName, "tests_oxr_presence");
		ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
		ici.enabledExtensionNames = extensions;
		ici.enabledExtensionCount = enable_presence ? 2 : 1;
		REQUIRE(fn<PFN_xrCreateInstance>("xrCreateInstance")(&ici, &instance) == XR_SUCCESS);

		XrSystemGetInfo sgi = {XR_TYPE_SYSTEM_GET_INFO};
		sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
		XrSystemId system = XR_NULL_SYSTEM_ID;
		REQUIRE(fn<PFN_xrGetSystem>("xrGetSystem")(instance, &sgi, &system) == XR_SUCCESS);

		XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
		sci.systemId = system;
		REQUIRE(fn<PFN_xrCreateSession>("xrCreateSession")(instance, &sci, &session) == XR_SUCCESS);
	}

	~App()
	{
		if (instance != XR_NULL_HANDLE) {
			fn<PFN_xrDestroyInstance>("xrDestroyInstance")(instance);
		}
	}

	void
	begin()
	{
		XrSessionBeginInfo sbi = {XR_TYPE_SESSION_BEGIN_INFO};
		sbi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		REQUIRE(fn<PFN_xrBeginSession>("xrBeginSession")(session, &sbi) == XR_SUCCESS);
	}

	//! End the session, so that it can begin again.
	void
	end()
	{
		REQUIRE(fn<PFN_xrRequestExitSession>("xrRequestExitSession")(session) == XR_SUCCESS);
		REQUIRE(fn<PFN_xrEndSession>("xrEndSession")(session) == XR_SUCCESS);
	}

	//! Take all events, return those about the user presence.
	std::vector<bool>
	poll()
	{
		auto xrPollEvent = fn<PFN_xrPollEvent>("xrPollEvent");
		std::vector<bool> ret;
		for (int i = 0; i < 100; i++) {
			XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
			XrResult res = xrPollEvent(instance, &event);
			if (res == XR_EVENT_UNAVAILABLE) {
				return ret;
			}
			REQUIRE(res == XR_SUCCESS);
			if (event.type == XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT) {
				auto *e = reinterpret_cast<XrEventDataUserPresenceChangedEXT *>(&event);
				CHECK(e->session == session);
				ret.push_back(e->isUserPresent == XR_TRUE);
			}
		}
		FAIL("Events never end");
		return ret;
	}
};

using Events = std::vector<bool>;

} // namespace

TEST_CASE("oxr_presence_events")
{
	sensor = {};
	sensor.has_get_presence = GENERATE(false, true);
	const bool worn = GENERATE(false, true);
	CAPTURE(sensor.has_get_presence, worn);
	sensor.worn = worn;

	App app;

	// Nothing before the session begins, not even for changes.
	CHECK(app.poll() == Events{});
	sensor.worn = !worn;
	CHECK(app.poll() == Events{});
	sensor.worn = worn;

	app.begin();

	SECTION("state at begin is sent once")
	{
		CHECK(app.poll() == Events{worn});
		CHECK(app.poll() == Events{});
		CHECK(app.poll() == Events{});
	}

	SECTION("change before the first poll is sent after the state at begin")
	{
		sensor.worn = !worn;
		CHECK(app.poll() == Events{worn, !worn});
		CHECK(app.poll() == Events{});
	}

	SECTION("each change is sent once")
	{
		CHECK(app.poll() == Events{worn});
		for (int i = 0; i < 3; i++) {
			sensor.worn = !worn;
			CHECK(app.poll() == Events{!worn});
			CHECK(app.poll() == Events{});
			sensor.worn = worn;
			CHECK(app.poll() == Events{worn});
			CHECK(app.poll() == Events{});
		}
	}

	// Reading the inputs is a round trip to the service for its clients.
	if (sensor.has_get_presence) {
		CHECK(sensor.updates == 0);
	}
}

TEST_CASE("oxr_presence_not_sent")
{
	sensor = {};
	sensor.worn = true;

	SECTION("extension not enabled")
	{
		App app(false);
		app.begin();
		CHECK(app.poll() == Events{});
		sensor.worn = false;
		CHECK(app.poll() == Events{});
	}

	SECTION("device has no such input")
	{
		sensor.has_input = false;
		App app;
		app.begin();
		CHECK(app.poll() == Events{});
		sensor.worn = false;
		CHECK(app.poll() == Events{});
	}
}
