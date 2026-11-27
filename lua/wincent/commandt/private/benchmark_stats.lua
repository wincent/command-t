-- SPDX-FileCopyrightText: Copyright 2026-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local M = {}

-- Thresholds (in fractional change, e.g. 0.01 = 1%) for classifying a paired
-- comparison whose 95% CI straddles 0%.
M.NO_EFFECT_BOUND = 0.01 -- max(|lo|, |hi|) <= 1% -> no effect
M.TOO_NOISY_SPAN = 0.05 -- hi - lo >= 5 percentage points -> too noisy

M.VERDICT_EMOJI = {
  speedup = '🟢',
  slowdown = '🔴',
  no_effect = '🔵',
  inconclusive = '🟡',
  too_noisy = '🟤',
}

local function sorted_copy(values)
  local copy = {}
  for i = 1, #values do
    copy[i] = values[i]
  end
  table.sort(copy)
  return copy
end

-- Linear-interpolation quantile (R type 7 / NumPy default) on a pre-sorted array.
function M.quantile_sorted(sorted, q)
  local n = #sorted
  assert(n >= 1, 'quantile_sorted() requires at least one value')
  assert(q >= 0 and q <= 1, 'quantile_sorted() requires q in [0, 1]')
  if n == 1 then
    return sorted[1]
  end
  local pos = 1 + (n - 1) * q
  local lo = math.floor(pos)
  local hi = math.ceil(pos)
  return sorted[lo] + (sorted[hi] - sorted[lo]) * (pos - lo)
end

-- Returns best (min), p50 (median), and iqr (p75 - p25) for a list of timings.
function M.summarize(values)
  local sorted = sorted_copy(values)
  local best = sorted[1]
  local p50 = M.quantile_sorted(sorted, 0.5)
  local iqr = M.quantile_sorted(sorted, 0.75) - M.quantile_sorted(sorted, 0.25)
  return {
    best = best,
    p50 = p50,
    iqr = iqr,
  }
end

-- Complementary error function erfc(x) for x >= 0.
-- Abramowitz & Stegun 7.1.26 (max error <= 1.5e-7).
local function erfc(x)
  if x == 0 then
    return 1.0
  end
  if x < 0 then
    return 2 - erfc(-x)
  end
  local t = 1 / (1 + 0.3275911 * x)
  local poly = t * (0.254829592 + t * (-0.284496736 + t * (1.421413741 + t * (-1.453152027 + t * 1.061405429))))
  return poly * math.exp(-x * x)
end

-- Exact null distribution of the Wilcoxon signed-rank statistic W+ for `n`
-- untied non-zero pairs: returns dp[s] = P(W+ == s) for s = 0 .. n*(n+1)/2.
local EXACT_MAX_N = 60
local dp_cache = {}

local function wilcoxon_null_pmf(n)
  local cached = dp_cache[n]
  if cached then
    return cached
  end
  local dp = { [0] = 1.0 }
  local max_sum = 0
  for k = 1, n do
    local next_dp = {}
    for s = 0, max_sum do
      local p = dp[s] * 0.5
      next_dp[s] = (next_dp[s] or 0) + p
      next_dp[s + k] = (next_dp[s + k] or 0) + p
    end
    dp = next_dp
    max_sum = max_sum + k
  end
  dp_cache[n] = dp
  return dp
end

-- Largest integer k >= 0 such that P(W+ <= k) <= alpha / 2 (two-sided alpha).
-- Returns nil if no such k exists (e.g. n <= 5 for alpha = 0.05).
local function wilcoxon_critical_k(n, alpha)
  alpha = alpha or 0.05
  local half_alpha = alpha / 2
  if n <= EXACT_MAX_N then
    local dp = wilcoxon_null_pmf(n)
    local max_sum = n * (n + 1) / 2
    local cdf = 0
    local best_k = nil
    for k = 0, max_sum do
      cdf = cdf + dp[k]
      if cdf <= half_alpha + 1e-12 then
        best_k = k
      else
        break
      end
    end
    return best_k
  end
  -- Normal approximation for large n (two-sided 95% z = 1.959963984540054).
  local z = 1.959963984540054
  local mean = n * (n + 1) / 4
  local sd = math.sqrt(n * (n + 1) * (2 * n + 1) / 24)
  local k = math.floor(mean - z * sd - 0.5)
  if k < 0 then
    return nil
  end
  return k
end

