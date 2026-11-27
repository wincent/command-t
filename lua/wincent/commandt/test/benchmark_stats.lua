-- SPDX-FileCopyrightText: Copyright 2026-present Greg Hurrell and contributors.
-- SPDX-License-Identifier: BSD-2-Clause

local stats = require('wincent.commandt.private.benchmark_stats')

describe('benchmark_stats', function()
  describe('summarize()', function()
    it('computes best, p50, and iqr for odd and even sample sizes', function()
      local odd = stats.summarize({ 5, 1, 3, 2, 4 })
      expect(odd.best).to_be(1)
      expect(odd.p50).to_be(3)
      expect(odd.iqr).to_be(2) -- p75=4, p25=2

      local even = stats.summarize({ 10, 2, 8, 4, 6, 12 })
      expect(even.best).to_be(2)
      expect(even.p50).to_be(7)
      -- sorted: {2, 4, 6, 8, 10, 12}, n=6 -> p25 at pos 2.25 = 4.5, p75 at pos 4.75 = 9.5
      expect(even.iqr).to_be_close_to(5.0)
    end)

    it('is unaffected by extreme right-tail spikes in p50 and iqr', function()
      local clean = stats.summarize({ 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 })
      local spiked = stats.summarize({ 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 99.0 })
      expect(spiked.p50).to_be(clean.p50)
      expect(spiked.iqr).to_be(clean.iqr)
    end)
  end)

  describe('wilcoxon_p()', function()
    it('returns exact two-sided p-values for small untied samples', function()
      -- n = 5, all negative -> 2 / 2^5 = 0.0625
      expect(stats.wilcoxon_p({ -1, -2, -3, -4, -5 })).to_be_close_to(0.0625, 1e-12)

      -- n = 6, all negative -> 2 / 2^6 = 0.03125
      expect(stats.wilcoxon_p({ -1, -2, -3, -4, -5, -6 })).to_be_close_to(0.03125, 1e-12)

      -- n = 10, all negative -> 2 / 2^10 = 1/512
      expect(stats.wilcoxon_p({ -1, -2, -3, -4, -5, -6, -7, -8, -9, -10 })).to_be_close_to(1 / 512, 1e-12)

      -- n = 10, W+ = 8 (single positive of rank 8 -> exact two-sided p = 2 * 25 / 1024 = 0.048828125)
      expect(stats.wilcoxon_p({ -1, -2, -3, -4, -5, -6, -7, 8, -9, -10 })).to_be_close_to(50 / 1024, 1e-12)
    end)

    it('returns 1.0 when all differences are zero', function()
      expect(stats.wilcoxon_p({ 0, 0, 0, 0, 0, 0 })).to_be(1.0)
    end)

    it('handles ties cleanly via tie-corrected normal approximation', function()
      local p = stats.wilcoxon_p({ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 })
      expect(p < 0.01).to_be(true)
      expect(p > 0).to_be(true)
    end)

    it('handles large n (> 60) via normal approximation', function()
      local diffs = {}
      for i = 1, 70 do
        diffs[i] = -i
      end
      local p = stats.wilcoxon_p(diffs)
      expect(p < 0.0001).to_be(true)
    end)
  end)

  describe('paired_analysis()', function()
    it('treats identical-factor spikes on BASE and HEAD symmetrically', function()
      -- 10 pairs: 8 identical (0%), 1 pair where BASE spikes 2x, 1 pair where HEAD spikes 2x.
      local base = { 1, 1, 1, 1, 1, 1, 1, 1, 2, 1 }
      local head = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 2 }
      local result = stats.paired_analysis(base, head)
      expect(result.delta).to_be_close_to(0, 1e-12)
      expect(result.p).to_be_close_to(1.0, 1e-12)
    end)

    it('detects a consistent speedup with matching Hodges-Lehmann delta and 95% CI', function()
      local base = {}
      local head = {}
      for i = 1, 20 do
        -- Simulate 5% thermal drift across the session while HEAD is ~2% faster.
        local drift = 1 + (i - 1) * 0.0025
        local jitter = ((i % 3) - 1) * 0.001
        base[i] = 1.0 * drift
        head[i] = 1.0 * drift * (0.98 + jitter)
      end
      local result = stats.paired_analysis(base, head)
      expect(result.delta).to_be_close_to(-0.02, 0.002)
      expect(result.ci_lo < result.delta).to_be(true)
      expect(result.ci_hi > result.delta).to_be(true)
      expect(result.ci_hi < 0).to_be(true)
      expect(result.p < 0.001).to_be(true)
      expect(result.verdict).to_be('speedup')
      expect(result.emoji).to_be('🟢')
    end)

    it('detects a consistent slowdown', function()
      local base = {}
      local head = {}
      for i = 1, 20 do
        base[i] = 1.0
        head[i] = 1.03 + ((i % 5) - 2) * 0.001
      end
      local result = stats.paired_analysis(base, head)
      expect(result.delta).to_be_close_to(0.03, 0.002)
      expect(result.ci_lo > 0).to_be(true)
      expect(result.p < 0.001).to_be(true)
      expect(result.verdict).to_be('slowdown')
      expect(result.emoji).to_be('🔴')
    end)

    it('preserves exact duality between Wilcoxon p < 0.05 and 95% CI excluding 0', function()
      -- At n = 10, critical W+ = 8 -> two-sided p = 50/1024 = 0.0488 < 0.05.
      -- Construct exact log-ratios with distinct magnitudes where only rank 8 is positive.
      local base = {}
      local head = {}
      for i = 1, 10 do
        base[i] = 1.0
        local r = (i == 8) and (i * 0.001) or (-i * 0.001)
        head[i] = math.exp(r)
      end
      local sig = stats.paired_analysis(base, head)
      expect(sig.p < 0.05).to_be(true)
      expect(sig.ci_hi < 0).to_be(true)

      -- Make rank 9 positive instead -> W+ = 9 -> two-sided p = 66/1024 = 0.0645 > 0.05.
      head[8] = math.exp(-8 * 0.001)
      head[9] = math.exp(9 * 0.001)
      local nonsig = stats.paired_analysis(base, head)
      expect(nonsig.p > 0.05).to_be(true)
      expect(nonsig.ci_hi >= 0).to_be(true)
    end)

    it('returns nil CI and too_noisy verdict when n <= 5', function()
      local base = { 1, 1, 1, 1, 1 }
      local head = { 0.9, 0.9, 0.9, 0.9, 0.9 }
      local result = stats.paired_analysis(base, head)
      expect(result.delta).to_be_close_to(-0.1, 1e-6)
      expect(result.ci_lo).to_be(nil)
      expect(result.ci_hi).to_be(nil)
      expect(result.verdict).to_be('too_noisy')
      expect(result.emoji).to_be('🟤')
    end)
  end)

  describe('classify()', function()
    it('classifies all five verdicts accurately', function()
      expect(stats.classify(-0.025, -0.008)).to_be('speedup')
      expect(stats.classify(0.005, 0.020)).to_be('slowdown')
      expect(stats.classify(-0.006, 0.004)).to_be('no_effect')
      expect(stats.classify(-0.024, 0.005)).to_be('inconclusive')
      expect(stats.classify(-0.040, 0.030)).to_be('too_noisy')
      expect(stats.classify(nil, nil)).to_be('too_noisy')
    end)
  end)

  describe('format_p()', function()
    it('formats small and normal p-values cleanly', function()
      expect(stats.format_p(0.0002)).to_be('<0.001')
      expect(stats.format_p(0.0059)).to_be('0.006')
      expect(stats.format_p(0.0581)).to_be('0.058')
      expect(stats.format_p(1.0)).to_be('1.000')
    end)
  end)
end)
