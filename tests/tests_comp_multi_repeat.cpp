// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Tests that a client that is late doesn't hold up the output, which repeats the last complete frame instead.
 */

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_session.h"

#include "os/os_time.h"

#include "util/u_misc.h"
#include "util/u_pacing.h"

#include "multi/comp_multi_interface.h"

#include "catch_amalgamated.hpp"

#include <atomic>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace {

constexpr int64_t MS = 1000 * 1000;
constexpr int64_t PERIOD = 5 * MS;

//! What the output showed at one refresh.
struct Shown
{
	int64_t when = 0;
	struct xrt_swapchain *left = nullptr, *right = nullptr;
	uint32_t left_image = 0, right_image = 0;
	bool finished = false;
};

//! The part that draws to the screen.
struct Output
{
	struct xrt_compositor_native base = {};

	std::mutex mutex;
	Shown current;
	std::vector<Shown> shown;

	int64_t frame_id = 0;
	int64_t last_display = 0;

	//! The GPU work of the client's frames is done, or not.
	std::atomic<bool> gpu_done{true};
};

//! The swapchain of one eye, counts what is done with it before it is shown.
struct Eye
{
	struct xrt_swapchain base = {};
	Output *out = nullptr;

	//! The last image that was finished.
	std::atomic<uint32_t> finished{0};
	std::atomic<bool> too_early{false};
};

xrt_result_t
finish_image(struct xrt_swapchain *xsc, uint32_t index)
{
	Eye &eye = *(Eye *)xsc;
	if (!eye.out->gpu_done) {
		eye.too_early = true;
	}
	os_nanosleep(3 * PERIOD); // Takes time, but not the output's.
	eye.finished = index;
	return XRT_SUCCESS;
}

Output &
output(struct xrt_compositor *xc)
{
	return *(Output *)xc;
}

struct Fence
{
	struct xrt_compositor_fence base;
	Output *out;
};

xrt_result_t
fence_wait(struct xrt_compositor_fence *xcf, uint64_t timeout)
{
	const int64_t end = os_monotonic_get_ns() + (int64_t)timeout;
	while (!((Fence *)xcf)->out->gpu_done) {
		if (os_monotonic_get_ns() > end) {
			return XRT_TIMEOUT;
		}
		os_nanosleep(MS / 4);
	}
	return XRT_SUCCESS;
}

xrt_result_t
import_fence(struct xrt_compositor *xc, xrt_graphics_sync_handle_t handle, struct xrt_compositor_fence **out_xcf)
{
	close(handle);
	Fence *f = new Fence{};
	f->base.wait = fence_wait;
	f->base.destroy = [](struct xrt_compositor_fence *xcf) { delete (Fence *)xcf; };
	f->out = &output(xc);
	*out_xcf = &f->base;
	return XRT_SUCCESS;
}

void
setup(Output &out)
{
	struct xrt_compositor &xc = out.base.base;
	xc.begin_session = [](struct xrt_compositor *, const struct xrt_begin_session_info *) { return XRT_SUCCESS; };
	xc.end_session = [](struct xrt_compositor *) { return XRT_SUCCESS; };
	xc.predict_frame = [](struct xrt_compositor *xc, int64_t *out_frame_id, int64_t *out_wake, int64_t *out_gpu,
	                      int64_t *out_display, int64_t *out_period) {
		Output &o = output(xc);
		o.last_display = std::max(o.last_display + PERIOD, os_monotonic_get_ns() + 2 * MS);
		*out_frame_id = ++o.frame_id;
		*out_wake = o.last_display - 2 * MS;
		*out_gpu = o.last_display - MS;
		*out_display = o.last_display;
		*out_period = PERIOD;
		return XRT_SUCCESS;
	};
	xc.mark_frame = [](struct xrt_compositor *, int64_t, enum xrt_compositor_frame_point, int64_t) {
		return XRT_SUCCESS;
	};
	xc.begin_frame = [](struct xrt_compositor *, int64_t) { return XRT_SUCCESS; };
	xc.discard_frame = [](struct xrt_compositor *, int64_t) { return XRT_SUCCESS; };
	xc.layer_begin = [](struct xrt_compositor *xc, const struct xrt_layer_frame_data *) {
		output(xc).current = {};
		return XRT_SUCCESS;
	};
	xc.layer_projection = [](struct xrt_compositor *xc, struct xrt_device *,
	                         struct xrt_swapchain *xscs[XRT_MAX_VIEWS], const struct xrt_layer_data *data) {
		const uint32_t left = data->proj.v[0].sub.image_index, right = data->proj.v[1].sub.image_index;
		output(xc).current = {
		    0,    xscs[0], xscs[1],
		    left, right,   ((Eye *)xscs[0])->finished >= left && ((Eye *)xscs[1])->finished >= right};
		return XRT_SUCCESS;
	};
	xc.layer_commit = [](struct xrt_compositor *xc, xrt_graphics_sync_handle_t) {
		Output &o = output(xc);
		std::lock_guard<std::mutex> lock(o.mutex);
		o.current.when = os_monotonic_get_ns();
		o.shown.push_back(o.current);
		return XRT_SUCCESS;
	};
	xc.import_fence = import_fence;
	xc.destroy = [](struct xrt_compositor *) {};
}

