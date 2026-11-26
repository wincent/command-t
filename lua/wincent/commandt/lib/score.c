/**
 * SPDX-FileCopyrightText: Copyright 2010-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "score.h"

#include <assert.h> /* for assert() */
#include <stddef.h> /* for size_t */
#include <stdint.h> /* for INT32_MAX, SIZE_MAX, UINT32_MAX, int32_t, uint32_t, uint64_t */
#ifdef DEBUG_SCORING
#include <stdio.h> /* for fprintf(), stdout */
#endif
#include <stdlib.h> /* for NULL, free() */
#include <string.h> /* for memchr() */

#include "xmalloc.h" /* for xcalloc(), xmalloc() */

// Scoring tunables.
//
// The per-character "factor ladder" (see `factor_for()`) is inherited verbatim
// from the historical scorer, so all of the boundary-preference behaviour ("/"
// beats "_" beats "." etc.) is unchanged. On top of it, a character that matches
// immediately after the previous match (a "consecutive" character, ie. part of a
// contiguous run) is worth `BONUS_CONSECUTIVE`. Because that exceeds every
// boundary bonus, a contiguous substring match dominates a scattered one (eg.
// "com" prefers "command/x" over "c/o/m/x", and "ab" prefers a consecutive "ab"
// over a split match), which also biases matches towards whole filename
// components without needing a separate basename term.
//
// The bonus is a constant (rather than growing with run length) on purpose: it
// keeps the score of a match a function of the matched positions alone, with no
// dependence on the order in which characters were placed. That is what lets the
// dynamic program below find the true maximum with a single value per cell.
#define BONUS_CAMEL 0.8f // camelCase hump.
#define BONUS_SLASH 0.9f // Character follows a "/".
#define BONUS_WORD 0.8f // Character follows "-", "_", " ", or a digit.
#define BONUS_DOT 0.7f // Character follows ".".
#define BONUS_CONSECUTIVE \
    1.3f // Character immediately follows the previous match.

// Longest candidate whose per-query DP scratch is served from the stack when
// `commandt_score()` is called without a reusable `score_scratch_t`; longer
// candidates fall back to a single heap allocation so they cannot overflow it.
// (Overridable at build time so tests can force the heap path.)
#ifndef SCORE_SCRATCH_STACK
#define SCORE_SCRATCH_STACK 2048
#endif

_Static_assert(
    sizeof(float) == sizeof(uint32_t) && _Alignof(float) == _Alignof(uint32_t),
    "DP score and position buffers share a single allocation"
);

void commandt_score_scratch_init(score_scratch_t *scratch) {
    scratch->dp_buffer = NULL;
    scratch->scores = NULL;
    scratch->lists = NULL;
    scratch->dp_capacity = 0;
    scratch->forbidden = NULL;
    scratch->forbidden_capacity = 0;
    scratch->rightmost = scratch->rightmost_inline;
    scratch->rightmost_capacity = SCORE_RIGHTMOST_INLINE;
}

void commandt_score_scratch_destroy(score_scratch_t *scratch) {
    free(scratch->dp_buffer);
    free(scratch->forbidden);
    if (scratch->rightmost != scratch->rightmost_inline) {
        free(scratch->rightmost);
    }
    commandt_score_scratch_init(scratch);
}

static size_t grow_capacity(size_t current, size_t initial, size_t needed) {
    size_t capacity = current ? current : initial;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) {
            return needed;
        }
        capacity *= 2;
    }
    return capacity;
}

static __attribute__((noinline)) void score_scratch_grow_dp(
    score_scratch_t *scratch, size_t needed
) {
    size_t capacity = grow_capacity(scratch->dp_capacity, 256, needed);
    free(scratch->dp_buffer);
    // Reserve space for two DP score rows plus the running prefix-maximum row.
    size_t score_bytes = 3 * capacity * sizeof(float);
    size_t list_bytes = 2 * capacity * sizeof(uint32_t);
    char *buffer = xmalloc(score_bytes + list_bytes);
    scratch->dp_buffer = buffer;
    scratch->scores = (float *)buffer;
    scratch->lists = (uint32_t *)(buffer + score_bytes);
    scratch->dp_capacity = capacity;
}

static __attribute__((noinline)) void score_scratch_grow_forbidden(
    score_scratch_t *scratch, size_t needed
) {
    size_t capacity = grow_capacity(scratch->forbidden_capacity, 64, needed);
    free(scratch->forbidden);
    scratch->forbidden = xmalloc(capacity * sizeof(uint32_t));
    scratch->forbidden_capacity = capacity;
}

static __attribute__((noinline)) void score_scratch_grow_rightmost(
    score_scratch_t *scratch, size_t needed
) {
    size_t capacity =
        grow_capacity(scratch->rightmost_capacity, SCORE_RIGHTMOST_INLINE, needed);
    if (scratch->rightmost != scratch->rightmost_inline) {
        free(scratch->rightmost);
    }
    scratch->rightmost = xmalloc(capacity * sizeof(uint32_t));
    scratch->rightmost_capacity = capacity;
}

// Work cap. Count both matching DP cells and interior-gap predecessor checks.
// Counting only cells misses the potentially quadratic predecessor searches in
// low-diversity candidates (eg. long runs of a's followed by long runs of b's).
// Past this budget, abandon the exact DP for the fallback. This limits matching
// and predecessor work; string scans and fallback still depend on input length.
// Ordinary paths fit comfortably within the budget. (Overridable at build time
// so tests can force it.)
#ifndef SCORE_CELL_CAP
#define SCORE_CELL_CAP 16384
#endif

// Slack factor applied to `commandt_score_upper_bound()` and early-exit bounds
// to avoid false pruning from floating-point rounding in the scorer (including
// under `-ffast-math`).
#define SCORE_UPPER_BOUND_SLACK 1.0e-4f

static inline char downcase(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c | 0x20) : c;
}

static inline unsigned char ascii_fold_mask(bool ignore_case, unsigned char target) {
    assert(!(ignore_case && target >= 'A' && target <= 'Z'));
    return (ignore_case && target >= 'a' && target <= 'z') ? 0x20u : 0u;
}

// Index of the leftmost "forbidden" dot (a "." at index 0 or after a "/"), or
// NO_FORBIDDEN_DOT if there is none. UNSET_FIRST_DOT triggers the initial scan.
// The result depends only on the candidate and is reused by both the empty-query
// dot filter and the scorer's dot gate.
static __attribute__((noinline)) ssize_t
    compute_forbidden_dot_index(haystack_t *haystack, const str_t *candidate) {
    const char *s = candidate->contents;
    size_t len = candidate->length;
    ssize_t found = NO_FORBIDDEN_DOT;
    for (size_t k = 0; k < len; k++) {
        if (s[k] == '.' && (k == 0 || s[k - 1] == '/')) {
            found = (ssize_t)k;
            break;
        }
    }
    haystack->first_dot = found <= INT32_MAX ? (int32_t)found : UNSET_FIRST_DOT;
    return found;
}

static inline ssize_t forbidden_dot_index(
    haystack_t *haystack, const str_t *candidate
) {
    if (haystack->first_dot == UNSET_FIRST_DOT) {
        return compute_forbidden_dot_index(haystack, candidate);
    }
    return haystack->first_dot;
}

// Precomputed interior-gap decay factors `0.75f / (float)d` for distances
// `2 <= d < INV_GAP_SIZE`. Indices 0 and 1 hold `1.0f` to match `factor_for()`
// for distance <= 1 without dividing by zero.
#define INV_GAP_SIZE 256
#define INV_GAP_ENTRY(d) (0.75f / (float)(d))
#define INV_GAP_4(b) \
    INV_GAP_ENTRY((b) + 0), INV_GAP_ENTRY((b) + 1), INV_GAP_ENTRY((b) + 2), \
        INV_GAP_ENTRY((b) + 3)
