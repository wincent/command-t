/**
 * SPDX-FileCopyrightText: Copyright 2016-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "heap.h"

#include <stddef.h> /* for size_t */
#include <stdlib.h> /* for free(), NULL */

#include "compare.h" /* for commandt_cmp_score() */
#include "xmalloc.h" /* for xmalloc() */

_Static_assert(sizeof(heap_entry_t) == 16, "Keep heap entries compact at 16 bytes");

#define HEAP_PARENT(index) ((index - 1) / 2)
#define HEAP_LEFT(index) (2 * index + 1)
#define HEAP_RIGHT(index) (2 * index + 2)

// Forward declarations.
static int heap_compare(heap_t *heap, unsigned a_idx, unsigned b_idx);
static void heap_heapify(heap_t *heap, unsigned idx);
static int heap_property(heap_t *heap, unsigned parent_idx, unsigned child_idx);
static void heap_swap(heap_t *heap, unsigned a, unsigned b);

void heap_init(heap_t *heap, unsigned capacity) {
    heap->capacity = capacity;
    heap->count = 0;
    heap->entries = xmalloc((size_t)capacity * sizeof(heap_entry_t));
}

void heap_destroy(heap_t *heap) {
    free(heap->entries);
    heap->entries = NULL;
    heap->count = 0;
    heap->capacity = 0;
}

heap_t *heap_new(unsigned capacity) {
    heap_t *heap = xmalloc(sizeof(heap_t));
    heap_init(heap, capacity);
    return heap;
}

void heap_free(heap_t *heap) {
    if (!heap) {
        return;
    }
    heap_destroy(heap);
    free(heap);
}

void heap_replace_top(heap_t *heap, heap_entry_t value) {
    // Overwrite the root (current worst) and sift it down into place.
    heap->entries[0] = value;
    heap_heapify(heap, 0);
}

void heap_insert(heap_t *heap, heap_entry_t value) {
    unsigned idx, parent_idx;

    // If at capacity, ignore.
    if (heap->count == heap->capacity) {
        return;
    }

    // Insert into first empty slot.
    idx = heap->count;
    heap->entries[idx] = value;
    heap->count++;

    // Bubble upwards until heap property is restored.
    parent_idx = HEAP_PARENT(idx);
    while (idx && !heap_property(heap, parent_idx, idx)) {
        heap_swap(heap, idx, parent_idx);
        idx = parent_idx;
        parent_idx = HEAP_PARENT(idx);
    }
}

/**
 * Compare values at indices `a_idx` and `b_idx`.
 *
 * Hard-coded to use (inlined) `commandt_cmp_score()` for speed.
 */
static int heap_compare(heap_t *heap, unsigned a_idx, unsigned b_idx) {
    return commandt_cmp_score(&heap->entries[a_idx], &heap->entries[b_idx]);
}

/**
 * Restores the heap property starting at `idx`.
 */
static void heap_heapify(heap_t *heap, unsigned idx) {
    unsigned left_idx = HEAP_LEFT(idx);
    unsigned right_idx = HEAP_RIGHT(idx);
    unsigned smallest_idx = right_idx < heap->count
        ? (heap_compare(heap, left_idx, right_idx) > 0 ? left_idx : right_idx)
        : left_idx < heap->count ? left_idx
                                 : idx;

    if (smallest_idx != idx && !heap_property(heap, idx, smallest_idx)) {
        // Swap with smallest_idx child.
        heap_swap(heap, idx, smallest_idx);
        heap_heapify(heap, smallest_idx);
    }
}

/**
 * Returns 1 if the heap property holds (ie. parent < child).
 */
static int heap_property(heap_t *heap, unsigned parent_idx, unsigned child_idx) {
    return heap_compare(heap, parent_idx, child_idx) > 0;
}

/**
 * Swaps the values at indexes `a` and `b` within `heap`.
 */
static void heap_swap(heap_t *heap, unsigned a, unsigned b) {
    heap_entry_t tmp = heap->entries[a];
    heap->entries[a] = heap->entries[b];
    heap->entries[b] = tmp;
}
