-- SPDX-FileCopyrightText: Copyright 2026-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local ffi = require('ffi')
local c = require('wincent.commandt.private.lib.c')
local matcher_new = require('wincent.commandt.private.lib.matcher_new')
local matcher_run = require('wincent.commandt.private.lib.matcher_run')
local scanner_new_copy = require('wincent.commandt.private.lib.scanner_new_copy')

-- Compare one calling thread with pooled matchers on the same candidate order.
-- At least 1,000 candidates are needed to actually dispatch work to the pool.
-- Meaningful candidates are placed in different 64-candidate worker stripes;
-- the repeated filler only makes the input large enough to exercise threading.
describe('single-threaded versus pooled matchers', function()
  local scanners = {}
  local matchers = {}

  local function get_matcher(paths, options)
    local scanner = scanner_new_copy(paths)
    local matcher = matcher_new(scanner, options)
    scanners[#scanners + 1] = scanner
    matchers[#matchers + 1] = matcher
    return {
      match = function(query)
        local result = matcher_run(matcher, query)
        local matches = {}
        for i = 0, result.match_count - 1 do
          local candidate = result.matches[i]
          matches[#matches + 1] = ffi.string(candidate.contents, candidate.length)
        end
        c.commandt_result_free(ffi.gc(result, nil))
        return matches
      end,
    }
  end

  after(function()
    for _, matcher in ipairs(matchers) do
      c.commandt_matcher_free(ffi.gc(matcher, nil))
    end
    for _, scanner in ipairs(scanners) do
      c.commandt_scanner_free(ffi.gc(scanner, nil))
    end
    matchers = {}
    scanners = {}
  end)

  it('returns the same top three across two and four workers, including ties and the final partial stripe', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    paths[1] = 'z.ab'
    paths[65] = 'y.ab'
    paths[129] = 'x.ab'
    paths[193] = 'w.ab'
    paths[257] = 'v.ab'
    paths[1025] = 'ab'

    local single = get_matcher(paths, { height = 3, threads = 1 })
    local two_workers = get_matcher(paths, { height = 3, threads = 2 })
    local four_workers = get_matcher(paths, { height = 3, threads = 4 })

    expect(single.match('ab')).to_equal({ 'ab', 'v.ab', 'w.ab' })
    expect(two_workers.match('ab')).to_equal({ 'ab', 'v.ab', 'w.ab' })
    expect(four_workers.match('ab')).to_equal({ 'ab', 'v.ab', 'w.ab' })
  end)

  it('agrees across query extensions, deletions, replacements, repeats, and case changes', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    paths[1] = 'a'
    paths[65] = 'ab'
    paths[129] = 'aB'
    paths[193] = 'abc'
    paths[257] = 'Ab'
    paths[385] = 'AB'
    paths[577] = 'x/a'
    paths[1025] = 'a/b'

    local single = get_matcher(paths, { height = 3, threads = 1 })
    local pooled = get_matcher(paths, { height = 3, threads = 4 })

    expect(single.match('!')).to_equal({})
    expect(pooled.match('!')).to_equal({})
    expect(pooled.match('a')).to_equal(single.match('a'))
    expect(pooled.match('ab')).to_equal(single.match('ab'))
    expect(pooled.match('abc')).to_equal(single.match('abc'))
    expect(pooled.match('ab')).to_equal(single.match('ab'))
    expect(pooled.match('aB')).to_equal(single.match('aB'))
    expect(pooled.match('ab')).to_equal(single.match('ab'))
    expect(pooled.match('ab')).to_equal(single.match('ab'))
    expect(pooled.match('filler')).to_equal(single.match('filler'))
    expect(pooled.match('')).to_equal(single.match(''))
  end)

  it('selects the same alphabetical top three for cold and repeated dot queries across worker stripes', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    paths[1] = 'z.'
    paths[65] = 'y.'
    paths[129] = 'x.'
    paths[193] = 'a.b'
    paths[257] = 'b.c'
    paths[321] = 'c.d'

    local single = get_matcher(paths, { height = 3, threads = 1 })
    local pooled = get_matcher(paths, { height = 3, threads = 4 })

    expect(single.match('.')).to_equal({ 'a.b', 'b.c', 'c.d' })
    expect(pooled.match('.')).to_equal({ 'a.b', 'b.c', 'c.d' })
    expect(single.match('.')).to_equal({ 'a.b', 'b.c', 'c.d' })
    expect(pooled.match('.')).to_equal({ 'a.b', 'b.c', 'c.d' })
    expect(single.match('.c')).to_equal({ 'b.c' })
    expect(pooled.match('.c')).to_equal({ 'b.c' })
    expect(single.match('.')).to_equal({ 'a.b', 'b.c', 'c.d' })
    expect(pooled.match('.')).to_equal({ 'a.b', 'b.c', 'c.d' })
  end)

  it('excludes hidden components consistently across worker stripes', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    paths[1] = 'a.b/.hidden'
    paths[65] = 'a.b'
    paths[129] = 'x/.b'
    paths[193] = 'x.b'
    paths[1025] = '.ab'

    local single = get_matcher(paths, { height = 3, threads = 1, never_show_dot_files = true })
    local pooled = get_matcher(paths, { height = 3, threads = 4, never_show_dot_files = true })

    expect(single.match('.')).to_equal({ 'a.b', 'x.b' })
    expect(pooled.match('.')).to_equal({ 'a.b', 'x.b' })
    expect(single.match('.b')).to_equal({ 'a.b', 'x.b' })
    expect(pooled.match('.b')).to_equal({ 'a.b', 'x.b' })
  end)

  it('scores a long candidate on a background worker without overflowing its small stack', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    local long_candidate = string.rep('x', 30000) .. 'ab'
    paths[65] = long_candidate -- Worker 1, not the calling thread's stripe.

    local single = get_matcher(paths, { height = 1, threads = 1 })
    local pooled = get_matcher(paths, { height = 1, threads = 4 })

    expect(single.match('ab')).to_equal({ long_candidate })
    expect(pooled.match('ab')).to_equal({ long_candidate })
  end)

  it('grows and reuses worker scratch for long hidden-dot candidates and long needles', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    local long_hidden = string.rep('/.x', 1000) .. '/.yz'
    local long_needle = string.rep('q', 160)
    local long_needle_match = 'dir/' .. long_needle .. '/tail'
    paths[65] = long_hidden -- Worker 1.
    paths[129] = long_needle_match -- Worker 2.

    local single = get_matcher(paths, { height = 3, threads = 1 })
    local pooled = get_matcher(paths, { height = 3, threads = 4 })

    expect(single.match('.yz')).to_equal({ long_hidden })
    expect(pooled.match('.yz')).to_equal({ long_hidden })
    expect(single.match(long_needle)).to_equal({ long_needle_match })
    expect(pooled.match(long_needle)).to_equal({ long_needle_match })
    -- Reuse the grown scratch buffers on a subsequent ordinary query.
    expect(pooled.match('filler-0001')).to_equal(single.match('filler-0001'))
  end)

  it('agrees across pooled-to-single-threaded active-list transitions, overflow, zero active, and backspace', function()
    local paths = {}
    -- 2,600 candidates:
    -- - "a": ~1,600 matches (> 50%, overflows active recording across 4 workers)
    -- - "ab": ~1,100 matches (<= 50% and >= THREAD_THRESHOLD, pooled active list)
    -- - "abc": 80 matches (< THREAD_THRESHOLD, single-threaded active compaction)
    -- - "abcd": 5 matches (single-threaded active compaction)
    -- - "abcde": 0 matches (zero-active list)
    for i = 1, 1000 do
      paths[#paths + 1] = string.format('0000-%04d', i)
    end
    for i = 1, 500 do
      paths[#paths + 1] = string.format('a-%04d', i)
    end
    for i = 1, 1020 do
      paths[#paths + 1] = string.format('ab-%04d', i)
    end
    for i = 1, 75 do
      paths[#paths + 1] = string.format('abc-%04d', i)
    end
    for i = 1, 5 do
      paths[#paths + 1] = string.format('abcd-%04d', i)
    end

    local single = get_matcher(paths, { height = 5, threads = 1 })
    local pooled = get_matcher(paths, { height = 5, threads = 4 })

    local queries = {
      '',
      'a',
      'ab',
      'abc',
      'abcd',
      'abcde',
      'abcdef',
      'abcd',
      'abc',
      'ab',
      'a',
      '0000',
      '0000-0001',
      '',
    }
    for _, query in ipairs(queries) do
      local fresh = get_matcher(paths, { height = 5, threads = 1 })
      local expected = fresh.match(query)
      expect(single.match(query)).to_equal(expected)
      expect(pooled.match(query)).to_equal(expected)
    end
  end)

  it('retains length-pruned candidates in worker stripes when narrowing drops below the thread threshold', function()
    local paths = {}
    for i = 1, 1500 do
      paths[i] = string.format('0000-%04d', i)
    end
    -- Place short matches and long matches across distinct 64-entry stripes.
    paths[1] = 'ab'
    paths[65] = 'ab/' .. string.rep('x', 120) .. '/target1'
    paths[129] = 'ab/' .. string.rep('y', 120) .. '/target2'
    paths[193] = 'ab/mid'

    local single = get_matcher(paths, { height = 1, threads = 1 })
    local pooled = get_matcher(paths, { height = 1, threads = 4 })

    for _, query in ipairs({ '', 'a', 'ab', 'abtarget2', 'ab', 'abtarget1' }) do
      local fresh = get_matcher(paths, { height = 1, threads = 1 })
      local expected = fresh.match(query)
      expect(single.match(query)).to_equal(expected)
      expect(pooled.match(query)).to_equal(expected)
    end
  end)

  it(
    'shares global_threshold across workers without dropping ties, leaking partial scores, or breaking narrowing',
    function()
      local paths = {}
      for i = 1, 4096 do
        paths[i] = string.format('0000-%04d', i)
      end

      -- Worker 0's first chunk (1..64) has `limit` concentrated equal-scoring
      -- matches that immediately raise `global_threshold`.
      paths[1] = 'z5/ab'
      paths[2] = 'z4/ab'
      paths[3] = 'z3/ab'
      paths[4] = 'z2/ab'
      paths[5] = 'z1/ab'

      -- Other workers have:
      -- 1. Weak early matches in chunk 0 (inserted before global_threshold rises).
      paths[65] = 'a/' .. string.rep('p', 40) .. '/b/weak1'
      paths[129] = 'a/' .. string.rep('p', 40) .. '/b/weak2'

      -- 2. Hidden-dot candidates that pass reverse prescan for "ab" and can
      --    return a positive partial score under mid-DP threshold pruning without
      --    proving a complete match.
      for chunk = 1, 10 do
        local base = chunk * 256
        paths[base + 65] = 'a' .. string.rep('x', 30) .. '/.hidden/b'
        paths[base + 129] = 'a' .. string.rep('y', 30) .. '/.hidden/b'
        paths[base + 193] = 'a' .. string.rep('z', 30) .. '/.hidden/b'
      end

      -- 3. Long candidates length-pruned under `global_threshold` that must still
      --    be found when the query is extended (including after a failed query).
      paths[2049 + 64] = 'ab/' .. string.rep('m', 120) .. '/target1'
      paths[2049 + 128] = 'ab/' .. string.rep('n', 120) .. '/target2'
      paths[2049 + 192] = 'a' .. string.rep('k', 40) .. 'b/midtarget'

      -- 4. Late exact-score ties in other workers that win alphabetically over
      --    Worker 0's `z*/ab` entries, plus one strictly higher match in Worker 2.
      paths[3840 + 65] = 'a1/ab'
      paths[3840 + 129] = 'a2/ab'
      paths[3840 + 193] = 'a3/ab'
      paths[3584 + 129] = 'ab'

      local single = get_matcher(paths, { height = 5, threads = 1 })
      local two = get_matcher(paths, { height = 5, threads = 2 })
      local four = get_matcher(paths, { height = 5, threads = 4 })
      local eight = get_matcher(paths, { height = 5, threads = 8 })

      -- First run a failing query to cache 0.0f everywhere, then replace with
      -- "ab" (!narrowing) so length-pruned candidates must reset stale zeros to
      -- UNSET_SCORE, then extend, and finally run alphabetical queries.
      local queries = {
        'qqq',
        'ab',
        'abtarget1',
        'ab',
        'abtarget2',
        'ab',
        'abmidtarget',
        '.',
        '',
        'ab',
      }
      for _, query in ipairs(queries) do
        local fresh = get_matcher(paths, { height = 5, threads = 1 })
        local expected = fresh.match(query)
        expect(single.match(query)).to_equal(expected)
        expect(two.match(query)).to_equal(expected)
        expect(four.match(query)).to_equal(expected)
        expect(eight.match(query)).to_equal(expected)
      end
    end
  )

  it('agrees when global_threshold operates during pooled active-list compaction', function()
    local paths = {}
    -- 4,200 candidates: ~1,600 match "a" (<= 50% and >= THREAD_THRESHOLD), so
    -- narrowing from "a" to "ab" runs pooled `compact_active_list`.
    for i = 1, 2600 do
      paths[#paths + 1] = string.format('0000-%04d', i)
    end
    for i = 1, 1600 do
      paths[#paths + 1] = string.format('a/%s/%04d/b', string.rep('x', 20 + (i % 60)), i)
    end
    -- Concentrate strong matches in one worker stripe and exact ties + long
    -- extension targets in other stripes.
    paths[2601] = 'z3/ab'
    paths[2602] = 'z2/ab'
    paths[2603] = 'z1/ab'
    paths[2601 + 256 + 64] = 'a1/ab'
    paths[2601 + 256 + 128] = 'a2/ab'
    paths[2601 + 512 + 192] = 'a/' .. string.rep('w', 100) .. '/b/tailtarget'

    local single = get_matcher(paths, { height = 3, threads = 1 })
    local pooled = get_matcher(paths, { height = 3, threads = 4 })

    for _, query in ipairs({ '', 'a', 'ab', 'abtailtarget', 'ab', 'a', '' }) do
      local fresh = get_matcher(paths, { height = 3, threads = 1 })
      local expected = fresh.match(query)
      expect(single.match(query)).to_equal(expected)
      expect(pooled.match(query)).to_equal(expected)
    end
  end)

  it('agrees on cold and warmed empty queries across worker stripes, dot policies, and high-bit bytes', function()
    local paths = {}
    for i = 1, 1025 do
      paths[i] = string.format('filler-%04d', i)
    end
    paths[1] = '\xff-late'
    paths[65] = '.hidden-w1'
    paths[129] = 'dir/.hidden-w2'
    paths[193] = 'alpha'
    paths[257] = 'A-top'
    paths[321] = ''
    paths[1025] = '\x80-tail'

    for _, extra in ipairs({
      {},
      { always_show_dot_files = true },
      { never_show_dot_files = true },
    }) do
      local single_opts = { height = 4, threads = 1 }
      local pooled_opts = { height = 4, threads = 4 }
      for k, v in pairs(extra) do
        single_opts[k] = v
        pooled_opts[k] = v
      end
      local single = get_matcher(paths, single_opts)
      local pooled = get_matcher(paths, pooled_opts)

      for _, query in ipairs({ '!', '', '', '.hidden', 'alpha', '', '' }) do
        local fresh = get_matcher(paths, single_opts)
        local expected = fresh.match(query)
        expect(single.match(query)).to_equal(expected)
        expect(pooled.match(query)).to_equal(expected)
      end
    end
  end)

  it(
    'reuses per-worker heaps and merge buffer cleanly across pooled, single-threaded, zero-match, and limit=1 runs',
    function()
      local paths = {}
      for i = 1, 1400 do
        paths[i] = string.format('dir%02d/item-%04d', i % 17, i)
      end
      -- Place unique and tied targets across distinct 64-candidate worker stripes.
      paths[1] = 'solo/needle-only'
      paths[65] = 'a-pair/match'
      paths[129] = 'b-pair/match'
      paths[193] = 'c-pair/match'
      paths[257] = 'd-pair/match'
      paths[321] = 'e-pair/match'

      -- Exercise unused pooled matcher destruction (0 runs) under sanitizers.
      get_matcher(paths, { height = 1, threads = 4 })
      get_matcher(paths, { height = 5, threads = 8 })

      local queries = {
        '', -- pooled alphabetical (all workers populate heaps)
        'no-such-match', -- pooled zero matches (all heaps must reset to 0)
        'solo', -- pooled -> single match in worker 0 only
        'solo/needle-only', -- single-threaded active narrowing (1 match)
        'solo/needle-only-miss', -- single-threaded active narrowing (0 matches)
        'pair/match', -- pooled again after single-threaded run (5 matches across stripes)
        '.', -- pooled lone-dot alphabetical
        'dir', -- pooled full-heap across all workers
        'solo/needle', -- pooled -> 1 match
        '', -- pooled alphabetical again
      }

      for _, height in ipairs({ 1, 5 }) do
        local single = get_matcher(paths, { height = height, threads = 1 })
        local two = get_matcher(paths, { height = height, threads = 2 })
        local four = get_matcher(paths, { height = height, threads = 4 })
        local eight = get_matcher(paths, { height = height, threads = 8 })

        for _, query in ipairs(queries) do
          local fresh = get_matcher(paths, { height = height, threads = 1 })
          local expected = fresh.match(query)
          expect(single.match(query)).to_equal(expected)
          expect(two.match(query)).to_equal(expected)
          expect(four.match(query)).to_equal(expected)
          expect(eight.match(query)).to_equal(expected)
        end
      end
    end
  )
end)
