// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The viewer's eyes from the shared memory page of `hypxr-eyes`.
 * @ingroup drv_screen3d
 */

#include "os/os_threading.h"
#include "os/os_time.h"

#include "util/u_file.h"
#include "util/u_misc.h"

#include "s3d_eye_history.h"
#include "s3d_eye_source.h"
#include "s3d_eyes_page.h"

#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/futex.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

//! Also how long it takes at most to stop the thread.
#define WAIT_NS (100 * U_TIME_1MS_IN_NS)

//! A tracker that is silent for this long has lost the viewer, whatever its last sample says.
#define SILENT_NS (250 * U_TIME_1MS_IN_NS)

#define PAGE_DEBUG(p, ...) U_LOG_IFL_D((p)->log_level, __VA_ARGS__)
#define PAGE_INFO(p, ...) U_LOG_IFL_I((p)->log_level, __VA_ARGS__)
#define PAGE_WARN(p, ...) U_LOG_IFL_W((p)->log_level, __VA_ARGS__)

/*!
 * @implements s3d_eye_source
 */
struct eyes_page_source
{
	struct s3d_eye_source base;

	enum u_logging_level log_level;
	char path[PATH_MAX];

	//! Protects everything below, runs the thread that follows the page.
	struct os_thread_helper oth;

	struct s3d_eye_history history;

	//! When the newest sample arrived.
	int64_t arrived_ns;

	//! Has a writer that is alive.
	bool connected;

	//! The samples are from an earlier writer, whose times have nothing to do with those of the next one.
	bool stale;

	//! Has said that the tracker doesn't predict far enough.
	bool said_short;
};

/*!
 * The mapped page, only touched by the thread.
 */
struct mapped_page
{
	const struct s3d_eyes_page *page;
	dev_t dev;
	ino_t ino;
};


/*
 *
 * The page.
 *
 */

static bool
is_usable(const struct s3d_eyes_page *page)
{
	return __atomic_load_n(&page->magic, __ATOMIC_ACQUIRE) == S3D_EYES_PAGE_MAGIC &&
	       page->version == S3D_EYES_PAGE_VERSION;
}

static void
unmap_page(struct mapped_page *mp)
{
	if (mp->page != NULL) {
		munmap((void *)mp->page, sizeof(*mp->page));
	}
	U_ZERO(mp);
}

static bool
map_page(const char *path, struct mapped_page *out_mp)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}

	struct stat st;
	void *ptr = MAP_FAILED;
	if (fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(struct s3d_eyes_page)) {
		ptr = mmap(NULL, sizeof(struct s3d_eyes_page), PROT_READ, MAP_SHARED, fd, 0);
	}
	close(fd);

	if (ptr == MAP_FAILED) {
		return false;
	}

	*out_mp = (struct mapped_page){.page = ptr, .dev = st.st_dev, .ino = st.st_ino};
	if (!is_usable(out_mp->page)) {
		unmap_page(out_mp);
		return false;
	}

	return true;
}

//! A new writer may have put a new file in the place of the one we have mapped.
static bool
is_replaced(const char *path, const struct mapped_page *mp)
{
	struct stat st;
	return stat(path, &st) != 0 || st.st_dev != mp->dev || st.st_ino != mp->ino;
}

//! False if the writer was inside, in that case wait for the wake up that follows.
static bool
read_page(const struct s3d_eyes_page *page, struct s3d_eyes_page *out_copy, uint32_t *out_sequence)
{
	*out_sequence = __atomic_load_n(&page->sequence, __ATOMIC_ACQUIRE);
	if ((*out_sequence & 1) != 0) {
		return false;
	}

	memcpy(out_copy, page, sizeof(*out_copy));
	__atomic_thread_fence(__ATOMIC_ACQUIRE);

	return __atomic_load_n(&page->sequence, __ATOMIC_RELAXED) == *out_sequence;
}

static void
wait_for_page(const struct s3d_eyes_page *page, uint32_t sequence)
{
	const struct timespec timeout = {.tv_sec = 0, .tv_nsec = WAIT_NS};
	syscall(SYS_futex, &page->sequence, FUTEX_WAIT, sequence, &timeout, NULL, 0);
}

static bool
is_finite(const float v[3])
{
	return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}


/*
 *
 * The thread.
 *
 */

static void
push_sample_locked(struct eyes_page_source *src, const struct s3d_eyes_page *page)
{
	const struct s3d_eyes eyes = {
	    .left = {page->left[0], page->left[1], page->left[2]},
	    .right = {page->right[0], page->right[1], page->right[2]},
	    .time_ns = page->target_ns,
	    .tracked = (page->flags & S3D_EYES_PAGE_TRACKING) != 0,
	};

	src->arrived_ns = os_monotonic_get_ns();

	if (src->stale) {
		src->stale = false;
		U_ZERO(&src->history);
	}

	s3d_eye_history_push(&src->history, &eyes);
}

