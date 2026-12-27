// Copyright 2026, Andrew Gaspar
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Publishes the user presence to clients through shared memory.
 * @author Andrew Gaspar
 * @ingroup ipc_server
 */

#pragma once

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_device.h"

#include "os/os_threading.h"

#include "shared/ipc_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Reads the user presence of the head device on a thread of its own and writes
 * it to @ref ipc_shared_memory::presence of each client, so that clients can
 * look at it on every event poll without a round trip to the service.
 *
 * The thread has normal priority and no other job, reading the state may block
 * on the driver. It sleeps while there are no clients.
 *
 * @ingroup ipc_server
 */
struct ipc_server_presence
{
	//! The thread, its lock protects all fields but @ref refresh_mutex.
	struct os_thread_helper oth;

	//! Held from reading the device until the state is published, so that updates are published in order.
	struct os_mutex refresh_mutex;

	//! Head device, NULL if presence isn't published. Set once.
	struct xrt_device *xdev;

	//! Where to publish for each client, NULL if not connected.
	xrt_atomic_s32_t *words[IPC_MAX_CLIENTS];

	//! Number of non-NULL entries in @ref words.
	uint32_t word_count;

	//! Last published state, see @ref ipc_presence_bits.
	int32_t value;
};

/*!
 * Init the locks, doesn't start anything.
 *
 * @public @memberof ipc_server_presence
 */
int
ipc_server_presence_init(struct ipc_server_presence *isp);

/*!
 * Start publishing the presence of the head device. Does nothing if there is no
 * head device, it can't tell, or this has been started already. Calls must be
 * serialized.
 *
 * @public @memberof ipc_server_presence
 */
void
ipc_server_presence_start(struct ipc_server_presence *isp, struct xrt_device *head);

/*!
 * Stop the thread and destroy the locks, call after all clients are gone and
 * before the device is destroyed.
 *
 * @public @memberof ipc_server_presence
 */
void
ipc_server_presence_fini(struct ipc_server_presence *isp);

/*!
 * Publish to this client from now on, the current state is there on return.
 * Does nothing if not started or if the client was added already. May block on
 * the driver, don't hold locks that others need.
 *
 * @public @memberof ipc_server_presence
 */
void
ipc_server_presence_add_client(struct ipc_server_presence *isp, uint32_t index, xrt_atomic_s32_t *word);

/*!
 * Stop publishing to this client, its memory isn't touched after return. Does
 * not wait for the driver. Fine to call if the client was never added.
 *
 * @public @memberof ipc_server_presence
 */
void
ipc_server_presence_remove_client(struct ipc_server_presence *isp, uint32_t index);

#ifdef __cplusplus
}
#endif
