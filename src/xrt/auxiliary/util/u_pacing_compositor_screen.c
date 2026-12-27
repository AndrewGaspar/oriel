// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Compositor pacing for a window on a desktop that reports when pictures were shown.
 * @ingroup aux_pacing
 */

#include "math/m_api.h"

#include "util/u_metrics.h"
#include "util/u_misc.h"
#include "util/u_pacing.h"
#include "util/u_time.h"
#include "util/u_var.h"

#include <assert.h>

//! Frames we remember until the report arrives, which is after a few refreshes.
#define FRAME_COUNT 16

//! How many reports the delay is worked out from. Odd, so that there is one in the middle.
#define DELAY_COUNT 9

/*!
 * How much of the difference between a reported refresh and the expected one is taken over, as a divisor. Reports can
 * be off by a millisecond. The times that apps get must not follow that: a picture that was made for a time even half a
 * millisecond after that of the frame counts as one for the next frame.
 */
#define PHASE_DIVISOR 16

/*!
 * So many reports in a row have to agree that the refreshes are at another time than expected, before the expectation
 * jumps there. That happens when a desktop starts its refresh cycle anew, for example after it was held up. Following
 * it with @ref PHASE_DIVISOR takes dozens of frames, and beyond half a period it goes the wrong way. Meanwhile each
 * picture looks as if it was one refresh late, so apps would be asked for pictures a whole period further ahead.
 */
#define JUMP_COUNT 3

//! More refreshes than this between hand over and display isn't a delay but a hidden window.
#define MAX_DELAY 8

//! A screen that is this much faster than the limit still gets one picture per refresh, 60 Hz is often 59.95 or 60.05.
#define TOLERANCE 0.02

struct frame
{
	int64_t frame_id;

	//! The refresh that the picture was made for.
	int64_t refresh_time_ns;
};

/*!
 * @implements u_pacing_compositor
 */
struct screen_pacer
{
	struct u_pacing_compositor base;

	int64_t min_frame_period_ns;
	int64_t comp_time_ns;
	int64_t margin_ns;

	//! Time between two refreshes, the same as the frame period until we know better.
	int64_t refresh_period_ns;

	//! When a refresh happened, all others are whole periods away from it. Zero until there is a report.
	int64_t known_refresh_ns;

	//! The refresh that the last frame was made for.
	int64_t last_refresh_ns;

	//! How far the last reports were from the expected refreshes, only counts those in a row that agree.
	int64_t jump_ns;
	uint32_t jump_count;

	//! How many refreshes later than intended the last pictures appeared, a ring buffer.
	int32_t delays[DELAY_COUNT];
	uint32_t delay_index;

	int64_t frame_id_generator;
	struct frame frames[FRAME_COUNT];
};


/*
 *
 * Helper functions.
 *
 */

static inline struct screen_pacer *
screen_pacer(struct u_pacing_compositor *upc)
{
	return (struct screen_pacer *)upc;
}

//! Rounds up, for a positive or negative @p value.
static int64_t
div_ceil(int64_t value, int64_t by)
{
	return value / by + (value % by > 0 ? 1 : 0);
}

static int64_t
calc_frame_period(const struct screen_pacer *sp)
{
	const double refreshes = (double)sp->min_frame_period_ns / (double)sp->refresh_period_ns;

	int64_t whole = (int64_t)refreshes;
	if (refreshes - (double)whole > TOLERANCE) {
		whole++;
	}

	return MAX(whole, 1) * sp->refresh_period_ns;
}

//! The refresh that is nearest to the given time.
static int64_t
align_to_refresh(const struct screen_pacer *sp, int64_t time_ns)
{
	const int64_t half_ns = sp->refresh_period_ns / 2;
	return sp->known_refresh_ns +
	       div_ceil(time_ns - sp->known_refresh_ns - half_ns, sp->refresh_period_ns) * sp->refresh_period_ns;
}

//! From the nearest expected refresh, at most half a period in either direction.
static int64_t
calc_phase_error(const struct screen_pacer *sp, int64_t time_ns)
{
	return time_ns - align_to_refresh(sp, time_ns);
}

/*!
 * Learns from a report when the refreshes are.
 *
 * @return False if the time doesn't fit to the others, nothing else can be learned from such a report.
 */
