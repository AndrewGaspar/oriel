// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Preview header for XR_ORIELX_fixed_screen extension.
 * @ingroup external_openxr
 *
 * Tells an app that its views go to a screen that stands still, such as a 3D monitor, and where that screen is. An app
 * that doesn't enable it gets correct views too: this is for what the views don't say, for example to put a menu exactly
 * on the glass, to choose what is in front of it and what behind, or to know that the viewer has gone.
 *
 * There are no functions, only a structure that the app chains to @c XrViewState in @c xrLocateViews. The extension is
 * offered for every device: @c isFixedScreen says if there is such a screen.
 *
 * The name and the numbers are not registered with Khronos.
 */
#ifndef XR_ORIELX_FIXED_SCREEN_H
#define XR_ORIELX_FIXED_SCREEN_H 1

#include "openxr_extension_helpers.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XR_ORIELX_fixed_screen 1
#define XR_ORIELX_fixed_screen_SPEC_VERSION 1
#define XR_ORIELX_FIXED_SCREEN_EXTENSION_NAME "XR_ORIELX_fixed_screen"

XR_STRUCT_ENUM(XR_TYPE_VIEW_FIXED_SCREEN_ORIELX, 1005998001);
// XrViewFixedScreenORIELX extends XrViewState
typedef struct XrViewFixedScreenORIELX {
    XrStructureType       type;
    void* XR_MAY_ALIAS    next;
    // XR_FALSE on a headset, everything below is zero then.
    XrBool32              isFixedScreen;
    // The viewer's eyes are seen now. If not, the views are for where they were last, or for a nominal viewer.
    // The same as XR_VIEW_STATE_POSITION_TRACKED_BIT.
    XrBool32              isViewerTracked;
    // Centre of the app's picture on the glass, in XrViewLocateInfo::space and at its displayTime, +Z to the viewer.
    // What is drawn here appears on the glass.
    XrPosef               pose;
    // Size of the picture in the app's world. Both views cover exactly this rectangle.
    XrExtent2Df           size;
    // Size of the picture on the real glass, in metres.
    XrExtent2Df           physicalSize;
    // The part of the screen that shows the picture, in the screen's pixels from its top left, and all of the screen.
    // The part can be smaller than the screen, and move, when the picture is in a window.
    XrRect2Di             pictureRect;
    XrExtent2Di           screenPixels;
} XrViewFixedScreenORIELX;

#ifdef __cplusplus
}
#endif

#endif
