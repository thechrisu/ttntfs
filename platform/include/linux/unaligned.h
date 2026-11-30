/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Fork shim for <linux/unaligned.h>.
 *
 * Upstream's unaligned.h defines get/put_unaligned_le16/32/64(); in the
 * fork those live in <asm/byteorder.h>, so this header is only the
 * include-path spelling that ported kernel code asks for. Added for the
 * WOF lib/ decompressors (round 43, docs/WOF-DESIGN.md §4 step 1).
 */
#ifndef _LINUX_UNALIGNED_H
#define _LINUX_UNALIGNED_H

#include <asm/byteorder.h>

#endif /* _LINUX_UNALIGNED_H */
