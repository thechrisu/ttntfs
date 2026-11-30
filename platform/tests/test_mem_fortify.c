/*
 * test_mem_fortify.c - platform_malloc/krealloc under _FORTIFY_SOURCE.
 *
 * Round 44: platform_malloc's slack zeroing (memset(p + size, 0,
 * usable - size)) aborted under _FORTIFY_SOURCE=3 (Ubuntu gcc's
 * default at -O1+, including -DCMAKE_BUILD_TYPE=RelWithDebInfo):
 * fortify knows the allocation is only `size` bytes, so the write
 * past it is out of bounds. The same pattern in krealloc's slack
 * zeroing aborted too. The fix zeroes the slack with a volatile
 * byte loop (zero_slack() in platform/src/mem.c), which no
 * fortified call sees.
 *
 * The test exists to reproduce the abort: platform/src/mem.c is
 * compiled into this binary with -O2 -D_FORTIFY_SOURCE=3 (see
 * CMakeLists.txt), so a pre-fix mem.c aborts on the first kmalloc
 * here. With the fix, the allocations succeed and the __GFP_ZERO
 * krealloc tail is zero. On macOS there is no glibc fortify, so the
 * binary is the contract check only.
 *
 * The driver TU itself is built with the project's normal flags
 * (-O0, no fortify), so its own memset calls are not fortified.
 */
#include <stdio.h>
#include <string.h>
#include <linux/slab.h>

static int failures, checks;

#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

int main(void)
{
	char *p, *q;

	/* The abort site, pre-fix: a 16-byte request has usable 24, so
	 * the slack write in platform_malloc is 8 bytes past the
	 * fortify-visible object. */
	p = kmalloc(16, GFP_KERNEL);
	CHECK(p != NULL);
	if (!p)
		return 1;
	memset(p, 'x', 16);

	/* krealloc with __GFP_ZERO: the tail past the old request must
	 * be zero, including the slack bytes [16, 24) that only
	 * platform_malloc's slack zeroing can have cleared. */
	q = krealloc(p, 4096, GFP_KERNEL | __GFP_ZERO);
	CHECK(q != NULL);
	if (!q)
		return 1;
	CHECK(q[0] == 'x' && q[15] == 'x');
	CHECK(q[16] == 0);
	CHECK(q[4095] == 0);

	/* A second krealloc round-trip exercises krealloc's own slack
	 * zeroing (the second fixed site): shrink to 32, then grow with
	 * __GFP_ZERO — the bytes past 32 must be zero. */
	p = krealloc(q, 32, GFP_KERNEL);
	CHECK(p != NULL);
	if (!p)
		return 1;
	CHECK(p[0] == 'x' && p[15] == 'x');
	q = krealloc(p, 4096, GFP_KERNEL | __GFP_ZERO);
	CHECK(q != NULL);
	if (!q)
		return 1;
	CHECK(q[32] == 0);
	CHECK(q[4095] == 0);
	kfree(q);

	/* Other sizes with slack: 1 byte (usable 24) and 100 bytes. */
	p = kmalloc(1, GFP_KERNEL);
	CHECK(p != NULL);
	if (p)
		kfree(p);
	p = kmalloc(100, GFP_KERNEL);
	CHECK(p != NULL);
	if (p)
		kfree(p);

	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
