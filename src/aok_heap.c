/*
 * aok_heap.c -- what a dash leaves on its thread, and taking it back.
 *
 * WHY. A native program is a C function on a guest task's host thread
 * (kernel/native.c). When dash exec's -- the `exec` builtin, or the last
 * command of `sh -c '...'` -- AOK replaces the task's image in place, keeping
 * its pid as Linux does (native_exec_in_place, kernel/native.h). dash's C stack
 * is abandoned there, never unwound, and the THREAD carries on as whatever the
 * exec loaded. Two things of dash's are left on it:
 *
 *   - its heap: every block memalloc.c's allocator handed out. Nothing frees
 *     them, because nothing returns to the code that would.
 *
 *   - its globals, which tools/dash-tls-rewrite.py made thread-locals so two
 *     dashes on two tasks are two separate shells. On ONE thread they are one
 *     shell: a dash exec'd later on the same task (`exec sh -c ...`, a wrapper
 *     script exec'ing another script) would start with the first one's
 *     variables, functions, traps and parser state.
 *
 * So the allocator records what it hands out, per thread, and the next dash
 * on the thread frees it all and puts the globals back from a snapshot the
 * first dash on any thread took of them before it touched one. When no dash
 * comes, the thread's end frees the heap (the key's destructor).
 *
 * A pointer set rather than a header on each block: dash frees blocks that
 * libc made (getcwd(0, 0) in cd.c) with the same ckfree as its own, and a
 * block with no header must not be read as having one. A pointer not in the
 * set is simply freed.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "aok_heap.h"

__thread int aok_heap_untracked;

/* Open addressing; a slot is empty (NULL), deleted (TOMB) or a block. */
#define TOMB ((void *) 1)

struct aok_heap {
	void **slot;
	size_t cap;		/* a power of two, or 0 */
	size_t used;		/* blocks plus tombstones */
	size_t live;
};

static __thread struct aok_heap *aok_heap_mine;
static pthread_key_t aok_heap_key;
static pthread_once_t aok_heap_key_once = PTHREAD_ONCE_INIT;

static void aok_heap_release(struct aok_heap *h);

static void
aok_heap_destroy(void *arg)
{
	struct aok_heap *h = arg;

	aok_heap_release(h);
	free(h->slot);
	free(h);
}

static void
aok_heap_make_key(void)
{
	pthread_key_create(&aok_heap_key, aok_heap_destroy);
}

static size_t
aok_heap_hash(const void *p, size_t cap)
{
	uint64_t x = (uint64_t) (uintptr_t) p >> 4;

	x *= 0x9e3779b97f4a7c15ull;
	return (size_t) (x >> 32) & (cap - 1);
}

/* Room for one more, rehashing without the tombstones when needed. Returns 0
 * when the host has no memory for the set; the block then goes untracked,
 * which costs a leak and nothing else. */
static int
aok_heap_room(struct aok_heap *h)
{
	void **old;
	size_t oldcap, cap, i;

	if (h->cap && (h->used + 1) * 2 <= h->cap)
		return 1;
	/* Half full at most once rebuilt, counting only live blocks. */
	cap = h->cap ? h->cap : 64;
	while ((h->live + 1) * 4 > cap)
		cap *= 2;
	old = h->slot;
	oldcap = h->cap;
	h->slot = calloc(cap, sizeof(*h->slot));
	if (!h->slot) {
		h->slot = old;
		return 0;
	}
	h->cap = cap;
	h->used = h->live = 0;
	for (i = 0; i < oldcap; i++) {
		void *p = old[i];
		size_t j;

		if (!p || p == TOMB)
			continue;
		for (j = aok_heap_hash(p, cap); h->slot[j]; j = (j + 1) & (cap - 1))
			;
		h->slot[j] = p;
		h->used++;
		h->live++;
	}
	free(old);
	return 1;
}

void
aok_heap_add(void *p)
{
	struct aok_heap *h = aok_heap_mine;
	size_t j;

	if (!p || aok_heap_untracked)
		return;
	if (!h) {
		pthread_once(&aok_heap_key_once, aok_heap_make_key);
		h = calloc(1, sizeof(*h));
		if (!h)
			return;
		aok_heap_mine = h;
		pthread_setspecific(aok_heap_key, h);
	}
	if (!aok_heap_room(h))
		return;
	for (j = aok_heap_hash(p, h->cap); h->slot[j] && h->slot[j] != TOMB;
	     j = (j + 1) & (h->cap - 1))
		;
	if (!h->slot[j])
		h->used++;
	h->slot[j] = p;
	h->live++;
}

int
aok_heap_del(void *p)
{
	struct aok_heap *h = aok_heap_mine;
	size_t j;

	if (!p || !h || !h->cap)
		return 0;
	for (j = aok_heap_hash(p, h->cap); h->slot[j]; j = (j + 1) & (h->cap - 1)) {
		if (h->slot[j] == p) {
			h->slot[j] = TOMB;
			h->live--;
			return 1;
		}
	}
	return 0;
}

/* Every block this thread's dash still owns, freed; the set kept, empty. */
static void
aok_heap_release(struct aok_heap *h)
{
	size_t i;

	if (!h)
		return;
	for (i = 0; i < h->cap; i++) {
		if (h->slot[i] && h->slot[i] != TOMB)
			free(h->slot[i]);
		h->slot[i] = NULL;
	}
	h->used = h->live = 0;
}

/* The snapshot is taken once, by whichever dash first starts on a fresh
 * thread, and only ever read after that. */
static pthread_once_t aok_tls_once = PTHREAD_ONCE_INIT;
static __thread int aok_dash_has_run;

static void
aok_tls_save(void)
{
	aok_tls_snapshot_all(0);
}

void
aok_dash_thread_start(void)
{
	if (!aok_dash_has_run) {
		/* This thread's globals are as the program image has them. */
		aok_dash_has_run = 1;
		pthread_once(&aok_tls_once, aok_tls_save);
		return;
	}
	/* An earlier dash on this thread exec'd in place: its heap and its
	 * globals are still here. The heap first, while nothing points into
	 * it from anywhere that matters -- the globals that do are about to
	 * be overwritten. */
	aok_heap_release(aok_heap_mine);
	aok_tls_snapshot_all(1);
	aok_heap_untracked = 0;
	aok_dash_has_run = 1;
}