#define INV_GAP_16(b) \
    INV_GAP_4((b) + 0), INV_GAP_4((b) + 4), INV_GAP_4((b) + 8), \
        INV_GAP_4((b) + 12)
#define INV_GAP_64(b) \
    INV_GAP_16((b) + 0), INV_GAP_16((b) + 16), INV_GAP_16((b) + 32), \
        INV_GAP_16((b) + 48)

static const float INV_GAP[] = {
    1.0f,
    1.0f,
    INV_GAP_ENTRY(2),
    INV_GAP_ENTRY(3),
    INV_GAP_4(4),
    INV_GAP_4(8),
    INV_GAP_4(12),
    INV_GAP_16(16),
    INV_GAP_16(32),
    INV_GAP_16(48),
    INV_GAP_64(64),
    INV_GAP_64(128),
    INV_GAP_64(192),
};

_Static_assert(
    sizeof(INV_GAP) / sizeof(INV_GAP[0]) == INV_GAP_SIZE,
    "INV_GAP table size must match INV_GAP_SIZE"
);

#undef INV_GAP_64
#undef INV_GAP_16
#undef INV_GAP_4
#undef INV_GAP_ENTRY

static inline float inv_gap_factor(size_t distance) {
    if (__builtin_expect(distance < INV_GAP_SIZE, 1)) {
        return INV_GAP[distance];
    }
    return 0.75f / (float)distance;
}

// The historical per-character factor: how much a match at `haystack_idx` is
// worth relative to `max_score_per_char`, given that the previous matched
// character was at `last_idx`. A distance of 0 or 1 (ie. the very first
// character, or a character immediately following the previous match) is worth
// the full amount; otherwise the factor depends on the character preceding the
// match (a boundary) or decays with the size of the gap.
static inline float factor_for(const char *haystack, size_t j, size_t last_idx) {
    size_t distance = j - last_idx;
    if (distance <= 1) {
        return 1.0f;
    }
    char last = haystack[j - 1];
    char d = haystack[j];

    // Ordered with most common branches first.
    if (last >= 'a' && last <= 'z') {
        if (d >= 'A' && d <= 'Z') {
            return BONUS_CAMEL;
        }
        return inv_gap_factor(distance);
    } else if (last == '/') {
        return BONUS_SLASH;
    } else if (last == '-' || last == '_' || last == ' ' || (last >= '0' && last <= '9')) {
        return BONUS_WORD;
    } else if (last == '.') {
        return BONUS_DOT;
    }
    // No "special" char behind this one, so the factor diminishes as the gap
    // grows.
    return inv_gap_factor(distance);
}

// The part of `factor_for()` that does *not* depend on the previous match's
// position: the boundary bonus for a character at `j` (which is a function of
// `haystack[j - 1]` and `haystack[j]` alone). Returns a negative sentinel when
// the character sits in the interior of a word, where the factor instead decays
// with the gap and so genuinely depends on the previous match. Requires j >= 1.
static inline float boundary_factor(const char *haystack, size_t j) {
    char last = haystack[j - 1];
    char d = haystack[j];
    if (last >= 'a' && last <= 'z') {
        if (d >= 'A' && d <= 'Z') {
            return BONUS_CAMEL;
        }
        return -1.0f; // Interior of a word: gap-dependent.
    } else if (last == '/') {
        return BONUS_SLASH;
    } else if (last == '-' || last == '_' || last == ' ' || (last >= '0' && last <= '9')) {
        return BONUS_WORD;
    } else if (last == '.') {
        return BONUS_DOT;
    }
    return -1.0f; // Interior (non-boundary): gap-dependent.
}

// A single greedy left-to-right alignment: match each needle character at the
// earliest position after the previous match. Scores it with the same rules as
// the DP, so the result is one valid alignment's score, hence a lower bound on
// the true (maximum) score. Used only as the work-cap fallback for degenerate
// candidates; being a lower bound, it can only ever under-rank such a candidate,
// never displace a legitimate result.
static float score_greedy(
    const char *haystack,
    size_t haystack_len,
    const char *needle,
    size_t needle_length,
    float base,
    bool ignore_case
) {
    float total = 0.0f;
    size_t last = 0;
    size_t pos = 0;
    for (size_t i = 0; i < needle_length; i++) {
        unsigned char target = (unsigned char)needle[i];
        unsigned char fold_mask = ascii_fold_mask(ignore_case, target);
        while (pos < haystack_len &&
               ((unsigned char)haystack[pos] | fold_mask) != target) {
            pos++;
        }
        // The needle is a subsequence of the haystack (the pre-scan proved it),
        // so a match is always found before the end.
        float q = (i > 0 && pos == last + 1)
            ? BONUS_CONSECUTIVE
            : factor_for(haystack, pos, i == 0 ? 0 : last);
        total += base * q;
        last = pos;
        pos++;
    }
    return total;
}

// Try the ordinary left-to-right greedy alignment while rejecting any path
// that skips a forbidden dot. Most capped hidden-dot candidates take this cheap
// path and retain the same useful lower-bound score as ordinary capped input.
// `valid` tells the caller whether the returned score belongs to a complete
// alignment or whether the complete fallback below is still needed.
static float score_greedy_with_dots(
    const char *haystack,
    size_t limit,
    const char *needle,
    size_t needle_length,
    float base,
    bool ignore_case,
    bool *valid
) {
    float total = 0.0f;
    size_t last = 0;
    size_t pos = 0;
    *valid = false;
    for (size_t i = 0; i < needle_length; i++) {
        unsigned char target = (unsigned char)needle[i];
        unsigned char fold_mask = ascii_fold_mask(ignore_case, target);
        while (pos < limit) {
            char c = haystack[pos];
            bool matches = ((unsigned char)c | fold_mask) == target;
            if (c == '.' && (pos == 0 || haystack[pos - 1] == '/') && !matches) {
                return 0.0f;
            }
            if (matches) {
                break;
            }
            pos++;
        }
        if (pos == limit) {
            return 0.0f;
        }
        float factor = i > 0 && pos == last + 1
            ? BONUS_CONSECUTIVE
            : factor_for(haystack, pos, i == 0 ? 0 : last);
        total += base * factor;
        last = pos++;
    }
    *valid = true;
    return total;
}

// Determine whether a dot-constrained candidate still matches after the exact
// DP reaches its work cap. A bitset tracks every reachable needle-prefix length:
// ordinary characters may be skipped or consumed, while crossing a forbidden
// dot requires the next needle character to be a dot. That query dot may consume
// the current hidden dot or keep searching for a later one. For human-sized
// needles this uses one or two machine words and is linear in candidate length.
static float score_with_dots_fallback(
    const char *haystack,
    size_t limit,
    const char *needle,
    size_t needle_length,
    float base,
    bool ignore_case
) {
    bool greedy_valid;
    float greedy = score_greedy_with_dots(
        haystack, limit, needle, needle_length, base, ignore_case, &greedy_valid
    );
    if (greedy_valid) {
        return greedy;
    }

    size_t words = (needle_length + 64) / 64;
    uint64_t *masks = xcalloc(256 * words, sizeof(uint64_t));
    uint64_t *states = xcalloc(words, sizeof(uint64_t));
    uint64_t *next_states = xmalloc(words * sizeof(uint64_t));

    for (size_t i = 0; i < needle_length; i++) {
        unsigned char c = (unsigned char)needle[i];
        masks[(size_t)c * words + i / 64] |= UINT64_C(1) << (i % 64);
    }
    states[0] = UINT64_C(1); // Zero needle characters matched.

    size_t full_word = needle_length / 64;
    uint64_t full_bit = UINT64_C(1) << (needle_length % 64);
    float result = 0.0f;

    for (size_t pos = 0; pos < limit; pos++) {
        char c = haystack[pos];
        bool forbidden = c == '.' && (pos == 0 || haystack[pos - 1] == '/');
        char compared = ignore_case ? downcase(c) : c;
        uint64_t *mask = masks + (size_t)(unsigned char)compared * words;
        uint64_t carry = 0;

        if (forbidden) {
            bool any = false;
            for (size_t w = 0; w < words; w++) {
                uint64_t eligible = states[w] & mask[w];
                // While the next needle character is a dot, we may either keep
                // searching past this hidden component or consume its dot now.
                next_states[w] = eligible | (eligible << 1) | carry;
                carry = eligible >> 63;
                any = any || next_states[w] != 0;
            }
            if (!any) {
                goto done;
            }
            for (size_t w = 0; w < words; w++) {
                states[w] = next_states[w];
            }
        } else {
            for (size_t w = 0; w < words; w++) {
                uint64_t eligible = states[w] & mask[w];
                uint64_t shifted = (eligible << 1) | carry;
                carry = eligible >> 63;
                states[w] |= shifted;
            }
        }

        if (states[full_word] & full_bit) {
            // Every matched character contributes at least `base * 0.5 / limit`
            // under the scoring ladder. Return that conservative positive lower
            // bound, preserving the capped scorer's under-ranking guarantee.
            result = base * 0.5f * (float)needle_length / (float)limit;
            goto done;
        }
    }

done:
    free(next_states);
    free(states);
    free(masks);
    return result;
}

