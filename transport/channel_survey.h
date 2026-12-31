/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/* Times are microseconds. Reject empty, stuck and implausible readings.
 * The two counters are read separately over USB, so allow some skew.
 * Bounds also keep the products below UINT_MAX on 32-bit hosts.
 */
static inline int xone_busy_score(unsigned int busy, unsigned int idle,
				 unsigned int elapsed)
{
	unsigned int total;

	if (elapsed < 100000 || elapsed > 500000 ||
	    busy > elapsed + elapsed / 4 || idle > elapsed + elapsed / 4)
		return -1;
	total = busy + idle;
	if (total < elapsed - elapsed / 4 || total > elapsed + elapsed / 4)
		return -1;

	return (busy * 1000U + total / 2) / total;
}

/* Rank by occupied airtime (per mille), then calibrated transmit power. */
static inline int xone_prefer_channel(int score, unsigned int power,
				      int best, unsigned int best_power)
{
	return score >= 0 && (best < 0 || score < best ||
			      (score == best && power > best_power));
}