static bool
update_phase(struct screen_pacer *sp, int64_t presented_ns)
{
	const int64_t error_ns = calc_phase_error(sp, presented_ns);

	if (llabs(error_ns) <= sp->refresh_period_ns / 4) {
		sp->known_refresh_ns = presented_ns - error_ns + error_ns / PHASE_DIVISOR;
		sp->jump_count = 0;
		return true;
	}

	// Half a period early and half a period late are the same.
	int64_t change_ns = llabs(error_ns - sp->jump_ns);
	change_ns = MIN(change_ns, sp->refresh_period_ns - change_ns);
	const bool agrees = sp->jump_count > 0 && change_ns <= sp->refresh_period_ns / 8;

	sp->jump_ns = error_ns;
	sp->jump_count = agrees ? sp->jump_count + 1 : 1;
	if (sp->jump_count < JUMP_COUNT) {
		return false;
	}

	sp->known_refresh_ns = presented_ns;
	sp->jump_count = 0;

	// Made for refreshes that don't exist, it can't be said how late they are.
	U_ZERO_ARRAY(sp->frames);

	return false;
}

//! The middle one, a single picture that was late doesn't change it.
static int32_t
calc_delay(const struct screen_pacer *sp)
{
	for (int32_t delay = 0; delay < MAX_DELAY; delay++) {
		uint32_t count = 0;
		for (uint32_t i = 0; i < DELAY_COUNT; i++) {
			count += sp->delays[i] <= delay ? 1 : 0;
		}
		if (count > DELAY_COUNT / 2) {
			return delay;
		}
	}

	return MAX_DELAY;
}


/*
 *
 * Member functions.
 *
 */

static void
pc_predict(struct u_pacing_compositor *upc,
           int64_t now_ns,
           int64_t *out_frame_id,
           int64_t *out_wake_up_time_ns,
           int64_t *out_desired_present_time_ns,
           int64_t *out_present_slop_ns,
           int64_t *out_predicted_display_time_ns,
           int64_t *out_predicted_display_period_ns,
           int64_t *out_min_display_period_ns)
{
	struct screen_pacer *sp = screen_pacer(upc);

	const int64_t period_ns = calc_frame_period(sp);
	const int64_t earliest_ns = now_ns + sp->comp_time_ns + sp->margin_ns;

	// One period after the last one, or if it is too late for that the next refresh that can still be reached.
	int64_t refresh_ns = align_to_refresh(sp, sp->last_refresh_ns + period_ns);
	if (refresh_ns < earliest_ns) {
		refresh_ns += div_ceil(earliest_ns - refresh_ns, sp->refresh_period_ns) * sp->refresh_period_ns;
	}
	sp->last_refresh_ns = refresh_ns;

	const int64_t frame_id = ++sp->frame_id_generator;
	sp->frames[frame_id % FRAME_COUNT] = (struct frame){.frame_id = frame_id, .refresh_time_ns = refresh_ns};

	*out_frame_id = frame_id;
	*out_wake_up_time_ns = refresh_ns - sp->margin_ns - sp->comp_time_ns;
	*out_desired_present_time_ns = refresh_ns - sp->margin_ns;
	*out_present_slop_ns = U_TIME_HALF_MS_IN_NS;
	*out_predicted_display_time_ns = refresh_ns + calc_delay(sp) * sp->refresh_period_ns;
	*out_predicted_display_period_ns = period_ns;
	*out_min_display_period_ns = period_ns;

	if (!u_metrics_is_active()) {
		return;
	}

	struct u_metrics_system_frame umsf = {
	    .frame_id = frame_id,
	    .predicted_display_time_ns = *out_predicted_display_time_ns,
	    .predicted_display_period_ns = *out_predicted_display_period_ns,
	    .desired_present_time_ns = *out_desired_present_time_ns,
	    .wake_up_time_ns = *out_wake_up_time_ns,
	    .present_slop_ns = *out_present_slop_ns,
	};

	u_metrics_write_system_frame(&umsf);
}

static void
pc_mark_point(struct u_pacing_compositor *upc, enum u_timing_point point, int64_t frame_id, int64_t when_ns)
{
	// The time that the work takes is a setting.
}