// Exact forward DP for candidates whose matchable range contains one or more
// forbidden dots. For a non-dot needle character, a transition from predecessor
// `p` to position `j` is valid exactly when `p` is at or after the latest
// forbidden dot before `j`. Dot rows may keep searching across hidden components
// and match a later dot. Other rows advance a segment-start cursor at forbidden
// dots and use the same prefix-maximum optimization as the common scorer.
static __attribute__((noinline)) float score_with_dots(
    const char *haystack,
    const char *needle,
    size_t needle_length,
    const uint32_t *rightmost_match,
    size_t first_dot,
    bool ignore_case,
    float *scores,
    uint32_t *lists,
    uint32_t *forbidden,
    float base,
    float threshold
) {
    size_t limit = (size_t)rightmost_match[needle_length - 1] + 1;
    size_t forbidden_count = 0;
    for (size_t k = first_dot; k < limit; k++) {
        if (haystack[k] == '.' && (k == 0 || haystack[k - 1] == '/')) {
            forbidden[forbidden_count++] = (uint32_t)k;
        }
    }

    // `scores` holds three `limit`-sized float rows: `cur_score`, `prev_score`,
    // and `prev_prefix_max`.
    float *prev_score = scores + limit, *cur_score = scores;
    float *prev_prefix_max = scores + 2 * limit;
    uint32_t *prev_list = lists + limit, *cur_list = lists;
    size_t prev_count = 0, cur_count = 0;
    float consecutive_bonus = base * BONUS_CONSECUTIVE;
    float max_gap_term = base * INV_GAP[2];
    const bool small_gap = limit <= INV_GAP_SIZE;
    float row_max = 0.0f;
    size_t cells = 0;

    // Before the first matched character, a non-dot may not skip a forbidden
    // dot. A leading query dot may search across hidden components for the dot
    // that produces the best complete alignment.
    size_t row_end = rightmost_match[0];
    char needle_0 = needle[0];
    if (needle_0 != '.' && (size_t)forbidden[0] < row_end) {
        row_end = forbidden[0];
    }
    unsigned char target_0 = (unsigned char)needle_0;
    unsigned char fold_0 = ascii_fold_mask(ignore_case, target_0);
    for (size_t j = 0; j <= row_end; j++) {
        if (((unsigned char)haystack[j] | fold_0) != target_0) {
            continue;
        }
        if (++cells > SCORE_CELL_CAP) {
            goto capped;
        }
        float score = base * factor_for(haystack, j, 0);
        cur_score[j] = score;
        cur_list[cur_count++] = (uint32_t)j;
        if (score > row_max) {
            row_max = score;
        }
    }
    if (cur_count == 0) {
        return 0.0f;
    }
    if (threshold > 0.0f && needle_length > 1) {
        float bound =
            row_max + BONUS_CONSECUTIVE * base * (float)(needle_length - 1);
        if (bound * (1.0f + SCORE_UPPER_BOUND_SLACK) < threshold) {
            return row_max;
        }
    }

    for (size_t i = 1; i < needle_length; i++) {
        prev_count = cur_count;
        float *score_swap = prev_score;
        prev_score = cur_score;
        cur_score = score_swap;
        uint32_t *list_swap = prev_list;
        prev_list = cur_list;
        cur_list = list_swap;
        cur_count = 0;

        char needle_i = needle[i];
        unsigned char target_i = (unsigned char)needle_i;
        unsigned char fold_i = ascii_fold_mask(ignore_case, target_i);
        size_t segment_start = 0;
        size_t pk = 0;
        // A query dot may keep searching across hidden components and match a
        // later dot, so only non-dot rows enforce segment boundaries.
        size_t forbidden_index = needle_i == '.' ? forbidden_count : 0;
        float prefix_max = 0.0f;
        row_max = 0.0f;

        size_t first_j = (size_t)prev_list[0] + 1;
        size_t row_limit = rightmost_match[i];
        for (size_t j = first_j; j <= row_limit; j++) {
            if (((unsigned char)haystack[j] | fold_i) != target_i) {
                continue;
            }
            // A forbidden dot at `j` can be matched. It constrains transitions
            // only after the scan advances beyond it.
            while (forbidden_index < forbidden_count &&
                   (size_t)forbidden[forbidden_index] < j) {
                size_t minimum = forbidden[forbidden_index++];
                while (segment_start < prev_count &&
                       (size_t)prev_list[segment_start] < minimum) {
                    segment_start++;
                }
                pk = segment_start;
                prefix_max = 0.0f;
            }

            if (++cells > SCORE_CELL_CAP) {
                goto capped;
            }

            while (pk < prev_count && (size_t)prev_list[pk] + 2 <= j) {
                float score = prev_score[prev_list[pk]];
                prefix_max = score > prefix_max ? score : prefix_max;
                prev_prefix_max[pk] = prefix_max;
                pk++;
            }

            float best = 0.0f;
            if (pk < prev_count && (size_t)prev_list[pk] == j - 1) {
                best = prev_score[j - 1] + consecutive_bonus;
            }

            if (pk > segment_start) {
                float factor = boundary_factor(haystack, j);
                if (factor >= 0.0f) {
                    float candidate = base * factor + prefix_max;
                    if (candidate > best) {
                        best = candidate;
                    }
                } else if (prefix_max + max_gap_term > best) {
                    for (size_t t = pk; t-- > segment_start;) {
                        if (++cells > SCORE_CELL_CAP) {
                            goto capped;
                        }
                        size_t p = prev_list[t];
                        size_t gap = j - p;
                        float gap_term = base *
                            (small_gap || gap < INV_GAP_SIZE
                                 ? INV_GAP[gap]
                                 : 0.75f / (float)gap);
                        if (prev_prefix_max[t] + gap_term <= best) {
                            break;
                        }
                        float candidate = prev_score[p] + gap_term;
                        if (candidate > best) {
                            best = candidate;
                        }
                    }
                }
            }

            if (best > 0.0f) {
                cur_score[j] = best;
                cur_list[cur_count++] = (uint32_t)j;
                row_max = best > row_max ? best : row_max;
            }
        }

        if (cur_count == 0) {
            return 0.0f;
        }
        if (threshold > 0.0f && i < needle_length - 1) {
            float remaining = (float)(needle_length - 1 - i);
            float bound = row_max + BONUS_CONSECUTIVE * base * remaining;
            if (bound * (1.0f + SCORE_UPPER_BOUND_SLACK) < threshold) {
                return row_max;
            }
        }
    }

    return row_max;

capped:
    return score_with_dots_fallback(
        haystack, limit, needle, needle_length, base, ignore_case
    );
}

