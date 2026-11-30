/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Fork shim for <linux/array_size.h>.
 *
 * Upstream's array_size.h defines ARRAY_SIZE(); in the fork the macro
 * lives in <linux/kernel.h>, so this header is only the include-path
 * spelling that ported kernel code asks for. Added for the WOF lib/
 * decompressors (round 43, docs/WOF-DESIGN.md §4 step 1).
 */
#ifndef _LINUX_ARRAY_SIZE_H
#define _LINUX_ARRAY_SIZE_H

#include <linux/kernel.h>

#endif /* _LINUX_ARRAY_SIZE_H */
