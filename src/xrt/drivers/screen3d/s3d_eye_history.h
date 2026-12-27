// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The last positions of the viewer's eyes, and what they say about other times.
 * @ingroup drv_screen3d
 */

#pragma once

#include "s3d_views.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! At 120 samples a second this is a quarter of a second, much more than the distance between two views.
#define S3D_EYE_HISTORY_COUNT 32

//! For how long after the newest sample the viewer is assumed to keep moving. The error grows with the square of it.
#define S3D_EYE_HISTORY_MAX_AHEAD_NS (20 * 1000 * 1000)

/*!
 * How far apart the two samples are that the speed is taken from: the first that is old enough, if it isn't too old.
 * These are two steps of a 120 Hz tracker, or three if a sample is missing. Neighbours are too close, the noise of
 * their positions would become the speed.
 */
#define S3D_EYE_HISTORY_MIN_BASE_NS (15 * 1000 * 1000)
#define S3D_EYE_HISTORY_MAX_BASE_NS (30 * 1000 * 1000)

/*!
 * Zero initialise to make it empty.
 *
 * @ingroup drv_screen3d
 */
struct s3d_eye_history
{
	//! The newest is at `(count - 1) % S3D_EYE_HISTORY_COUNT`, times only go up.
	struct s3d_eyes samples[S3D_EYE_HISTORY_COUNT];
	uint64_t count;
};

/*!
 * Add the newest sample. One that isn't for a later time than the newest corrects that one, and replaces it.
 *
 * @public @memberof s3d_eye_history
 */
void
s3d_eye_history_push(struct s3d_eye_history *history, const struct s3d_eyes *eyes);

/*!
 * Where the eyes are at the given time.
 *
 * Between two samples this interpolates, before the oldest it is the oldest. After the newest the eyes go on as they
 * moved in the last samples, for at most @ref S3D_EYE_HISTORY_MAX_AHEAD_NS, and stay there. They don't go on if the
 * tracker didn't see the viewer in one of those samples, or if there are none at a useful distance.
 *
 * @param[out] out_beyond_ns How far the time is after the newest sample, zero or less if it isn't.
 *
 * @return false if the history is empty.
 *
 * @public @memberof s3d_eye_history
 */
bool
s3d_eye_history_get(const struct s3d_eye_history *history,
                    int64_t at_time_ns,
                    struct s3d_eyes *out_eyes,
                    int64_t *out_beyond_ns);

#ifdef __cplusplus
}
#endif