// Forward dynamic program for candidates without hidden dots in `[0, limit)`.
// `D[i][j]` is the best score for matching `needle[0..i]` with `needle[i]`
// anchored at haystack position `j`. We keep only the current and previous
// rows, each stored sparsely as a list of the reachable positions plus a
// position-indexed score array. Because a character's contribution depends only
// on its position and the previous match's position (never on run length), a
// single score per cell suffices to find the global maximum. Each row's
// reachable positions are appended to its list in ascending order, which the
// fast path below relies on.
static __attribute__((noinline)) float score_dp(
    const char *haystack_p,
    size_t haystack_len,
    const char *needle_p,
    size_t needle_length,
    const uint32_t *rightmost_match_p,
    bool ignore_case,
    float *scores,
    uint32_t *lists,
    float base,
    float threshold
) {
    size_t limit = (size_t)rightmost_match_p[needle_length - 1] + 1;
    // `scores` holds three `limit`-sized float rows: `cur_score`, `prev_score`,
    // and `prev_prefix_max`.
    float *prev_score = scores + limit, *cur_score = scores;
    float *prev_prefix_max = scores + 2 * limit;
    uint32_t *prev_list = lists + limit, *cur_list = lists;
    size_t prev_count = 0, cur_count = 0;
    float consecutive_bonus = base * BONUS_CONSECUTIVE;
    float max_gap_term = base * INV_GAP[2];
    const bool small_gap = limit <= INV_GAP_SIZE;

    // `row_max` is the best score in the row just completed. After row `i`, the
    // final score cannot exceed `row_max + BONUS_CONSECUTIVE * base * remaining`
    // (every full alignment's partial through row `i` is at most `row_max`, and
    // each remaining character adds at most `BONUS_CONSECUTIVE * base`). So once
    // that bound falls below `threshold` the candidate cannot enter the results
    // heap and we abandon it, returning `row_max`. Keep it positive so later
    // query extensions can reconsider the candidate, even if a complete match
    // has not been proved. It is below `threshold`, so it cannot be selected.
    float row_max = 0.0f;

    // Shared budget for matching cells and interior-gap predecessor checks.
    // Once exhausted, any further work takes the greedy fallback.
    size_t work_remaining = SCORE_CELL_CAP;

    // Row 0: place needle[0] at each matching position.
    unsigned char target_0 = (unsigned char)needle_p[0];
    unsigned char fold_0 = ascii_fold_mask(ignore_case, target_0);
    size_t row0_limit = rightmost_match_p[0];
    for (size_t j = 0; j <= row0_limit; j++) {
        if (((unsigned char)haystack_p[j] | fold_0) != target_0) {
            continue;
        }
        if (work_remaining-- == 0) {
            goto capped;
        }
        float c = base * factor_for(haystack_p, j, 0);
        cur_score[j] = c;
        cur_list[cur_count++] = (uint32_t)j;
        if (c > row_max) {
            row_max = c;
        }
    }
    if (cur_count == 0) {
        return 0.0f;
    }
    if (threshold > 0.0f && needle_length > 1) {
        float bound =
            row_max + BONUS_CONSECUTIVE * base * (float)(needle_length - 1);
        if (bound * (1.0f + SCORE_UPPER_BOUND_SLACK) < threshold) {
            return row_max;
        }
    }

    // Rows 1..needle_length-1.
    for (size_t i = 1; i < needle_length; i++) {
        // Swap: previous row becomes what we just computed.
        prev_count = cur_count;
        float *ts = prev_score;
        prev_score = cur_score;
        cur_score = ts;
        uint32_t *tl = prev_list;
        prev_list = cur_list;
        cur_list = tl;
        cur_count = 0;

        unsigned char target_i = (unsigned char)needle_p[i];
        unsigned char fold_i = ascii_fold_mask(ignore_case, target_i);

        // `prefix_max` tracks the best previous-row score among positions
        // `p <= j - 2` (ie. eligible non-consecutive predecessors), advanced
        // incrementally as `j` increases. `pk` is how far into `prev_list` it
        // has consumed. Every reachable score is strictly positive, so `0.0f`
        // acts as the identity and `pk > 0` indicates at least one eligible
        // predecessor.
        size_t pk = 0;
        float prefix_max = 0.0f;
        row_max = 0.0f;

        // The leftmost position `needle[i]` could occupy is one past the
        // leftmost reachable predecessor: any `j <= prev_list[0]` has no
        // predecessor below it, so scanning those positions can only ever yield
        // an empty cell.
        size_t first_j = (size_t)prev_list[0] + 1;
        size_t row_limit = rightmost_match_p[i];
        for (size_t j = first_j; j <= row_limit; j++) {
            if (((unsigned char)haystack_p[j] | fold_i) != target_i) {
                continue;
            }
            if (work_remaining-- == 0) {
                goto capped;
            }

            // Fast path. Fold every eligible non-consecutive predecessor
            // `p <= j - 2` into `prefix_max` and record the running prefix
            // maximum at each index so the interior-gap scan can terminate as
            // soon as `prev_prefix_max[t] + gap_term <= best`. Afterwards
            // `prev_list[pk]` is the first entry `> j - 2`, so it names the
            // consecutive predecessor exactly when it equals `j - 1`.
            while (pk < prev_count && (size_t)prev_list[pk] + 2 <= j) {
                float s = prev_score[prev_list[pk]];
                prefix_max = s > prefix_max ? s : prefix_max;
                prev_prefix_max[pk] = prefix_max;
                pk++;
            }

            float best = 0.0f;

            // Consecutive predecessor at `j - 1` (worth `BONUS_CONSECUTIVE`).
            if (pk < prev_count && (size_t)prev_list[pk] == j - 1) {
                best = prev_score[j - 1] + consecutive_bonus;
            }

            if (pk > 0) {
                float bf = boundary_factor(haystack_p, j);
                if (bf >= 0.0f) {
                    // Boundary bonus is independent of the predecessor, so the
                    // best non-consecutive score just adds it to `prefix_max`.
                    float cand = base * bf + prefix_max;
                    if (cand > best) {
                        best = cand;
                    }
                } else if (prefix_max + max_gap_term > best) {
                    // Interior gap: contribution `base * 0.75 / (j - p)`
                    // shrinks as the gap grows. Skip the loop altogether when
                    // even the minimum gap (`j - p == 2`, worth `max_gap_term`)
                    // plus `prefix_max` cannot beat `best`. Otherwise scan
                    // predecessors closest-first and stop once
                    // `prev_prefix_max[t] + gap_term <= best`.
                    for (size_t t = pk; t-- > 0;) {
                        if (work_remaining-- == 0) {
                            goto capped;
                        }
                        size_t p = prev_list[t];
                        size_t gap = j - p;
                        float gap_term = base *
                            (small_gap || gap < INV_GAP_SIZE
                                 ? INV_GAP[gap]
                                 : 0.75f / (float)gap);
                        if (prev_prefix_max[t] + gap_term <= best) {
                            break;
                        }
                        float cand = prev_score[p] + gap_term;
                        if (cand > best) {
                            best = cand;
                        }
                    }
                }
            }

            assert(best > 0.0f);
            cur_score[j] = best;
            cur_list[cur_count++] = (uint32_t)j;
            row_max = best > row_max ? best : row_max;
        }

        if (cur_count == 0) {
            // No way to match needle[0..i]; nothing can extend it either.
            return 0.0f;
        }
        if (threshold > 0.0f && i < needle_length - 1) {
            float remaining = (float)(needle_length - 1 - i);
            float bound = row_max + BONUS_CONSECUTIVE * base * remaining;
            if (bound * (1.0f + SCORE_UPPER_BOUND_SLACK) < threshold) {
                return row_max;
            }
        }
    }

#ifdef DEBUG_SCORING
    fprintf(stdout, "needle='%.*s' ", (int)needle_length, needle_p);
    fprintf(stdout, "haystack='%.*s' ", (int)haystack_len, haystack_p);
    fprintf(stdout, "score=%f\n", row_max);
#endif

    // The answer is the best score in the final row.
    return row_max;

capped:
    // Too many matched positions for the exact DP to be worthwhile on this
    // (degenerate) candidate; fall back to a single greedy alignment.
    return score_greedy(
        haystack_p, haystack_len, needle_p, needle_length, base, ignore_case
    );
}

