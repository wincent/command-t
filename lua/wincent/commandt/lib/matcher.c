/**
 * SPDX-FileCopyrightText: Copyright 2010-present Greg Hurrell and contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "matcher.h"

#include <assert.h> /* for assert */
#include <pthread.h> /* for pthread_create, pthread_join etc */
#include <stdatomic.h> /* for atomic_bool, atomic_compare_exchange_weak_explicit(), atomic_init(), atomic_load_explicit(), atomic_store_explicit() */
#include <stdbool.h> /* for bool */
#include <stddef.h> /* for offsetof(), size_t */
#include <stdint.h> /* for SIZE_MAX, UINT32_MAX, uint32_t, uint64_t */
#include <stdlib.h> /* for free(), posix_memalign(), qsort(), NULL */
#include <string.h> /* for memchr(), memcmp(), memcpy(), strlen() */

#ifdef __APPLE__
#include <dispatch/dispatch.h> /* for dispatch_semaphore_t and friends */
#else
#include <errno.h> /* for errno, EINTR */
#include <semaphore.h> /* for sem_t, sem_init(), sem_post(), sem_wait() */
#endif

#include "commandt.h" /* for active_list_t, haystack_t, matcher_t, scanner_t */
#include "compare.h" /* for commandt_cmp_alpha(), commandt_cmp_score(), commandt_cmp_str() */
#include "die.h" /* for die() */
#include "heap.h" /* for HEAP_PEEK(), heap_destroy(), heap_entry_t, heap_insert(), heap_replace_top(), heap_t */
#include "scanner.h" /* for scanner_count_snapshot() */
#include "score.h" /* for HAYSTACK_BITMASK_COMPUTED, UNSET_HAYSTACK_BITMASK, UNSET_NEEDLE_BITMASK, UNSET_SCORE, commandt_haystack_bitmask_computed(), commandt_haystack_char_bit(), commandt_score_max_viable_length(), commandt_score_scratch_destroy(), commandt_score_scratch_init(), commandt_score_with_scratch(), score_scratch_t */
#include "str.h" /* for str_t */
#include "xmalloc.h" /* for xmalloc(), xrealloc() */
#include "xmap.h" /* for xmap(), xmunmap() */

// Avoid the overhead of threading when search space is small.
#define THREAD_THRESHOLD 1000

// Switch a narrowing query from a full linear scan to iterating the compact
// active-candidate index lists once active candidates drop to at most
// `1 / ACTIVE_THRESHOLD_DIVISOR` of the previously covered candidates.
#define ACTIVE_THRESHOLD_DIVISOR 2

// Arbitrary limit to stop people from doing self-harm.
#define MAX_THREADS 128

_Static_assert(
    sizeof(unsigned) <= sizeof(uint32_t), "candidate indices must fit in uint32_t"
);
_Static_assert(
    sizeof(float) == sizeof(uint32_t),
    "global_threshold_bits stores IEEE-754 float bits in uint32_t"
);

// Each worker processes a chunk of 64 consecutive candidates at a time to
// maximize CPU cache locality and amortize global threshold refreshes.
#define CHUNK_SIZE 64

// Cache line size used to pad the per-worker pool slots so that one worker
// writing its results never invalidates a neighbouring worker's (or the main
// thread's) cache line. 128 bytes covers Apple Silicon's 128-byte cache lines
// (and hardware prefetch pairing); it is harmless over-padding on x86-64's
// 64-byte lines.
#define CACHELINE 128

_Static_assert(
    (CHUNK_SIZE * sizeof(haystack_t)) % CACHELINE == 0,
    "Worker haystack chunks must be cache-line aligned"
);

typedef struct {
    unsigned worker_count;
    unsigned worker_index;
    matcher_t *matcher;
    score_scratch_t *scratch;
    active_list_t *active;
    heap_t *heap;
    _Atomic uint32_t *global_threshold_bits;

    // May need to temporarily override matcher as a result of smart_case.
    bool ignore_case;
    bool sort_by_score;

    // Snapshot of the scanner's candidate count for this run (an async scanner's
    // count may keep growing, but a single run works against a fixed snapshot).
    unsigned candidate_count;

    // When `use_active` is true, iterate the active-candidate index list(s)
    // covering `[0, active_covered)` and scan newly streamed candidates in
    // `[active_covered, candidate_count)`. Otherwise scan `[0, candidate_count)`
    // linearly, recording surviving indices into `active` if `record_active`.
    unsigned active_covered;
    unsigned record_limit;
    bool *active_overflow;
    bool use_active;
    bool record_active;
} worker_args_t;

// A one-shot wake primitive (a binary semaphore) used to build the matcher's
// fork/join barrier. Every edge is single-producer/single-consumer, so there is
// never any lock contention: the main thread posts `go` and a worker waits on
// it; the worker posts `done` and the main thread waits on it. POSIX unnamed
// semaphores are unsupported on macOS (`sem_init()` fails with `ENOSYS`), so we
// use a GCD dispatch semaphore there and a POSIX semaphore everywhere else.
#ifdef __APPLE__
typedef dispatch_semaphore_t signal_t;

static inline void signal_init(signal_t *signal) {
    *signal = dispatch_semaphore_create(0);
}

static inline void signal_destroy(signal_t *signal) {
    dispatch_release(*signal);
}

static inline void signal_post(signal_t *signal) {
    dispatch_semaphore_signal(*signal);
}

static inline void signal_wait(signal_t *signal) {
    dispatch_semaphore_wait(*signal, DISPATCH_TIME_FOREVER);
}
#else
typedef sem_t signal_t;

static inline void signal_init(signal_t *signal) {
    if (sem_init(signal, 0, 0) != 0) {
        die("sem_init() failed", errno);
    }
}

static inline void signal_destroy(signal_t *signal) {
    sem_destroy(signal);
}

static inline void signal_post(signal_t *signal) {
    if (sem_post(signal) != 0) {
        die("sem_post() failed", errno);
    }
}

static inline void signal_wait(signal_t *signal) {
    // `sem_wait()` can return early if interrupted by a signal; just retry.
    while (sem_wait(signal) != 0) {
        if (errno == EINTR) {
            continue;
        }
        die("sem_wait() failed", errno);
    }
}
#endif

