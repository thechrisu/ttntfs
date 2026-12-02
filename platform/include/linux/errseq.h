/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 TechTag GmbH */
#ifndef _LINUX_ERRSEQ_H
#define _LINUX_ERRSEQ_H

#include <linux/types.h>
#include <linux/err.h>
#include <linux/log2.h>

/*
 * Error sequences (kernel lib/errseq.c, ported). An errseq_t records
 * errors in one place and lets any number of consumers tell whether a
 * new error arrived since they last looked.
 *
 * Encoding (u32): low ERRSEQ_SHIFT bits hold the error magnitude
 * (MAX_ERRNO = 4095, so ERRSEQ_SHIFT = ilog2(4096) = 12); bit 12 is the
 * SEEN flag (set when the value has been sampled since it was recorded);
 * bits 13..31 are a counter, bumped when a new error overwrites a value
 * that was sampled. The counter is what distinguishes a second -EIO
 * from the first one: without it, cur == since after a repeat of the
 * same error and the second occurrence is invisible.
 *
 * This used to live as stubs in <linux/fs.h> (errseq_check a no-op
 * returning 0; errseq_set sticky-first, storing -err as the whole u32,
 * whose low 12 bits are 0xFFB for -EIO, not 5). F25 replaces them with
 * the kernel semantics.
 *
 * PORT: the kernel uses atomics (READ_ONCE/try_cmpxchg). This port is
 * single-threaded on the errseq paths, so plain loads/stores are used.
 * If the driver ever goes multithreaded, revisit.
 */

/* The low bits are designated for error code (max of MAX_ERRNO). */
#define ERRSEQ_SHIFT		ilog2(MAX_ERRNO + 1)
/* This bit is used as a flag to indicate whether the value has been seen. */
#define ERRSEQ_SEEN		(1 << ERRSEQ_SHIFT)
/* The lowest bit of the counter. */
#define ERRSEQ_CTR_INC		(1 << (ERRSEQ_SHIFT + 1))

/*
 * errseq_set - set an errseq_t for later reporting.
 * Overwrites the error bits and clears SEEN; bumps the counter iff the
 * last value was sampled. Returns @err (the port's historical signature;
 * the kernel's __errseq_set returns the new errseq_t value).
 */
static inline int errseq_set(errseq_t *eseq, int err)
{
	errseq_t old, new;

	if (!err)
		return 0;
	old = *eseq;
	/* Clear out error bits and set new error. */
	new = (old & ~(errseq_t)(MAX_ERRNO | ERRSEQ_SEEN)) | (errseq_t)-err;
	if (old & ERRSEQ_SEEN)
		new += ERRSEQ_CTR_INC;
	*eseq = new;
	return err;
}

/*
 * errseq_sample - grab the current errseq_t value.
 * Marks the stored value SEEN when it is non-zero, and returns the
 * value with SEEN set, so a later errseq_set bumps the counter.
 */
static inline errseq_t errseq_sample(errseq_t *eseq)
{
	errseq_t cur = *eseq;

	if (cur) {
		cur |= ERRSEQ_SEEN;
		*eseq = cur;
	}
	return cur;
}

/*
 * errseq_check - has an error occurred since a particular sample point?
 * Returns the latest error set in the errseq_t, or 0 if it hasn't
 * changed since @since. Does not mark SEEN (use check_and_advance when
 * the observation must make a repeat of the same error visible).
 */
static inline int errseq_check(errseq_t *eseq, errseq_t since)
{
	errseq_t cur = *eseq;

	if (cur == since)
		return 0;
	return -(int)(cur & MAX_ERRNO);
}

/*
 * errseq_check_and_advance - check an errseq_t and advance to the
 * current value. Samples (marking SEEN) so a later errseq_set bumps the
 * counter; on a change, advances *since to the sampled value and returns
 * the latest error, else returns 0.
 */
static inline int errseq_check_and_advance(errseq_t *eseq, errseq_t *since)
{
	errseq_t cur = errseq_sample(eseq);

	if (cur == *since)
		return 0;
	*since = cur;
	return -(int)(cur & MAX_ERRNO);
}

#endif /* _LINUX_ERRSEQ_H */
