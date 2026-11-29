/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Rafal Rabczuk
 *
 * Pure arithmetic shared by the driver and its unit tests.
 *
 * Nothing here touches an MSR, the softc or any kernel facility, which is
 * the point: the fiddly parts of RAPL are the encodings, and encodings can
 * be got wrong silently.  Keeping them in a file that compiles in userland
 * means they can be checked against known values instead of against a
 * machine that happens to be on the desk.
 */

#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdint.h>
#include <errno.h>
#endif

#ifndef UINT32_MAX
#define	UINT32_MAX	0xffffffffU
#endif

#include "intel_rapl.h"

/*
 * Time window conversions.
 *
 * The hardware stores the averaging interval as a mantissa/exponent pair:
 *
 *	window = 2^Y * (1 + Z/4) * time_unit
 *
 * Both directions are pure arithmetic on the raw field, taking the time unit
 * shift as a parameter rather than reading the softc, so they can be unit
 * tested outside the kernel.
 *
 * Each direction exists in seconds and in milliseconds.  Seconds are enough
 * for PL1, which is averaged over tens of seconds, but PL2 windows are
 * commonly a few milliseconds and floor to zero when expressed in seconds.
 */

/*
 * Raw field -> window length in quarter ticks; Y must be below 31.
 *
 * Quarters, because 2^Y * (1 + Z/4) is not a whole number of ticks for
 * Y below 2 - which is where the millisecond-scale windows live - and 64
 * bits, because 2^30 * 7 does not fit in 32.
 */
#define	RAPL_QTICK_SHIFT	2

static uint64_t
rapl_window_qticks(uint32_t y, uint32_t z)
{
	return ((1ULL << y) * (4 + z));
}

/* Split the 7-bit field into Y and Z; false when Y would overflow. */
static int
rapl_window_split(uint32_t field, uint32_t *y, uint32_t *z)
{
	*y = field & PKG_LIMIT_TIME_Y_MASK;
	*z = (field >> (PKG_LIMIT_TIME_Z_SHIFT - PKG_LIMIT_TIME_Y_SHIFT)) &
	    PKG_LIMIT_TIME_Z_MASK;
	return (*y < 31);
}

uint32_t
rapl_window_decode(uint32_t field, uint32_t time_shift)
{
	uint32_t y, z;

	if (!rapl_window_split(field, &y, &z))
		return (RAPL_MAX_WINDOW_SEC);

	return ((uint32_t)(rapl_window_qticks(y, z) >>
	    (time_shift + RAPL_QTICK_SHIFT)));
}

uint32_t
rapl_window_decode_ms(uint32_t field, uint32_t time_shift)
{
	uint32_t y, z;
	uint64_t ms;

	if (!rapl_window_split(field, &y, &z))
		return (RAPL_MAX_WINDOW_MS);

	/* round to nearest: 2.44 ms should not read back as 2 */
	time_shift += RAPL_QTICK_SHIFT;
	ms = (rapl_window_qticks(y, z) * 1000 + (1ULL << (time_shift - 1))) >>
	    time_shift;
	return (ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms);
}

/*
 * Find the field whose window is nearest to the target, given in quarter
 * ticks.
 *
 * Search rather than solve.  The representable values are sparse and
 * unevenly spaced, so picking the nearest one outright is simpler and less
 * error-prone than inverting the formula and rounding.
 */
static uint32_t
rapl_window_nearest(uint64_t target)
{
	uint32_t y, z, best_y, best_z;
	uint64_t cand, err, best_err = ~0ULL;

	best_y = 0;
	best_z = 0;
	for (y = 0; y < 31; y++) {
		for (z = 0; z < 4; z++) {
			cand = rapl_window_qticks(y, z);
			err = (cand > target) ? cand - target : target - cand;
			if (err < best_err) {
				best_err = err;
				best_y = y;
				best_z = z;
			}
		}
	}

	return ((best_y & PKG_LIMIT_TIME_Y_MASK) |
	    ((best_z & PKG_LIMIT_TIME_Z_MASK) <<
	    (PKG_LIMIT_TIME_Z_SHIFT - PKG_LIMIT_TIME_Y_SHIFT)));
}

uint32_t
rapl_window_encode(uint32_t seconds, uint32_t time_shift)
{
	if (seconds == 0)
		seconds = 1;
	if (seconds > RAPL_MAX_WINDOW_SEC)
		seconds = RAPL_MAX_WINDOW_SEC;

	return (rapl_window_nearest((uint64_t)seconds <<
	    (time_shift + RAPL_QTICK_SHIFT)));
}

uint32_t
rapl_window_encode_ms(uint32_t ms, uint32_t time_shift)
{
	if (ms > RAPL_MAX_WINDOW_MS)
		ms = RAPL_MAX_WINDOW_MS;

	/*
	 * No floor here, unlike the seconds variant: the search cannot return
	 * anything shorter than one tick, which is the shortest window the
	 * hardware can express.
	 */
	return (rapl_window_nearest((((uint64_t)ms <<
	    (time_shift + RAPL_QTICK_SHIFT)) + 500) / 1000));
}

/*
 * Is this limit acceptable given the configured bounds?
 *
 * Split out from the MSR path so the policy can be tested on its own.
 */
int
rapl_check_bounds(uint32_t watts, uint32_t min_allowed, uint32_t max_allowed)
{
	if (watts < min_allowed)
		return (EINVAL);
	if (max_allowed != 0 && watts > max_allowed)
		return (EINVAL);
	return (0);
}