// A single pooled worker. `commandt_matcher_run()` publishes `args` while the
// worker is parked (so no lock is needed), posts `go`, and later waits on
// `done` before reading `heap`. The semaphore posts/waits provide the
// release/acquire ordering that makes those writes visible across threads.
typedef struct {
    // Pad each slot onto its own cache line to avoid false sharing between
    // workers (and the main thread) as they write `args`/`heap`.
    _Alignas(CACHELINE) worker_args_t args;
    heap_t heap;
    signal_t go;
    signal_t done;
    pthread_t thread;
    matcher_pool_t *pool;
    score_scratch_t scratch;
    active_list_t active;
    bool active_overflow;
} pool_worker_t;

// A persistent pool of background workers, created once per matcher and reused
// across every run. The main thread always handles the final stripe itself, so
// the pool only holds `matcher->threads - 1` background threads.
struct matcher_pool {
    unsigned worker_count;
    atomic_bool shutdown;
    // Shared lower bound on the global `limit`-th score (IEEE-754 bit pattern
    // of a non-negative `float`), monotonically raised by workers whose local
    // heap is full. Padded onto its own cache line away from the pool header
    // and the per-worker slots.
    _Alignas(CACHELINE) _Atomic uint32_t global_threshold_bits;
    pool_worker_t workers[];
};

_Static_assert(
    offsetof(matcher_pool_t, global_threshold_bits) >= CACHELINE,
    "global_threshold_bits must not share a cache line with pool metadata"
);
_Static_assert(
    offsetof(matcher_pool_t, workers) -
            offsetof(matcher_pool_t, global_threshold_bits) >=
        CACHELINE,
    "global_threshold_bits must not share a cache line with worker slots"
);
_Static_assert(
    sizeof(pool_worker_t) % CACHELINE == 0,
    "pool_worker_t slots must be cache-line sized to prevent false sharing"
);

// Forward declarations.
static void active_list_grow(active_list_t *list, unsigned needed);
static void aligned_heap_init(heap_t *heap, unsigned capacity);
static uint32_t calculate_bitmask(const char *str, unsigned long length);
static int cmp_alpha_p(const void *a, const void *b);
static int cmp_score_p(const void *a, const void *b);
static void get_matches(const worker_args_t *worker_args);
static matcher_pool_t *pool_create(unsigned worker_count, unsigned limit);
static void pool_destroy(matcher_pool_t *pool);
static void *pool_worker_run(void *arg);

static void aligned_heap_init(heap_t *heap, unsigned capacity) {
    assert(capacity > 0);
    size_t size = (size_t)capacity * sizeof(heap_entry_t);
    heap_entry_t *entries = NULL;
    int err = posix_memalign((void **)&entries, CACHELINE, size);
    if (err != 0) {
        die("posix_memalign() failed", err);
    }
    heap->count = 0;
    heap->capacity = capacity;
    heap->entries = entries;
}

static inline void active_list_init(active_list_t *list) {
    list->indices = NULL;
    list->count = 0;
    list->capacity = 0;
}

static inline void active_list_destroy(active_list_t *list) {
    free(list->indices);
    active_list_init(list);
}

