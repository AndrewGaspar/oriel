// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief Tests of the 3D screen driver: the views, what counts as tracked, and the page with the viewer's eyes.
 */

#include "os/os_time.h"

#include "screen3d/s3d_eye_history.h"
#include "screen3d/s3d_eye_source.h"
#include "screen3d/s3d_eyes_page.h"
#include "screen3d/s3d_views.h"

#include "catch_amalgamated.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/futex.h>
#include <random>
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

constexpr int64_t MS = 1000 * 1000;

const struct s3d_view_setup SETUP = {
    {0.597f, 0.336f}, 0.6f, 2.0f, 0.3249197f, 1.0f, 1.0f,
};

struct s3d_eyes
eyes_at(float x, float y, float z, float ipd = 0.063f)
{
	return {{x - ipd / 2, y, z}, {x + ipd / 2, y, z}, 0, true};
}

//! Where a point ends up in the picture of one eye, 0 to 1 from the left and from the bottom.
std::array<double, 2>
project(const struct s3d_views &views, int eye, const std::array<double, 3> &point)
{
	const struct xrt_vec3 h = views.head.position;
	const struct xrt_vec3 e = views.eyes[eye].position;
	const struct xrt_fov &fov = views.fovs[eye];
	const double depth = h.z + e.z - point[2];
	const double x = (point[0] - h.x - e.x) / depth;
	const double y = (point[1] - h.y - e.y) / depth;
	const double l = std::tan(fov.angle_left), r = std::tan(fov.angle_right);
	const double d = std::tan(fov.angle_down), u = std::tan(fov.angle_up);
	return {(x - l) / (r - l), (y - d) / (u - d)};
}

} // namespace


TEST_CASE("screen3d_views_nominal")
{
	const struct s3d_eyes eyes = s3d_view_setup_nominal_eyes(&SETUP, 0.063f);
	CHECK_FALSE(eyes.tracked);

	struct s3d_views views;
	s3d_views_calc(&SETUP, &eyes, &views);

	CHECK(views.head.position.x == Catch::Approx(0).margin(1e-7));
	CHECK(views.head.position.y == Catch::Approx(0).margin(1e-7));
	CHECK(views.head.position.z == Catch::Approx(0).margin(1e-7));
	CHECK(views.head.orientation.w == 1.0f);
	CHECK(views.eyes[0].position.x == Catch::Approx(-0.0315));
	CHECK(views.eyes[1].position.x == Catch::Approx(0.0315));

	CHECK(std::tan(views.fovs[0].angle_up) == Catch::Approx(0.3249197));
	CHECK(std::tan(views.fovs[0].angle_down) == Catch::Approx(-0.3249197));

	// Each eye looks a little towards the other one.
	const double half = 0.3249197 * 0.597 / 0.336;
	CHECK(std::tan(views.fovs[0].angle_left) == Catch::Approx(-half + 0.0315 / 2));
	CHECK(std::tan(views.fovs[0].angle_right) == Catch::Approx(half + 0.0315 / 2));
	CHECK(views.fovs[1].angle_right == Catch::Approx(-views.fovs[0].angle_left));
	CHECK(views.fovs[1].angle_left == Catch::Approx(-views.fovs[0].angle_right));
}

TEST_CASE("screen3d_views_window_stands_still")
{
	// Wherever the viewer is, what lies on the glass is at the same place of both pictures.
	const struct s3d_eyes eyes = GENERATE(eyes_at(0, 0, 0.6f), eyes_at(0.2f, 0.1f, 0.5f),
	                                      eyes_at(-0.3f, -0.12f, 0.9f), eyes_at(0.05f, 0.02f, 0.35f, 0.07f));
	struct s3d_views views;
	s3d_views_calc(&SETUP, &eyes, &views);

	const struct xrt_vec2 window = s3d_view_setup_window_size(&SETUP);
	CHECK(window.y == Catch::Approx(2 * 2.0 * 0.3249197));
	CHECK(window.x / window.y == Catch::Approx(0.597 / 0.336));

	for (const double u : {0.0, 0.25, 0.5, 1.0}) {
		for (const double v : {0.0, 0.7, 1.0}) {
			const std::array<double, 3> on_glass = {(u - 0.5) * window.x, (v - 0.5) * window.y, -2.0};
			for (int eye = 0; eye < 2; eye++) {
				CHECK(project(views, eye, on_glass)[0] == Catch::Approx(u).margin(1e-5));
				CHECK(project(views, eye, on_glass)[1] == Catch::Approx(v).margin(1e-5));
			}
		}
	}

	// Something behind the glass is further right for the right eye, something in front further left.
	CHECK(project(views, 1, {0, 0, -3})[0] > project(views, 0, {0, 0, -3})[0]);
	CHECK(project(views, 1, {0, 0, -1.5})[0] < project(views, 0, {0, 0, -1.5})[0]);
}

