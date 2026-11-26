/**
 * SPDX-FileCopyrightText: Copyright 2010-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

/**
 * @file
 *
 * Heap entry ordering comparators.
 *
 * `static inline` in a header for inlining into hot callers.
 */

#ifndef COMPARE_H
#define COMPARE_H

#include <stddef.h> /* for size_t */
#include <string.h> /* for memcmp() */

#include "heap.h" /* for heap_entry_t */
#include "str.h" /* for str_t */

/**
 * Orders two `str_t` alphabetically by contents, with the shorter string
 * winning ties. Safe for non-NUL-terminated buffers.
 */
static inline int commandt_cmp_str(const str_t *a_str, const str_t *b_str) {
    const char *a_ptr = a_str->contents;
    const char *b_ptr = b_str->contents;
    size_t a_len = a_str->length;
    size_t b_len = b_str->length;
    size_t min_len = a_len < b_len ? a_len : b_len;
    if (min_len > 0) {
        unsigned char a0 = (unsigned char)a_ptr[0];
        unsigned char b0 = (unsigned char)b_ptr[0];
        if (a0 != b0) {
            return (int)a0 - (int)b0;
        }
        if (min_len > 1) {
            int order = memcmp(a_ptr + 1, b_ptr + 1, min_len - 1);
            if (order != 0) {
                return order;
            }
        }
    }
    return a_len < b_len ? -1 : (a_len > b_len ? 1 : 0);
}

/**
 * Orders two `heap_entry_t` alphabetically by candidate contents, with the
 * shorter string winning ties.
 */
static inline int commandt_cmp_alpha(const heap_entry_t *a, const heap_entry_t *b) {
    return commandt_cmp_str(a->candidate, b->candidate);
}

/**
 * Orders two `heap_entry_t` by score, descending, breaking ties alphabetically.
 *
 * Called directly by `heap.c` (the heap's hard-coded comparator) and, via
 * `cmp_score_p()`, by the final `qsort()` in matcher.c.
 */
static inline int commandt_cmp_score(const heap_entry_t *a, const heap_entry_t *b) {
    float a_score = a->score;
    float b_score = b->score;
    if (a_score > b_score) {
        return -1; // `a` should appear before `b`.
    } else if (a_score < b_score) {
        return 1; // `b` should appear before `a`.
    } else {
        return commandt_cmp_alpha(a, b);
    }
}

#endif