static __attribute__((noinline)) void active_list_grow(
    active_list_t *list, unsigned needed
) {
    unsigned capacity = list->capacity ? list->capacity : 256;
    while (capacity < needed) {
        if (capacity > UINT32_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    list->indices = xrealloc(list->indices, (size_t)capacity * sizeof(uint32_t));
    list->capacity = capacity;
}

static void *pool_worker_run(void *arg) {
    pool_worker_t *worker = arg;
    for (;;) {
        signal_wait(&worker->go);
        if (atomic_load_explicit(&worker->pool->shutdown, memory_order_acquire)) {
            break;
        }
        get_matches(&worker->args);
        signal_post(&worker->done);
    }
    return NULL;
}

static matcher_pool_t *pool_create(unsigned worker_count, unsigned limit) {
    size_t size =
        sizeof(matcher_pool_t) + (size_t)worker_count * sizeof(pool_worker_t);

    // `malloc()` only guarantees `max_align_t` alignment, but the per-worker
    // slots are over-aligned to a cache line, so allocate to that boundary.
    matcher_pool_t *pool = NULL;
    int err = posix_memalign((void **)&pool, CACHELINE, size);
    if (err != 0) {
        die("posix_memalign() failed", err);
    }

    pool->worker_count = worker_count;
    atomic_store_explicit(&pool->shutdown, false, memory_order_relaxed);
    atomic_init(&pool->global_threshold_bits, 0);

    for (unsigned i = 0; i < worker_count; i++) {
        pool_worker_t *worker = &pool->workers[i];
        worker->pool = pool;
        aligned_heap_init(&worker->heap, limit);
        commandt_score_scratch_init(&worker->scratch);
        active_list_init(&worker->active);
        worker->active_overflow = false;
        signal_init(&worker->go);
        signal_init(&worker->done);
        err = pthread_create(&worker->thread, NULL, pool_worker_run, worker);
        if (err != 0) {
            die("pthread_create() failed", err);
        }
    }

    return pool;
}

static void pool_destroy(matcher_pool_t *pool) {
    if (!pool) {
        return;
    }

    // Ask every worker to exit, then wait for and clean up each one. Like every
    // other matcher entry point this only runs on the single owning thread with
    // no run in flight, so the workers are guaranteed to be parked on `go`.
    atomic_store_explicit(&pool->shutdown, true, memory_order_release);
    for (unsigned i = 0; i < pool->worker_count; i++) {
        signal_post(&pool->workers[i].go);
    }
    for (unsigned i = 0; i < pool->worker_count; i++) {
        pthread_join(pool->workers[i].thread, NULL);
        heap_destroy(&pool->workers[i].heap);
        commandt_score_scratch_destroy(&pool->workers[i].scratch);
        active_list_destroy(&pool->workers[i].active);
        signal_destroy(&pool->workers[i].go);
        signal_destroy(&pool->workers[i].done);
    }

    free(pool);
}

static inline void haystack_init(haystack_t *haystack, const str_t *candidate) {
    haystack->bitmask = UNSET_HAYSTACK_BITMASK;
    haystack->score = UNSET_SCORE;
    haystack->length = candidate->length > (size_t)UINT32_MAX
        ? UINT32_MAX
        : (uint32_t)candidate->length;
    haystack->first_dot = UNSET_FIRST_DOT;
}

matcher_t *commandt_matcher_new(
    scanner_t *scanner,
    bool always_show_dot_files,
    bool ignore_case,
    bool ignore_spaces,
    unsigned limit,
    bool never_show_dot_files,
    bool smart_case,
    uint64_t threads
) {
    assert(limit > 0);
    assert(threads > 0);
    if (threads > MAX_THREADS) {
        threads = MAX_THREADS;
    }

    matcher_t *matcher = xmalloc(sizeof(matcher_t));
    matcher->scanner = scanner;

    // Size the haystacks slab to the scanner's capacity so it never has to move
    // as an async scanner streams more candidates in; it is a sparse mmap, so
    // the reservation only costs physical memory for entries actually touched.
    unsigned capacity = scanner->capacity;
    matcher->haystacks_size = (size_t)capacity * sizeof(haystack_t);
    matcher->haystacks = capacity ? xmap(matcher->haystacks_size) : NULL;

    unsigned count = scanner_count_snapshot(scanner);
    for (unsigned i = 0; i < count; i++) {
        haystack_init(&matcher->haystacks[i], &scanner->candidates[i]);
    }
    matcher->initialized = count;

    matcher->always_show_dot_files = always_show_dot_files;
    matcher->ignore_case = ignore_case;
    matcher->ignore_spaces = ignore_spaces;
    matcher->never_show_dot_files = never_show_dot_files;
    matcher->smart_case = smart_case;
    matcher->limit = limit;
    matcher->threads = (unsigned int)threads;
    matcher->needle = NULL;
    matcher->needle_length = 0;
    matcher->needle_bitmask = UNSET_NEEDLE_BITMASK;
    matcher->last_needle = NULL;
    matcher->last_needle_length = 0;
    matcher->needle_buf = NULL;
    matcher->needle_buf_capacity = 0;
    matcher->last_needle_buf = NULL;
    matcher->last_needle_buf_capacity = 0;

    // Create the persistent worker pool once, here, rather than spawning and
    // joining threads on every `commandt_matcher_run()`. The main thread always
    // handles the final stripe itself, so the pool only needs `threads - 1`
    // background workers; a single-threaded matcher needs none.
    matcher->pool =
        matcher->threads > 1 ? pool_create(matcher->threads - 1, limit) : NULL;
    aligned_heap_init(&matcher->main_heap, limit);
    if (matcher->threads > 1) {
        size_t matches_size =
            (size_t)matcher->threads * limit * sizeof(heap_entry_t);
        heap_entry_t *matches = NULL;
        int err = posix_memalign((void **)&matches, CACHELINE, matches_size);
        if (err != 0) {
            die("posix_memalign() failed", err);
        }
        matcher->matches = matches;
    } else {
        matcher->matches = NULL;
    }
    matcher->scratch = xmalloc(sizeof(score_scratch_t));
    commandt_score_scratch_init(matcher->scratch);
    active_list_init(&matcher->active);
    matcher->active_total = 0;
    matcher->active_covered = 0;
    matcher->active_valid = false;

    return matcher;
}

void commandt_matcher_free(matcher_t *matcher) {
    // Note that we don't free the scanner here (the scanner's owner is
    // responsible for freeing it).
    pool_destroy(matcher->pool);
    heap_destroy(&matcher->main_heap);
    free(matcher->matches);
    active_list_destroy(&matcher->active);
    commandt_score_scratch_destroy(matcher->scratch);
    free(matcher->scratch);
    if (matcher->haystacks && matcher->haystacks_size) {
        xmunmap(matcher->haystacks, matcher->haystacks_size);
    }
    free(matcher->needle_buf);
    free(matcher->last_needle_buf);
    free(matcher);
}

result_t *commandt_matcher_run(matcher_t *matcher, const char *needle) {
    scanner_t *scanner = matcher->scanner;
    unsigned candidate_count = scanner_count_snapshot(scanner);
    unsigned limit = matcher->limit;
    unsigned matches_count = 0;

    // An async scanner may have streamed in more candidates since the last run
    // (or since `matcher_new()`); initialize their haystacks now. `count` only
    // grows and every entry below `candidate_count` is immutable, so no further
    // synchronization is needed.
    for (unsigned i = matcher->initialized; i < candidate_count; i++) {
        haystack_init(&matcher->haystacks[i], &scanner->candidates[i]);
    }
    matcher->initialized = candidate_count;

    size_t needle_length = strlen(needle);
    if (needle_length + 1 > matcher->needle_buf_capacity) {
        size_t capacity =
            matcher->needle_buf_capacity ? matcher->needle_buf_capacity : 64;
        while (capacity < needle_length + 1) {
            if (capacity > SIZE_MAX / 2) {
                capacity = needle_length + 1;
                break;
            }
            capacity *= 2;
        }
        matcher->needle_buf = xrealloc(matcher->needle_buf, capacity);
        matcher->needle_buf_capacity = capacity;
    }
    char *needle_copy = matcher->needle_buf;
    memcpy(needle_copy, needle, needle_length + 1);

    // Downcase needle if required.
    bool ignore_case = matcher->ignore_case;

    if (matcher->ignore_case || matcher->smart_case) {
        for (size_t i = 0; i < needle_length; i++) {
            char c = needle_copy[i];
            if (c >= 'A' && c <= 'Z') {
                if (matcher->smart_case) {
                    ignore_case = false;
                    break;
                } else {
                    needle_copy[i] = c + 'a' - 'A'; // Add 32 to downcase.
                }
            }
        }
    }

    // Delete spaces from needle if required.
    if (matcher->ignore_spaces) {
        size_t src = 0;
        size_t dest = 0;
        while (src < needle_length) {
            char c = needle_copy[src];
            if (c != ' ') {
                if (dest == src) {
                    dest++;
                } else {
                    needle_copy[dest++] = c;
                }
            }
            src++;
        }
        needle_copy[dest] = '\0';
        needle_length -= src - dest;
    }

    matcher->needle = needle_copy;
    matcher->needle_length = needle_length;
    matcher->needle_bitmask = calculate_bitmask(matcher->needle, needle_length);

    if (matcher->last_needle) {
        // Check whether current search extends previous search; if so, we can
        // skip all the non-matches from last time without looking at them.
        bool is_extension = needle_length >= matcher->last_needle_length &&
            (matcher->last_needle_length == 0 ||
             memcmp(
                 matcher->needle, matcher->last_needle, matcher->last_needle_length
             ) == 0);
        if (!is_extension) {
            matcher->last_needle = NULL;
            matcher->last_needle_length = 0;
            matcher->active_valid = false;
            matcher->active_total = 0;
            matcher->active_covered = 0;
        }
    }

    bool narrowing = matcher->last_needle != NULL;
    bool use_active = narrowing && needle_length > 0 && matcher->active_valid &&
        matcher->active_covered > 0 &&
        matcher->active_total <=
            matcher->active_covered / ACTIVE_THRESHOLD_DIVISOR;
    bool record_active = !use_active && needle_length > 0 && candidate_count > 0;
    unsigned active_covered = use_active ? matcher->active_covered : 0;

    unsigned work_count = use_active
        ? matcher->active_total + (candidate_count - active_covered)
        : candidate_count;
    unsigned worker_count = matcher->threads > 0 ? matcher->threads : 1;
    if (work_count < THREAD_THRESHOLD) {
        worker_count = 1;
    }

    // Per-worker cap when recording a fresh active list during a full scan.
    // Once a worker's stripe clearly exceeds its share of the active-list
    // threshold, it aborts recording and finishes in the plain scan loop so
    // high-survival queries (like 1-2 character prefixes) avoid unnecessary
    // writes and reallocations.
    unsigned record_limit = 0;
    if (record_active) {
        unsigned max_total = candidate_count / ACTIVE_THRESHOLD_DIVISOR;
        if (worker_count == 1) {
            record_limit = max_total;
        } else {
            unsigned per_worker = (max_total / worker_count) * 2 + 64;
            record_limit = per_worker < max_total ? per_worker : max_total;
        }
    }

    // The empty query and the lone "." query are ordered alphabetically;
    // otherwise we sort by score.
    bool sort_by_score =
        !(needle_length == 0 ||
          (needle_length == 1 && matcher->needle[0] == '.'));

    // Clear background worker active counts before a single-threaded full scan
    // so no stale indices from an earlier pooled run can survive into a later
    // narrowing run.
    matcher_pool_t *pool = matcher->pool;
    if (!use_active && worker_count == 1 && pool) {
        for (unsigned i = 0; i < pool->worker_count; i++) {
            pool->workers[i].active.count = 0;
        }
    }

    // Reset the shared threshold before waking workers on multi-threaded
    // score-sorted queries. Disabled on single-threaded and alphabetical runs.
    _Atomic uint32_t *global_threshold_bits = NULL;
    if (worker_count > 1 && sort_by_score) {
        global_threshold_bits = &pool->global_threshold_bits;
        atomic_store_explicit(global_threshold_bits, 0, memory_order_relaxed);
    }

    // Get unsorted matches.

    // Wake `worker_count - 1` pooled background workers to process their stripes
    // in parallel, then process the final stripe on this (the calling) thread
    // while they run. Because `commandt_matcher_run()` is only ever called from
    // a single thread (Neovim's main loop), the pool is quiescent on entry, so
    // we can publish each worker's arguments without a lock; the `go` post
    // carries the release barrier that makes them visible to the worker.
    for (unsigned i = 0; i + 1 < worker_count; i++) {
        pool_worker_t *worker = &pool->workers[i];
        worker->active_overflow = false;
        worker->args.worker_count = worker_count;
        worker->args.worker_index = i;
        worker->args.matcher = matcher;
        worker->args.scratch = &worker->scratch;
        worker->args.active = &worker->active;
        worker->args.heap = &worker->heap;
        worker->args.global_threshold_bits = global_threshold_bits;
        worker->args.ignore_case = ignore_case;
        worker->args.sort_by_score = sort_by_score;
        worker->args.candidate_count = candidate_count;
        worker->args.active_covered = active_covered;
        worker->args.record_limit = record_limit;
        worker->args.active_overflow = &worker->active_overflow;
        worker->args.use_active = use_active;
        worker->args.record_active = record_active;
        signal_post(&worker->go);
    }

    bool main_overflow = false;
    {
        // Final stripe (`worker_index == worker_count - 1`) on the main thread.
        worker_args_t main_args = {
            .worker_count = worker_count,
            .worker_index = worker_count - 1,
            .matcher = matcher,
            .scratch = matcher->scratch,
            .active = &matcher->active,
            .heap = &matcher->main_heap,
            .global_threshold_bits = global_threshold_bits,
            .ignore_case = ignore_case,
            .sort_by_score = sort_by_score,
            .candidate_count = candidate_count,
            .active_covered = active_covered,
            .record_limit = record_limit,
            .active_overflow = &main_overflow,
            .use_active = use_active,
            .record_active = record_active,
        };
        get_matches(&main_args);
    }

    heap_entry_t *matches;
    if (worker_count == 1) {
        // Single-threaded run: sort the main heap's entries in place without
        // copying into `matcher->matches`.
        matches = matcher->main_heap.entries;
        matches_count = matcher->main_heap.count;
    } else {
        matches = matcher->matches;
        if (matcher->main_heap.count > 0) {
            memcpy(
                matches,
                matcher->main_heap.entries,
                matcher->main_heap.count * sizeof(heap_entry_t)
            );
            matches_count = matcher->main_heap.count;
        }

        // Collect each background worker's heap once it signals completion.
        for (unsigned i = 0; i + 1 < worker_count; i++) {
            pool_worker_t *worker = &pool->workers[i];
            signal_wait(&worker->done);
            heap_t *heap = &worker->heap;
            if (heap->count > 0) {
                memcpy(
                    matches + matches_count,
                    heap->entries,
                    heap->count * sizeof(heap_entry_t)
                );
                matches_count += heap->count;
            }
        }
    }

    if (use_active) {
        unsigned total_active = matcher->active.count;
        if (pool) {
            for (unsigned i = 0; i < pool->worker_count; i++) {
                total_active += pool->workers[i].active.count;
            }
        }
        matcher->active_total = total_active;
        matcher->active_covered = candidate_count;
        matcher->active_valid = true;
    } else if (record_active) {
        bool overflow = main_overflow;
        unsigned total_active = matcher->active.count;
        for (unsigned i = 0; i + 1 < worker_count; i++) {
            if (pool->workers[i].active_overflow) {
                overflow = true;
            }
            total_active += pool->workers[i].active.count;
        }
        if (overflow) {
            matcher->active_total = 0;
            matcher->active_covered = 0;
            matcher->active_valid = false;
        } else {
            matcher->active_total = total_active;
            matcher->active_covered = candidate_count;
            matcher->active_valid = true;
        }
    } else {
        matcher->active_total = 0;
        matcher->active_covered = 0;
        matcher->active_valid = false;
    }

    unsigned count = matches_count;
    if (count > 1) {
        if (!sort_by_score) {
            // Alphabetic order if search string is only "" or "."
            qsort(matches, count, sizeof(heap_entry_t), cmp_alpha_p);
        } else {
            qsort(matches, count, sizeof(heap_entry_t), cmp_score_p);
        }
    }

    result_t *results = xmalloc(sizeof(result_t));
    results->matches = xmalloc(limit * sizeof(str_t *));
    results->match_count = 0;
    results->candidate_count = candidate_count;

    for (unsigned i = 0; i < count && results->match_count < limit; i++) {
        if (matches[i].score > 0.0f) {
            results->matches[results->match_count++] = matches[i].candidate;
        }
    }

    // Save this state to potentially speed subsequent searches by swapping the
    // backing needle buffers rather than reallocating on every run.
    char *tmp_buf = matcher->last_needle_buf;
    size_t tmp_capacity = matcher->last_needle_buf_capacity;
    matcher->last_needle_buf = matcher->needle_buf;
    matcher->last_needle_buf_capacity = matcher->needle_buf_capacity;
    matcher->needle_buf = tmp_buf;
    matcher->needle_buf_capacity = tmp_capacity;
    matcher->last_needle = matcher->last_needle_buf;
    matcher->last_needle_length = needle_length;

    return results;
}

void commandt_result_free(result_t *result) {
    free(result->matches);
    free(result);
}

static uint32_t calculate_bitmask(const char *str, unsigned long length) {
    uint32_t mask = 0;
    for (unsigned long i = 0; i < length; i++) {
        mask |= commandt_haystack_char_bit((unsigned char)str[i]);
    }
    return mask & ~HAYSTACK_BITMASK_COMPUTED;
}

/**
 * Comparison function for use with `qsort()`.
 */
static int cmp_alpha_p(const void *a, const void *b) {
    const heap_entry_t *a_entry = a;
    const heap_entry_t *b_entry = b;
    return commandt_cmp_alpha(a_entry, b_entry);
}

/**
 * Comparison function for use with `qsort()`.
 */
static int cmp_score_p(const void *a, const void *b) {
    const heap_entry_t *a_entry = a;
    const heap_entry_t *b_entry = b;
    return commandt_cmp_score(a_entry, b_entry);
}

static inline uint32_t float_to_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static inline float bits_to_float(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static __attribute__((noinline)) float publish_global_threshold(
    _Atomic uint32_t *global_threshold_bits, float value
) {
    assert(value >= 0.0f);
    uint32_t desired = float_to_bits(value);
    uint32_t current =
        atomic_load_explicit(global_threshold_bits, memory_order_relaxed);
    while (bits_to_float(current) < value) {
        if (atomic_compare_exchange_weak_explicit(
                global_threshold_bits, &current, desired, memory_order_relaxed, memory_order_relaxed
            )) {
            return value;
        }
    }
    return bits_to_float(current);
}

static inline void refresh_global_threshold(
    _Atomic uint32_t *global_threshold_bits,
    size_t needle_length,
    float *threshold_p,
    size_t *max_viable_length_p
) {
    if (!global_threshold_bits) {
        return;
    }
    float global_threshold = bits_to_float(
        atomic_load_explicit(global_threshold_bits, memory_order_relaxed)
    );
    if (__builtin_expect(global_threshold > *threshold_p, 0)) {
        *threshold_p = global_threshold;
        *max_viable_length_p =
            commandt_score_max_viable_length(needle_length, global_threshold);
    }
}

/**
 * Evaluates a single candidate against the current query, updating `heap`,
 * `threshold_p`, `max_viable_length_p`, and (when the local heap is full and
 * its root raises the bound) `global_threshold_bits`. Returns `true` if the
 * candidate remains viable for future query extensions (`haystack->score !=
 * 0.0f`), or `false` if it is a proven non-match (`haystack->score == 0.0f`).
 */
static inline __attribute__((always_inline)) bool evaluate_candidate(
    haystack_t *haystack,
    str_t *candidate,
    matcher_t *matcher,
    score_scratch_t *scratch,
    heap_t *heap,
    bool ignore_case,
    bool narrowing,
    bool sort_by_score,
    uint32_t needle_bitmask,
    size_t needle_length,
    unsigned limit,
    float *threshold_p,
    size_t *max_viable_length_p,
    _Atomic uint32_t *global_threshold_bits
) {
    assert(needle_length > 0);

    // Run the bitmask prefilter before length pruning: `bitmask` sits in L1
    // alongside `score` and `length`, so candidates missing a required
    // character bucket are permanently marked `0.0f` for subsequent query
    // extensions without touching `scanner->candidates`.
    if (needle_bitmask != 0) {
        uint32_t bitmask = haystack->bitmask;
        if (commandt_haystack_bitmask_computed(bitmask) &&
            (needle_bitmask & bitmask) != needle_bitmask) {
            haystack->score = 0.0f;
            return false;
        }
    }

    size_t max_viable_length = *max_viable_length_p;
    if (max_viable_length != SIZE_MAX &&
        (haystack->length > max_viable_length ||
         (__builtin_expect(max_viable_length >= (size_t)UINT32_MAX, 0) &&
          haystack->length == UINT32_MAX &&
          candidate->length > max_viable_length))) {
        // We did not establish whether this candidate matches the current
        // query. A stale zero would incorrectly mark it as a known non-match if
        // the query is then extended.
        if (!narrowing && haystack->score == 0.0f) {
            haystack->score = UNSET_SCORE;
        }
        return true;
    }

    // A lone query dot can match any literal dot under the default or
    // always-show policy; alphabetical ordering discards its numeric score.
    // Keep using the scorer to initialize caches needed by later queries, and
    // for never-show's whole-path filtering. The dot-index cache is not needed
    // when hidden components are always allowed.
    float threshold = *threshold_p;
    float score;
    if (!sort_by_score && needle_length == 1 && !matcher->never_show_dot_files &&
        commandt_haystack_bitmask_computed(haystack->bitmask) &&
        (matcher->always_show_dot_files ||
         haystack->first_dot != UNSET_FIRST_DOT)) {
        score = memchr(candidate->contents, '.', candidate->length) ? 1.0f : 0.0f;
    } else {
        score = commandt_score_with_scratch(
            haystack, candidate, matcher, ignore_case, threshold, scratch
        );
    }

    if (score == 0.0f) {
        haystack->score = 0.0f;
        return false;
    }

    assert(score > 0.0f);

    // Alphabetical queries (lone ".") must select, not just display, results in
    // alphabetical order. Equal positive scores make the heap use its
    // alphabetical tiebreaker.
    if (!sort_by_score) {
        score = 1.0f;
    }
    haystack->score = score;

    // A worker using a shared `global_threshold` before its own local heap
    // fills may receive a positive partial score below `threshold` without
    // proving a complete match. Never insert any candidate scoring strictly
    // below `threshold` into the local heap (it cannot reach the global
    // top-`limit` anyway); keeping its nonzero `haystack->score` leaves it
    // eligible for future query extensions.
    if (sort_by_score && score < threshold) {
        return true;
    }

    heap_entry_t entry = {
        .score = score,
        .candidate = candidate,
    };
    if (heap->count == limit) {
        // Full heap: replace the worst entry (root) in place if this candidate
        // beats it, avoiding an insert-then-extract.
        if (commandt_cmp_score(&entry, &HEAP_PEEK(heap)) < 0) {
            heap_replace_top(heap, entry);
            if (sort_by_score) {
                float new_threshold = HEAP_PEEK(heap).score;
                if (new_threshold > threshold) {
                    if (global_threshold_bits) {
                        new_threshold = publish_global_threshold(
                            global_threshold_bits, new_threshold
                        );
                    }
                    *threshold_p = new_threshold;
                    *max_viable_length_p = commandt_score_max_viable_length(
                        needle_length, new_threshold
                    );
                }
            }
        }
    } else {
        heap_insert(heap, entry);
        if (sort_by_score && heap->count == limit) {
            float new_threshold = HEAP_PEEK(heap).score;
            if (new_threshold > threshold) {
                if (global_threshold_bits) {
                    new_threshold = publish_global_threshold(
                        global_threshold_bits, new_threshold
                    );
                }
                *threshold_p = new_threshold;
                *max_viable_length_p =
                    commandt_score_max_viable_length(needle_length, new_threshold);
            }
        }
    }

    return true;
}

static __attribute__((noinline)) unsigned compact_active_list(
    active_list_t *slot,
    haystack_t *haystacks,
    str_t *candidates,
    matcher_t *matcher,
    score_scratch_t *scratch,
    heap_t *heap,
    bool ignore_case,
    bool sort_by_score,
    uint32_t needle_bitmask,
    size_t needle_length,
    unsigned limit,
    float *threshold_p,
    size_t *max_viable_length_p,
    _Atomic uint32_t *global_threshold_bits
) {
    uint32_t *indices = slot->indices;
    unsigned in_count = slot->count;
    unsigned out_count = 0;
    float threshold = *threshold_p;
    size_t max_viable_length = *max_viable_length_p;
    for (unsigned chunk_start = 0; chunk_start < in_count;
         chunk_start += CHUNK_SIZE) {
        refresh_global_threshold(
            global_threshold_bits, needle_length, &threshold, &max_viable_length
        );
        unsigned chunk_end = chunk_start + CHUNK_SIZE;
        if (chunk_end > in_count) {
            chunk_end = in_count;
        }
        for (unsigned j = chunk_start; j < chunk_end; j++) {
            uint32_t idx = indices[j];
            haystack_t *haystack = haystacks + idx;
            assert(haystack->score != 0.0f);
            if (evaluate_candidate(
                    haystack,
                    candidates + idx,
                    matcher,
                    scratch,
                    heap,
                    ignore_case,
                    true,
                    sort_by_score,
                    needle_bitmask,
                    needle_length,
                    limit,
                    &threshold,
                    &max_viable_length,
                    global_threshold_bits
                )) {
                indices[out_count++] = idx;
            }
        }
    }
    *threshold_p = threshold;
    *max_viable_length_p = max_viable_length;
    slot->count = out_count;
    return out_count;
}

static __attribute__((noinline)) void scan_tail_active(
    active_list_t *active,
    unsigned out_count,
    unsigned start,
    unsigned candidate_count,
    unsigned worker_index,
    unsigned worker_count,
    unsigned chunk_size,
    haystack_t *haystacks,
    str_t *candidates,
    matcher_t *matcher,
    score_scratch_t *scratch,
    heap_t *heap,
    bool ignore_case,
    bool sort_by_score,
    uint32_t needle_bitmask,
    size_t needle_length,
    unsigned limit,
    float *threshold_p,
    size_t *max_viable_length_p,
    _Atomic uint32_t *global_threshold_bits
) {
    uint32_t *active_indices = active->indices;
    unsigned active_capacity = active->capacity;
    float threshold = *threshold_p;
    size_t max_viable_length = *max_viable_length_p;

    for (unsigned chunk_start = start + worker_index * chunk_size;
         chunk_start < candidate_count;
         chunk_start += worker_count * chunk_size) {
        refresh_global_threshold(
            global_threshold_bits, needle_length, &threshold, &max_viable_length
        );
        unsigned chunk_end = chunk_start + chunk_size;
        if (chunk_end > candidate_count) {
            chunk_end = candidate_count;
        }
        for (unsigned i = chunk_start; i < chunk_end; i++) {
            if (evaluate_candidate(
                    haystacks + i,
                    candidates + i,
                    matcher,
                    scratch,
                    heap,
                    ignore_case,
                    true,
                    sort_by_score,
                    needle_bitmask,
                    needle_length,
                    limit,
                    &threshold,
                    &max_viable_length,
                    global_threshold_bits
                )) {
                if (__builtin_expect(out_count == active_capacity, 0)) {
                    active_list_grow(active, out_count + 1);
                    active_indices = active->indices;
                    active_capacity = active->capacity;
                }
                active_indices[out_count++] = i;
            }
        }
    }

    *threshold_p = threshold;
    *max_viable_length_p = max_viable_length;
    active->count = out_count;
}

static __attribute__((noinline)) void scan_chunks_unrecorded(
    unsigned first_index,
    unsigned first_chunk_end,
    unsigned next_chunk_start,
    unsigned candidate_count,
    unsigned worker_count,
    unsigned chunk_size,
    haystack_t *haystacks,
    str_t *candidates,
    matcher_t *matcher,
    score_scratch_t *scratch,
    heap_t *heap,
    bool ignore_case,
    bool narrowing,
    bool sort_by_score,
    uint32_t needle_bitmask,
    size_t needle_length,
    unsigned limit,
    float *threshold_p,
    size_t *max_viable_length_p,
    _Atomic uint32_t *global_threshold_bits
) {
    float threshold = *threshold_p;
    size_t max_viable_length = *max_viable_length_p;

    for (unsigned i = first_index; i < first_chunk_end; i++) {
        haystack_t *haystack = haystacks + i;
        if (narrowing && haystack->score == 0.0f) {
            continue;
        }
        evaluate_candidate(
            haystack,
            candidates + i,
            matcher,
            scratch,
            heap,
            ignore_case,
            narrowing,
            sort_by_score,
            needle_bitmask,
            needle_length,
            limit,
            &threshold,
            &max_viable_length,
            global_threshold_bits
        );
    }

    for (unsigned chunk_start = next_chunk_start; chunk_start < candidate_count;
         chunk_start += worker_count * chunk_size) {
        refresh_global_threshold(
            global_threshold_bits, needle_length, &threshold, &max_viable_length
        );
        unsigned chunk_end = chunk_start + chunk_size;
        if (chunk_end > candidate_count) {
            chunk_end = candidate_count;
        }
        for (unsigned i = chunk_start; i < chunk_end; i++) {
            haystack_t *haystack = haystacks + i;
            if (narrowing && haystack->score == 0.0f) {
                continue;
            }
            evaluate_candidate(
                haystack,
                candidates + i,
                matcher,
                scratch,
                heap,
                ignore_case,
                narrowing,
                sort_by_score,
                needle_bitmask,
                needle_length,
                limit,
                &threshold,
                &max_viable_length,
                global_threshold_bits
            );
        }
    }

    *threshold_p = threshold;
    *max_viable_length_p = max_viable_length;
}

static __attribute__((noinline)) void scan_empty(
    unsigned worker_index,
    unsigned worker_count,
    unsigned chunk_size,
    unsigned candidate_count,
    haystack_t *haystacks,
    str_t *candidates,
    matcher_t *matcher,
    heap_t *heap,
    unsigned limit
) {
    bool filter_dots =
        matcher->never_show_dot_files || !matcher->always_show_dot_files;
    const str_t *worst = NULL;
    int worst0 = -1;

    for (unsigned chunk_start = worker_index * chunk_size;
         chunk_start < candidate_count;
         chunk_start += worker_count * chunk_size) {
        unsigned chunk_end = chunk_start + chunk_size;
        if (chunk_end > candidate_count) {
            chunk_end = candidate_count;
        }
        haystack_t *haystack = haystacks + chunk_start;
        str_t *candidate = candidates + chunk_start;
        unsigned count = chunk_end - chunk_start;
        for (unsigned j = 0; j < count; j++, haystack++, candidate++) {
            uint32_t bitmask = haystack->bitmask;
            int32_t first_dot = haystack->first_dot;
            if (__builtin_expect(
                    commandt_haystack_bitmask_computed(bitmask) &&
                        (first_dot != UNSET_FIRST_DOT || !filter_dots),
                    1
                )) {
                if (__builtin_expect(filter_dots && first_dot >= 0, 0)) {
                    haystack->score = -1.0f;
                    continue;
                }
                haystack->score = 1.0f;
            } else {
                float score = commandt_score_with_scratch(
                    haystack, candidate, matcher, false, 0.0f, NULL
                );
                haystack->score = score;
                if (score <= 0.0f) {
                    continue;
                }
            }

            if (__builtin_expect(worst != NULL, 1)) {
                int cand0 = haystack->length > 0
                    ? (int)(unsigned char)candidate->contents[0]
                    : -1;
                if (__builtin_expect(cand0 > worst0, 1)) {
                    continue;
                }
                if (cand0 < worst0 || commandt_cmp_str(candidate, worst) < 0) {
                    heap_entry_t entry = {
                        .score = 1.0f,
                        .candidate = candidate,
                    };
                    heap_replace_top(heap, entry);
                    worst = HEAP_PEEK(heap).candidate;
                    worst0 = worst->length > 0
                        ? (int)(unsigned char)worst->contents[0]
                        : -1;
                }
            } else {
                heap_entry_t entry = {
                    .score = 1.0f,
                    .candidate = candidate,
                };
                heap_insert(heap, entry);
                if (heap->count == limit) {
                    worst = HEAP_PEEK(heap).candidate;
                    worst0 = worst->length > 0
                        ? (int)(unsigned char)worst->contents[0]
                        : -1;
                }
            }
        }
    }
}

static void get_matches(const worker_args_t *worker_args) {
    unsigned worker_count = worker_args->worker_count;
    unsigned worker_index = worker_args->worker_index;
    matcher_t *matcher = worker_args->matcher;
    score_scratch_t *scratch = worker_args->scratch;
    active_list_t *active = worker_args->active;
    heap_t *heap = worker_args->heap;
    _Atomic uint32_t *global_threshold_bits = worker_args->global_threshold_bits;
    bool ignore_case = worker_args->ignore_case;
    bool sort_by_score = worker_args->sort_by_score;
    unsigned candidate_count = worker_args->candidate_count;
    size_t needle_length = matcher->needle_length;
    bool narrowing = matcher->last_needle != NULL;
    haystack_t *haystacks = matcher->haystacks;
    str_t *candidates = matcher->scanner->candidates;
    uint32_t needle_bitmask = matcher->needle_bitmask;
    unsigned limit = matcher->limit;

    assert(!global_threshold_bits || sort_by_score);
    assert(heap->capacity == limit);

    heap->count = 0;

    // Effective pruning threshold: the maximum of this worker's full-heap root
    // score and the highest `global_threshold` observed from other workers.
    // `max_viable_length` tracks the longest candidate that can still reach
    // `threshold`. Both are updated only when `threshold` strictly increases.
    float threshold = 0.0f;
    size_t max_viable_length = SIZE_MAX;

    unsigned chunk_size = CHUNK_SIZE;

    if (needle_length == 0) {
        assert(!worker_args->use_active);
        assert(!worker_args->record_active);
        assert(!sort_by_score);
        scan_empty(
            worker_index,
            worker_count,
            chunk_size,
            candidate_count,
            haystacks,
            candidates,
            matcher,
            heap,
            limit
        );
        return;
    }

    if (worker_args->use_active) {
        unsigned active_covered = worker_args->active_covered;
        if (worker_count == 1 && matcher->pool) {
            // Single-threaded active run: iterate every worker slot's active
            // list plus the main slot sequentially on the calling thread
            // without waking the pool.
            matcher_pool_t *pool = matcher->pool;
            for (unsigned w = 0; w < pool->worker_count; w++) {
                if (pool->workers[w].active.count > 0) {
                    compact_active_list(
                        &pool->workers[w].active,
                        haystacks,
                        candidates,
                        matcher,
                        scratch,
                        heap,
                        ignore_case,
                        sort_by_score,
                        needle_bitmask,
                        needle_length,
                        limit,
                        &threshold,
                        &max_viable_length,
                        global_threshold_bits
                    );
                }
            }
        }

        unsigned out_count = 0;
        if (active->count > 0) {
            out_count = compact_active_list(
                active,
                haystacks,
                candidates,
                matcher,
                scratch,
                heap,
                ignore_case,
                sort_by_score,
                needle_bitmask,
                needle_length,
                limit,
                &threshold,
                &max_viable_length,
                global_threshold_bits
            );
        }

        if (active_covered < candidate_count) {
            scan_tail_active(
                active,
                out_count,
                active_covered,
                candidate_count,
                worker_index,
                worker_count,
                chunk_size,
                haystacks,
                candidates,
                matcher,
                scratch,
                heap,
                ignore_case,
                sort_by_score,
                needle_bitmask,
                needle_length,
                limit,
                &threshold,
                &max_viable_length,
                global_threshold_bits
            );
        }

        return;
    }

    if (worker_args->record_active) {
        uint32_t *active_indices = active->indices;
        unsigned active_capacity = active->capacity;
        unsigned active_count = 0;
        unsigned record_limit = worker_args->record_limit;

        for (unsigned chunk_start = worker_index * chunk_size;
             chunk_start < candidate_count;
             chunk_start += worker_count * chunk_size) {
            refresh_global_threshold(
                global_threshold_bits, needle_length, &threshold, &max_viable_length
            );
            unsigned chunk_end = chunk_start + chunk_size;
            if (chunk_end > candidate_count) {
                chunk_end = candidate_count;
            }
            for (unsigned i = chunk_start; i < chunk_end; i++) {
                haystack_t *haystack = haystacks + i;
                if (narrowing && haystack->score == 0.0f) {
                    // Skip over this candidate because it didn't match last
                    // time and it can't match this time either.
                    continue;
                }
                if (evaluate_candidate(
                        haystack,
                        candidates + i,
                        matcher,
                        scratch,
                        heap,
                        ignore_case,
                        narrowing,
                        sort_by_score,
                        needle_bitmask,
                        needle_length,
                        limit,
                        &threshold,
                        &max_viable_length,
                        global_threshold_bits
                    )) {
                    if (__builtin_expect(active_count >= record_limit, 0)) {
                        active->count = 0;
                        *worker_args->active_overflow = true;
                        scan_chunks_unrecorded(
                            i + 1,
                            chunk_end,
                            chunk_start + worker_count * chunk_size,
                            candidate_count,
                            worker_count,
                            chunk_size,
                            haystacks,
                            candidates,
                            matcher,
                            scratch,
                            heap,
                            ignore_case,
                            narrowing,
                            sort_by_score,
                            needle_bitmask,
                            needle_length,
                            limit,
                            &threshold,
                            &max_viable_length,
                            global_threshold_bits
                        );
                        return;
                    }
                    if (__builtin_expect(active_count == active_capacity, 0)) {
                        active_list_grow(active, active_count + 1);
                        active_indices = active->indices;
                        active_capacity = active->capacity;
                    }
                    active_indices[active_count++] = i;
                }
            }
        }
        active->count = active_count;
        return;
    }

    scan_chunks_unrecorded(
        0,
        0,
        worker_index * chunk_size,
        candidate_count,
        worker_count,
        chunk_size,
        haystacks,
        candidates,
        matcher,
        scratch,
        heap,
        ignore_case,
        narrowing,
        sort_by_score,
        needle_bitmask,
        needle_length,
        limit,
        &threshold,
        &max_viable_length,
        global_threshold_bits
    );
}
