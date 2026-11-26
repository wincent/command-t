/**
 * SPDX-FileCopyrightText: Copyright 2021-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef COMMANDT_H
#define COMMANDT_H

#include <stdbool.h> /* for bool */
#include <stddef.h> /* for size_t */
#include <stdint.h> /* for int32_t, uint32_t */

#include "heap.h" /* for heap_entry_t, heap_t */
#include "str.h" /* for str_t */

// Mark FFI entry points declared in `lua/wincent/commandt/private/lib/c.lua`
// (and test-only FFI entry points) so `-fvisibility=hidden` keeps all internal
// symbols private to the shared library.
#if defined(_WIN32)
#define COMMANDT_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define COMMANDT_EXPORT __attribute__((visibility("default")))
#else
#define COMMANDT_EXPORT
#endif

// Sentinel values for haystack_t.first_dot.
#define UNSET_FIRST_DOT (-2)
#define NO_FORBIDDEN_DOT (-1)

/**
 * @internal
 *
 * Represents a single "haystack" (ie. a string to be searched for the needle).
 */
typedef struct {
    uint32_t bitmask;

    /**
     * Cached score and match state:
     *
     * - UNSET_SCORE: not yet checked for this query, or an old zero invalidated
     *   by pre-score pruning. Must not be skipped as a known non-match.
     * - 0.0f: a proven non-match. Can be skipped when the query is repeated or
     *   extended, but must be reconsidered when the query is replaced.
     * - -1.0f: a hidden candidate excluded for the empty query. Kept nonzero so
     *   a later non-empty query can reconsider it.
     * - Other positive values: an exact score, a work-cap fallback score, or a
     *   partial score from threshold pruning. Alphabetical queries store 1.0f
     *   for every match, so the heap selects by its alphabetical tiebreaker.
     *
     * Only zero allows narrowing to skip a candidate. Nonzero does not prove a
     * complete match: threshold pruning may stop before one is established.
     *
     * Pre-score pruning can leave an earlier value unchanged. If the query was
     * replaced, an old zero must become UNSET_SCORE before taking that shortcut;
     * otherwise a later extension could incorrectly skip this candidate.
     *
     * Before heap insertion, scoring replaces the cached value for the current
     * query. Neither UNSET_SCORE nor a stale value may enter the heap.
     */
    float score;

    /**
     * Cached copy of `scanner->candidates[i].length`, saturated at `UINT32_MAX`
     * so pre-score length pruning avoids touching `scanner->candidates`. When
     * `length == UINT32_MAX` and `max_viable_length >= UINT32_MAX`, callers
     * fall back to `scanner->candidates[i].length`.
     */
    uint32_t length;

    /**
     * Index of the leftmost "forbidden" dot (a "." beginning a hidden path
     * component: at index 0 or immediately after a "/"), or NO_FORBIDDEN_DOT if
     * there is none. UNSET_FIRST_DOT means it has not been scanned yet (or
     * exceeded INT32_MAX and could not be cached). This is a property of the
     * candidate alone, so it is computed lazily and reused across queries,
     * including empty queries during streaming.
     */
    int32_t first_dot;
} haystack_t;

/**
 * How a scanner produces its candidates.
 */
typedef enum {
    /**
     * All candidates are present by the time the scanner is returned (the copy,
     * str, file, and synchronous exec scanners). There is nothing to produce.
     */
    SCANNER_EAGER = 0,

    /**
     * Candidates are produced asynchronously by a background thread reading from
     * a child process's stdout (see `commandt_scanner_new_exec_async()`).
     */
    SCANNER_EXEC,
} scanner_kind_t;

typedef struct {
    /**
     * Number of candidates currently stored in the scanner. For async scanners
     * this grows over time and is published/read with release/acquire ordering.
     * Readers that can overlap production must use scanner_count_snapshot()
     * (or commandt_scanner_count_snapshot() through FFI), not a plain load.
     */
    unsigned count;

    str_t *candidates;

    /**
     * @internal
     *
     * Book-keeping detail, needed for call to `munmap()`.
     */
    ssize_t candidates_size;

    /**
     * @internal
     *
     * Book-keeping detail, needed for call to `munmap()`.
     */
    char *buffer;

    /**
     * @internal
     *
     * Book-keeping detail, needed for call to `munmap()`.
     */
    ssize_t buffer_size;

    /**
     * @internal
     *
     * Maximum number of candidates the scanner may ever hold. Used to size the
     * matcher's `haystacks` slab up front so it never has to move.
     */
    unsigned capacity;

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    int kind; // `scanner_kind_t`.

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    int fd; // Read end of the child's stdout pipe, or -1.

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    int pid; // Child PID, or -1.

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    unsigned drop; // Leading characters to drop from each candidate.

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    unsigned max_files; // Cap on candidate count, or 0 for unlimited.

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    int done; // Non-zero once production has finished.

    /**
     * @internal
     *
     * Streaming/async production state.
     */
    void *thread; // Producer `pthread_t *`, or NULL.
} scanner_t;

