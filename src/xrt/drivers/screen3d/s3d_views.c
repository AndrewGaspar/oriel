// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Off-axis views through a fixed screen, for the 3D screen driver.
 * @ingroup drv_screen3d
 */

#include "math/m_vec3.h"

#include "s3d_views.h"

#include <math.h>

//! An eye never gets closer to the app's window than this, behind it there is no view.
#define MIN_DISTANCE_M 0.05f


void
s3d_view_setup_physical(struct s3d_view_setup *setup)
{
	setup->distance_m = setup->viewer_m;
	setup->half_tan_y = (setup->size_m.y / 2.0f) / setup->viewer_m;
}

struct xrt_vec2
s3d_view_setup_window_size(const struct s3d_view_setup *setup)
{
	const float height = 2.0f * setup->half_tan_y * setup->distance_m;

	return (struct xrt_vec2){height * setup->size_m.x / setup->size_m.y, height};
}

struct s3d_eyes
s3d_view_setup_nominal_eyes(const struct s3d_view_setup *setup, float ipd_m)
{
	return (struct s3d_eyes){
	    .left = {-ipd_m / 2.0f, 0.0f, setup->viewer_m},
	    .right = {ipd_m / 2.0f, 0.0f, setup->viewer_m},
	    .time_ns = 0,
	    .tracked = false,
	};
}

void
s3d_views_calc(const struct s3d_view_setup *setup, const struct s3d_eyes *eyes, struct s3d_views *out_views)
{
	const struct xrt_vec2 window = s3d_view_setup_window_size(setup);
	const struct xrt_vec3 nominal = {0.0f, 0.0f, setup->viewer_m};

	const struct xrt_vec3 middle = m_vec3_mul_scalar(m_vec3_add(eyes->left, eyes->right), 0.5f);
	struct xrt_vec3 head = m_vec3_mul_scalar(m_vec3_sub(middle, nominal), setup->parallax);

	// Both eyes move together, so that a viewer with the nose on the glass doesn't get two unrelated views.
	const float nearest = -setup->distance_m + MIN_DISTANCE_M;
	const struct xrt_vec3 half = m_vec3_mul_scalar(m_vec3_sub(eyes->right, eyes->left), 0.5f * setup->ipd_factor);
	head.z = fmaxf(head.z, nearest + fabsf(half.z));

	out_views->head = (struct xrt_pose){XRT_QUAT_IDENTITY, head};

	for (int i = 0; i < 2; i++) {
		const struct xrt_vec3 offset = m_vec3_mul_scalar(half, i == 0 ? -1.0f : 1.0f);
		const struct xrt_vec3 eye = m_vec3_add(head, offset);
		const float distance = setup->distance_m + eye.z;

		out_views->eyes[i] = (struct xrt_pose){XRT_QUAT_IDENTITY, offset};
		out_views->fovs[i] = (struct xrt_fov){
		    .angle_left = atanf((-window.x / 2.0f - eye.x) / distance),
		    .angle_right = atanf((window.x / 2.0f - eye.x) / distance),
		    .angle_up = atanf((window.y / 2.0f - eye.y) / distance),
		    .angle_down = atanf((-window.y / 2.0f - eye.y) / distance),
		};
	}
}

enum xrt_space_relation_flags
s3d_eyes_relation_flags(const struct s3d_eyes *eyes)
{
	int flags = XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT;
	if (eyes->tracked) {
		flags |= XRT_SPACE_RELATION_POSITION_TRACKED_BIT;
	}

	return (enum xrt_space_relation_flags)flags;
}
