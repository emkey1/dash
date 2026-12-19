/*
 * aok_heap.h -- what dash leaves on its thread, and taking it back, for dash
 * compiled as a native program in AOK-Workstation. The whole story is in
 * aok_heap.c.
 */
#ifndef AOK_HEAP_H
#define AOK_HEAP_H

#include <stddef.h>

/* memalloc.c's allocator calls these for every block it hands out or takes
 * back, so this thread's shell knows what it owns. */
void aok_heap_add(void *p);
int aok_heap_del(void *p);		/* 1 when p was this thread's */

/* While above zero, blocks are made untracked: aok_fork.c's handoff to a
 * re-launched child, which the CHILD frees on its own thread, and which must
 * not be freed here as well when this shell's heap is taken back. */
extern __thread int aok_heap_untracked;

/* Called by kernel/dash_glue.c as a dash starts on a thread. The first dash on
 * a thread records how dash's globals start out (they are pristine on a fresh
 * thread); a later dash on the same thread -- the task exec'd in place and
 * dash runs on it again -- frees what the earlier one left behind and puts
 * every global back the way it started. */
void aok_dash_thread_start(void);

/* tools/dash-tls-reset.py's generated half, in aok_tls_reset.c: every
 * thread-local of dash's copied to (save) or from (restore) one shared
 * snapshot. */
void aok_tls_snapshot_all(int restore);

#endif
