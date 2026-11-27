-- SPDX-FileCopyrightText: Copyright 2014-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local ffi = require('ffi')
local path = require('wincent.commandt.private.path')
local stats = require('wincent.commandt.private.benchmark_stats')

local caller_path = path.caller()
local data_directory = (caller_path + '../../../../../data')

data_directory:prepend_to_package_path()

local function shell_quote(str)
  return "'" .. tostring(str):gsub("'", "'\\''") .. "'"
end

local function is_tty()
  local no_color = os.getenv('NO_COLOR')
  if no_color and no_color ~= '' then
    return false
  end
  local ok, result = pcall(function()
    if ffi.os == 'Windows' then
      ffi.cdef([[int _isatty(int fd);]])
      return ffi.C._isatty(1) ~= 0
    else
      ffi.cdef([[int isatty(int fd);]])
      return ffi.C.isatty(1) ~= 0
    end
  end)
  return ok and result or false
end

local function red(text)
  return '\027[31m' .. text .. '\027[0m'
end

local function dim(text)
  return '\027[2m' .. text .. '\027[0m'
end

local function nonempty(str)
  if str and str ~= '' then
    return str
  end
  return nil
end

local function run_capture(cmd)
  local handle = io.popen(cmd)
  if not handle then
    return nil
  end
  local output = handle:read('*all')
  handle:close()
  if not output then
    return nil
  end
  return (output:gsub('%s+$', ''))
end

local function exec_ok(cmd)
  local status = os.execute(cmd)
  -- LuaJIT (Lua 5.1) returns integer exit code 0 on success; Lua 5.2+ returns true.
  return status == 0 or status == true
end

local function resolve_commit(repo_root, rev)
  local cmd = 'command git -C '
    .. shell_quote(repo_root)
    .. ' rev-parse --verify --quiet '
    .. shell_quote(rev .. '^{commit}')
    .. ' 2>/dev/null'
  local sha = nonempty(run_capture(cmd))
  if not sha then
    io.stderr:write(red('Error: Could not resolve revision "' .. rev .. '"') .. '\n')
    os.exit(1)
  end
  return sha
end

local function is_worktree_dirty(repo_root)
  local cmd = 'command git -C ' .. shell_quote(repo_root) .. ' status --porcelain 2>/dev/null'
  local status = run_capture(cmd)
  return status ~= nil and status ~= ''
end

local function resolve_revisions(repo_root)
  local env_base = nonempty(os.getenv('BASE'))
  local env_head = nonempty(os.getenv('HEAD'))
  local head_sha = resolve_commit(repo_root, 'HEAD')
  local dirty = is_worktree_dirty(repo_root)

  local base_sha
  local target_sha
  local copy_dirty = false

  if env_base and env_head then
    base_sha = resolve_commit(repo_root, env_base)
    target_sha = resolve_commit(repo_root, env_head)
  elseif env_base then
    base_sha = resolve_commit(repo_root, env_base)
    target_sha = head_sha
    if env_base == 'HEAD' or base_sha == head_sha then
      copy_dirty = dirty
    end
  elseif env_head then
    target_sha = resolve_commit(repo_root, env_head)
    base_sha = resolve_commit(repo_root, target_sha .. '~1')
  else
    if dirty then
      base_sha = head_sha
      target_sha = head_sha
      copy_dirty = true
    else
      base_sha = resolve_commit(repo_root, 'HEAD~1')
      target_sha = head_sha
    end
  end

  local base_spec = {
    sha = base_sha,
    short = base_sha:sub(1, 7),
    copy_dirty = false,
  }
  local head_spec = {
    sha = target_sha,
    short = target_sha:sub(1, 7) .. (copy_dirty and '-dirty' or ''),
    copy_dirty = copy_dirty,
  }
  return base_spec, head_spec
end

local function seed_rng()
  local env_seed = tonumber(os.getenv('SEED'))
  if env_seed then
    math.randomseed(env_seed)
    return env_seed
  end
  local urandom = io.open('/dev/urandom', 'rb')
  if urandom then
    local bytes = urandom:read(4)
    urandom:close()
    if bytes and #bytes == 4 then
      local b1, b2, b3, b4 = bytes:byte(1, 4)
      local seed = b1 + b2 * 256 + b3 * 65536 + b4 * 16777216
      math.randomseed(seed)
      return seed
    end
  end
  local seed = os.time()
  math.randomseed(seed)
  return seed