static inline __attribute__((always_inline)) bool reverse_prescan_fast(
    const char *haystack_p,
    size_t haystack_len,
    const char *needle_p,
    size_t needle_length,
    bool ignore_case,
    uint32_t *rightmost_match_p
) {
    size_t needle_idx = needle_length - 1;
    size_t haystack_idx = haystack_len - 1;
    for (;;) {
        unsigned char target = (unsigned char)needle_p[needle_idx];
        unsigned char fold_mask = ascii_fold_mask(ignore_case, target);
        for (;;) {
            if (((unsigned char)haystack_p[haystack_idx] | fold_mask) == target) {
                rightmost_match_p[needle_idx] = (uint32_t)haystack_idx;
                if (needle_idx == 0) {
                    return true;
                }
                needle_idx--;
                haystack_idx--;
                break;
            }
            if (haystack_idx <= needle_idx) {
                return false;
            }
            haystack_idx--;
        }
    }
}

static __attribute__((noinline)) bool reverse_prescan_cold(
    haystack_t *haystack,
    const char *haystack_p,
    size_t haystack_len,
    const char *needle_p,
    size_t needle_length,
    bool ignore_case,
    uint32_t *rightmost_match_p
) {
    size_t needle_idx = needle_length - 1;
    size_t haystack_idx = haystack_len - 1;
    uint32_t mask = HAYSTACK_BITMASK_COMPUTED;
    bool found_needle = false;
    unsigned char target = (unsigned char)needle_p[needle_idx];
    unsigned char fold_mask = ascii_fold_mask(ignore_case, target);
    while (haystack_idx >= needle_idx) {
        char c = haystack_p[haystack_idx];
        char lower = downcase(c);
        mask |= commandt_haystack_char_bit((unsigned char)lower);

        if (((unsigned char)c | fold_mask) == target) {
            rightmost_match_p[needle_idx] = (uint32_t)haystack_idx;
            if (needle_idx == 0) {
                found_needle = true;
                break;
            }
            needle_idx--;
            target = (unsigned char)needle_p[needle_idx];
            fold_mask = ascii_fold_mask(ignore_case, target);
        }

        if (haystack_idx == 0) {
            break;
        }
        haystack_idx--;
    }
    // In case we broke out of the loop early, compute rest of mask.
    for (size_t i = 0; i <= haystack_idx; i++) {
        char lower = downcase(haystack_p[i]);
        mask |= commandt_haystack_char_bit((unsigned char)lower);
    }
    haystack->bitmask = mask;
    return found_needle;
}

static __attribute__((noinline)) void compute_haystack_bitmask(
    haystack_t *haystack, const char *haystack_p, size_t haystack_len
) {
    uint32_t mask = HAYSTACK_BITMASK_COMPUTED;
    for (size_t i = 0; i < haystack_len; i++) {
        char lower = downcase(haystack_p[i]);
        mask |= commandt_haystack_char_bit((unsigned char)lower);
    }
    haystack->bitmask = mask;
}

static __attribute__((noinline)) ssize_t compute_haystack_bitmask_and_first_dot(
    haystack_t *haystack, const str_t *candidate
) {
    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    uint32_t mask = HAYSTACK_BITMASK_COMPUTED;
    ssize_t first_dot = NO_FORBIDDEN_DOT;
    for (size_t i = 0; i < haystack_len; i++) {
        char c = haystack_p[i];
        char lower = downcase(c);
        mask |= commandt_haystack_char_bit((unsigned char)lower);
        if (first_dot < 0 && c == '.' && (i == 0 || haystack_p[i - 1] == '/')) {
            first_dot = (ssize_t)i;
        }
    }
    haystack->bitmask = mask;
    haystack->first_dot =
        first_dot <= INT32_MAX ? (int32_t)first_dot : UNSET_FIRST_DOT;
    return first_dot;
}

// Single-character fast path for warmed candidates over `[0, scan_end)`.
// Avoids reverse pre-scan and DP scratch completely: returns `base` immediately
// on a match at `j <= 1`, `base * BONUS_SLASH` on the first slash-boundary
// match at `j >= 2`, and uses `threshold` to stop after `j <= 1` when no later
// position can enter the results heap.
static __attribute__((noinline)) float score_single_char_range(
    const char *haystack_p,
    size_t haystack_len,
    size_t scan_end,
    char needle_0,
    bool ignore_case,
    float threshold
) {
    if (scan_end == 0) {
        return 0.0f;
    }

    unsigned char target = (unsigned char)needle_0;
    unsigned char fold_mask = ascii_fold_mask(ignore_case, target);

    if (((unsigned char)haystack_p[0] | fold_mask) == target) {
        return (1.0f / haystack_len + 1.0f) * 0.5f;
    }
    if (scan_end >= 2 && ((unsigned char)haystack_p[1] | fold_mask) == target) {
        return (1.0f / haystack_len + 1.0f) * 0.5f;
    }

    if (scan_end <= 2) {
        return 0.0f;
    }

    if (threshold > 0.0f) {
        float max_remaining = (1.0f / haystack_len + 1.0f) * 0.5f * BONUS_SLASH;
        if (max_remaining * (1.0f + SCORE_UPPER_BOUND_SLACK) < threshold) {
            return max_remaining;
        }
    }

    float best_factor = 0.0f;
    if (fold_mask != 0) {
        for (size_t j = 2; j < scan_end; j++) {
            if (((unsigned char)haystack_p[j] | 0x20u) == target) {
                float bf = boundary_factor(haystack_p, j);
                if (bf >= 0.0f) {
                    if (bf > best_factor) {
                        best_factor = bf;
                        if (bf == BONUS_SLASH) {
                            return (1.0f / haystack_len + 1.0f) * 0.5f *
                                BONUS_SLASH;
                        }
                    }
                } else if (best_factor == 0.0f) {
                    best_factor = inv_gap_factor(j);
                }
            }
        }
    } else {
        const char *p = haystack_p + 2;
        const char *end = haystack_p + scan_end;
        while (p < end) {
            const char *hit = memchr(p, target, (size_t)(end - p));
            if (!hit) {
                break;
            }
            size_t j = (size_t)(hit - haystack_p);
            float bf = boundary_factor(haystack_p, j);
            if (bf >= 0.0f) {
                if (bf > best_factor) {
                    best_factor = bf;
                    if (bf == BONUS_SLASH) {
                        return (1.0f / haystack_len + 1.0f) * 0.5f * BONUS_SLASH;
                    }
                }
            } else if (best_factor == 0.0f) {
                best_factor = inv_gap_factor(j);
            }
            p = hit + 1;
        }
    }

    return best_factor > 0.0f ? (1.0f / haystack_len + 1.0f) * 0.5f * best_factor
                              : 0.0f;
}

