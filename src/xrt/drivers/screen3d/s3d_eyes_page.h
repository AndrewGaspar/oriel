// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The layout of the page in which `hypxr-eyes` publishes the viewer's eyes.
 * @ingroup drv_screen3d
 */

#pragma once

#include <stdint.h>

#define S3D_EYES_PAGE_MAGIC 0x53455948u
#define S3D_EYES_PAGE_VERSION 1u
#define S3D_EYES_PAGE_FILE_NAME "hypxr-eyes"

//! In @ref s3d_eyes_page::flags, the tracker sees a viewer. Clear means the last known position.
#define S3D_EYES_PAGE_TRACKING 1u

/*!
 * One writer, any number of readers, no locks. Positions are as in @ref s3d_eyes, times are in the monotonic clock.
 */
struct s3d_eyes_page
{
	//! Written last when the page is created, cleared when the writer leaves.
	uint32_t magic;
	uint32_t version;

	//! Sequence lock and futex: odd while the writer is inside, bumped and woken for every sample.
	uint32_t sequence;
	uint32_t flags;

	//! When the viewer is at these positions, in the future for a predicted sample.
	int64_t target_ns;
	float left[3];
	float right[3];

	//! What the writer reads, for people.
	char source[64];
};
