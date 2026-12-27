// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Tests of the pacer for a window on a desktop.
 */

#include "util/u_pacing.h"

#include "catch_amalgamated.hpp"

#include <cstdint>
#include <cstdlib>

namespace {

constexpr int64_t MS = 1000 * 1000;
constexpr int64_t SECOND = 1000 * MS;
constexpr int64_t START = 1000 * SECOND;
constexpr int64_t LIMIT_60 = SECOND / 60;
constexpr int64_t COMP_TIME = 4 * MS;
constexpr int64_t MARGIN = 2 * MS;

struct Frame
{
	int64_t id, wake_up, present, slop, display, period, min_period;
};

struct Pacer
{
	struct u_pacing_compositor *upc = nullptr;

	explicit Pacer(int64_t min_period)
	{
		REQUIRE(u_pc_screen_create(min_period, COMP_TIME, MARGIN, &upc) == XRT_SUCCESS);
	}
	~Pacer()
	{
		u_pc_destroy(&upc);
	}

	Frame
	predict(int64_t now)
	{
		Frame f{};
		u_pc_predict(upc, now, &f.id, &f.wake_up, &f.present, &f.slop, &f.display, &f.period, &f.min_period);
		CHECK(f.wake_up >= now);
		CHECK(f.present == f.wake_up + COMP_TIME);
		CHECK(f.period == f.min_period);
		return f;
	}
};

//! A screen that shows at each refresh what was handed over before the one before it, as HypXRland does.
struct Screen
{
	int64_t refresh, phase;
	int64_t delay_refreshes = 1;

	int64_t
	shows(int64_t handed_over) const
	{
		const int64_t taken = phase + ((handed_over - phase + refresh - 1) / refresh) * refresh;
		return taken + delay_refreshes * refresh;
	}
};

} // namespace


TEST_CASE("pacing_screen_rate")
{
	struct Case
	{
		double screen_hz, limit_hz, expected_hz;
	};
	const Case c = GENERATE(Case{60, 60, 60}, Case{59.95, 60, 59.95}, Case{60.05, 60, 60.05}, Case{120, 60, 60},
	                        Case{165, 60, 55}, Case{144, 60, 48}, Case{240, 60, 60}, Case{165, 200, 165},
	                        Case{50, 60, 50}, Case{120, 30, 30});
	CAPTURE(c.screen_hz, c.limit_hz);

	Pacer pacer((int64_t)(SECOND / c.limit_hz));
	const Screen screen{(int64_t)(SECOND / c.screen_hz), START + 1234567};

	int64_t now = START;
	int64_t last_shown = 0;
	for (int i = 0; i < 300; i++) {
		const Frame f = pacer.predict(now);
		const int64_t shown = screen.shows(f.present);
		u_pc_screen_presented(pacer.upc, f.id, shown, screen.refresh);
		now = f.present + MS / 2;

		// Give it some frames to find the phase and the delay of the screen.
		if (i > 20) {
			CHECK((double)SECOND / (double)f.period == Catch::Approx(c.expected_hz).epsilon(0.001));
			CHECK(shown - last_shown == Catch::Approx(f.period).margin(10));
			CHECK(std::abs(f.display - shown) < 1000);
		}
		last_shown = shown;
	}
}

TEST_CASE("pacing_screen_without_reports")
{
	Pacer pacer(LIMIT_60);

	int64_t now = START;
	int64_t last = 0;
	for (int i = 0; i < 100; i++) {
		const Frame f = pacer.predict(now);
		CHECK(f.period == LIMIT_60);
		if (i > 0) {
			CHECK(f.display - last == LIMIT_60);
		}
		last = f.display;
		now = f.present;
	}
}

TEST_CASE("pacing_screen_late")
{
	Pacer pacer(LIMIT_60);
	const Screen screen{SECOND / 165, START};

	int64_t now = START;
	Frame f{};
	for (int i = 0; i < 30; i++) {
		f = pacer.predict(now);
		u_pc_screen_presented(pacer.upc, f.id, screen.shows(f.present), screen.refresh);
		now = f.present;
	}

	SECTION("a late frame takes the next refresh that it can reach")
	{
		const int64_t before = f.present;
		now = before + 3 * screen.refresh; // When the next one should have been handed over.
		f = pacer.predict(now);
		CHECK(f.wake_up - now < screen.refresh);
		CHECK(f.present - before >= LIMIT_60);

		// And the rate stays limited, it doesn't catch up.
		const Frame next = pacer.predict(f.present);
		CHECK(next.present - f.present == 3 * screen.refresh);
	}

	SECTION("a picture that the screen shows late doesn't move the others")
	{
		const Frame a = pacer.predict(now);
		u_pc_screen_presented(pacer.upc, a.id, screen.shows(a.present) + screen.refresh, screen.refresh);
		const Frame b = pacer.predict(a.present);
		CHECK(b.display - a.display == 3 * screen.refresh);
	}

	SECTION("a pause ends at once")
	{
		now += 10 * SECOND + 1234;
		f = pacer.predict(now);
		CHECK(f.wake_up - now < screen.refresh);
	}
}