end

local function dump(value, indent)
  indent = indent or ''
  if type(value) == 'nil' then
    return 'nil'
  elseif type(value) == 'boolean' then
    return value and 'true' or 'false'
  elseif type(value) == 'number' then
    return tostring(value)
  elseif type(value) == 'string' then
    if value:match("'") then
      error('dump(): cannot serialize string containing single quote')
    end
    return "'" .. value .. "'"
  elseif type(value) == 'table' then
    if value[1] ~= nil then -- Assume it's a list.
      local output = '{\n'
      for _, item in ipairs(value) do
        output = output .. indent .. '  ' .. dump(item, indent .. '  ') .. ',\n'
      end
      return output .. indent .. '}'
    else
      local keys = {}
      for key in pairs(value) do
        table.insert(keys, key)
      end
      table.sort(keys, function(a, b)
        return tostring(a) < tostring(b)
      end)
      local output = '{\n'
      for _, key in ipairs(keys) do
        local item = value[key]
        output = output .. indent .. '  ' .. '[' .. dump(key) .. '] = ' .. dump(item, indent .. '  ') .. ',\n'
      end
      return output .. indent .. '}'
    end
  else
    error('dump(): unsupported type ' .. type(value))
  end
end

local function round(number)
  return math.floor(number + 0.5)
end

local function cell_text(cell)
  return type(cell) == 'string' and cell or cell.text
end

local function cell_width(cell)
  if type(cell) == 'table' and cell.width then
    return cell.width
  end
  return #cell_text(cell)
end

local function align(cell, width)
  local text = cell_text(cell)
  local w = cell_width(cell)
  local pad = math.max(0, width - w)
  local aligned
  if type(cell) == 'table' and cell.align == 'center' then
    local left = round(pad / 2)
    local right = pad - left
    aligned = string.rep(' ', left) .. text .. string.rep(' ', right)
  elseif type(cell) == 'table' and cell.align == 'left' then
    aligned = text .. string.rep(' ', pad)
  else
    aligned = string.rep(' ', pad) .. text
  end
  if type(cell) == 'table' and cell.dim then
    return dim(aligned)
  end
  return aligned
end

local function center(text)
  return {
    align = 'center',
    text = text,
  }
end

local function float(number)
  return string.format('%.5f', number)
end

local function parens(text)
  return '(' .. text .. ')'
end

local function format_delta(pct)
  return string.format('[%+5.1f%%]', pct)
end

local function format_ci(lo, hi)
  if lo == nil or hi == nil then
    return '[      n/a     ]'
  end
  return string.format('[%+5.1f%%, %+5.1f%%]', lo, hi)
end

local function print_table(rows)
  local widths = {}
  for _, row in ipairs(rows) do
    for i, cell in ipairs(row) do
      local w = cell_width(cell)
      if w > (widths[i] or 0) then
        widths[i] = w
      end
    end
  end
  for _, row in ipairs(rows) do
    local parts = {}
    for i, cell in ipairs(row) do
      table.insert(parts, align(cell, widths[i]))
    end
    print((table.concat(parts, ' '):gsub('%s+$', '')))
  end
end

local function copy_uncommitted_changes(repo_root, dest_dir)
  -- Apply tracked modifications, staged changes, and deletions against HEAD.
  local diff_check = 'command git -C ' .. shell_quote(repo_root) .. ' diff --quiet HEAD'
  if not exec_ok(diff_check) then
    local apply_cmd = 'command git -C '
      .. shell_quote(repo_root)
      .. ' diff --binary HEAD | command git -C '
      .. shell_quote(dest_dir)
      .. ' apply --whitespace=nowarn'
    if not exec_ok(apply_cmd) then
      error('Failed to apply uncommitted tracked changes to throwaway worktree')
    end
  end

  -- Copy untracked non-ignored files preserving subdirectories and permissions.
  local copy_untracked = 'bash -c '
    .. shell_quote([=[
set -euo pipefail
repo="$1"
dest="$2"
while IFS= read -r -d '' file; do
  if [[ -f "$repo/$file" || -L "$repo/$file" ]]; then
    mkdir -p "$dest/$(dirname "$file")"
    cp -Pp "$repo/$file" "$dest/$file"
  fi
done < <(command git -C "$repo" ls-files -z --others --exclude-standard)
]=])
    .. ' _ '
    .. shell_quote(repo_root)
    .. ' '
    .. shell_quote(dest_dir)
  if not exec_ok(copy_untracked) then
    error('Failed to copy untracked files to throwaway worktree')
  end