xrt_result_t
get_view_config(struct xrt_compositor_native *, enum xrt_view_type, struct xrt_view_config *)
{
	return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
}

struct Client
{
	struct xrt_compositor_native *xcn = nullptr;
	Eye eyes[2] = {};
	struct xrt_device xdev = {};
	struct xrt_session_event_sink sink = {};

	void
	submit(uint32_t image)
	{
		struct xrt_compositor *xc = &xcn->base;
		int64_t frame_id = 0, display = 0, period = 0;
		REQUIRE(xrt_comp_wait_frame(xc, &frame_id, &display, &period) == XRT_SUCCESS);
		REQUIRE(xrt_comp_begin_frame(xc, frame_id) == XRT_SUCCESS);

		const struct xrt_layer_frame_data frame = {frame_id, display, XRT_BLEND_MODE_OPAQUE};
		REQUIRE(xrt_comp_layer_begin(xc, &frame) == XRT_SUCCESS);

		struct xrt_layer_data data = {};
		data.type = XRT_LAYER_PROJECTION;
		data.view_count = 2;
		data.proj.v[0].sub.image_index = image;
		data.proj.v[1].sub.image_index = image;
		struct xrt_swapchain *xscs[XRT_MAX_VIEWS] = {&eyes[0].base, &eyes[1].base};
		REQUIRE(xrt_comp_layer_projection(xc, &xdev, xscs, &data) == XRT_SUCCESS);

		REQUIRE(xrt_comp_layer_commit(xc, open("/dev/null", O_RDONLY | O_CLOEXEC)) == XRT_SUCCESS);
	}
};

} // namespace


TEST_CASE("comp_multi_repeats_last_complete_frame")
{
	Output out;
	setup(out);

	struct u_pacing_app_factory *upaf = nullptr;
	REQUIRE(u_pa_factory_create(&upaf) == XRT_SUCCESS);

	const struct xrt_system_compositor_info info = {};
	struct xrt_system_compositor *xsysc = nullptr;
	REQUIRE(comp_multi_create_system_compositor(&out.base, upaf, get_view_config, &info, false, &xsysc) ==
	        XRT_SUCCESS);

	Client client;
	client.sink.push_event = [](struct xrt_session_event_sink *, const union xrt_session_event *) {
		return XRT_SUCCESS;
	};
	for (Eye &eye : client.eyes) {
		eye.base.reference.count = 1000; // Not from an allocator, so nobody may destroy it.
		eye.base.finish_image = finish_image;
		eye.out = &out;
	}
	const struct xrt_session_info xsi = {};
	REQUIRE(xrt_syscomp_create_native_compositor(xsysc, &xsi, &client.sink, &client.xcn) == XRT_SUCCESS);
	struct xrt_compositor *xc = &client.xcn->base;
	REQUIRE(xrt_syscomp_set_state(xsysc, xc, true, true, os_monotonic_get_ns()) == XRT_SUCCESS);
	const struct xrt_begin_session_info begin = {};
	REQUIRE(xrt_comp_begin_session(xc, &begin) == XRT_SUCCESS);

	auto wait_for_image = [&](uint32_t image) {
		for (int i = 0; i < 400; i++) {
			{
				std::lock_guard<std::mutex> lock(out.mutex);
				if (!out.shown.empty() && out.shown.back().left != nullptr &&
				    out.shown.back().left_image == image) {
					return true;
				}
			}
			os_nanosleep(MS);
		}
		return false;
	};

	client.submit(1);
	REQUIRE(wait_for_image(1));
	{
		std::lock_guard<std::mutex> lock(out.mutex);
		out.shown.clear();
	}

	// The next frame is there, but the GPU takes twenty periods for it.
	out.gpu_done = false;
	client.submit(2);
	os_nanosleep(20 * PERIOD);
	{
		std::lock_guard<std::mutex> lock(out.mutex);
		CHECK(out.shown.size() >= 15);
		for (const Shown &s : out.shown) {
			CHECK(s.left == &client.eyes[0].base);
			CHECK(s.right == &client.eyes[1].base);
			CHECK(s.left_image == 1);
			CHECK(s.right_image == 1);
		}
	}

	out.gpu_done = true;
	CHECK(wait_for_image(2));
	{
		// One switch, and both eyes at once.
		std::lock_guard<std::mutex> lock(out.mutex);
		uint32_t last = 1;
		for (const Shown &s : out.shown) {
			CHECK(s.left_image == s.right_image);
			CHECK(s.finished);
			CHECK(s.left_image >= last);
			last = s.left_image;
		}
	}

	CHECK_FALSE(client.eyes[0].too_early);
	CHECK_FALSE(client.eyes[1].too_early);

	CHECK(xrt_comp_end_session(xc) == XRT_SUCCESS);
	xrt_comp_native_destroy(&client.xcn);
	xrt_syscomp_destroy(&xsysc);
}