TEST_CASE("pacing_screen_change")
{
	Pacer pacer(LIMIT_60);

	int64_t now = START;
	for (const int hz : {60, 165, 120}) {
		CAPTURE(hz);
		const Screen screen{SECOND / hz, now + 777777};
		Frame f{};
		for (int i = 0; i < 20; i++) {
			f = pacer.predict(now);
			u_pc_screen_presented(pacer.upc, f.id, screen.shows(f.present), screen.refresh);
			now = f.present;
		}
		CHECK(f.period == (hz == 165 ? 3 : hz / 60) * screen.refresh);
		CHECK(std::abs(f.display - screen.shows(f.present)) < 1000);

		// Doesn't say how fast it is, for example because the rate is variable.
		u_pc_screen_presented(pacer.upc, f.id, screen.shows(f.present), 0);
		CHECK(pacer.predict(now).period == f.period);
	}
}

TEST_CASE("pacing_screen_inexact_reports")
{
	Pacer pacer(LIMIT_60);
	const Screen screen{SECOND / 60, START + 1234567};

	int64_t now = START;
	int64_t last = 0;
	for (int i = 0; i < 500; i++) {
		const Frame f = pacer.predict(now);
		// Mostly up to 0.7 ms off either way, sometimes much more.
		const int64_t off = i % 50 == 49 ? 7 * MS : ((i * 7919) % 1401 - 700) * MS / 1000;
		const int64_t shown = screen.shows(f.present);
		u_pc_screen_presented(pacer.upc, f.id, shown + off, screen.refresh);
		now = f.present + MS / 2;

		if (i > 20) {
			// An app works out its next times from an earlier frame, half a millisecond is what it may be
			// off.
			CHECK(std::abs(f.display - last - f.period) < MS / 2);
		}
		last = f.display;
	}
}

// A desktop that was held up may start its refreshes anew, anywhere between two of the old ones.
TEST_CASE("pacing_screen_phase_jump")
{
	const int hz = GENERATE(60, 120, 165);
	const int percent = GENERATE(10, 30, 45, 50, 55, 70, 90);
	CAPTURE(hz, percent);

	Pacer pacer(LIMIT_60);
	Screen screen{SECOND / hz, START + 1234567};

	int64_t now = START;
	int64_t lead = 0;
	for (int i = 0; i < 200; i++) {
		if (i == 100) {
			screen.phase += screen.refresh * percent / 100;
		}
		const Frame f = pacer.predict(now);
		const int64_t shown = screen.shows(f.present);
		u_pc_screen_presented(pacer.upc, f.id, shown, screen.refresh);
		now = f.present + MS / 2;

		// The pictures appear as soon after the hand over as before, so apps must not be asked for later ones.
		if (i == 99) {
			lead = f.display - f.wake_up;
		}
		if (i >= 99) {
			CHECK(f.display - f.wake_up == lead);
		}

		// Three reports to notice it. Less than a quarter of a period is smoothed out instead.
		if (i > (percent == 10 || percent == 90 ? 180 : 103)) {
			CHECK(std::abs(f.display - shown) < MS / 10);
		}
	}
}

//! An app whose frames take longer than a period on the GPU, but overlap. Returns the period that it is asked for.
static int64_t
overlapping_app_period(xrt_result_t (*create)(struct u_pacing_app_factory **))
{
	struct u_pacing_app_factory *upaf = nullptr;
	REQUIRE(create(&upaf) == XRT_SUCCESS);
	struct u_pacing_app *upa = nullptr;
	u_paf_create(upaf, &upa);
	REQUIRE(upa != nullptr);

	int64_t period = 0;
	for (int i = 0; i < 200; i++) {
		const int64_t now = START + i * LIMIT_60;
		u_pa_info(upa, now + 10 * MS, LIMIT_60, 10 * MS);

		int64_t id = 0, wake_up = 0, display = 0;
		u_pa_predict(upa, now, &id, &wake_up, &display, &period);
		u_pa_mark_point(upa, id, U_TIMING_POINT_WAKE_UP, now);
		u_pa_mark_point(upa, id, U_TIMING_POINT_BEGIN, now);
		u_pa_mark_delivered(upa, id, now + 4 * MS, display);
		u_pa_mark_gpu_done(upa, id, now + 22 * MS);
	}

	u_pa_destroy(&upa);
	u_paf_destroy(&upaf);
	return period;
}

TEST_CASE("pacing_app_overlapping_frames")
{
	CHECK(overlapping_app_period(u_pa_factory_create) == 2 * LIMIT_60);
	CHECK(overlapping_app_period(u_pa_factory_create_full_rate) == LIMIT_60);
}
