// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Where the 3D screen driver gets the viewer's eyes from.
 * @ingroup drv_screen3d
 */

#pragma once

#include "util/u_logging.h"

#include "s3d_views.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Something that knows where the viewer's eyes are.
 *
 * There is one implementation, @ref s3d_eye_source_page_create. The planned second one is HypXRland's
 * `hypxr_viewpoint_v1` Wayland protocol, which gives the eyes relative to the window of the app on whatever monitor
 * the window is on, including one that hangs in a headset. That needs the size of the screen to come from the source
 * as well: add it to @ref s3d_eyes then, in the place of @ref s3d_view_setup::size_m.
 *
 * @ingroup drv_screen3d
 */
struct s3d_eye_source
{
	/*!
	 * Where the eyes are at the given time, which may be in the future. Never blocks and may be called from any
	 * thread.
	 *
	 * @return false if no viewer was ever seen, the caller then assumes a nominal one. A viewer who is lost, or
	 * whose source is gone, stays at the last known position with s3d_eyes::tracked clear.
	 */
	bool (*get_eyes)(struct s3d_eye_source *source, int64_t at_time_ns, struct s3d_eyes *out_eyes);

	void (*destroy)(struct s3d_eye_source *source);
};

static inline bool
s3d_eye_source_get_eyes(struct s3d_eye_source *source, int64_t at_time_ns, struct s3d_eyes *out_eyes)
{
	return source->get_eyes(source, at_time_ns, out_eyes);
}

static inline void
s3d_eye_source_destroy(struct s3d_eye_source **source_ptr)
{
	struct s3d_eye_source *source = *source_ptr;
	if (source == NULL) {
		return;
	}

	source->destroy(source);
	*source_ptr = NULL;
}

/*!
 * Reads the page of shared memory in which `hypxr-eyes` publishes the viewer's eyes, see @ref s3d_eyes_page. The page
 * may appear, disappear and be replaced at any time.
 *
 * @param path      The file, or NULL for `$XDG_RUNTIME_DIR/hypxr-eyes`.
 * @param log_level How much to log.
 *
 * @ingroup drv_screen3d
 */
struct s3d_eye_source *
s3d_eye_source_page_create(const char *path, enum u_logging_level log_level);


#ifdef __cplusplus
}
#endif
