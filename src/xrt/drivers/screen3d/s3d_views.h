// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Off-axis views through a fixed screen, for the 3D screen driver.
 * @ingroup drv_screen3d
 */

#pragma once

#include "xrt/xrt_defines.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Where a viewer's eyes are, in metres. The origin is the centre of the screen, +X is right, +Y is up and +Z points
 * from the glass to the viewer.
 *
 * @ingroup drv_screen3d
 */
struct s3d_eyes
{
	struct xrt_vec3 left, right;

	//! When the viewer is there, in the monotonic clock.
	int64_t time_ns;

	//! Clear if this is not where a tracker sees the viewer now: a last known or a nominal position.
	bool tracked;
};

/*!
 * How a real screen becomes the views of an app.
 *
 * The app doesn't know about the screen, so it gets a camera: a window of `half_tan_y` that hangs `distance_m` in
 * front of a viewer who is `viewer_m` away from the real glass. What the app draws at that distance appears on the
 * glass. With @ref s3d_view_setup_physical the window has the real size and place, which is right for an app that
 * measures its world in real metres, and a very narrow view for a game.
 *
 * @ingroup drv_screen3d
 */
struct s3d_view_setup
{
	//! Physical size of the screen.
	struct xrt_vec2 size_m;

	//! Distance of the nominal viewer from the glass.
	float viewer_m;

	//! Distance of the app's window from its nominal viewer.
	float distance_m;

	//! Tangent of half the vertical field of view that the nominal viewer has through the app's window.
	float half_tan_y;

	//! How much of the viewer's movement the app sees, 1 is all of it.
	float parallax;

	//! How much of the distance between the eyes the app sees, 1 is all of it.
	float ipd_factor;
};

/*!
 * What an app is told, in a space where the nominal viewer is the origin and looks along -Z.
 *
 * @ingroup drv_screen3d
 */
struct s3d_views
{
	//! The point between the eyes. The orientation is always identity: a screen doesn't turn with the viewer.
	struct xrt_pose head;

	//! Relative to @ref head.
	struct xrt_pose eyes[2];

	struct xrt_fov fovs[2];
};

/*!
 * Make the app's window as large and as far away as the glass really is.
 *
 * @public @memberof s3d_view_setup
 */
void
s3d_view_setup_physical(struct s3d_view_setup *setup);

/*!
 * The app's window in the space of @ref s3d_views: its centre is (0, 0, -distance_m).
 *
 * @public @memberof s3d_view_setup
 */
struct xrt_vec2
s3d_view_setup_window_size(const struct s3d_view_setup *setup);

/*!
 * The eyes of a viewer in front of the centre of the screen.
 *
 * @public @memberof s3d_view_setup
 */
struct s3d_eyes
s3d_view_setup_nominal_eyes(const struct s3d_view_setup *setup, float ipd_m);

/*!
 * Calculate the views, is well defined for any finite position of the eyes.
 *
 * @public @memberof s3d_views
 */
void
s3d_views_calc(const struct s3d_view_setup *setup, const struct s3d_eyes *eyes, struct s3d_views *out_views);

/*!
 * The flags that go with a pose that came from @p eyes. The orientation is valid but never tracked, since nothing
 * measures it. The position is tracked as long as the viewer is.
 *
 * @ingroup drv_screen3d
 */
enum xrt_space_relation_flags
s3d_eyes_relation_flags(const struct s3d_eyes *eyes);


#ifdef __cplusplus
}
#endif