TEST_CASE("screen3d_views_physical")
{
	struct s3d_view_setup setup = SETUP;
	s3d_view_setup_physical(&setup);

	const struct xrt_vec2 window = s3d_view_setup_window_size(&setup);
	CHECK(window.x == Catch::Approx(0.597));
	CHECK(window.y == Catch::Approx(0.336));

	// The angles are the real ones between the eye and the edges of the glass.
	const struct s3d_eyes eyes = eyes_at(0.1f, -0.05f, 0.7f, 0.06f);
	struct s3d_views views;
	s3d_views_calc(&setup, &eyes, &views);
	CHECK(std::tan(views.fovs[0].angle_left) == Catch::Approx((-0.2985 - 0.07) / 0.7));
	CHECK(std::tan(views.fovs[1].angle_right) == Catch::Approx((0.2985 - 0.13) / 0.7));
	CHECK(std::tan(views.fovs[1].angle_up) == Catch::Approx((0.168 + 0.05) / 0.7));
}

TEST_CASE("screen3d_views_factors")
{
	struct s3d_view_setup setup = SETUP;
	setup.parallax = 0.0f;
	setup.ipd_factor = 0.5f;

	const struct s3d_eyes eyes = eyes_at(0.2f, 0.1f, 0.8f, 0.06f);
	struct s3d_views views;
	s3d_views_calc(&setup, &eyes, &views);
	CHECK(views.head.position.x == 0.0f);
	CHECK(views.head.position.z == 0.0f);
	CHECK(views.eyes[1].position.x == Catch::Approx(0.015));
}

TEST_CASE("screen3d_views_finite")
{
	// Through the glass, or one eye behind the other.
	for (const struct s3d_eyes &eyes : {eyes_at(0, 0, 0), eyes_at(0, 0, -5), eyes_at(3, 3, -100)}) {
		struct s3d_views views;
		s3d_views_calc(&SETUP, &eyes, &views);
		for (const struct xrt_fov &fov : views.fovs) {
			CHECK(std::isfinite(fov.angle_left));
			CHECK(fov.angle_left < fov.angle_right);
			CHECK(fov.angle_down < fov.angle_up);
		}
	}
}

TEST_CASE("screen3d_tracked_flags")
{
	struct s3d_eyes eyes = eyes_at(0, 0, 0.6f);

	const int valid = XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT;
	CHECK((int)s3d_eyes_relation_flags(&eyes) == (valid | XRT_SPACE_RELATION_POSITION_TRACKED_BIT));

	eyes.tracked = false;
	CHECK((int)s3d_eyes_relation_flags(&eyes) == valid);
}


/*
 *
 * Beyond the newest sample.
 *
 */

namespace {

//! 120 samples a second.
constexpr int64_t STEP = 8333333;

constexpr double AMPLITUDE = 0.1, OMEGA = 2 * M_PI / 4;
constexpr double MAX_SPEED = AMPLITUDE * OMEGA, MAX_ACCELERATION = MAX_SPEED * OMEGA;

//! A viewer who sways, metres.
double
sway(int64_t t)
{
	return AMPLITUDE * std::sin(OMEGA * (double)t / 1e9);
}

struct History
{
	struct s3d_eye_history h = {};
	int64_t beyond = 0;

	void
	push(double x, int64_t t, bool tracked = true)
	{
		struct s3d_eyes eyes = eyes_at((float)x, 0.1f, 0.6f);
		eyes.time_ns = t;
		eyes.tracked = tracked;
		s3d_eye_history_push(&h, &eyes);
	}

	struct s3d_eyes
	at(int64_t t)
	{
		struct s3d_eyes eyes = {};
		REQUIRE(s3d_eye_history_get(&h, t, &eyes, &beyond));
		return eyes;
	}

	double
	x(int64_t t)
	{
		const struct s3d_eyes eyes = at(t);
		return ((double)eyes.left.x + (double)eyes.right.x) / 2;
	}
};

} // namespace