// Single-pass cold path for `needle_length == 1`: computes `bitmask`,
// `first_dot`, and the exact single-character score together without touching
// DP buffers.
static __attribute__((noinline)) float score_single_char_cold(
    haystack_t *haystack, const str_t *candidate, const matcher_t *matcher, bool ignore_case
) {
    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    char needle_0 = matcher->needle[0];
    bool always_show = matcher->always_show_dot_files;
    bool never_show = !always_show && matcher->never_show_dot_files;
    unsigned char target = (unsigned char)needle_0;
    unsigned char fold_mask = ascii_fold_mask(ignore_case, target);

    uint32_t mask = HAYSTACK_BITMASK_COMPUTED;
    ssize_t first_dot = NO_FORBIDDEN_DOT;
    float best_factor = 0.0f;
    bool can_match = true;

    for (size_t j = 0; j < haystack_len; j++) {
        char c = haystack_p[j];
        char lower = downcase(c);
        mask |= commandt_haystack_char_bit((unsigned char)lower);

        if (first_dot < 0 && c == '.' && (j == 0 || haystack_p[j - 1] == '/')) {
            first_dot = (ssize_t)j;
            if (!always_show && needle_0 != '.') {
                can_match = false;
            }
        }

        if (can_match && ((unsigned char)c | fold_mask) == target) {
            float factor = factor_for(haystack_p, j, 0);
            if (factor > best_factor) {
                best_factor = factor;
            }
        }
    }

    haystack->bitmask = mask;
    haystack->first_dot =
        first_dot <= INT32_MAX ? (int32_t)first_dot : UNSET_FIRST_DOT;

    if (never_show && first_dot >= 0) {
        return 0.0f;
    }
    if (best_factor == 0.0f) {
        return 0.0f;
    }
    return (1.0f / haystack_len + 1.0f) * 0.5f * best_factor;
}

static __attribute__((noinline)) float score_oversized(
    haystack_t *haystack, const str_t *candidate, matcher_t *matcher, bool ignore_case
) {
    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    const char *needle_p = matcher->needle;
    size_t needle_length = matcher->needle_length;

    if (!commandt_haystack_bitmask_computed(haystack->bitmask)) {
        compute_haystack_bitmask(haystack, haystack_p, haystack_len);
    }

    ssize_t first_dot = matcher->always_show_dot_files
        ? NO_FORBIDDEN_DOT
        : forbidden_dot_index(haystack, candidate);
    if ((matcher->never_show_dot_files && first_dot >= 0) ||
        (!matcher->always_show_dot_files && needle_p[0] != '.' && first_dot == 0)) {
        return 0.0f;
    }

    float base = (1.0f / haystack_len + 1.0f / needle_length) / 2.0f;
    if (first_dot >= 0) {
        return score_with_dots_fallback(
            haystack_p, haystack_len, needle_p, needle_length, base, ignore_case
        );
    }

    size_t pos = 0;
    size_t last = 0;
    float total = 0.0f;
    for (size_t i = 0; i < needle_length; i++) {
        unsigned char target = (unsigned char)needle_p[i];
        unsigned char fold_mask = ascii_fold_mask(ignore_case, target);
        while (pos < haystack_len &&
               ((unsigned char)haystack_p[pos] | fold_mask) != target) {
            pos++;
        }
        if (pos == haystack_len) {
            return 0.0f;
        }
        float q = (i > 0 && pos == last + 1)
            ? BONUS_CONSECUTIVE
            : factor_for(haystack_p, pos, i == 0 ? 0 : last);
        total += base * q;
        last = pos++;
    }
    return total;
}

static __attribute__((noinline)) float score_dp_stack(
    const char *haystack_p,
    size_t haystack_len,
    const char *needle_p,
    size_t needle_length,
    const uint32_t *rightmost_match_p,
    bool ignore_case,
    float base,
    float threshold
) {
    float stack_score[3 * SCORE_SCRATCH_STACK];
    uint32_t stack_list[2 * SCORE_SCRATCH_STACK];
    return score_dp(
        haystack_p,
        haystack_len,
        needle_p,
        needle_length,
        rightmost_match_p,
        ignore_case,
        stack_score,
        stack_list,
        base,
        threshold
    );
}

static __attribute__((noinline)) float score_with_dots_stack(
    const char *haystack_p,
    const char *needle_p,
    size_t needle_length,
    const uint32_t *rightmost_match_p,
    size_t first_dot,
    bool ignore_case,
    float base,
    float threshold
) {
    float stack_score[3 * SCORE_SCRATCH_STACK];
    uint32_t stack_list[2 * SCORE_SCRATCH_STACK];
    uint32_t stack_forbidden[(SCORE_SCRATCH_STACK + 1) / 2];
    return score_with_dots(
        haystack_p,
        needle_p,
        needle_length,
        rightmost_match_p,
        first_dot,
        ignore_case,
        stack_score,
        stack_list,
        stack_forbidden,
        base,
        threshold
    );
}

static __attribute__((noinline)) float score_without_scratch(
    haystack_t *haystack,
    const str_t *candidate,
    matcher_t *matcher,
    bool ignore_case,
    float threshold
) {
    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    const char *needle_p = matcher->needle;
    size_t needle_length = matcher->needle_length;
    bool always_show_dot_files = matcher->always_show_dot_files;
    bool never_show_dot_files = matcher->never_show_dot_files;
    bool compute_bitmasks =
        !commandt_haystack_bitmask_computed(haystack->bitmask);

    uint32_t rightmost_stack[SCORE_RIGHTMOST_INLINE];
    uint32_t *rightmost_heap = NULL;
    uint32_t *rightmost_match_p = rightmost_stack;
    if (needle_length > SCORE_RIGHTMOST_INLINE) {
        rightmost_heap = xmalloc(needle_length * sizeof(uint32_t));
        rightmost_match_p = rightmost_heap;
    }

    bool found = compute_bitmasks
        ? reverse_prescan_cold(
              haystack,
              haystack_p,
              haystack_len,
              needle_p,
              needle_length,
              ignore_case,
              rightmost_match_p
          )
        : reverse_prescan_fast(
              haystack_p, haystack_len, needle_p, needle_length, ignore_case, rightmost_match_p
          );
    if (!found) {
        free(rightmost_heap);
        return 0.0f;
    }

    size_t limit = (size_t)rightmost_match_p[needle_length - 1] + 1;
    float base = (1.0f / haystack_len + 1.0f / needle_length) / 2.0f;

    ssize_t first_dot = always_show_dot_files
        ? NO_FORBIDDEN_DOT
        : forbidden_dot_index(haystack, candidate);
    if (never_show_dot_files && first_dot >= 0) {
        free(rightmost_heap);
        return 0.0f;
    }

    bool has_dots = first_dot >= 0 && (size_t)first_dot < limit;
    float result;
    if (limit <= SCORE_SCRATCH_STACK) {
        if (has_dots) {
            result = score_with_dots_stack(
                haystack_p,
                needle_p,
                needle_length,
                rightmost_match_p,
                (size_t)first_dot,
                ignore_case,
                base,
                threshold
            );
        } else {
            result = score_dp_stack(
                haystack_p,
                haystack_len,
                needle_p,
                needle_length,
                rightmost_match_p,
                ignore_case,
                base,
                threshold
            );
        }
    } else if (has_dots) {
        size_t max_forbidden = (limit - (size_t)first_dot + 1) / 2;
        size_t score_bytes = 3 * limit * sizeof(float);
        size_t list_bytes = 2 * limit * sizeof(uint32_t);
        size_t forbidden_bytes = max_forbidden * sizeof(uint32_t);
        char *heap = xmalloc(score_bytes + list_bytes + forbidden_bytes);
        float *scores = (float *)heap;
        uint32_t *lists = (uint32_t *)(heap + score_bytes);
        uint32_t *forbidden = (uint32_t *)(heap + score_bytes + list_bytes);
        result = score_with_dots(
            haystack_p,
            needle_p,
            needle_length,
            rightmost_match_p,
            (size_t)first_dot,
            ignore_case,
            scores,
            lists,
            forbidden,
            base,
            threshold
        );
        free(heap);
    } else {
        size_t score_bytes = 3 * limit * sizeof(float);
        size_t list_bytes = 2 * limit * sizeof(uint32_t);
        char *heap = xmalloc(score_bytes + list_bytes);
        float *scores = (float *)heap;
        uint32_t *lists = (uint32_t *)(heap + score_bytes);
        result = score_dp(
            haystack_p,
            haystack_len,
            needle_p,
            needle_length,
            rightmost_match_p,
            ignore_case,
            scores,
            lists,
            base,
            threshold
        );
        free(heap);
    }

    free(rightmost_heap);
    return result;
}

