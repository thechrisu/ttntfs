/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Fork shim for <linux/bits.h>.
 *
 * Upstream's bits.h defines BIT() / GENMASK() et al; in the fork those
 * live in <linux/bitops.h>, so this header is only the include-path
 * spelling that ported kernel code asks for. Added for the WOF lib/
 * decompressors (round 43, docs/WOF-DESIGN.md §4 step 1).
 */
#ifndef _LINUX_BITS_H
#define _LINUX_BITS_H

#include <linux/bitops.h>

#endif /* _LINUX_BITS_H */
