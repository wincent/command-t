/**
 * SPDX-FileCopyrightText: Copyright 2016-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

/**
 * @file
 *
 * A fixed size min-heap, originally generic, but now specialized for maximium
 * performance in Command-T in three ways:
 *
 * 1. It's specifically hard-coded to store `heap_entry_t` values inline so
 *    heap sifts read scores without chasing pointers into `haystack_t` or
 *    `scanner->candidates`.
 * 2. Comparisons are done using hard-coded (and inlined)
 *    `commandt_cmp_score()`, avoiding indirection via a function pointer.
 * 3. When the heap is full, we rely on the caller to do a comparison and
 *    replace the worst entry (the root) in place with a cheap
 *    `heap_replace_top()` shortcut.
 */

#ifndef HEAP_H
#define HEAP_H

#include "str.h" /* for str_t */

// Define short names for convenience, but all external symbols need prefixes.
#define heap_destroy commandt_heap_destroy
#define heap_free commandt_heap_free
#define heap_init commandt_heap_init
#define heap_insert commandt_heap_insert
#define heap_new commandt_heap_new
#define heap_replace_top commandt_heap_replace_top

typedef struct {
    float score;
    str_t *candidate;
} heap_entry_t;

typedef struct {
    unsigned count;
    unsigned capacity;
    heap_entry_t *entries;
} heap_t;

#define HEAP_PEEK(heap) ((heap)->entries[0])

/**
 * Releases the entries buffer owned by `heap` without freeing `heap` itself.
 */
void heap_destroy(heap_t *heap);

/**
 * Frees a previously created heap.
 */
void heap_free(heap_t *heap);

/**
 * Initializes `heap` in place with storage for `capacity` entries.
 */
void heap_init(heap_t *heap, unsigned capacity);

/**
 * Inserts `value` into `heap`.
 */
void heap_insert(heap_t *heap, heap_entry_t value);

/**
 * Returns a new heap.
 */
heap_t *heap_new(unsigned capacity);

/**
 * Replaces the root (worst entry) of `heap` with `value` and restores the heap
 * property.
 *
 * **NOTE:** The caller must have determined that `value` sorts before the
 * current root, allowing us to avoid an expensive insert-then-extract.
 */
void heap_replace_top(heap_t *heap, heap_entry_t value);

#endif