static void
set_connected(struct eyes_page_source *src, const struct s3d_eyes_page *page)
{
	const bool connected = page != NULL;

	os_thread_helper_lock(&src->oth);
	const bool changed = src->connected != connected;
	src->connected = connected;
	src->stale |= changed;
	os_thread_helper_unlock(&src->oth);

	if (!changed) {
		return;
	}
	if (connected) {
		PAGE_INFO(src, "Eyes from '%s': %.*s", src->path, (int)sizeof(page->source), page->source);
	} else {
		PAGE_WARN(src, "Eyes from '%s' are gone, the viewer stays where they were last seen", src->path);
	}
}

static void *
follow_page(void *ptr)
{
	struct eyes_page_source *src = (struct eyes_page_source *)ptr;
	struct mapped_page mp = {0};
	uint32_t pushed = 1; // No complete sample has an odd sequence.

	os_thread_name_self("Screen3D eyes");

	os_thread_helper_lock(&src->oth);
	while (os_thread_helper_is_running_locked(&src->oth)) {
		os_thread_helper_unlock(&src->oth);

		if (mp.page != NULL && !is_usable(mp.page)) {
			unmap_page(&mp);
		}
		if (mp.page == NULL && map_page(src->path, &mp)) {
			pushed = 1;
		}
		set_connected(src, mp.page);

		if (mp.page == NULL) {
			os_nanosleep(WAIT_NS);
			os_thread_helper_lock(&src->oth);
			continue;
		}

		struct s3d_eyes_page page;
		uint32_t sequence = 0;
		if (read_page(mp.page, &page, &sequence) && sequence != pushed && sequence != 0) {
			pushed = sequence;
			if (is_finite(page.left) && is_finite(page.right)) {
				os_thread_helper_lock(&src->oth);
				push_sample_locked(src, &page);
				os_thread_helper_unlock(&src->oth);
			}
		} else {
			const int64_t before_ns = os_monotonic_get_ns();
			wait_for_page(mp.page, sequence);

			// Woke up without a sample: is the file that we have mapped still the one with that name?
			if (os_monotonic_get_ns() - before_ns >= WAIT_NS && is_replaced(src->path, &mp)) {
				unmap_page(&mp);
			}
		}

		os_thread_helper_lock(&src->oth);
	}
	os_thread_helper_unlock(&src->oth);

	unmap_page(&mp);

	return NULL;
}


/*
 *
 * Member functions.
 *
 */

static bool
eyes_page_get_eyes(struct s3d_eye_source *source, int64_t at_time_ns, struct s3d_eyes *out_eyes)
{
	struct eyes_page_source *src = (struct eyes_page_source *)source;
	int64_t beyond_ns = 0;

	os_thread_helper_lock(&src->oth);

	const bool ret = s3d_eye_history_get(&src->history, at_time_ns, out_eyes, &beyond_ns);
	if (!src->connected || os_monotonic_get_ns() - src->arrived_ns > SILENT_NS) {
		out_eyes->tracked = false;
	}

	const bool beyond = ret && out_eyes->tracked && beyond_ns > 0;
	const bool say_short = beyond && beyond_ns > U_TIME_1MS_IN_NS && !src->said_short;
	src->said_short |= say_short;

	os_thread_helper_unlock(&src->oth);

	if (say_short) {
		PAGE_WARN(
		    src,
		    "A picture is for %.1f ms after the tracker's newest prediction. For such pictures the eyes go on "
		    "as they moved, for at most %.0f ms.",
		    time_ns_to_ms_f(beyond_ns), time_ns_to_ms_f(S3D_EYE_HISTORY_MAX_AHEAD_NS));
	}
	if (beyond) {
		// The tests read this.
		PAGE_DEBUG(src, "Eyes at %" PRId64 " are %" PRId64 " ns beyond the newest", at_time_ns, beyond_ns);
	}

	return ret;
}

static void
eyes_page_destroy(struct s3d_eye_source *source)
{
	struct eyes_page_source *src = (struct eyes_page_source *)source;

	os_thread_helper_destroy(&src->oth);

	free(src);
}


/*
 *
 * 'Exported' functions.
 *
 */

struct s3d_eye_source *
s3d_eye_source_page_create(const char *path, enum u_logging_level log_level)
{
	struct eyes_page_source *src = U_TYPED_CALLOC(struct eyes_page_source);
	src->base.get_eyes = eyes_page_get_eyes;
	src->base.destroy = eyes_page_destroy;
	src->log_level = log_level;

	if (path != NULL) {
		snprintf(src->path, sizeof(src->path), "%s", path);
	} else if (u_file_get_path_in_runtime_dir(S3D_EYES_PAGE_FILE_NAME, src->path, sizeof(src->path)) <= 0) {
		U_LOG_E("No runtime directory to look for '%s' in", S3D_EYES_PAGE_FILE_NAME);
		free(src);
		return NULL;
	}

	if (os_thread_helper_init(&src->oth) != 0) {
		U_LOG_E("Failed to init threading");
		free(src);
		return NULL;
	}
	if (os_thread_helper_start(&src->oth, follow_page, src) != 0) {
		U_LOG_E("Failed to start the thread");
		os_thread_helper_destroy(&src->oth);
		free(src);
		return NULL;
	}

	return &src->base;
}
