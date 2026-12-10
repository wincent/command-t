-- SPDX-FileCopyrightText: Copyright 2025-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local normalize_opts = vim.fn.has('nvim-0.13') == 1 and { plain = true } or { expand_env = false }

local function relativize(directory, file)
  if directory ~= '' then
    return vim.fs.normalize(vim.fs.joinpath(directory, file), normalize_opts)
  else
    return file
  end
end

return relativize
