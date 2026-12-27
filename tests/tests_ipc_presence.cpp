// Copyright 2026, Andrew Gaspar
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Tests for publishing the user presence to IPC clients.
 * @author Andrew Gaspar
 * @ingroup tests
 */

#include "catch_amalgamated.hpp"

#include "server/ipc_server_presence.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

using namespace std::chrono_literals;

namespace {

constexpr int32_t kUnknown = 0;
constexpr int32_t kAbsent = IPC_PRESENCE_VALID;
constexpr int32_t kPresent = IPC_PRESENCE_VALID | IPC_PRESENCE_PRESENT;

//! Way more than the publisher's period, for loaded machines.
constexpr auto kTimeout = 5s;

//! A few of the publisher's periods.
constexpr auto kAFewPeriods = 300ms;

//! A head device with a wear sensor, all inputs are only written by update_inputs like real drivers do.
struct Head
{
	struct xrt_device base = {};
	struct xrt_input inputs[2] = {};

	std::atomic<bool> worn{false};
	std::atomic<bool> fail{false};
	std::atomic<uint32_t> updates{0};

	std::mutex mutex;
	std::condition_variable condition;
	bool block = false;
	bool blocked = false;

	Head()
	{
		inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;
		inputs[1].name = XRT_INPUT_GENERIC_HEAD_DETECT;
		base.inputs = inputs;
		base.input_count = 2;
		base.supported.presence = true;
		base.update_inputs = [](struct xrt_device *xdev) {
			Head *head = reinterpret_cast<Head *>(xdev);
			{
				std::unique_lock<std::mutex> lock(head->mutex);
				head->blocked = head->block;
				head->condition.notify_all();
				head->condition.wait(lock, [&] { return !head->block; });
				head->blocked = false;
			}
			head->updates++;
			if (head->fail) {
				return XRT_ERROR_DEVICE_CREATION_FAILED;
			}
			head->inputs[1].value.boolean = head->worn;
			return XRT_SUCCESS;
		};
	}

	void
	setBlocked(bool value)
	{
		std::lock_guard<std::mutex> lock(mutex);
		block = value;
		condition.notify_all();
	}

	bool
	waitUntilBlocked()
	{
		std::unique_lock<std::mutex> lock(mutex);
		return condition.wait_for(lock, kTimeout, [&] { return blocked; });
	}
};

struct Publisher
{
	struct ipc_server_presence isp = {};

	Publisher()
	{
		REQUIRE(ipc_server_presence_init(&isp) == 0);
	}

	~Publisher()
	{
		ipc_server_presence_fini(&isp);
	}
};

bool
becomes(xrt_atomic_s32_t &word, int32_t value)
{
	const auto end = std::chrono::steady_clock::now() + kTimeout;
	while (xrt_atomic_s32_load(&word) != value) {
		if (std::chrono::steady_clock::now() > end) {
			return false;
		}
		std::this_thread::sleep_for(1ms);
	}
	return true;
}

} // namespace

TEST_CASE("ipc_presence_not_supported")
{
	Head head;
	Publisher p;
	xrt_atomic_s32_t word = kUnknown;

	SECTION("never started") {}
	SECTION("no head device")
	{
		ipc_server_presence_start(&p.isp, nullptr);
	}
	SECTION("no wear sensor")
	{
		head.base.supported.presence = false;
		ipc_server_presence_start(&p.isp, &head.base);
	}

	ipc_server_presence_add_client(&p.isp, 0, &word);
	std::this_thread::sleep_for(kAFewPeriods);
	CHECK(xrt_atomic_s32_load(&word) == kUnknown);
	CHECK(head.updates == 0);
	ipc_server_presence_remove_client(&p.isp, 0);
}

