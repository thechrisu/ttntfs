/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 TechTag GmbH */
/*
 * Memory for the user-space port: kmalloc family, page allocation,
 * kmem_cache with constructors, and vmap (linux/slab.h, linux/pagemap.h).
 *
 * Pages returned by alloc_page() are standalone folios allocated by the
 * page cache itself (folio_alloc_standalone: PAGE_SIZE-aligned data,
 * initialised lock, refcount 1, counted in its live-folio total) so
 * put_page()/folio_put() from platform/pagecache free them, as compress.c
 * does.
 *
 * vmap() cannot alias memory in user space (a folio is 4 KiB, the host page
 * 16 KiB), so it returns a contiguous copy. vunmap() of a writable mapping
 * copies the buffer back into the pages. Callers that need the pages'
 * contents while still mapped must read the mapped buffer (compress.c's
 * write path was ported to do exactly that).
 */
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#else
/* Linux: malloc_size() is macOS-only; glibc's equivalent is
 * malloc_usable_size() in <malloc.h>. */
#include <malloc.h>
#define malloc_size(p) malloc_usable_size((void *)(p))
#endif
#include <pthread.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/mm_types.h>
#include <linux/pagemap.h>

/* ------------------------------------------------------------------ */
/* kmalloc                                                             */

/* Launder a pointer past the compiler's object-size tracking.
 * glibc's malloc_usable_size() says the bytes in [size, usable)
 * are usable, but the compiler's object-size model only knows the
 * requested size, so a write into the slack looks like an overflow
 * to both checkers that use it: _FORTIFY_SOURCE=3's __memset_chk
 * (Ubuntu gcc's default at -O1+) and UBSan's object-size check
 * (part of -fsanitize=undefined). Routing the pointer through a
 * noinline function makes its size unknown to both, which is
 * correct here: the write stays inside the usable size. */
static noinline void *opaque_ptr(void *p)
{
	return p;
}

/* Zero [size, usable) of an allocation. This must NOT go through
 * memset(): under _FORTIFY_SOURCE=3 the fortified memset knows the
 * allocation is only `size` bytes and aborts on the write past it,
 * so any -O1+ gcc build aborted on the first kmalloc. A volatile
 * byte loop is not a fortified call and is never folded back into a
 * memset, and the pointer is laundered through opaque_ptr() so
 * UBSan's object-size check cannot see the store is past the
 * requested size either. */
static void zero_slack(void *p, size_t size, size_t usable)
{
	volatile unsigned char *s =
		(volatile unsigned char *)opaque_ptr((char *)p + size);
	size_t n = usable - size;

	while (n--)
		*s++ = 0;
}

void *platform_malloc(size_t size, gfp_t gfp)
{
	void *p = malloc(size ? size : 1);
	if (p && (gfp & __GFP_ZERO))
		memset(p, 0, size);
	/* Zero the slack between the requested size and the allocator's
	 * usable size. On macOS malloc_size() == requested size, so this
	 * is a no-op. On Linux glibc malloc_usable_size() rounds a 16-byte
	 * request up to 24, and krealloc() below uses the usable size as
	 * the old size: without this, bytes 16..23 would keep heap garbage
	 * and a __GFP_ZERO krealloc would leave them unzeroed, failing
	 * test_bdev's krealloc check (and, in real use, leaking stale
	 * bytes into a supposedly zeroed tail). */
	if (p && size) {
		size_t usable = malloc_size(p);
		if (usable > size)
			zero_slack(p, size, usable);
	}
	return p;
}

void platform_free(const void *p)
{
	free((void *)p);
}

void *krealloc(const void *p, size_t new_size, gfp_t gfp)
{
	size_t old_size = p ? malloc_size(p) : 0;
	void *n;

	if (!new_size) {
		free((void *)p);
		return NULL;
	}
	n = realloc((void *)p, new_size);
	if (n && (gfp & __GFP_ZERO) && new_size > old_size)
		memset((char *)n + old_size, 0, new_size - old_size);
	/* Zero the new allocation's slack too, for the same reason as in
	 * platform_malloc(): the next krealloc must not see stale bytes
	 * between the requested size and the usable size. Same fortify
	 * rule as there: zero_slack(), not memset(). */
	if (n && new_size) {
		size_t usable = malloc_size(n);
		if (usable > new_size)
			zero_slack(n, new_size, usable);
	}
	return n;
}

char *kstrdup(const char *s, gfp_t gfp)
{
	size_t len;
	char *p;

	if (!s)
		return NULL;
	len = strlen(s) + 1;
	p = platform_malloc(len, gfp);
	if (p)
		memcpy(p, s, len);
	return p;
}

char *kstrndup(const char *s, size_t max, gfp_t gfp)
{
	size_t len;
	char *p;

	if (!s)
		return NULL;
	len = strnlen(s, max);
	p = platform_malloc(len + 1, gfp);
	if (p) {
		memcpy(p, s, len);
		p[len] = '\0';
	}
	return p;
}