TEST_CASE("screen3d_eye_history_ahead")
{
	History s;
	struct s3d_eyes eyes = {};
	CHECK_FALSE(s3d_eye_history_get(&s.h, 0, &eyes, &s.beyond));

	// For more than two of its periods, at all phases of the time between two samples.
	double worst = 0, worst_held = 0;
	for (int i = 0; i < 1000; i++) {
		const int64_t newest = i * STEP;
		s.push(sway(newest), newest);
		if (i < 2) {
			continue;
		}
		for (int64_t ahead = MS / 2; ahead <= 20 * MS; ahead += MS / 2) {
			const double error = std::fabs(s.x(newest + ahead) - sway(newest + ahead));
			// The line through two points of a curve, seen from after them.
			const double a = (double)ahead / 1e9, base = 2 * (double)STEP / 1e9;
			REQUIRE(error <= MAX_ACCELERATION * a * (a + base) / 2 + 1e-6);
			REQUIRE(s.beyond == ahead);
			worst = std::max(worst, error);
			worst_held = std::max(worst_held, std::fabs(sway(newest) - sway(newest + ahead)));
		}
	}
	// A tenth of a millimetre and not three.
	CHECK(worst < 0.0001);
	CHECK(worst_held > 0.003);
}

TEST_CASE("screen3d_eye_history_bound")
{
	History s;
	for (int i = 0; i <= 10; i++) {
		s.push(0.2 * (double)(i * STEP) / 1e9, i * STEP); // 0.2 m/s
	}
	const int64_t newest = 10 * STEP;
	const double x = s.x(newest);

	CHECK(s.x(newest + 10 * MS) - x == Catch::Approx(0.002).margin(1e-6));
	CHECK(s.x(newest + 20 * MS) - x == Catch::Approx(0.004).margin(1e-6));

	// Then the eyes stay there, they neither go on nor jump back.
	const struct s3d_eyes last = s.at(newest + 20 * MS);
	for (const int64_t ahead : {21 * MS, 50 * MS, 10000 * MS}) {
		const struct s3d_eyes eyes = s.at(newest + ahead);
		CHECK(std::memcmp(&eyes.left, &last.left, sizeof(eyes.left)) == 0);
		CHECK(std::memcmp(&eyes.right, &last.right, sizeof(eyes.right)) == 0);
		CHECK(eyes.tracked);
	}
}

TEST_CASE("screen3d_eye_history_noise")
{
	// A tracker is wrong by up to this much, differently in each sample.
	constexpr double NOISE = 0.0005;
	std::mt19937 random(1);
	std::uniform_real_distribution<double> noise(-NOISE, NOISE);

	History s;
	double worst = 0, sum = 0;
	int count = 0;
	for (int i = 0; i < 1000; i++) {
		const int64_t newest = i * STEP;
		s.push(noise(random), newest);
		if (i < 2) {
			continue;
		}
		for (int64_t ahead = 0; ahead <= 60 * MS; ahead += 5 * MS) {
			const double error = std::fabs(s.x(newest + ahead));
			// Taken over two steps 20 ms are 1.2 times the distance of the samples. Over one it would be 2.4.
			REQUIRE(error <= NOISE * (1 + 2 * 1.2) + 1e-6);
			worst = std::max(worst, error);
			sum += error * error;
			count++;
		}
	}
	CHECK(worst > NOISE); // It does cost something.
	CHECK(std::sqrt(sum / count) < 1.5 * NOISE);
}

TEST_CASE("screen3d_eye_history_lost")
{
	History s;
	const auto move = [](int64_t t) { return 0.2 * (double)t / 1e9; };
	for (int i = 0; i <= 10; i++) {
		s.push(move(i * STEP), i * STEP);
	}

	// Nobody is seen: the position is the tracker's, and doesn't go on.
	s.push(move(10 * STEP), 11 * STEP, false);
	CHECK(s.x(11 * STEP + 15 * MS) == Catch::Approx(move(10 * STEP)).margin(1e-7));
	CHECK_FALSE(s.at(11 * STEP + 15 * MS).tracked);

	// Found again elsewhere, that is no movement. Goes on as soon as all samples it needs are from after that.
	s.push(0.3, 12 * STEP);
	CHECK(s.x(12 * STEP + 15 * MS) == Catch::Approx(0.3).margin(1e-7));
	CHECK(s.at(12 * STEP + 15 * MS).tracked);
	s.push(0.31, 13 * STEP);
	CHECK(s.x(13 * STEP + 15 * MS) == Catch::Approx(0.31).margin(1e-7));
	s.push(0.32, 14 * STEP);
	CHECK(s.x(14 * STEP + STEP) == Catch::Approx(0.33).margin(1e-6));
}