static void
pc_info(struct u_pacing_compositor *upc,
        int64_t frame_id,
        int64_t desired_present_time_ns,
        int64_t actual_present_time_ns,
        int64_t earliest_present_time_ns,
        int64_t present_margin_ns,
        int64_t when_ns)
{
	u_pc_screen_presented(upc, frame_id, actual_present_time_ns, 0);
}

static void
pc_info_gpu(
    struct u_pacing_compositor *upc, int64_t frame_id, int64_t gpu_start_ns, int64_t gpu_end_ns, int64_t when_ns)
{
	if (!u_metrics_is_active()) {
		return;
	}

	struct u_metrics_system_gpu_info umgi = {
	    .frame_id = frame_id,
	    .gpu_start_ns = gpu_start_ns,
	    .gpu_end_ns = gpu_end_ns,
	    .when_ns = when_ns,
	};

	u_metrics_write_system_gpu_info(&umgi);
}

static void
pc_update_vblank_from_display_control(struct u_pacing_compositor *upc, int64_t last_vblank_ns)
{
	screen_pacer(upc)->known_refresh_ns = last_vblank_ns;
}

static void
pc_update_present_offset(struct u_pacing_compositor *upc, int64_t frame_id, int64_t present_to_display_offset_ns)
{
	// Measured with the reports.
}

static void
pc_destroy(struct u_pacing_compositor *upc)
{
	struct screen_pacer *sp = screen_pacer(upc);

	u_var_remove_root(sp);

	free(sp);
}


/*
 *
 * 'Exported' functions.
 *
 */

void
u_pc_screen_presented(struct u_pacing_compositor *upc, int64_t frame_id, int64_t presented_ns, int64_t refresh_ns)
{
	struct screen_pacer *sp = screen_pacer(upc);
	assert(sp->base.predict == pc_predict);

	const bool new_period = refresh_ns > 0 && refresh_ns != sp->refresh_period_ns;
	if (new_period) {
		sp->refresh_period_ns = refresh_ns;
		// Counted in refreshes of the old length.
		U_ZERO_ARRAY(sp->delays);
	}

	if (new_period || sp->known_refresh_ns == 0) {
		sp->known_refresh_ns = presented_ns;
		sp->jump_count = 0;
	} else if (!update_phase(sp, presented_ns)) {
		return;
	}

	const struct frame *f = &sp->frames[frame_id % FRAME_COUNT];
	if (f->frame_id != frame_id) {
		return;
	}

	const int64_t late_ns = presented_ns - f->refresh_time_ns;
	const int64_t delay = div_ceil(late_ns - sp->refresh_period_ns / 2, sp->refresh_period_ns);
	sp->delays[sp->delay_index++ % DELAY_COUNT] = (int32_t)CLAMP(delay, 0, MAX_DELAY);
}

xrt_result_t
u_pc_screen_create(int64_t min_frame_period_ns,
                   int64_t comp_time_ns,
                   int64_t margin_ns,
                   struct u_pacing_compositor **out_upc)
{
	assert(min_frame_period_ns > 0);

	struct screen_pacer *sp = U_TYPED_CALLOC(struct screen_pacer);
	sp->base.predict = pc_predict;
	sp->base.mark_point = pc_mark_point;
	sp->base.info = pc_info;
	sp->base.info_gpu = pc_info_gpu;
	sp->base.update_vblank_from_display_control = pc_update_vblank_from_display_control;
	sp->base.update_present_offset = pc_update_present_offset;
	sp->base.destroy = pc_destroy;
	sp->min_frame_period_ns = min_frame_period_ns;
	sp->refresh_period_ns = min_frame_period_ns;
	sp->comp_time_ns = comp_time_ns;
	sp->margin_ns = margin_ns;

	u_var_add_root(sp, "Screen pacer", true);
	u_var_add_i64(sp, &sp->comp_time_ns, "Compositor time(ns)");
	u_var_add_i64(sp, &sp->margin_ns, "Margin(ns)");
	u_var_add_ro_i64(sp, &sp->refresh_period_ns, "Refresh period(ns)");
	u_var_add_ro_i64(sp, &sp->last_refresh_ns, "Last refresh(ns)");

	*out_upc = &sp->base;

	return XRT_SUCCESS;
}