/* ------------------------------------------------------------------ */
/* Page-aligned allocations                                            */

static void *page_aligned_alloc(size_t size, gfp_t gfp)
{
	void *p = NULL;
	if (posix_memalign(&p, PAGE_SIZE, size) != 0)
		return NULL;
	if (gfp & __GFP_ZERO)
		memset(p, 0, size);
	return p;
}

unsigned long __get_free_pages(gfp_t gfp, unsigned int order)
{
	return (unsigned long)page_aligned_alloc(PAGE_SIZE << order, gfp);
}

unsigned long __get_free_page(gfp_t gfp)
{
	return __get_free_pages(gfp, 0);
}

void free_pages(unsigned long addr, unsigned int order)
{
	(void)order;
	free((void *)addr);
}

void free_page(unsigned long addr)
{
	free((void *)addr);
}

struct page *alloc_page(gfp_t gfp)
{
	/* Allocated by the page cache so its live-folio accounting (which
	 * folio_put() decrements on free) stays balanced. */
	return (struct page *)folio_alloc_standalone(gfp);
}

void __free_page(struct page *page)
{
	if (page)
		folio_put(page_folio(page));
}

/* ------------------------------------------------------------------ */
/* kmem_cache                                                          */

struct kmem_cache {
	char name[40];
	unsigned int size;
	unsigned int align;
	unsigned int flags;
	void (*ctor)(void *);
};

struct kmem_cache *kmem_cache_create(const char *name, unsigned int size, unsigned int align,
				     unsigned int flags, void (*ctor)(void *))
{
	struct kmem_cache *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	if (name)
		strlcpy(s->name, name, sizeof(s->name));
	s->size = size ? size : 1;
	if (flags & SLAB_HWCACHE_ALIGN && align < 64)
		align = 64;
	if (align < sizeof(void *))
		align = sizeof(void *);
	s->align = align;
	s->flags = flags;
	s->ctor = ctor;
	return s;
}

void kmem_cache_destroy(struct kmem_cache *s)
{
	free(s);
}

void *kmem_cache_alloc(struct kmem_cache *s, gfp_t gfp)
{
	void *p = NULL;

	if (!s)
		return NULL;
	if (s->align > 16) {
		if (posix_memalign(&p, s->align, round_up((size_t)s->size, s->align)) != 0)
			return NULL;
	} else {
		p = malloc(s->size);
		if (!p)
			return NULL;
	}
	/* Kernel semantics: a constructor initialises the object; zeroing
	 * on top of it would undo that, so __GFP_ZERO applies only without. */
	if (s->ctor)
		s->ctor(p);
	else if (gfp & __GFP_ZERO)
		memset(p, 0, s->size);
	return p;
}

void kmem_cache_free(struct kmem_cache *s, void *p)
{
	(void)s;
	free(p);
}

/* ------------------------------------------------------------------ */
/* vmap                                                                */

struct vmap_region {
	struct list_head link;
	void *buf;
	unsigned int count;
	int prot;
	struct page *pages[];
};

static LIST_HEAD(vmap_regions);
static pthread_mutex_t vmap_lock = PTHREAD_MUTEX_INITIALIZER;

void *vmap(struct page **pages, unsigned int count, unsigned long flags, int prot)
{
	struct vmap_region *r;
	unsigned int i;

	(void)flags;
	if (!count)
		return NULL;
	r = malloc(sizeof(*r) + (size_t)count * sizeof(struct page *));
	if (!r)
		return NULL;
	r->buf = page_aligned_alloc((size_t)count * PAGE_SIZE, 0);
	if (!r->buf) {
		free(r);
		return NULL;
	}
	r->count = count;
	r->prot = prot;
	for (i = 0; i < count; i++) {
		r->pages[i] = pages[i];
		if (pages[i])
			memcpy((char *)r->buf + (size_t)i * PAGE_SIZE, page_address(pages[i]), PAGE_SIZE);
		else
			memset((char *)r->buf + (size_t)i * PAGE_SIZE, 0, PAGE_SIZE);
	}
	pthread_mutex_lock(&vmap_lock);
	list_add(&r->link, &vmap_regions);
	pthread_mutex_unlock(&vmap_lock);
	return r->buf;
}

void vunmap(const void *addr)
{
	struct vmap_region *r, *found = NULL;
	unsigned int i;

	if (!addr)
		return;
	pthread_mutex_lock(&vmap_lock);
	list_for_each_entry(r, &vmap_regions, link) {
		if (r->buf == addr) {
			found = r;
			list_del(&r->link);
			break;
		}
	}
	pthread_mutex_unlock(&vmap_lock);
	if (!found) {
		WARN_ON(1);
		return;
	}
	if (found->prot != PAGE_KERNEL_RO)
		for (i = 0; i < found->count; i++)
			if (found->pages[i])
				memcpy(page_address(found->pages[i]),
				       (char *)found->buf + (size_t)i * PAGE_SIZE, PAGE_SIZE);
	free(found->buf);
	free(found);
}