TEST_CASE("screen3d_eye_history_base")
{
	History s;

	// One sample, and two that are too close.
	s.push(0, 0);
	CHECK(s.x(10 * MS) == Catch::Approx(0).margin(1e-7));
	s.push(0.01, STEP);
	CHECK(s.x(STEP + 10 * MS) == Catch::Approx(0.01).margin(1e-7));

	// One is missing.
	s.push(0.03, 3 * STEP);
	CHECK(s.x(4 * STEP) == Catch::Approx(0.04).margin(1e-6));

	// All are missing for too long.
	s.push(0.1, 3 * STEP + 31 * MS);
	CHECK(s.x(3 * STEP + 41 * MS) == Catch::Approx(0.1).margin(1e-7));

	// One that corrects the newest takes its place.
	s.push(0.2, 3 * STEP + 31 * MS);
	CHECK(s.x(3 * STEP + 31 * MS) == Catch::Approx(0.2).margin(1e-7));
	CHECK(s.h.count == 4);

	// Who sits still does so exactly.
	History still;
	for (int i = 0; i < 100; i++) {
		still.push(0.1234567, i * STEP);
	}
	const struct s3d_eyes there = still.at(99 * STEP);
	int moved = 0;
	for (int64_t t = 90 * STEP; t < 105 * STEP; t += MS / 100) {
		const struct s3d_eyes eyes = still.at(t);
		moved += std::memcmp(&eyes.left, &there.left, sizeof(eyes.left)) != 0 ||
		         std::memcmp(&eyes.right, &there.right, sizeof(eyes.right)) != 0;
	}
	CHECK(moved == 0);
}


/*
 *
 * The page.
 *
 */

namespace {

struct Writer
{
	struct s3d_eyes_page *page = nullptr;

	explicit Writer(const std::string &path)
	{
		const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
		REQUIRE(fd >= 0);
		REQUIRE(ftruncate(fd, sizeof(*page)) == 0);
		page = (struct s3d_eyes_page *)mmap(nullptr, sizeof(*page), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		close(fd);
		REQUIRE(page != MAP_FAILED);
		page->version = S3D_EYES_PAGE_VERSION;
		std::strcpy(page->source, "test");
	}
	~Writer()
	{
		__atomic_store_n(&page->magic, 0u, __ATOMIC_RELEASE);
		munmap(page, sizeof(*page));
	}

	void
	write(float x, int64_t target_ns, bool tracking = true)
	{
		__atomic_fetch_add(&page->sequence, 1, __ATOMIC_ACQ_REL);
		page->flags = tracking ? S3D_EYES_PAGE_TRACKING : 0;
		page->target_ns = target_ns;
		const float left[3] = {x - 0.03f, 0.1f, 0.6f};
		const float right[3] = {x + 0.03f, 0.1f, 0.6f};
		std::memcpy(page->left, left, sizeof(left));
		std::memcpy(page->right, right, sizeof(right));
		__atomic_fetch_add(&page->sequence, 1, __ATOMIC_ACQ_REL);
		__atomic_store_n(&page->magic, S3D_EYES_PAGE_MAGIC, __ATOMIC_RELEASE);
		syscall(SYS_futex, &page->sequence, FUTEX_WAKE, INT32_MAX, nullptr, nullptr, 0);
	}
};

struct Source
{
	std::string dir;
	std::string path;
	struct s3d_eye_source *source = nullptr;

	Source()
	{
		char name[] = "/tmp/oriel-test-eyes.XXXXXX";
		REQUIRE(mkdtemp(name) != nullptr);
		dir = name;
		path = dir + "/eyes";
		source = s3d_eye_source_page_create(path.c_str(), U_LOGGING_ERROR);
		REQUIRE(source != nullptr);
	}
	~Source()
	{
		s3d_eye_source_destroy(&source);
		std::filesystem::remove_all(dir);
	}

