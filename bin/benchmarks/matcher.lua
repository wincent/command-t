#!/usr/bin/env luajit

-- SPDX-FileCopyrightText: Copyright 2014-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local ffi = require('ffi')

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

local matcher_new
local matcher_run
local scanner_new_copy

local options = {
  threads = tonumber(os.getenv('THREADS')),
  -- TODO may want to put something in here (like a high limit) to make this an
  -- apples-to-apples comparison
  -- although in reality, no client will (or should) ever ask for more than,
  -- say, 100 matches...
}

benchmark({
  config = 'wincent.commandt.benchmark.configs.matcher',

  setup = function(config)
    if not matcher_new then
      matcher_new = require('wincent.commandt.private.lib.matcher_new')
      matcher_run = require('wincent.commandt.private.lib.matcher_run')
      scanner_new_copy = require('wincent.commandt.private.lib.scanner_new_copy')
    end
    local scanner = scanner_new_copy(config.paths)
    local matcher = matcher_new(scanner, options)
    return { matcher, scanner }
  end,

  run = function(config, setup)
    local matcher, _scanner = unpack(setup)
    for _, query in ipairs(config.queries) do
      local input = ''
      for letter in query:gmatch('.') do
        local matches = matcher_run(matcher, input)
        for k = 0, matches.match_count - 1 do
          local str = matches.matches[k]
          ffi.string(str.contents, str.length)
        end
        input = input .. letter
      end
      local matches = matcher_run(matcher, input)
      for k = 0, matches.match_count - 1 do
        local str = matches.matches[k]
        ffi.string(str.contents, str.length)
      end
    end
  end,
})
