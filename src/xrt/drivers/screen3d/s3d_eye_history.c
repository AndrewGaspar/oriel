// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The last positions of the viewer's eyes, and what they say about other times.
 * @ingroup drv_screen3d
 */

#include "math/m_vec3.h"

#include "math/m_api.h"

#include "s3d_eye_history.h"

//! @p back samples before the newest.
static const struct s3d_eyes *
get_sample(const struct s3d_eye_history *history, uint64_t back)
{
	return &history->samples[(history->count - 1 - back) % S3D_EYE_HISTORY_COUNT];
}

/*!
 * On the line through two positions, 0 is @p from and 1 is @p to. Unlike @ref m_vec3_lerp this returns exactly the same
 * position for two equal ones: a still viewer stays still.
 */
static struct xrt_vec3
on_line(struct xrt_vec3 from, struct xrt_vec3 to, float t)
{
	return m_vec3_add(from, m_vec3_mul_scalar(m_vec3_sub(to, from), t));
}

static struct s3d_eyes
on_line_at(const struct s3d_eyes *a, const struct s3d_eyes *b, int64_t at_time_ns)
{
	const float t = (float)((double)(at_time_ns - a->time_ns) / (double)(b->time_ns - a->time_ns));

	return (struct s3d_eyes){
	    .left = on_line(a->left, b->left, t),
	    .right = on_line(a->right, b->right, t),
	    .time_ns = at_time_ns,
	    .tracked = a->tracked && b->tracked,
	};
}

static struct s3d_eyes
extrapolate(const struct s3d_eye_history *history, uint64_t stored, int64_t beyond_ns)
{
	const struct s3d_eyes *newest = get_sample(history, 0);

	for (uint64_t back = 0; back < stored; back++) {
		const struct s3d_eyes *base = get_sample(history, back);
		const int64_t base_ns = newest->time_ns - base->time_ns;

		// Who was just found again may be somewhere else, that is no movement.
		if (!base->tracked || base_ns > S3D_EYE_HISTORY_MAX_BASE_NS) {
			break;
		}
		if (base_ns >= S3D_EYE_HISTORY_MIN_BASE_NS) {
			return on_line_at(base, newest, newest->time_ns + MIN(beyond_ns, S3D_EYE_HISTORY_MAX_AHEAD_NS));
		}
	}

	return *newest;
}


/*
 *
 * 'Exported' functions.
 *
 */

void
s3d_eye_history_push(struct s3d_eye_history *history, const struct s3d_eyes *eyes)
{
	if (history->count > 0 && eyes->time_ns <= get_sample(history, 0)->time_ns) {
		history->count--;
	}

	history->samples[history->count++ % S3D_EYE_HISTORY_COUNT] = *eyes;
}

bool
s3d_eye_history_get(const struct s3d_eye_history *history,
                    int64_t at_time_ns,
                    struct s3d_eyes *out_eyes,
                    int64_t *out_beyond_ns)
{
	if (history->count == 0) {
		return false;
	}

	const uint64_t stored = MIN(history->count, S3D_EYE_HISTORY_COUNT);

	*out_beyond_ns = at_time_ns - get_sample(history, 0)->time_ns;
	if (*out_beyond_ns > 0) {
		*out_eyes = extrapolate(history, stored, *out_beyond_ns);
		return true;
	}

	for (uint64_t back = 0; back < stored; back++) {
		const struct s3d_eyes *before = get_sample(history, back);
		if (before->time_ns == at_time_ns) {
			*out_eyes = *before;
			return true;
		}
		if (before->time_ns < at_time_ns) {
			*out_eyes = on_line_at(before, get_sample(history, back - 1), at_time_ns);
			return true;
		}
	}

	*out_eyes = *get_sample(history, stored - 1);

	return true;
}
