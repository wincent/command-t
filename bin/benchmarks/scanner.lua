#!/usr/bin/env luajit

-- SPDX-FileCopyrightText: Copyright 2014-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local pwd = os.getenv('PWD')
local source_directory = debug.getinfo(1).source:match('@?(.*/)') or ''
local lua_directory = (source_directory:sub(1, 1) == '/' and source_directory or (pwd .. '/' .. source_directory))
  .. '../../lua'

package.path = lua_directory .. '/?.lua;' .. package.path
package.path = lua_directory .. '/?/init.lua;' .. package.path

local benchmark = require('wincent.commandt.private.benchmark')

local target_worktree = os.getenv('COMMANDT_BENCHMARK_WORKTREE')
if target_worktree and target_worktree ~= '' then
  package.path = target_worktree .. '/lua/?.lua;' .. target_worktree .. '/lua/?/init.lua;' .. package.path
end

benchmark({
  config = 'wincent.commandt.benchmark.configs.scanner',

  setup = function(config)
    collectgarbage()
    local scanner = nil
    if config.stub then
      -- For scanners that otherwise depend on Neovim for a list of candidates.
      config.stub()
    end
    if type(config.source) == 'string' then
      scanner = require(config.source)
    elseif type(config.source) == 'function' then
      scanner = config.source()
    else
      error('`source` should be a string or function')
    end
    if scanner.name == 'watchman' then
      -- We don't have a real JSON parser here, so we fake it.
      local fallback = '/opt/homebrew/var/run/watchman/wincent-state/sock'
      local file = assert(io.popen('watchman get-sockname', 'r'))
      local output = file:read('*all')
      file:close()
      local name = output:match('"sockname":%s*"([^"]+)"') or fallback
      scanner.set_sockname(name)
    end
    return scanner
  end,

  run = function(_config, setup)
    -- Exec adapters start an async scan and wait for completion here, so the
    -- timed region includes producer creation, scanning, joining, and cleanup.
    -- These timings are not directly comparable to the old synchronous scans.
    local scanner = setup.scanner(pwd) -- For now, only Watchman wants pwd.
    assert(scanner.count > 0)
  end,

  teardown = function(config)
    if config.unstub then
      config.unstub()
    end
  end,
})
