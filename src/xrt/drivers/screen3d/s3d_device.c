// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The device of the 3D screen driver.
 * @ingroup drv_screen3d
 */

#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_mathinclude.h"

#include "util/u_debug.h"
#include "util/u_device.h"
#include "util/u_distortion_mesh.h"
#include "util/u_misc.h"
#include "util/u_var.h"
#include "util/u_visibility_mask.h"

#include "s3d_eye_source.h"
#include "s3d_interface.h"
#include "s3d_views.h"

#include <stdio.h>
#include <string.h>

DEBUG_GET_ONCE_LOG_OPTION(log, "SCREEN3D_LOG", U_LOGGING_INFO)
DEBUG_GET_ONCE_OPTION(size_mm, "SCREEN3D_SIZE_MM", "597x336")
DEBUG_GET_ONCE_OPTION(view_px, "SCREEN3D_VIEW_PX", "1920x2160")
DEBUG_GET_ONCE_FLOAT_OPTION(max_fps, "SCREEN3D_MAX_FPS", 60.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(viewer_mm, "SCREEN3D_VIEWER_MM", 600.0f)
DEBUG_GET_ONCE_BOOL_OPTION(physical, "SCREEN3D_PHYSICAL", false)
DEBUG_GET_ONCE_FLOAT_OPTION(fov_deg, "SCREEN3D_FOV_DEG", 36.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(distance_mm, "SCREEN3D_DISTANCE_MM", 2000.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(parallax, "SCREEN3D_PARALLAX", 1.0f)
DEBUG_GET_ONCE_FLOAT_OPTION(ipd_factor, "SCREEN3D_IPD_FACTOR", 1.0f)
DEBUG_GET_ONCE_OPTION(eyes, "SCREEN3D_EYES", NULL)

#define S3D_INFO(s3d, ...) U_LOG_XDEV_IFL_I(&(s3d)->base, (s3d)->log_level, __VA_ARGS__)

//! Average distance between two eyes, for when nobody has seen the viewer's.
#define NOMINAL_IPD_M 0.063f

//! Where the nominal viewer is in tracking space, a seated or standing person like in the other drivers.
#define NOMINAL_HEIGHT_M 1.6f

/*!
 * @implements xrt_device
 */
struct s3d_device
{
	struct xrt_device base;

	enum u_logging_level log_level;

	//! Doesn't change after creation, so it is safe to use from any thread.
	struct s3d_view_setup setup;

	struct s3d_eye_source *source;
};


/*
 *
 * Helpers.
 *
 */

static inline struct s3d_device *
s3d_device(struct xrt_device *xdev)
{
	return (struct s3d_device *)xdev;
}

static bool
parse_size(const char *name, const char *str, float min, float max, struct xrt_vec2 *out_size)
{
	float x = 0.0f;
	float y = 0.0f;
	char rest = '\0';

	if (sscanf(str, "%fx%f%c", &x, &y, &rest) != 2 || !(x >= min && x <= max) || !(y >= min && y <= max)) {
		U_LOG_E("%s: '%s' isn't WIDTHxHEIGHT, each from %.0f to %.0f", name, str, min, max);
		return false;
	}

	*out_size = (struct xrt_vec2){x, y};
	return true;
}

static bool
check_range(const char *name, float value, float min, float max)
{
	// Also catches a value that isn't a number.
	if (value >= min && value <= max) {
		return true;
	}

	U_LOG_E("%s: %f isn't from %.1f to %.1f", name, value, min, max);
	return false;
}

static bool
read_setup(struct s3d_view_setup *out_setup)
{
	struct xrt_vec2 size_mm;
	if (!parse_size("SCREEN3D_SIZE_MM", debug_get_option_size_mm(), 10.0f, 10000.0f, &size_mm)) {
		return false;
	}

	const float fov_deg = debug_get_float_option_fov_deg();
	const float viewer_mm = debug_get_float_option_viewer_mm();
	const float distance_mm = debug_get_float_option_distance_mm();
	const float parallax = debug_get_float_option_parallax();
	const float ipd_factor = debug_get_float_option_ipd_factor();

	if (!check_range("SCREEN3D_FOV_DEG", fov_deg, 1.0f, 150.0f) ||
	    !check_range("SCREEN3D_VIEWER_MM", viewer_mm, 100.0f, 10000.0f) ||
	    !check_range("SCREEN3D_DISTANCE_MM", distance_mm, 100.0f, 100000.0f) ||
	    !check_range("SCREEN3D_PARALLAX", parallax, 0.0f, 10.0f) ||
	    !check_range("SCREEN3D_IPD_FACTOR", ipd_factor, 0.0f, 10.0f)) {
		return false;
	}

	*out_setup = (struct s3d_view_setup){
	    .size_m = {size_mm.x / 1000.0f, size_mm.y / 1000.0f},
	    .viewer_m = viewer_mm / 1000.0f,
	    .distance_m = distance_mm / 1000.0f,
	    .half_tan_y = tanf(DEG_TO_RAD(fov_deg) / 2.0f),
	    .parallax = parallax,
	    .ipd_factor = ipd_factor,
	};

	if (debug_get_bool_option_physical()) {
		s3d_view_setup_physical(out_setup);
	}

	return true;
}

static void
get_views(struct s3d_device *s3d,
          int64_t at_timestamp_ns,
          struct s3d_views *out_views,
          struct xrt_space_relation *out_head)
{
	struct s3d_eyes eyes;
	if (!s3d_eye_source_get_eyes(s3d->source, at_timestamp_ns, &eyes)) {
		eyes = s3d_view_setup_nominal_eyes(&s3d->setup, NOMINAL_IPD_M);
	}

	s3d_views_calc(&s3d->setup, &eyes, out_views);

	U_ZERO(out_head);
	out_head->pose = out_views->head;
	out_head->pose.position.y += NOMINAL_HEIGHT_M;
	out_head->relation_flags = s3d_eyes_relation_flags(&eyes);
}


/*
 *
 * Member functions.
 *
 */

static xrt_result_t
s3d_device_get_tracked_pose(struct xrt_device *xdev,
                            enum xrt_input_name name,
                            int64_t at_timestamp_ns,
                            struct xrt_space_relation *out_relation)
{
	struct s3d_device *s3d = s3d_device(xdev);

	if (name != XRT_INPUT_GENERIC_HEAD_POSE) {
		U_LOG_XDEV_UNSUPPORTED_INPUT(&s3d->base, s3d->log_level, name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	struct s3d_views views;
	get_views(s3d, at_timestamp_ns, &views, out_relation);

	return XRT_SUCCESS;
}

static xrt_result_t
s3d_device_get_view_poses(struct xrt_device *xdev,
                          const struct xrt_vec3 *default_eye_relation,
                          int64_t at_timestamp_ns,
                          enum xrt_view_type view_type,
                          uint32_t view_count,
                          struct xrt_space_relation *out_head_relation,
                          struct xrt_fov *out_fovs,
                          struct xrt_pose *out_poses)
{
	struct s3d_device *s3d = s3d_device(xdev);

	if (view_type != XRT_VIEW_TYPE_STEREO || view_count != 2) {
		U_LOG_XDEV_IFL_E(&s3d->base, s3d->log_level, "Only has two views, not %u", view_count);
		return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
	}

	struct s3d_views views;
	get_views(s3d, at_timestamp_ns, &views, out_head_relation);

	for (uint32_t i = 0; i < 2; i++) {
		out_fovs[i] = views.fovs[i];
		out_poses[i] = views.eyes[i];
	}

	return XRT_SUCCESS;
}

static xrt_result_t
s3d_device_get_visibility_mask(struct xrt_device *xdev,
                               enum xrt_visibility_mask_type type,
                               uint32_t view_index,
                               struct xrt_visibility_mask **out_mask)
{
	// There is no lens, so all of the picture is visible up to its corners.
	u_visibility_mask_get_noop(type, out_mask);

	return XRT_SUCCESS;
}

static void
s3d_device_destroy(struct xrt_device *xdev)
{
	struct s3d_device *s3d = s3d_device(xdev);

	u_var_remove_root(s3d);
	s3d_eye_source_destroy(&s3d->source);
	u_device_free(&s3d->base);
}


/*
 *
 * 'Exported' functions.
 *
 */

struct xrt_device *
s3d_device_create(void)
{
	struct s3d_view_setup setup;
	struct xrt_vec2 view_px;
	const float max_fps = debug_get_float_option_max_fps();

	if (!read_setup(&setup) ||
	    !parse_size("SCREEN3D_VIEW_PX", debug_get_option_view_px(), 64.0f, 8192.0f, &view_px) ||
	    !check_range("SCREEN3D_MAX_FPS", max_fps, 10.0f, 1000.0f)) {
		return NULL;
	}

	struct s3d_device *s3d = U_DEVICE_ALLOCATE(
	    struct s3d_device, (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE), 1, 0);
	s3d->log_level = debug_get_log_option_log();
	s3d->setup = setup;

	s3d->base.name = XRT_DEVICE_GENERIC_HMD;
	s3d->base.device_type = XRT_DEVICE_TYPE_HMD;
	s3d->base.update_inputs = u_device_noop_update_inputs;
	s3d->base.get_tracked_pose = s3d_device_get_tracked_pose;
	s3d->base.get_view_poses = s3d_device_get_view_poses;
	s3d->base.get_visibility_mask = s3d_device_get_visibility_mask;
	s3d->base.destroy = s3d_device_destroy;
	s3d->base.inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;
	snprintf(s3d->base.str, XRT_DEVICE_NAME_LEN, "3D screen");
	snprintf(s3d->base.serial, XRT_DEVICE_NAME_LEN, "3D screen");

	s3d->base.hmd->view_count = 2;
	s3d->base.tracking_origin->type = XRT_TRACKING_TYPE_OTHER;
	snprintf(s3d->base.tracking_origin->name, XRT_TRACKING_NAME_LEN, "3D screen");

	// Only the place of the eyes is measured, nothing knows which way the viewer looks.
	s3d->base.supported.position_tracking = true;
	s3d->base.supported.orientation_tracking = false;

	// The picture is both views side by side. The fields of view here are only the ones without a viewer.
	struct u_device_simple_info info = {
	    .display =
	        {
	            .w_pixels = (int)view_px.x * 2,
	            .h_pixels = (int)view_px.y,
	            .w_meters = setup.size_m.x,
	            .h_meters = setup.size_m.y,
	        },
	    .lens_horizontal_separation_meters = setup.size_m.x / 2.0f,
	    .lens_vertical_position_meters = setup.size_m.y / 2.0f,
	    .fov = {1.0f, 1.0f},
	};
	if (!u_device_setup_split_side_by_side(&s3d->base, &info)) {
		U_LOG_E("Failed to setup the screen");
		u_device_free(&s3d->base);
		return NULL;
	}
	u_distortion_mesh_set_none(&s3d->base);

	const struct s3d_eyes nominal = s3d_view_setup_nominal_eyes(&setup, NOMINAL_IPD_M);
	struct s3d_views views;
	s3d_views_calc(&setup, &nominal, &views);
	for (uint32_t i = 0; i < 2; i++) {
		s3d->base.hmd->distortion.fov[i] = views.fovs[i];
	}

	s3d->base.hmd->screens[0].nominal_frame_interval_ns = time_s_to_ns(1.0 / max_fps);

	s3d->source = s3d_eye_source_page_create(debug_get_option_eyes(), s3d->log_level);
	if (s3d->source == NULL) {
		u_device_free(&s3d->base);
		return NULL;
	}

	u_var_add_root(s3d, "3D screen", true);
	u_var_add_log_level(s3d, &s3d->log_level, "log_level");

	const struct xrt_vec2 window = s3d_view_setup_window_size(&setup);
	s3d->base.hmd->fixed_screen = (struct xrt_fixed_screen){
	    .active = true,
	    .pose = {XRT_QUAT_IDENTITY, {0.0f, NOMINAL_HEIGHT_M, -setup.distance_m}},
	    .size = window,
	    .physical_size_m = setup.size_m,
	    .pixels = {(int)view_px.x * 2, (int)view_px.y},
	};

	S3D_INFO(s3d,
	         "%.0f x %.0f mm of glass, viewer at %.0f mm. Apps see a window of %.2f x %.2f m, %.2f m away. "
	         "%.0f x %.0f per eye, at most %.1f pictures a second.",
	         setup.size_m.x * 1000.0f, setup.size_m.y * 1000.0f, setup.viewer_m * 1000.0f, window.x, window.y,
	         setup.distance_m, view_px.x, view_px.y, max_fps);

	return &s3d->base;
}