static inline bool upper_bound_prunable(
    size_t needle_length, size_t candidate_length, float threshold
) {
    return commandt_score_upper_bound(needle_length, candidate_length) *
        (1.0f + SCORE_UPPER_BOUND_SLACK) <
        threshold;
}

__attribute__((noinline)) float commandt_score_upper_bound(
    size_t needle_length, size_t candidate_length
) {
    if (needle_length == 0 || candidate_length == 0) {
        return 1.0f;
    }
    float base = (1.0f / candidate_length + 1.0f / needle_length) / 2.0f;

    // Best case: every needle character forms a single contiguous run. The first
    // character is worth at most 1.0; each subsequent one at most
    // `BONUS_CONSECUTIVE` (which exceeds every boundary bonus). This is an
    // admissible upper bound: no alignment can score higher, so it is safe to
    // use for pruning.
    return base * (1.0f + BONUS_CONSECUTIVE * (float)(needle_length - 1));
}

size_t commandt_score_max_viable_length(size_t needle_length, float threshold) {
    if (needle_length == 0 || threshold <= 0.0f) {
        return SIZE_MAX;
    }

    // `commandt_score_upper_bound(n, L)` is monotonically non-increasing in L.
    // If even `SIZE_MAX` cannot be pruned, no length can be pruned.
    if (!upper_bound_prunable(needle_length, SIZE_MAX, threshold)) {
        return SIZE_MAX;
    }
    if (upper_bound_prunable(needle_length, 1, threshold)) {
        return 0;
    }

    // Solve `M * (1/L + 1/n) * (1 + slack) = threshold` for `L` in double
    // precision, where `M = (1 + BONUS_CONSECUTIVE * (n - 1)) / 2`.
    double multiplier =
        (1.0 + (double)BONUS_CONSECUTIVE * (double)(needle_length - 1)) * 0.5;
    double rhs = (double)threshold /
        (multiplier * (1.0 + (double)SCORE_UPPER_BOUND_SLACK));
    double inv_length = rhs - 1.0 / (double)needle_length;

    // Clamp the initial estimate to a range safely representable in `size_t`.
    // 2^53 is exact in IEEE-754 double and safely below `SIZE_MAX`.
    const double max_exact_double = 9007199254740992.0; // 2^53
    size_t length;
    if (inv_length <= 0.0 || 1.0 / inv_length >= max_exact_double) {
        length = (size_t)max_exact_double;
    } else {
        double estimate = 1.0 / inv_length;
        length = estimate < 1.0 ? 1 : (size_t)estimate;
    }

    // Validate the boundary against `commandt_score_upper_bound()` so rounding
    // under `-ffast-math` cannot cause false pruning or under-pruning. On
    // return, `length` is viable and `length + 1` is prunable.
    if (upper_bound_prunable(needle_length, length, threshold)) {
        size_t hi = length;
        size_t step = 1;
        size_t lo = hi - 1;
        while (lo > 1 && upper_bound_prunable(needle_length, lo, threshold)) {
            hi = lo;
            if (step >= (hi - 1) / 2) {
                lo = 1;
                break;
            }
            step *= 2;
            lo = hi - step;
        }
        while (lo + 1 < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (upper_bound_prunable(needle_length, mid, threshold)) {
                hi = mid;
            } else {
                lo = mid;
            }
        }
        return lo;
    }

    if (!upper_bound_prunable(needle_length, length + 1, threshold)) {
        size_t lo = length + 1;
        size_t step = 1;
        size_t hi = lo + 1;
        while (hi < SIZE_MAX &&
               !upper_bound_prunable(needle_length, hi, threshold)) {
            lo = hi;
            if (step > (SIZE_MAX - lo) / 2) {
                hi = SIZE_MAX;
                break;
            }
            step *= 2;
            hi = lo + step;
        }
        while (lo + 1 < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (upper_bound_prunable(needle_length, mid, threshold)) {
                hi = mid;
            } else {
                lo = mid;
            }
        }
        return lo;
    }

    return length;
}

static __attribute__((noinline)) float score_empty_cold(
    haystack_t *haystack, const str_t *candidate, const matcher_t *matcher
) {
    ssize_t first_dot = haystack->first_dot;
    if (!commandt_haystack_bitmask_computed(haystack->bitmask)) {
        first_dot = compute_haystack_bitmask_and_first_dot(haystack, candidate);
    }
    if (matcher->never_show_dot_files || !matcher->always_show_dot_files) {
        if (first_dot == UNSET_FIRST_DOT) {
            first_dot = forbidden_dot_index(haystack, candidate);
        }
        if (first_dot >= 0) {
            return -1.0f;
        }
    }
    return 1.0f;
}

static __attribute__((noinline)) float score_dp_cold(
    haystack_t *haystack,
    const str_t *candidate,
    const matcher_t *matcher,
    bool ignore_case,
    float threshold,
    score_scratch_t *scratch
) {
    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    const char *needle_p = matcher->needle;
    size_t needle_length = matcher->needle_length;
    uint32_t *rightmost_match_p = scratch->rightmost;
    size_t limit = (size_t)rightmost_match_p[needle_length - 1] + 1;

    ssize_t first_dot = matcher->always_show_dot_files
        ? NO_FORBIDDEN_DOT
        : forbidden_dot_index(haystack, candidate);
    if (matcher->never_show_dot_files && first_dot >= 0) {
        return 0.0f;
    }

    if (limit > scratch->dp_capacity) {
        score_scratch_grow_dp(scratch, limit);
    }

    if (first_dot >= 0 && (size_t)first_dot < limit) {
        size_t max_forbidden = (limit - (size_t)first_dot + 1) / 2;
        if (max_forbidden > scratch->forbidden_capacity) {
            score_scratch_grow_forbidden(scratch, max_forbidden);
        }
        float base = (1.0f / haystack_len + 1.0f / needle_length) / 2.0f;
        return score_with_dots(
            haystack_p,
            needle_p,
            needle_length,
            rightmost_match_p,
            (size_t)first_dot,
            ignore_case,
            scratch->scores,
            scratch->lists,
            scratch->forbidden,
            base,
            threshold
        );
    }

    float base = (1.0f / haystack_len + 1.0f / needle_length) / 2.0f;
    return score_dp(
        haystack_p,
        haystack_len,
        needle_p,
        needle_length,
        rightmost_match_p,
        ignore_case,
        scratch->scores,
        scratch->lists,
        base,
        threshold
    );
}

