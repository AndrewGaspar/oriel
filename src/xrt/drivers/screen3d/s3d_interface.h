// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Interface to the 3D screen driver.
 * @ingroup drv_screen3d
 */

#pragma once

#include "xrt/xrt_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * @defgroup drv_screen3d 3D screen driver
 * @ingroup drv
 *
 * @brief A screen that shows each eye its own picture without glasses, and that knows where the viewer's eyes are.
 */

/*!
 * @dir drivers/screen3d
 *
 * @brief @ref drv_screen3d files.
 */

/*!
 * Creates the screen, everything about it comes from the `SCREEN3D_*` environment variables.
 *
 * @ingroup drv_screen3d
 */
struct xrt_device *
s3d_device_create(void);


#ifdef __cplusplus
}
#endif