-- Two-sided Wilcoxon signed-rank p-value for a list of signed differences `diffs`.
-- Uses exact DP when there are no ties and n_nonzero <= 60, and a tie-corrected
-- normal approximation with continuity correction otherwise.
function M.wilcoxon_p(diffs)
  local nonzero = {}
  for i = 1, #diffs do
    local d = diffs[i]
    if d ~= 0 then
      table.insert(nonzero, {
        abs = math.abs(d),
        sign = d > 0 and 1 or -1,
      })
    end
  end

  local n = #nonzero
  if n == 0 then
    return 1.0
  end

  table.sort(nonzero, function(a, b)
    return a.abs < b.abs
  end)

  -- Assign average mid-ranks and detect ties.
  local w_plus = 0
  local has_ties = false
  local tie_correction = 0
  local i = 1
  while i <= n do
    local j = i
    while j < n and nonzero[j + 1].abs == nonzero[i].abs do
      j = j + 1
    end
    local count = j - i + 1
    if count > 1 then
      has_ties = true
      tie_correction = tie_correction + count * (count * count - 1)
    end
    local avg_rank = (i + j) / 2
    for k = i, j do
      if nonzero[k].sign > 0 then
        w_plus = w_plus + avg_rank
      end
    end
    i = j + 1
  end

  local max_sum = n * (n + 1) / 2
  local w_min = math.min(w_plus, max_sum - w_plus)

  if not has_ties and n <= EXACT_MAX_N then
    local dp = wilcoxon_null_pmf(n)
    local tail = 0
    for s = 0, math.floor(w_min + 1e-9) do
      tail = tail + dp[s]
    end
    return math.min(1.0, 2 * tail)
  end

  local mean = max_sum / 2
  local variance = n * (n + 1) * (2 * n + 1) / 24 - tie_correction / 48
  if variance <= 0 then
    return 1.0
  end
  local z = math.max(0, math.abs(w_plus - mean) - 0.5) / math.sqrt(variance)
  return math.min(1.0, erfc(z / math.sqrt(2)))
end

-- Hodges-Lehmann pseudomedian and exact two-sided 95% Wilcoxon confidence
-- interval for `diffs` (computed from all n*(n+1)/2 Walsh averages).
-- Returns estimate, ci_lo, ci_hi (ci_lo/ci_hi are nil when n <= 5).
function M.hodges_lehmann(diffs)
  local n = #diffs
  assert(n >= 1, 'hodges_lehmann() requires at least one pair')

  local walsh = {}
  for i = 1, n do
    local di = diffs[i]
    for j = i, n do
      table.insert(walsh, (di + diffs[j]) / 2)
    end
  end
  table.sort(walsh)

  local estimate = M.quantile_sorted(walsh, 0.5)
  local crit_k = wilcoxon_critical_k(n, 0.05)
  if crit_k == nil then
    return estimate, nil, nil
  end

  local m = #walsh
  local lo_idx = math.max(1, math.min(m, crit_k + 1))
  local hi_idx = math.max(1, math.min(m, m - crit_k))
  return estimate, walsh[lo_idx], walsh[hi_idx]
end

-- Classify a paired comparison (ci_lo and ci_hi as fractional changes, e.g.
-- -0.02 = -2%) into one of:
--   'speedup' | 'slowdown' | 'no_effect' | 'inconclusive' | 'too_noisy'
function M.classify(ci_lo, ci_hi)
  if ci_lo == nil or ci_hi == nil then
    return 'too_noisy'
  end
  if ci_hi < 0 then
    return 'speedup'
  end
  if ci_lo > 0 then
    return 'slowdown'
  end
  if math.max(math.abs(ci_lo), math.abs(ci_hi)) <= M.NO_EFFECT_BOUND then
    return 'no_effect'
  end
  if (ci_hi - ci_lo) >= M.TOO_NOISY_SPAN then
    return 'too_noisy'
  end
  return 'inconclusive'
end

-- Full paired analysis of `base` and `head` timings using log-ratios
-- r[i] = log(head[i] / base[i]), converted back to fractional changes via
-- exp(x) - 1 (multiply by 100 for percentages).
function M.paired_analysis(base, head)
  assert(#base == #head, 'paired_analysis() requires equal-length paired arrays')
  assert(#base >= 1, 'paired_analysis() requires at least one pair')

  local log_ratios = {}
  for i = 1, #base do
    assert(base[i] > 0 and head[i] > 0, 'paired_analysis() requires positive timings')
    log_ratios[i] = math.log(head[i] / base[i])
  end

  local p = M.wilcoxon_p(log_ratios)
  local est_log, lo_log, hi_log = M.hodges_lehmann(log_ratios)

  local delta = math.exp(est_log) - 1
  local ci_lo = lo_log and (math.exp(lo_log) - 1) or nil
  local ci_hi = hi_log and (math.exp(hi_log) - 1) or nil
  local verdict = M.classify(ci_lo, ci_hi)

  return {
    delta = delta,
    ci_lo = ci_lo,
    ci_hi = ci_hi,
    p = p,
    verdict = verdict,
    emoji = M.VERDICT_EMOJI[verdict],
  }
end

function M.format_p(p)
  if p == nil then
    return ''
  elseif p < 0.001 then
    return '<0.001'
  else
    return string.format('%.3f', p)
  end
end

return M