/**
 * @internal
 *
 * Opaque, persistent per-matcher worker pool (defined in `matcher.c`).
 */
typedef struct matcher_pool matcher_pool_t;

/**
 * @internal
 *
 * Reusable per-worker scoring scratch (defined in `score.h`).
 */
typedef struct score_scratch score_scratch_t;

/**
 * @internal
 *
 * Compact list of candidate indices with `haystack->score != 0.0f` from the
 * previous run, used to avoid rescanning proven non-matches on narrowing
 * queries.
 */
typedef struct {
    uint32_t *indices;
    unsigned count;
    unsigned capacity;
} active_list_t;

/**
 * @internal
 *
 * The matcher's instance state.
 */
typedef struct {
    /**
     * Note the matcher doesn't take ownership of the `scanner` as these can be
     * expensive to copy or recreate.
     */
    scanner_t *scanner;
    haystack_t *haystacks;

    bool always_show_dot_files;
    bool ignore_case;
    bool ignore_spaces;
    bool never_show_dot_files;
    bool smart_case;
    // bool sort;

    /**
     * Limit the number of returned results. Must be non-zero.
     */
    unsigned limit;
    unsigned threads;

    /**
     * The matcher owns reusable buffers for normalizing the caller's needle and
     * retaining the previous normalized needle for incremental narrowing.
     * `needle` and `last_needle` are non-owning views into `needle_buf` and
     * `last_needle_buf` (or `NULL` when no previous query is active). At the
     * end of a run, the two backing buffers are swapped so `last_needle`
     * retains the normalized query without copying or reallocating.
     */
    const char *needle;
    size_t needle_length;
    uint32_t needle_bitmask;

    const char *last_needle;
    size_t last_needle_length;

    char *needle_buf;
    size_t needle_buf_capacity;
    char *last_needle_buf;
    size_t last_needle_buf_capacity;

    /**
     * `haystacks` is a slab sized to the scanner's capacity; `haystacks_size` is
     * its byte size (for `munmap()`) and `initialized` tracks how many entries
     * have been set up so far (the rest are set up lazily as an async scanner
     * streams more candidates in).
     */
    size_t haystacks_size;
    unsigned initialized;

    /**
     * Persistent worker pool (see `matcher_pool_t`), reused across every run.
     * `NULL` when the matcher is configured for a single thread (there are no
     * background workers to pool).
     */
    matcher_pool_t *pool;

    /**
     * Reusable top-`limit` min-heap for the calling thread's stripe (background
     * workers each own their own `heap_t` inside `pool_worker_t`).
     */
    heap_t main_heap;

    /**
     * Reusable merge buffer sized to `threads * limit` entries for collecting
     * per-worker heaps before sorting on multi-threaded runs (`NULL` when
     * `threads == 1`, where `main_heap.entries` is sorted directly).
     */
    heap_entry_t *matches;

    /**
     * Reusable scoring scratch for the calling thread's stripe (background
     * workers each own their own scratch inside `pool_worker_t`).
     */
    score_scratch_t *scratch;

    /**
     * Compact active-candidate tracking for narrowing queries. `active` holds
     * the calling thread's stripe (background workers each own their own
     * `active_list_t` inside `pool_worker_t`). When `active_valid` is true, the
     * union of all per-slot active lists is a disjoint partition of every
     * candidate in `[0, active_covered)` with `score != 0.0f`, and
     * `active_total` is their combined count.
     */
    active_list_t active;
    unsigned active_total;
    unsigned active_covered;
    bool active_valid;
} matcher_t;

typedef struct {
    // Will roll-over in 2038, and as we're only using this for benchmarks, we
    // don't care.
    uint32_t seconds;
    uint32_t microseconds;
} benchmark_t;

/**
 * For benchmarking, returns number of seconds and microseconds since the epoch.
 *
 * Wrapper around `clock_gettime()`, because Lua's own `os.time()` only returns
 * integral numbers of seconds.
 */
COMMANDT_EXPORT benchmark_t commandt_epoch();

/**
 * Return number of processors on the current machine.
 */
COMMANDT_EXPORT unsigned commandt_processors();

#endif
