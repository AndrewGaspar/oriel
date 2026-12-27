// Copyright 2026, Andrew Gaspar
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Publishes the user presence to clients through shared memory.
 * @author Andrew Gaspar
 * @ingroup ipc_server
 */

#include "os/os_time.h"

#include "util/u_device.h"
#include "util/u_logging.h"
#include "util/u_time.h"
#include "util/u_trace_marker.h"

#include "server/ipc_server_presence.h"

#include <assert.h>

//! How old the published state can get, plus the time the driver takes.
#define PRESENCE_PERIOD_NS ((int64_t)50 * U_TIME_1MS_IN_NS)


/*
 *
 * Helpers.
 *
 */

static void
refresh(struct ipc_server_presence *isp)
{
	// Not the thread's lock, that one must not wait for the driver.
	os_mutex_lock(&isp->refresh_mutex);

	bool present = false;
	xrt_result_t xret = u_device_get_presence_from_inputs(isp->xdev, &present);

	os_thread_helper_lock(&isp->oth);

	// Keep the last known state on failure.
	if (xret == XRT_SUCCESS) {
		isp->value = IPC_PRESENCE_VALID | (present ? IPC_PRESENCE_PRESENT : 0);
	}

	for (uint32_t i = 0; i < ARRAY_SIZE(isp->words); i++) {
		if (isp->words[i] != NULL) {
			xrt_atomic_s32_store(isp->words[i], isp->value);
		}
	}

	os_thread_helper_unlock(&isp->oth);

	os_mutex_unlock(&isp->refresh_mutex);
}

static void *
run_thread(void *ptr)
{
	struct ipc_server_presence *isp = (struct ipc_server_presence *)ptr;

	U_TRACE_SET_THREAD_NAME("IPC Presence");
	os_thread_name_self("IPC Presence");

	os_thread_helper_lock(&isp->oth);

	while (os_thread_helper_is_running_locked(&isp->oth)) {
		if (isp->word_count == 0) {
			os_thread_helper_wait_locked(&isp->oth);
			continue;
		}

		os_thread_helper_unlock(&isp->oth);

		// Not a timed wait, those follow the wall clock which can jump.
		os_nanosleep(PRESENCE_PERIOD_NS);
		refresh(isp);

		os_thread_helper_lock(&isp->oth);
	}

	os_thread_helper_unlock(&isp->oth);

	return NULL;
}


/*
 *
 * 'Exported' functions.
 *
 */

int
ipc_server_presence_init(struct ipc_server_presence *isp)
{
	int ret = os_mutex_init(&isp->refresh_mutex);
	if (ret != 0) {
		return ret;
	}

	ret = os_thread_helper_init(&isp->oth);
	if (ret != 0) {
		os_mutex_destroy(&isp->refresh_mutex);
	}

	return ret;
}

void
ipc_server_presence_start(struct ipc_server_presence *isp, struct xrt_device *head)
{
	if (head == NULL || !head->supported.presence || os_thread_helper_is_running(&isp->oth)) {
		return;
	}

	os_thread_helper_lock(&isp->oth);
	isp->xdev = head;
	os_thread_helper_unlock(&isp->oth);

	if (os_thread_helper_start(&isp->oth, run_thread, isp) != 0) {
		U_LOG_E("Failed to start thread, clients have to ask for the user presence.");

		os_thread_helper_lock(&isp->oth);
		isp->xdev = NULL;
		os_thread_helper_unlock(&isp->oth);
	}
}

void
ipc_server_presence_fini(struct ipc_server_presence *isp)
{
	os_thread_helper_destroy(&isp->oth);
	os_mutex_destroy(&isp->refresh_mutex);
	isp->xdev = NULL;
}

void
ipc_server_presence_add_client(struct ipc_server_presence *isp, uint32_t index, xrt_atomic_s32_t *word)
{
	assert(index < ARRAY_SIZE(isp->words));

	os_thread_helper_lock(&isp->oth);
	const bool added = isp->xdev != NULL && isp->words[index] == NULL;
	if (added) {
		isp->words[index] = word;
		isp->word_count++;
		os_thread_helper_signal_locked(&isp->oth);
	}
	os_thread_helper_unlock(&isp->oth);

	// The thread may have been asleep for long.
	if (added) {
		refresh(isp);
	}
}

void
ipc_server_presence_remove_client(struct ipc_server_presence *isp, uint32_t index)
{
	assert(index < ARRAY_SIZE(isp->words));

	os_thread_helper_lock(&isp->oth);
	if (isp->words[index] != NULL) {
		isp->words[index] = NULL;
		isp->word_count--;
	}
	os_thread_helper_unlock(&isp->oth);
}