TEST_CASE("ipc_presence_known_when_added")
{
	Head head;
	head.worn = GENERATE(false, true);
	Publisher p;
	ipc_server_presence_start(&p.isp, &head.base);

	// No waiting in between, a client reads this right away.
	xrt_atomic_s32_t word = kUnknown;
	ipc_server_presence_add_client(&p.isp, 0, &word);
	CHECK(xrt_atomic_s32_load(&word) == (head.worn ? kPresent : kAbsent));

	// The second client doesn't get the state from the last refresh.
	ipc_server_presence_remove_client(&p.isp, 0);
	head.worn = !head.worn;
	xrt_atomic_s32_t other = kUnknown;
	ipc_server_presence_add_client(&p.isp, 1, &other);
	CHECK(xrt_atomic_s32_load(&other) == (head.worn ? kPresent : kAbsent));
}

TEST_CASE("ipc_presence_follows_the_device")
{
	Head head;
	Publisher p;
	ipc_server_presence_start(&p.isp, &head.base);

	xrt_atomic_s32_t words[2] = {kUnknown, kUnknown};
	ipc_server_presence_add_client(&p.isp, 0, &words[0]);
	ipc_server_presence_add_client(&p.isp, IPC_MAX_CLIENTS - 1, &words[1]);

	for (int i = 0; i < 3; i++) {
		head.worn = true;
		CHECK(becomes(words[0], kPresent));
		CHECK(becomes(words[1], kPresent));
		head.worn = false;
		CHECK(becomes(words[0], kAbsent));
		CHECK(becomes(words[1], kAbsent));
	}

	// One leaves, the other one is still served.
	ipc_server_presence_remove_client(&p.isp, 0);
	head.worn = true;
	CHECK(becomes(words[1], kPresent));
	CHECK(xrt_atomic_s32_load(&words[0]) == kAbsent);
}

TEST_CASE("ipc_presence_leaves_the_device_alone_without_clients")
{
	Head head;
	Publisher p;
	ipc_server_presence_start(&p.isp, &head.base);
	std::this_thread::sleep_for(kAFewPeriods);
	CHECK(head.updates == 0);

	xrt_atomic_s32_t word = kUnknown;
	ipc_server_presence_add_client(&p.isp, 0, &word);
	ipc_server_presence_add_client(&p.isp, 0, &word); // Clients may ask more than once.
	CHECK(head.updates >= 1);

	ipc_server_presence_remove_client(&p.isp, 0);
	ipc_server_presence_remove_client(&p.isp, 0);

	// A refresh may have been about to start.
	std::this_thread::sleep_for(kAFewPeriods);
	const uint32_t updates = head.updates;
	std::this_thread::sleep_for(kAFewPeriods);
	CHECK(head.updates == updates);

	// And it wakes up again.
	ipc_server_presence_add_client(&p.isp, 0, &word);
	head.worn = true;
	CHECK(becomes(word, kPresent));
}

TEST_CASE("ipc_presence_failing_device")
{
	Head head;
	head.worn = true;
	head.fail = true;
	Publisher p;
	ipc_server_presence_start(&p.isp, &head.base);

	// Never known, the client has to ask.
	xrt_atomic_s32_t word = kUnknown;
	ipc_server_presence_add_client(&p.isp, 0, &word);
	CHECK(xrt_atomic_s32_load(&word) == kUnknown);

	head.fail = false;
	CHECK(becomes(word, kPresent));

	// Doesn't look like taking it off.
	head.fail = true;
	const uint32_t updates = head.updates;
	while (head.updates < updates + 3) {
		std::this_thread::sleep_for(1ms);
	}
	CHECK(xrt_atomic_s32_load(&word) == kPresent);
}

TEST_CASE("ipc_presence_blocked_device")
{
	Head head;
	head.worn = true;
	Publisher p;
	ipc_server_presence_start(&p.isp, &head.base);

	xrt_atomic_s32_t word = kUnknown;
	ipc_server_presence_add_client(&p.isp, 0, &word);

	head.setBlocked(true);
	REQUIRE(head.waitUntilBlocked());
	head.worn = false;

	// The last state stays readable, and a client can leave.
	CHECK(xrt_atomic_s32_load(&word) == kPresent);
	ipc_server_presence_remove_client(&p.isp, 0);

	// As if the memory was used for something else now.
	xrt_atomic_s32_store(&word, 1234);
	head.setBlocked(false);
	std::this_thread::sleep_for(kAFewPeriods);
	CHECK(xrt_atomic_s32_load(&word) == 1234);
}
