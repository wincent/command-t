/**
 * SPDX-FileCopyrightText: Copyright 2010-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef SCORE_H
#define SCORE_H

#include <float.h> /* for FLT_MAX */
#include <stdbool.h> /* for bool */
#include <stddef.h> /* for size_t */
#include <stdint.h> /* for uint32_t */

#include "commandt.h" /* for COMMANDT_EXPORT, haystack_t, matcher_t, score_scratch_t */
#include "str.h" /* for str_t */

#ifdef COMMANDT_TEST
#define COMMANDT_TEST_EXPORT COMMANDT_EXPORT
#else
#define COMMANDT_TEST_EXPORT
#endif

// Needle masks use bits 0..30; bit 31 is reserved for HAYSTACK_BITMASK_COMPUTED
// so that a needle mask never equals UNSET_NEEDLE_BITMASK (UINT32_MAX) and
// candidate masks can record completion without affecting the subset test.
#define UNSET_HAYSTACK_BITMASK UINT32_C(0)
#define UNSET_NEEDLE_BITMASK UINT32_MAX
#define HAYSTACK_BITMASK_COMPUTED (UINT32_C(1) << 31)

static inline bool commandt_haystack_bitmask_computed(uint32_t bitmask) {
    return (bitmask & HAYSTACK_BITMASK_COMPUTED) != 0;
}

// Map a byte into one of 32 lossy buckets. Uppercase and lowercase ASCII
// letters differ by 32 and therefore share a bucket without downcasing.
// Distinct bytes congruent modulo 32 collide, producing harmless false
// positives in the prefilter. Masking the index makes the 32-bit shift defined
// while compiling to the same wrapping scalar shift used by the historical
// scorer.
static inline uint32_t commandt_haystack_char_bit(unsigned char c) {
    unsigned index = ((unsigned)c - (unsigned)'a') & 31u;
    return UINT32_C(1) << index;
}

// No cached score usable for narrowing. Also replaces an old zero when
// pre-score pruning skips a candidate after a query replacement.
// Overwritten by scoring before a candidate enters the results heap.
// FLT_MAX is outside the scoring range and finite, as required by -ffast-math.
#define UNSET_SCORE FLT_MAX

// Inline rightmost-match buffer size in `score_scratch_t` (and on the stack
// when `commandt_score()` is called without a scratch buffer). Covers ordinary
// queries without heap allocation; longer needles fall back to the heap.
#ifndef SCORE_RIGHTMOST_INLINE
#define SCORE_RIGHTMOST_INLINE 128
#endif

/**
 * Reusable per-worker scratch buffers for `commandt_score_with_scratch()`.
 * Allocated lazily and grown on demand so workers avoid both large stack frames
 * and per-candidate heap allocations.
 */
struct score_scratch {
    void *dp_buffer;
    float *scores;
    uint32_t *lists;
    size_t dp_capacity;

    uint32_t *forbidden;
    size_t forbidden_capacity;

    uint32_t *rightmost;
    size_t rightmost_capacity;
    uint32_t rightmost_inline[SCORE_RIGHTMOST_INLINE];
};

void commandt_score_scratch_init(score_scratch_t *scratch);
void commandt_score_scratch_destroy(score_scratch_t *scratch);

/**
 * Scores `haystack` against `matcher`'s normalized needle.
 *
 * Returns 0 for a non-match, or -1 for a hidden candidate excluded by an empty
 * query. With `threshold` set to 0, a positive return value proves a complete
 * match. It is either the exact score or a lower bound from the work-cap
 * fallback; disabling threshold pruning does not disable the work cap.
 *
 * A positive `threshold` is the minimum score needed to enter the full results
 * heap. If the candidate cannot reach it, scoring may stop early and return a
 * positive partial score below the threshold, without proving a complete match.
 * Do not replace that partial score with zero: later query extensions must be
 * able to reconsider the candidate.
 *
 * May fill the candidate's bitmask and dot-index caches, but does not assign
 * `haystack->score`. The matcher stores the return value, using 1.0f for positive
 * results on alphabetical queries. Never returns UNSET_SCORE; see the field's
 * contract for cached values retained by pre-score pruning.
 */
float commandt_score(
    haystack_t *haystack,
    const str_t *candidate,
    matcher_t *matcher,
    bool ignore_case,
    float threshold
);

/**
 * Like `commandt_score()`, but reuses `scratch` (when non-NULL) for DP and
 * pre-scan buffers instead of stack or per-call heap allocations.
 */
float commandt_score_with_scratch(
    haystack_t *haystack,
    const str_t *candidate,
    matcher_t *matcher,
    bool ignore_case,
    float threshold,
    score_scratch_t *scratch
);

/**
 * An admissible upper bound on the score that any candidate of length
 * `candidate_length` could achieve for a needle of length `needle_length`.
 */
COMMANDT_TEST_EXPORT float commandt_score_upper_bound(
    size_t needle_length, size_t candidate_length
);

/**
 * Returns the largest candidate length whose `commandt_score_upper_bound()`
 * (with floating-point slack) can still reach `threshold` for a needle of
 * length `needle_length`, or `SIZE_MAX` if no candidate length can be pruned.
 * Any non-empty candidate longer than the returned value cannot displace an
 * entry at `threshold` and may be skipped without scoring.
 */
COMMANDT_TEST_EXPORT size_t
    commandt_score_max_viable_length(size_t needle_length, float threshold);

#endif