	template <typename F>
	bool
	becomes(int64_t at, F &&wanted)
	{
		for (int i = 0; i < 200; i++) {
			struct s3d_eyes eyes = {};
			if (s3d_eye_source_get_eyes(source, at, &eyes) && wanted(eyes)) {
				return true;
			}
			os_nanosleep(5 * MS);
		}
		return false;
	}
};

bool
near(float a, float b)
{
	return std::fabs(a - b) < 1e-4f;
}

} // namespace

TEST_CASE("screen3d_eyes_page")
{
	Source s;
	struct s3d_eyes eyes = {};

	// Nobody has written anything yet, and that must not stop anyone.
	CHECK_FALSE(s3d_eye_source_get_eyes(s.source, 0, &eyes));

	const int64_t t0 = os_monotonic_get_ns();
	{
		Writer w(s.path);
		w.write(0.0f, t0);
		REQUIRE(s.becomes(t0, [](const s3d_eyes &e) { return e.tracked && near(e.left.x, -0.03f); }));
		w.write(0.1f, t0 + 10 * MS);
		REQUIRE(s.becomes(t0 + 10 * MS, [](const s3d_eyes &e) { return near(e.right.x, 0.13f); }));

		// In between, before and after what is known.
		CHECK(s.becomes(t0 + 4 * MS, [](const s3d_eyes &e) { return near(e.left.x, 0.01f); }));
		CHECK(s.becomes(t0 - 50 * MS, [](const s3d_eyes &e) { return near(e.left.x, -0.03f); }));
		CHECK(s.becomes(t0 + 50 * MS, [](const s3d_eyes &e) { return near(e.left.x, 0.07f); }));

		// A still viewer doesn't move at all, not even by a rounding error.
		w.write(0.1f, t0 + 15 * MS);
		REQUIRE(s.becomes(t0 + 15 * MS, [](const s3d_eyes &e) { return near(e.left.x, 0.07f); }));
		REQUIRE(s3d_eye_source_get_eyes(s.source, t0 + 10 * MS, &eyes));
		const struct s3d_eyes still = eyes;
		int moved = 0;
		for (int64_t at = t0 + 10 * MS; at < t0 + 15 * MS; at += MS / 200) {
			REQUIRE(s3d_eye_source_get_eyes(s.source, at, &eyes));
			moved += std::memcmp(&eyes.left, &still.left, sizeof(eyes.left)) != 0 ||
			         std::memcmp(&eyes.right, &still.right, sizeof(eyes.right)) != 0;
		}
		CHECK(moved == 0);

		// The tracker loses the viewer, who stays where they were.
		w.write(0.1f, t0 + 20 * MS, false);
		CHECK(s.becomes(t0 + 20 * MS, [](const s3d_eyes &e) { return !e.tracked && near(e.left.x, 0.07f); }));
		w.write(0.1f, t0 + 30 * MS, true);
		CHECK(s.becomes(t0 + 30 * MS, [](const s3d_eyes &e) { return e.tracked; }));

		// The tracker hangs.
		CHECK(s.becomes(t0 + 30 * MS, [](const s3d_eyes &e) { return !e.tracked && near(e.left.x, 0.07f); }));

		w.write(0.2f, t0 + 40 * MS, true);
		CHECK(s.becomes(t0 + 40 * MS, [](const s3d_eyes &e) { return e.tracked && near(e.left.x, 0.17f); }));

		// Garbage is ignored.
		w.write(NAN, t0 + 50 * MS, true);
		os_nanosleep(20 * MS);
		CHECK(s.becomes(t0 + 50 * MS, [](const s3d_eyes &e) { return near(e.left.x, 0.17f); }));
	}

	// The writer leaves.
	CHECK(s.becomes(t0 + 60 * MS, [](const s3d_eyes &e) { return !e.tracked && near(e.left.x, 0.17f); }));

	SECTION("another writer in the same file, with an older clock")
	{
		Writer w(s.path);
		w.write(-0.2f, t0 - 1000 * MS);
		CHECK(s.becomes(t0, [](const s3d_eyes &e) { return e.tracked && near(e.left.x, -0.23f); }));
	}

	SECTION("another writer in a new file")
	{
		std::filesystem::remove(s.path);
		Writer w(s.path);
		w.write(-0.2f, t0 + 1000 * MS);
		CHECK(s.becomes(t0, [](const s3d_eyes &e) { return e.tracked && near(e.left.x, -0.23f); }));
	}
}