end

local function build_worktree(dir, label, log_file)
  io.write('Building ' .. label .. '...')
  io.flush()
  local lib_dir = dir .. '/lua/wincent/commandt/lib'
  local cmd = 'make -C ' .. shell_quote(lib_dir) .. ' > ' .. shell_quote(log_file) .. ' 2>&1'
  if not exec_ok(cmd) then
    print(' failed!')
    local f = io.open(log_file, 'r')
    if f then
      io.stderr:write(f:read('*all'))
      f:close()
    end
    error('Failed to build ' .. label)
  end
  print(' done.')
  io.flush()
end

local function run_trial(options, config, time, label)
  local recorded = {}

  local header = string.format('%-22s  %9s   %10s', label, 'cpu', 'wall')
  print('\n' .. header)
  print(string.rep('-', #header))

  local cumulative_cpu_delta = 0
  local cumulative_wall_delta = 0
  for _, variant in ipairs(config.variants) do
    if variant.skip and variant.skip(variant) then
      print(string.format('%-22s  %9s', variant.name, 'skipping'))
    else
      local setup = options.setup and options.setup(variant)
      local wall_delta
      local cpu_delta = time.cpu(function()
        wall_delta = time.wall(function()
          for _ = 1, variant.times do
            options.run(variant, setup)
          end
        end)
      end)
      if options.teardown then
        options.teardown(variant)
      end

      cumulative_cpu_delta = cumulative_cpu_delta + cpu_delta
      cumulative_wall_delta = cumulative_wall_delta + wall_delta

      print(string.format('%-22s  %9s   %10s', variant.name, float(cpu_delta), parens(float(wall_delta))))

      recorded[variant.name] = {
        cpu = cpu_delta,
        wall = wall_delta,
      }
    end
  end

  print(string.format('%-22s  %9s   %10s', 'total', float(cumulative_cpu_delta), parens(float(cumulative_wall_delta))))

  recorded.total = {
    cpu = cumulative_cpu_delta,
    wall = cumulative_wall_delta,
  }

  return recorded
end

local function run_worker(options)
  local target_worktree = assert(nonempty(os.getenv('COMMANDT_BENCHMARK_WORKTREE')), 'missing WORKTREE')
  local out_file = nonempty(os.getenv('COMMANDT_BENCHMARK_OUT'))
  local label = nonempty(os.getenv('COMMANDT_BENCHMARK_LABEL')) or 'Trial'

  -- Sanity check: ensure C bindings are resolved from the throwaway worktree,
  -- never from the invoking checkout.
  local epoch_path = package.searchpath('wincent.commandt.private.lib.epoch', package.path)
  assert(
    epoch_path and epoch_path:sub(1, #target_worktree) == target_worktree,
    'Expected worktree library path under ' .. target_worktree .. ', got ' .. tostring(epoch_path)
  )

  local time = require('wincent.commandt.private.time')
  local epoch = require('wincent.commandt.private.lib.epoch')
  epoch() -- Force eager loading of the worktree's C library.

  local config = require(options.config)
  local recorded = run_trial(options, config, time, label)

  if out_file then
    local file, err = io.open(out_file, 'w+')
    if not file then
      error(err)
    end
    file:write('return ' .. dump(recorded) .. '\n')
    file:close()
  end
end

local function build_standalone_summary_table(config, timings, metric)
  local rows = {
    {
      '',
      center('best'),
      center('p50'),
      center('iqr'),
    },
  }

  local ordered_labels = {}
  for _, variant in ipairs(config.variants) do
    if timings[variant.name] then
      table.insert(ordered_labels, variant.name)
    end
  end
  if timings.total then
    table.insert(ordered_labels, 'total')
  end

  for _, label in ipairs(ordered_labels) do
    local summary = stats.summarize(timings[label][metric])
    table.insert(rows, {
      label,
      float(summary.best),
      float(summary.p50),
      float(summary.iqr),
    })
  end

  return rows
end

-- Standalone in-place mode used under CI (when BASE and HEAD are not set):
-- exercises the already-built checkout directly without requiring git history
-- (shallow clones lack HEAD~1) or rebuilding (preserving DEBUG=1 builds).
local function run_standalone(options)
  local times = tonumber(os.getenv('TIMES') or 40)
  if not times or times < 1 or math.floor(times) ~= times then
    io.stderr:write(red('Error: TIMES must be a positive integer') .. '\n')
    os.exit(1)
  end

  local time = require('wincent.commandt.private.time')
  local epoch = require('wincent.commandt.private.lib.epoch')
  epoch() -- Force eager loading of the already-built C library.

  local config = require(options.config)
  local timings = {}

  for i = 1, times do
    local label = string.format('Run %d/%d', i, times)
    local trial = run_trial(options, config, time, label)
    for variant_name, measurement in pairs(trial) do
      local slot = timings[variant_name]
      if not slot then
        slot = { cpu = {}, wall = {} }
        timings[variant_name] = slot
      end
      table.insert(slot.cpu, measurement.cpu)
      table.insert(slot.wall, measurement.wall)
    end
  end

  local run_word = times == 1 and 'run' or 'runs'
  print(string.format('\n\nCPU time (CI standalone, %d %s):\n', times, run_word))
  print_table(build_standalone_summary_table(config, timings, 'cpu'))

  print(string.format('\nWall time (CI standalone, %d %s):\n', times, run_word))
  print_table(build_standalone_summary_table(config, timings, 'wall'))
end

local function build_summary_table(config, results_timings, metric, interactive)
  local rows = {
    {
      '',
      center('best'),
      center('p50'),
      center('iqr'),
      center('+/-'),
      center('95% CI'),
      center('p'),
      '',
    },
  }

  local ordered_labels = {}
  for _, variant in ipairs(config.variants) do
    if results_timings[variant.name] then
      table.insert(ordered_labels, variant.name)
    end
  end
  if results_timings.total then
    table.insert(ordered_labels, 'total')
  end

  for _, label in ipairs(ordered_labels) do
    local entry = results_timings[label]
    local head = entry.head
    local p_val = entry[metric .. ' (p)']
    local p_str = stats.format_p(p_val)
    local p_cell = {
      text = p_str,
      align = 'right',
      dim = interactive and p_val ~= nil and p_val >= 0.05,
    }
    local verdict = entry[metric .. ' (verdict)']
    local emoji = stats.VERDICT_EMOJI[verdict] or ''

    table.insert(rows, {
      label,
      float(head[metric .. ' (best)']),
      float(head[metric .. ' (p50)']),
      float(head[metric .. ' (iqr)']),
      format_delta(entry[metric .. ' (+/-)']),
      format_ci(entry[metric .. ' (ci_lo)'], entry[metric .. ' (ci_hi)']),
      p_cell,
      { text = emoji, align = 'left', width = 2 },
    })
  end

  return rows
end

local function run_orchestrator(options)
  io.stdout:setvbuf('line')
  local pwd = assert(nonempty(os.getenv('PWD')), 'PWD is not set')
  local repo_root =
    nonempty(run_capture('command git -C ' .. shell_quote(pwd) .. ' rev-parse --show-toplevel 2>/dev/null'))
  if not repo_root then
    io.stderr:write(red('Error: Must be run inside a git repository') .. '\n')
    os.exit(1)
  end

  local script_arg = assert(arg and arg[0], 'Unable to determine benchmark script path')
  local script_path = path.Path.new(script_arg):is_absolute() and script_arg
    or path.Path.new(pwd .. '/' .. script_arg):normalize()

  local base_spec, head_spec = resolve_revisions(repo_root)

  local times = tonumber(os.getenv('TIMES') or 40)
  if not times or times < 1 or math.floor(times) ~= times then
    io.stderr:write(red('Error: TIMES must be a positive integer') .. '\n')
    os.exit(1)
  end

  seed_rng()

  local tmp_root = nonempty(run_capture('mktemp -d "${TMPDIR:-/tmp}/commandt-bench.XXXXXX"'))
  if not tmp_root then
    io.stderr:write(red('Error: Could not create temporary directory') .. '\n')
    os.exit(1)
  end

  local base_dir = tmp_root .. '/base'
  local head_dir = tmp_root .. '/head'
  local base_created = false
  local head_created = false

  local function cleanup()
    if base_created then
      os.execute(
        'command git -C '
          .. shell_quote(repo_root)
          .. ' worktree remove --force '
          .. shell_quote(base_dir)
          .. ' >/dev/null 2>&1'
      )
    end
    if head_created then
      os.execute(
        'command git -C '
          .. shell_quote(repo_root)
          .. ' worktree remove --force '
          .. shell_quote(head_dir)
          .. ' >/dev/null 2>&1'
      )
    end
    os.execute('rm -rf ' .. shell_quote(tmp_root))
  end

  local ok, err = xpcall(function()
    local pair_word = times == 1 and 'pair' or 'pairs'
    print(
      string.format(
        'Benchmarking HEAD=%s vs BASE=%s (%d randomized %s)...',
        head_spec.short,
        base_spec.short,
        times,
        pair_word
      )
    )

    local add_base = 'command git -C '
      .. shell_quote(repo_root)
      .. ' worktree add --detach --quiet '
      .. shell_quote(base_dir)
      .. ' '
      .. shell_quote(base_spec.sha)
    if not exec_ok(add_base) then
      error('Failed to create BASE throwaway worktree for ' .. base_spec.short)
    end
    base_created = true

    local add_head = 'command git -C '
      .. shell_quote(repo_root)
      .. ' worktree add --detach --quiet '
      .. shell_quote(head_dir)
      .. ' '
      .. shell_quote(head_spec.sha)
    if not exec_ok(add_head) then
      error('Failed to create HEAD throwaway worktree for ' .. head_spec.short)
    end
    head_created = true

    if head_spec.copy_dirty then
      copy_uncommitted_changes(repo_root, head_dir)
    end

    build_worktree(base_dir, 'BASE (' .. base_spec.short .. ')', tmp_root .. '/build-base.log')
    build_worktree(head_dir, 'HEAD (' .. head_spec.short .. ')', tmp_root .. '/build-head.log')

    local timings = {}

    local dirs = { base = base_dir, head = head_dir }
    local trial_file = tmp_root .. '/trial.lua'

    -- One untimed warmup pass to wake CPU clocks and warm OS filesystem caches.
    local warmup_label = 'Warmup [BASE]'
    local warmup_cmd = 'COMMANDT_BENCHMARK_WORKER=1'
      .. ' COMMANDT_BENCHMARK_WORKTREE='
      .. shell_quote(base_dir)
      .. ' COMMANDT_BENCHMARK_LABEL='
      .. shell_quote(warmup_label)
      .. ' luajit '
      .. shell_quote(script_path)
    if not exec_ok(warmup_cmd) then
      error('Benchmark worker failed on ' .. warmup_label)
    end

    for i = 1, times do
      local pair_order = (math.random(2) == 1) and { 'base', 'head' } or { 'head', 'base' }

      for _, side in ipairs(pair_order) do
        local trial_label = string.format('Pair %d/%d [%s]', i, times, side:upper())
        local cmd = 'COMMANDT_BENCHMARK_WORKER=1'
          .. ' COMMANDT_BENCHMARK_WORKTREE='
          .. shell_quote(dirs[side])
          .. ' COMMANDT_BENCHMARK_OUT='
          .. shell_quote(trial_file)
          .. ' COMMANDT_BENCHMARK_LABEL='
          .. shell_quote(trial_label)
          .. ' luajit '
          .. shell_quote(script_path)

        if not exec_ok(cmd) then
          error('Benchmark worker failed on ' .. trial_label)
        end

        local loader, load_err = loadfile(trial_file)
        if not loader then
          error('Failed to load worker timings: ' .. tostring(load_err))
        end
        local trial = loader()

        for variant_name, measurement in pairs(trial) do
          local slot = timings[variant_name]
          if not slot then
            slot = {
              base = { cpu = {}, wall = {} },
              head = { cpu = {}, wall = {} },
            }
            timings[variant_name] = slot
          end
          table.insert(slot[side].cpu, measurement.cpu)
          table.insert(slot[side].wall, measurement.wall)
        end
      end
    end

    for _, entry in pairs(timings) do
      for _, metric in ipairs({ 'cpu', 'wall' }) do
        local summary = stats.summarize(entry.head[metric])
        entry.head[metric .. ' (best)'] = summary.best
        entry.head[metric .. ' (p50)'] = summary.p50
        entry.head[metric .. ' (iqr)'] = summary.iqr

        local cmp = stats.paired_analysis(entry.base[metric], entry.head[metric])
        entry[metric .. ' (+/-)'] = cmp.delta * 100
        entry[metric .. ' (ci_lo)'] = cmp.ci_lo and (cmp.ci_lo * 100) or nil
        entry[metric .. ' (ci_hi)'] = cmp.ci_hi and (cmp.ci_hi * 100) or nil
        entry[metric .. ' (p)'] = cmp.p
        entry[metric .. ' (verdict)'] = cmp.verdict
      end
    end

    -- Render stacked CPU and Wall tables.
    local config = require(options.config)
    local interactive = is_tty()
    local header_suffix =
      string.format('(%s vs BASE=%s, %d randomized %s):', head_spec.short, base_spec.short, times, pair_word)

    print('\n\nCPU time ' .. header_suffix .. '\n')
    print_table(build_summary_table(config, timings, 'cpu', interactive))

    print('\nWall time ' .. header_suffix .. '\n')
    print_table(build_summary_table(config, timings, 'wall', interactive))

    print('\nLegend:')
    print('  iqr:    interquartile range (p75 - p25); spread of the middle 50% of runs.')
    print('          (https://en.wikipedia.org/wiki/Interquartile_range)')
    print('  +/-:    Hodges-Lehmann paired median change vs BASE.')
    print('          (https://en.wikipedia.org/wiki/Hodges%E2%80%93Lehmann_estimator)')
    print('  95% CI: range of true changes consistent with these pairs (wider = noisier measurement).')
    print('          (https://en.wikipedia.org/wiki/Confidence_interval)')
    print(
      '  p:      two-sided Wilcoxon signed-rank p-value; chance of seeing pairs this lopsided if true change is 0%.'
    )
    print('          (https://en.wikipedia.org/wiki/Wilcoxon_signed-rank_test)')
    print('  🟢 real speedup (CI entirely < 0%)')
    print('  🔴 real slowdown (CI entirely > 0%)')
    print('  🔵 no effect (CI within ±1%)')
    print("  🟡 inconclusive (CI straddles 0%; can't rule out a > 1% change)")
    print('  🟤 too noisy (CI span >= 5%, or TIMES < 6; re-run with higher TIMES)')
  end, debug.traceback)

  cleanup()

  if not ok then
    io.stderr:write(red(tostring(err)) .. '\n')
    os.exit(1)
  end
end

local function benchmark(options)
  assert(type(options) == 'table')
  assert(type(options.config) == 'string')
  assert(type(options.run) == 'function')
  assert(options.setup == nil or type(options.setup) == 'function')
  assert(options.skip == nil or type(options.skip) == 'function')
  assert(options.teardown == nil or type(options.teardown) == 'function')

  if os.getenv('COMMANDT_BENCHMARK_WORKER') == '1' then
    run_worker(options)
  elseif nonempty(os.getenv('CI')) and not nonempty(os.getenv('BASE')) and not nonempty(os.getenv('HEAD')) then
    run_standalone(options)
  else
    run_orchestrator(options)
  end
end

return benchmark
