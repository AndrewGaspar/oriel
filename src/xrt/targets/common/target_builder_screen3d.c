// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  3D screen builder.
 * @ingroup xrt_iface
 */

#include "xrt/xrt_config_drivers.h"
#include "xrt/xrt_prober.h"
#include "xrt/xrt_system.h"

#include "util/u_debug.h"
#include "util/u_misc.h"

#include "target_builder_helpers.h"
#include "target_builder_interface.h"

#include "screen3d/s3d_interface.h"

#ifndef XRT_BUILD_DRIVER_SCREEN3D
#error "Must only be built with XRT_BUILD_DRIVER_SCREEN3D set"
#endif

DEBUG_GET_ONCE_BOOL_OPTION(screen3d_enable, "SCREEN3D_ENABLE", false)

static const char *driver_list[] = {
    "screen3d",
};


/*
 *
 * Member functions.
 *
 */

static xrt_result_t
screen3d_estimate_system(struct xrt_builder *xb,
                         cJSON *config,
                         struct xrt_prober *xp,
                         struct xrt_builder_estimate *estimate)
{
	estimate->certain.head = true;

	return XRT_SUCCESS;
}

static xrt_result_t
screen3d_open_system_impl(struct xrt_builder *xb,
                          cJSON *config,
                          struct xrt_prober *xp,
                          struct xrt_tracking_origin *origin,
                          struct xrt_system_devices *xsysd,
                          struct xrt_frame_context *xfctx,
                          struct t_builder_options *tbo)
{
	struct xrt_device *head = s3d_device_create();
	if (head == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	xsysd->static_xdevs[xsysd->static_xdev_count++] = head;
	tbo->head = head;

	// The screen doesn't move, so what an app places in front of it must not depend on where the viewer sits.
	tbo->fixed_local_space = true;

	return XRT_SUCCESS;
}

static void
screen3d_destroy(struct xrt_builder *xb)
{
	free(xb);
}


/*
 *
 * 'Exported' functions.
 *
 */

struct xrt_builder *
t_builder_screen3d_create(void)
{
	struct t_builder *ub = U_TYPED_CALLOC(struct t_builder);

	// xrt_builder fields.
	ub->base.estimate_system = screen3d_estimate_system;
	ub->base.open_system = t_builder_open_system_static_roles;
	ub->base.destroy = screen3d_destroy;
	ub->base.identifier = "screen3d";
	ub->base.name = "3D screen";
	ub->base.driver_identifiers = driver_list;
	ub->base.driver_identifier_count = ARRAY_SIZE(driver_list);
	ub->base.exclude_from_automatic_discovery = !debug_get_bool_option_screen3d_enable();

	// t_builder fields.
	ub->open_system_static_roles = screen3d_open_system_impl;

	return &ub->base;
}