static __attribute__((noinline)) float score_candidate_cold(
    haystack_t *haystack,
    const str_t *candidate,
    matcher_t *matcher,
    bool ignore_case,
    float threshold,
    score_scratch_t *scratch
) {
    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    const char *needle_p = matcher->needle;
    size_t needle_length = matcher->needle_length;
    bool compute_bitmasks =
        !commandt_haystack_bitmask_computed(haystack->bitmask);

    if (haystack_len < needle_length) {
        if (compute_bitmasks) {
            compute_haystack_bitmask(haystack, haystack_p, haystack_len);
        }
        return 0.0f;
    }

    if (needle_length == 1) {
        if (compute_bitmasks) {
            return score_single_char_cold(
                haystack, candidate, matcher, ignore_case
            );
        }
        bool always_show = matcher->always_show_dot_files;
        bool never_show = !always_show && matcher->never_show_dot_files;
        ssize_t first_dot = always_show
            ? NO_FORBIDDEN_DOT
            : forbidden_dot_index(haystack, candidate);
        if (never_show && first_dot >= 0) {
            return 0.0f;
        }
        size_t scan_end = (!always_show && needle_p[0] != '.' && first_dot >= 0)
            ? (size_t)first_dot
            : haystack_len;
        return score_single_char_range(
            haystack_p, haystack_len, scan_end, needle_p[0], ignore_case, threshold
        );
    }

    if (haystack_len > (size_t)UINT32_MAX) {
        return score_oversized(haystack, candidate, matcher, ignore_case);
    }

    // Early dot-file rejection before reverse pre-scan (preserving the
    // bitmask invariant when `compute_bitmasks` is true).
    bool always_show = matcher->always_show_dot_files;
    bool never_show = !always_show && matcher->never_show_dot_files;
    if (!always_show) {
        if (never_show) {
            ssize_t first_dot = compute_bitmasks
                ? compute_haystack_bitmask_and_first_dot(haystack, candidate)
                : forbidden_dot_index(haystack, candidate);
            compute_bitmasks = false;
            if (first_dot >= 0) {
                return 0.0f;
            }
        } else if (needle_p[0] != '.') {
            if (haystack->first_dot == 0 ||
                (haystack->first_dot == UNSET_FIRST_DOT && haystack_p[0] == '.')) {
                haystack->first_dot = 0;
                if (compute_bitmasks) {
                    compute_haystack_bitmask(haystack, haystack_p, haystack_len);
                }
                return 0.0f;
            }
        }
    }

    if (!scratch) {
        return score_without_scratch(
            haystack, candidate, matcher, ignore_case, threshold
        );
    }

    if (needle_length > scratch->rightmost_capacity) {
        score_scratch_grow_rightmost(scratch, needle_length);
    }
    uint32_t *rightmost_match_p = scratch->rightmost;

    bool found = compute_bitmasks
        ? reverse_prescan_cold(
              haystack,
              haystack_p,
              haystack_len,
              needle_p,
              needle_length,
              ignore_case,
              rightmost_match_p
          )
        : reverse_prescan_fast(
              haystack_p, haystack_len, needle_p, needle_length, ignore_case, rightmost_match_p
          );
    if (!found) {
        return 0.0f;
    }

    return score_dp_cold(
        haystack, candidate, matcher, ignore_case, threshold, scratch
    );
}

float commandt_score_with_scratch(
    haystack_t *haystack,
    const str_t *candidate,
    matcher_t *matcher,
    bool ignore_case,
    float threshold,
    score_scratch_t *scratch
) {
    size_t needle_length = matcher->needle_length;
    uint32_t bitmask = haystack->bitmask;

    // Special case for zero-length search string. The empty query visits every
    // candidate before the user types anything, and again on every redraw while
    // a streaming finder fills in. Seize the initial pass to compute the
    // bitmask and leading-dot index in one go, so the O(n) mask work happens at
    // finder-open rather than spiking on the first keystroke.
    if (needle_length == 0) {
        if (!commandt_haystack_bitmask_computed(bitmask)) {
            return score_empty_cold(haystack, candidate, matcher);
        }
        if (matcher->never_show_dot_files || !matcher->always_show_dot_files) {
            int32_t first_dot = haystack->first_dot;
            if (first_dot == UNSET_FIRST_DOT) {
                return score_empty_cold(haystack, candidate, matcher);
            }
            if (first_dot >= 0) {
                return -1.0f;
            }
        }
        return 1.0f;
    }

    if (!commandt_haystack_bitmask_computed(bitmask)) {
        return score_candidate_cold(
            haystack, candidate, matcher, ignore_case, threshold, scratch
        );
    }

    if ((matcher->needle_bitmask & bitmask) != matcher->needle_bitmask) {
        return 0.0f;
    }

    const char *needle_p = matcher->needle;
    bool always_show = matcher->always_show_dot_files;
    bool never_show = !always_show && matcher->never_show_dot_files;
    int32_t first_dot = always_show ? NO_FORBIDDEN_DOT : haystack->first_dot;

    // Early dot-file rejection using L1-hot `haystack->first_dot` before
    // touching `candidate`:
    // - `never_show_dot_files`: any forbidden dot anywhere excludes it.
    // - default policy: a leading forbidden dot (`first_dot == 0`) cannot be
    //   crossed unless the query starts with '.'.
    if (!always_show) {
        if (never_show) {
            if (first_dot >= 0) {
                return 0.0f;
            }
        } else if (needle_p[0] != '.' && first_dot == 0) {
            return 0.0f;
        }
    }

    const char *haystack_p = candidate->contents;
    size_t haystack_len = candidate->length;
    if (haystack_len < needle_length) {
        return 0.0f;
    }

    if (!always_show && first_dot == UNSET_FIRST_DOT) {
        if (never_show) {
            if (forbidden_dot_index(haystack, candidate) >= 0) {
                return 0.0f;
            }
            first_dot = NO_FORBIDDEN_DOT;
        } else if (needle_p[0] != '.' && haystack_p[0] == '.') {
            haystack->first_dot = 0;
            return 0.0f;
        }
    }

    // Dedicated single-character fast path: no reverse pre-scan and no DP
    // scratch needed.
    if (needle_length == 1) {
        size_t scan_end = haystack_len;
        if (!always_show && !never_show && needle_p[0] != '.') {
            ssize_t dot = first_dot == UNSET_FIRST_DOT
                ? forbidden_dot_index(haystack, candidate)
                : first_dot;
            if (dot >= 0) {
                scan_end = (size_t)dot;
            }
        }
        return score_single_char_range(
            haystack_p, haystack_len, scan_end, needle_p[0], ignore_case, threshold
        );
    }

    if (!scratch || haystack_len > (size_t)UINT32_MAX ||
        needle_length > scratch->rightmost_capacity) {
        return score_candidate_cold(
            haystack, candidate, matcher, ignore_case, threshold, scratch
        );
    }

    uint32_t *rightmost_match_p = scratch->rightmost;
    if (!reverse_prescan_fast(
            haystack_p, haystack_len, needle_p, needle_length, ignore_case, rightmost_match_p
        )) {
        return 0.0f;
    }

    // Only positions in `[0, limit)` can participate in a match.
    size_t limit = (size_t)rightmost_match_p[needle_length - 1] + 1;

    // Dot-file handling. A "forbidden" dot is one that begins a hidden path
    // component (a "." at index 0 or immediately after a "/"). Depending on the
    // configured policy:
    //
    // - `always_show_dot_files`: no constraint.
    // - `never_show_dot_files`: any forbidden dot anywhere in the candidate
    //   excludes it, even if the match ends before that dot.
    // - default: crossing a forbidden dot requires the current needle character
    //   to be a dot. That query dot may keep searching across any number of
    //   hidden components and match a later dot; after it is consumed, another
    //   component requires another query dot.
    //
    // The cached `first_dot` makes the common case (no hidden component in the
    // matchable range) O(1). When a forbidden dot does fall in `[0, limit)`,
    // route to the separate dot-aware DP, keeping the common scorer free of
    // hidden-dot checks and avoiding allocating/touching `forbidden` otherwise.
    if (first_dot == UNSET_FIRST_DOT || limit > scratch->dp_capacity ||
        (first_dot >= 0 && (size_t)first_dot < limit)) {
        return score_dp_cold(
            haystack, candidate, matcher, ignore_case, threshold, scratch
        );
    }

    float base = (1.0f / haystack_len + 1.0f / needle_length) / 2.0f;
    return score_dp(
        haystack_p,
        haystack_len,
        needle_p,
        needle_length,
        rightmost_match_p,
        ignore_case,
        scratch->scores,
        scratch->lists,
        base,
        threshold
    );
}

float commandt_score(
    haystack_t *haystack,
    const str_t *candidate,
    matcher_t *matcher,
    bool ignore_case,
    float threshold
) {
    return commandt_score_with_scratch(
        haystack, candidate, matcher, ignore_case, threshold, NULL
    );
}
