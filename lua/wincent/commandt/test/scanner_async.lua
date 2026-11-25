-- SPDX-FileCopyrightText: Copyright 2026-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

-- Exercises the asynchronous exec scanner (`scanner_new_exec_async`) and the
-- matcher's streaming path (candidate count growing between runs) against the
-- real C library, the same way `test/matcher.lua` does.
--
-- Determinism without relying on timing:
--   - Tier 1 waits for `commandt_scanner_done()` before asserting, so results
--     are compared only against the complete candidate set.
--   - Tier 2 drives production through a FIFO and acquire-loads the published
--     count until it reaches a known value before asserting, so the producer
--     can never race ahead of what the test has fed it.

local ffi = require('ffi')

describe('scanner_new_exec_async', function()
  local c = require('wincent.commandt.private.lib.c')
  local matcher_new = require('wincent.commandt.private.lib.matcher_new')
  local matcher_run = require('wincent.commandt.private.lib.matcher_run')
  local scanner_new_copy = require('wincent.commandt.private.lib.scanner_new_copy')
  local scanner_new_exec_async = require('wincent.commandt.private.lib.scanner_new_exec_async')

  -- Hold references to every scanner/matcher for the duration of the run so the
  -- garbage collector can't free a scanner while a matcher still points at it.
  local keep_alive = {}
  local function retain(value)
    keep_alive[#keep_alive + 1] = value
    return value
  end

  local function wait_until(predicate, description)
    local waited = 0
    while not predicate() do
      os.execute('sleep 0.005')
      waited = waited + 5
      if waited > 5000 then
        error(description .. ' (timed out after 5s)')
      end
    end
  end

  local function wait_until_done(scanner)
    wait_until(function()
      return c.commandt_scanner_done(scanner)
    end, 'scanner did not finish')
  end

  local function now()
    local e = c.commandt_epoch()
    return tonumber(e.seconds) + tonumber(e.microseconds) / 1e6
  end

  local function match_all(matcher, query)
    local results = matcher_run(matcher, query)
    local out = {}
    for k = 0, results.match_count - 1 do
      local str = results.matches[k]
      table.insert(out, ffi.string(str.contents, str.length))
    end
    return out
  end

  -- Build a `printf` command that emits each path followed by a NUL.
  local function nul_command(paths)
    local args = {}
    for _, p in ipairs(paths) do
      args[#args + 1] = "'" .. p .. "'"
    end
    return "printf '%s\\0' " .. table.concat(args, ' ')
  end

  local function async_matcher(command, drop, max_files, options)
    local scanner = retain(scanner_new_exec_async(command, drop or 0, max_files or 0))
    wait_until_done(scanner)
    local matcher = retain(matcher_new(scanner, options or {}))
    return matcher, scanner
  end

  local function copy_matcher(paths, options)
    local scanner = retain(scanner_new_copy(paths))
    return retain(matcher_new(scanner, options or {}))
  end

  it('snapshots empty and populated eager scanners', function()
    for _, paths in ipairs({ {}, { 'alpha', 'beta' } }) do
      local scanner = retain(scanner_new_copy(paths))
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(#paths)
    end
  end)

  it('produces the same results as a synchronous scanner', function()
    local paths = { 'foo/bar', 'foo/baz', 'bing', 'foo/qux' }
    local async = async_matcher(nul_command(paths))
    local sync = copy_matcher(paths)
    for _, query in ipairs({ '', 'b', 'z', 'foo', 'q', 'xyz' }) do
      expect(match_all(async, query)).to_equal(match_all(sync, query))
    end
  end)

  it('handles a command that produces no output', function()
    local matcher, scanner = async_matcher('true')
    expect(c.commandt_scanner_count_snapshot(scanner)).to_be(0)
    expect(match_all(matcher, '')).to_equal({})
    expect(match_all(matcher, 'x')).to_equal({})
  end)

  it('honors max_files', function()
    local paths = {}
    for i = 1, 20 do
      paths[i] = 'file' .. i
    end
    local _, scanner = async_matcher(nul_command(paths), 0, 5)
    expect(c.commandt_scanner_count_snapshot(scanner)).to_be(5)
  end)

  it('drops the requested prefix', function()
    local matcher = async_matcher("printf '%s\\0' './foo' './bar'", 2, 0)
    expect(match_all(matcher, '')).to_equal({ 'bar', 'foo' })
  end)

  it('reports done, and can be stopped idempotently without losing results', function()
    local matcher, scanner = async_matcher(nul_command({ 'apple', 'banana' }))
    expect(not not c.commandt_scanner_done(scanner)).to_be(true)
    c.commandt_scanner_stop(scanner)
    c.commandt_scanner_stop(scanner) -- Idempotent.
    expect(not not c.commandt_scanner_done(scanner)).to_be(true)
    expect(c.commandt_scanner_count_snapshot(scanner)).to_be(2)
    -- Matching reads the slab, not the pipe, so it still works after stop.
    -- ("apple" outscores "banana" for "a": its match is at the start.)
    expect(match_all(matcher, 'a')).to_equal({ 'apple', 'banana' })
  end)

  it('stops promptly even while the command is still firehosing output', function()
    -- A pipeline (so `/bin/sh` forks children) that streams forever. This guards
    -- the teardown regression: stop() must signal the whole process group, not
    -- just the shell, or the orphaned producer keeps the pipe open and stop()
    -- blocks. A full regression hangs here (bounded only by the CI job timeout);
    -- a partial slowdown is caught by the timing assertion below.
    local command = "yes /a/reasonably/long/path/component/file.txt | tr '\\n' '\\0' 2>/dev/null"
    local scanner = retain(scanner_new_exec_async(command, 0, 0))
    os.execute('sleep 0.2') -- Let it stream.

    -- Stop first, so even if an assertion below fails the firehose is gone.
    local produced = c.commandt_scanner_count_snapshot(scanner)
    local start = now()
    c.commandt_scanner_stop(scanner)
    local elapsed = now() - start

    expect(produced > 0).to_be(true)
    expect(elapsed < 1).to_be(true)
    expect(not not c.commandt_scanner_done(scanner)).to_be(true)
  end)

  context('when waiting for completion', function()
    it('drains delayed and split tokens before returning, and tolerates repeated cleanup', function()
      local scanner = retain(scanner_new_exec_async("printf './al'; sleep 0.02; printf 'pha\\0./beta\\0'", 2, 0))
      c.commandt_scanner_wait(scanner)
      expect(not not c.commandt_scanner_done(scanner)).to_be(true)
      expect(tonumber(scanner.count)).to_be(2)

      c.commandt_scanner_wait(scanner)
      c.commandt_scanner_stop(scanner)
      c.commandt_scanner_wait(scanner)
      local matcher = retain(matcher_new(scanner, {}))
      expect(match_all(matcher, '')).to_equal({ 'alpha', 'beta' })
    end)

    it('handles an empty command result', function()
      local scanner = retain(scanner_new_exec_async('true', 0, 0))
      c.commandt_scanner_wait(scanner)
      expect(not not c.commandt_scanner_done(scanner)).to_be(true)
      expect(tonumber(scanner.count)).to_be(0)
    end)

    it('finishes at max_files even if the command would otherwise run forever', function()
      local scanner = retain(scanner_new_exec_async("while :; do printf './alpha\\0'; done", 2, 3))
      c.commandt_scanner_wait(scanner)
      expect(not not c.commandt_scanner_done(scanner)).to_be(true)
      expect(tonumber(scanner.count)).to_be(3)
      local matcher = retain(matcher_new(scanner, {}))
      expect(match_all(matcher, '')).to_equal({ 'alpha', 'alpha', 'alpha' })
    end)

    it('cleans up the command after stdout closes, without waiting for its remaining work', function()
      local scanner = retain(scanner_new_exec_async("printf 'alpha\\0'; exec 1>&-; sleep 5", 0, 0))
      local start = now()
      c.commandt_scanner_wait(scanner)
      local elapsed = now() - start
      expect(elapsed < 2).to_be(true)
      expect(not not c.commandt_scanner_done(scanner)).to_be(true)
      local matcher = retain(matcher_new(scanner, {}))
      expect(match_all(matcher, '')).to_equal({ 'alpha' })
    end)

    it('is a no-op for eager scanners', function()
      for _, paths in ipairs({ {}, { 'alpha' } }) do
        local scanner = retain(scanner_new_copy(paths))
        c.commandt_scanner_wait(scanner)
        c.commandt_scanner_wait(scanner)
        local matcher = retain(matcher_new(scanner, {}))
        expect(match_all(matcher, '')).to_equal(paths)
      end
    end)

    it('lets the benchmark adapter return a complete async scan', function()
      local exec = require('wincent.commandt.private.scanners.exec')
      local scanner = retain(exec.scanner("sleep 0.02; printf './alpha\\0./beta\\0'", 2, 1))
      expect(not not c.commandt_scanner_done(scanner)).to_be(true)
      expect(tonumber(scanner.count)).to_be(1)
      local matcher = retain(matcher_new(scanner, {}))
      expect(match_all(matcher, '')).to_equal({ 'alpha' })
    end)

    it('keeps the blocking constructor available as a compatibility wrapper', function()
      local scanner_new_exec = require('wincent.commandt.private.lib.scanner_new_exec')
      local scanner = retain(scanner_new_exec("printf './alpha\\0./beta\\0'", 2, 1))
      expect(not not c.commandt_scanner_done(scanner)).to_be(true)
      expect(tonumber(scanner.count)).to_be(1)
      local matcher = retain(matcher_new(scanner, {}))
      expect(match_all(matcher, '')).to_equal({ 'alpha' })
    end)
  end)

  context('while streaming (candidate count growing between runs)', function()
    it('matches like a synchronous scanner at each stage of production', function()
      local fifo = os.tmpname()
      os.remove(fifo) -- `tmpname` creates the file; remove so `mkfifo` can create it.
      local status = os.execute('mkfifo ' .. fifo)
      if status ~= 0 and status ~= true then
        error('mkfifo failed')
      end

      -- The scanner reads `cat`'s stdout; we feed `cat` through the FIFO.
      local scanner = retain(scanner_new_exec_async('cat ' .. fifo, 0, 0))
      -- Open O_RDWR ('r+') so the open never blocks and we hold a write end.
      local writer = assert(io.open(fifo, 'r+'))
      local matcher = retain(matcher_new(scanner, {}))

      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(0)

      local produced = {}
      local function feed(tokens)
        for _, token in ipairs(tokens) do
          writer:write(token)
          writer:write('\0')
          produced[#produced + 1] = token
        end
        writer:flush()
        local target = #produced
        wait_until(function()
          return c.commandt_scanner_count_snapshot(scanner) >= target
        end, 'count did not reach ' .. target)
      end

      local function expect_matches_synchronous(queries)
        for _, query in ipairs(queries) do
          local sync = copy_matcher(produced)
          expect(match_all(matcher, query)).to_equal(match_all(sync, query))
        end
      end

      feed({ 'alpha', 'beta', 'gamma' })
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(3)
      expect_matches_synchronous({ '', 'a', 'e', 'x' })

      feed({ 'delta', 'alef', 'echo' })
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(6)
      expect_matches_synchronous({ '', 'a', 'e', 'l', 'x' })

      writer:close() -- EOF: `cat` exits and the producer finishes.
      wait_until_done(scanner)
      expect_matches_synchronous({ '', 'a', 'e', 'l', 'd', 'x' })

      os.remove(fifo)
    end)
  end)

  context('when streaming crosses the 1,000-candidate worker threshold', function()
    local fifo
    local writer
    local scanner

    after(function()
      -- Clean up even if a comparison fails while the producer is waiting for
      -- more input. Closing the writer alone is not a substitute for stop().
      if writer then
        writer:close()
        writer = nil
      end
      if scanner then
        c.commandt_scanner_stop(scanner)
        scanner = nil
      end
      if fifo then
        os.remove(fifo)
        fifo = nil
      end
    end)

    it('matches fresh snapshots before, at, and after the threshold with one and four threads', function()
      fifo = os.tmpname()
      os.remove(fifo)
      local status = os.execute('mkfifo ' .. fifo)
      if status ~= 0 and status ~= true then
        error('mkfifo failed')
      end

      scanner = retain(scanner_new_exec_async('cat ' .. fifo, 0, 2048))
      writer = assert(io.open(fifo, 'r+'))
      local single = retain(matcher_new(scanner, { height = 3, threads = 1 }))
      local pooled = retain(matcher_new(scanner, { height = 3, threads = 4 }))
      local paths = {}

      -- This helper only feeds the pipe and waits for publication. All query
      -- sequences and comparisons are spelled out at each snapshot below.
      local function feed(tokens)
        for _, token in ipairs(tokens) do
          writer:write(token, '\0')
          paths[#paths + 1] = token
        end
        writer:flush()
        wait_until(function()
          return c.commandt_scanner_count_snapshot(scanner) == #paths
        end, 'streaming snapshot did not reach ' .. #paths)
      end

      expect(match_all(single, 'ab')).to_equal({})
      expect(match_all(pooled, 'ab')).to_equal({})

      local first_batch = {}
      for i = 1, 999 do
        first_batch[i] = string.format('filler-%04d', i)
      end
      first_batch[1] = 'z.ab'
      first_batch[65] = 'y.ab'
      first_batch[129] = 'x.ab'
      first_batch[193] = 'w.ab'
      first_batch[998] = 'a/b'
      first_batch[999] = 'a_b'
      feed(first_batch)
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(999)

      -- Both matchers still run entirely on the calling thread. Populate cached
      -- zeros, then replace the query and extend it before activating the pool.
      expect(match_all(single, '!')).to_equal({})
      expect(match_all(pooled, '!')).to_equal({})
      expect(match_all(pooled, 'a')).to_equal(match_all(single, 'a'))
      local fresh_999 = copy_matcher(paths, { height = 3, threads = 1 })
      local expected_999 = match_all(fresh_999, 'ab')
      expect(match_all(single, 'ab')).to_equal(expected_999)
      expect(match_all(pooled, 'ab')).to_equal(expected_999)

      -- Candidate 1,000 activates the pool and is a new best match. Repeating
      -- the query must include it despite all the earlier cached state.
      feed({ 'ab' })
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(1000)
      local fresh_1000 = copy_matcher(paths, { height = 3, threads = 1 })
      local expected_1000 = match_all(fresh_1000, 'ab')
      expect(expected_1000[1]).to_be('ab')
      expect(match_all(single, 'ab')).to_equal(expected_1000)
      expect(match_all(pooled, 'ab')).to_equal(expected_1000)

      -- The only match for the extended query is a newly published candidate.
      feed({ 'abc' })
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(1001)
      local fresh_1001 = copy_matcher(paths, { height = 3, threads = 1 })
      expect(match_all(fresh_1001, 'abc')).to_equal({ 'abc' })
      expect(match_all(single, 'abc')).to_equal({ 'abc' })
      expect(match_all(pooled, 'abc')).to_equal({ 'abc' })

      -- A replacement dot query uses alphabetical rather than score ordering.
      local fresh_dot = copy_matcher(paths, { height = 3, threads = 1 })
      local expected_dot = match_all(fresh_dot, '.')
      expect(match_all(single, '.')).to_equal(expected_dot)
      expect(match_all(pooled, '.')).to_equal(expected_dot)

      -- Cross another stripe boundary and switch smart-case mode. Position
      -- 1,089 belongs to a background worker, not the calling thread.
      local last_batch = {}
      for i = 1002, 1088 do
        last_batch[#last_batch + 1] = string.format('filler-%04d', i)
      end
      last_batch[24] = '.ac' -- Position 1,025, in a background worker's stripe.
      last_batch[#last_batch + 1] = 'aB'
      feed(last_batch)
      expect(c.commandt_scanner_count_snapshot(scanner)).to_be(1089)

      -- The repeated dot query mixes warmed candidates with an unscored tail.
      -- The new hidden candidate must initialize its mask and win a result slot;
      -- extending the query must then find its c instead of trusting stale state.
      expect(match_all(single, '.')).to_equal({ '.ac', 'w.ab', 'x.ab' })
      expect(match_all(pooled, '.')).to_equal({ '.ac', 'w.ab', 'x.ab' })
      expect(match_all(single, '.')).to_equal({ '.ac', 'w.ab', 'x.ab' })
      expect(match_all(pooled, '.')).to_equal({ '.ac', 'w.ab', 'x.ab' })
      expect(match_all(single, '.c')).to_equal({ '.ac' })
      expect(match_all(pooled, '.c')).to_equal({ '.ac' })

      local fresh_1089 = copy_matcher(paths, { height = 3, threads = 1 })
      expect(match_all(fresh_1089, 'aB')).to_equal({ 'aB' })
      expect(match_all(single, 'aB')).to_equal({ 'aB' })
      expect(match_all(pooled, 'aB')).to_equal({ 'aB' })

      writer:close()
      writer = nil
      wait_until_done(scanner)
      local completed = copy_matcher(paths, { height = 3, threads = 1 })
      local expected_completed = match_all(completed, 'ab')
      expect(match_all(single, 'ab')).to_equal(expected_completed)
      expect(match_all(pooled, 'ab')).to_equal(expected_completed)
    end)

    it('handles streaming tail growth across active-list single-threaded and pooled transitions', function()
      fifo = os.tmpname()
      os.remove(fifo)
      local status = os.execute('mkfifo ' .. fifo)
      if status ~= 0 and status ~= true then
        error('mkfifo failed')
      end

      scanner = retain(scanner_new_exec_async('cat ' .. fifo, 0, 4096))
      writer = assert(io.open(fifo, 'r+'))
      local single = retain(matcher_new(scanner, { height = 4, threads = 1 }))
      local pooled = retain(matcher_new(scanner, { height = 4, threads = 4 }))
      local paths = {}

      local function feed(tokens)
        for _, token in ipairs(tokens) do
          writer:write(token, '\0')
          paths[#paths + 1] = token
        end
        writer:flush()
        wait_until(function()
          return c.commandt_scanner_count_snapshot(scanner) == #paths
        end, 'streaming snapshot did not reach ' .. #paths)
      end

      local function assert_agrees(query)
        local fresh = copy_matcher(paths, { height = 4, threads = 1 })
        local expected = match_all(fresh, query)
        expect(match_all(single, query)).to_equal(expected)
        expect(match_all(pooled, query)).to_equal(expected)
      end

      -- Batch 1: 1,500 candidates, only 20 match "ab" (pooled full scan builds
      -- a compact active list across all 4 workers, then narrows < 1,000).
      local batch1 = {}
      for i = 1, 1500 do
        batch1[i] = string.format('0000-%04d', i)
      end
      for k = 0, 19 do
        batch1[1 + k * 64] = string.format('z%02d/ab', k)
      end
      feed(batch1)

      assert_agrees('ab')
      -- Active count is 20 (< 1,000): runs single-threaded active compaction.
      assert_agrees('ab')

      -- Batch 2: 200 more candidates (work_count = 20 + 200 < 1,000 -> stays
      -- single-threaded active mode while scanning newly arrived tail).
      local batch2 = {}
      for i = 1, 200 do
        batch2[i] = string.format('1111-%04d', i)
      end
      batch2[50] = 'ab'
      batch2[150] = 'abc-early'
      feed(batch2)
      assert_agrees('ab')

      -- Batch 3: 1,100 more candidates (work_count = 22 + 1,100 >= 1,000 ->
      -- transitions back to pooled active mode with parallel tail scan).
      local batch3 = {}
      for i = 1, 1100 do
        batch3[i] = string.format('2222-%04d', i)
      end
      batch3[65] = 'abc' -- Background worker stripe in the new tail.
      batch3[129] = 'abcd-worker' -- Another background worker stripe.
      feed(batch3)
      assert_agrees('ab')

      -- Narrow down below THREAD_THRESHOLD again, then stream more tail items
      -- and narrow further to verify all slots stay disjoint and complete.
      assert_agrees('abc')
      feed({ '3333-0001', 'abcd', '3333-0002' })
      assert_agrees('abcd')
      assert_agrees('abcde')
      -- Zero active + newly streamed match on repeated query.
      feed({ 'abcde-late' })
      assert_agrees('abcde')

      writer:close()
      writer = nil
      wait_until_done(scanner)
      assert_agrees('ab')
    end)
  end)
end)
