// The write side of a device input (DevicePlacer) against real NetTimelines and a simulated engine
// that reads them a capture delay behind with clear, as the audio thread does: a channel whose
// Denoise is on reads the same index as one whose Denoise is off, with no hole on switching on,
// switching off or re-anchoring, and never late.
#include "device_placer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#include "channel_layout.h"
#include "check.h"
#include "rates.h"

using namespace st;

namespace {

size_t timeline_frames(unsigned rate) {
  const size_t want = static_cast<size_t>(1.0 * rate * kNetTimelineMs / 1000.0);
  size_t p = 1;
  while (p < want) p <<= 1;
  return p;
}

double rms(const float* x, size_t n) {
  double s = 0.0;
  for (size_t i = 0; i < n; ++i) s += double(x[i]) * x[i];
  return std::sqrt(s / std::max<size_t>(n, 1));
}

struct Run {
  std::vector<float> got0, got1;  // what the engine read, by axis index - base
  bool late = false;
  bool unheld_silent = true;
  double before_db = 0.0, after_db = 0.0;  // ch1's attenuation around the level step
};

// `lead_s`: every placement that much early (the converter's loop may run that far before it
// re-anchors); `queue_s`: the driver's queue, which the engine is ahead of a placement by.
Run run(unsigned rate, double lead_s, double queue_s) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const unsigned first = channels().device_base();
  const size_t N = plan->n;
  Control ctl;
  DevicePlacer pl(2, first, timeline_frames(rate), plan);
  const uint64_t d = 1ull * kDeviceInputDelayMs * rate / 1000 + N;
  const uint64_t guard = 2ull * kTestPeriod;
  const uint64_t max_lead = static_cast<uint64_t>(1.0 * rate * kNetTimelineMs / 2000.0);
  const size_t m = rate / 100;
  const uint64_t queue = static_cast<uint64_t>(queue_s * rate), lead = static_cast<uint64_t>(lead_s * rate);
  const size_t len = 10ull * rate;
  const uint64_t base = 20ull * rate;

  // The same noise on both channels, never exactly zero, with clicks at 2, 5 and 8 s; from 9 s the
  // input of channel 1 is 12 dB louder (a hardware gain step).
  std::mt19937 rng(42);
  std::normal_distribution<float> nd(0.0f, 0.01f);
  std::vector<float> src(len);
  for (float& v : src) {
    v = nd(rng);
    if (v == 0.0f) v = 1e-9f;
  }
  for (const size_t c : {2ull * rate, 5ull * rate, 8ull * rate}) src[c] = 0.5f;
  const size_t step_at = 9ull * rate;
  const float step = std::pow(10.0f, 12.0f / 20.0f);

  Run r;
  r.got0.assign(len + 4 * N, 0.0f);
  r.got1.assign(len + 4 * N, 0.0f);
  std::vector<float> inter(2 * m), b0(kTestPeriod), b1(kTestPeriod);
  uint64_t out_next = base;
  pl.restart_at(out_next - lead);
  uint64_t eng_n = 0;
  bool engine_started = false;
  bool restarted = false;
  const size_t unheld = rate * 3 / 10;  // the engine has not held the axis back yet
  for (size_t s = 0; s < len; s += m) {
    const size_t mm = std::min(m, len - s);
    if (!restarted && s >= 7ull * rate) {
      restarted = true;
      out_next -= 300;
      pl.restart_at(out_next - lead);
    }
    const Denoise lv1 = s < rate ? Denoise::Off
                      : s < 4ull * rate ? Denoise::Hard
                      : s < 6ull * rate ? Denoise::Off : Denoise::Medium;
    ctl.inputs[first + 1].denoise.store(pack_denoise(lv1, 50));
    if (s == step_at) add_level_step_db(ctl.inputs[first + 1], 12.0f);
    for (size_t i = 0; i < mm; ++i) {
      inter[2 * i] = src[s + i];
      inter[2 * i + 1] = src[s + i] * (s + i >= step_at ? step : 1.0f);
    }
    const uint64_t at = out_next - lead;
    const uint64_t eng = out_next + mm + queue;
    const bool held = s >= unheld;
    if (pl.write(inter.data(), mm, at, ctl, held, eng - d, guard, max_lead)) r.late = true;
    out_next += mm;
    // The engine runs up to `eng`, a block at a time, reading d behind itself.
    if (!engine_started) {
      eng_n = eng - d;
      engine_started = true;
    }
    while (eng_n + kTestPeriod <= eng) {
      const uint64_t rd = eng_n - d;
      pl.timeline(0).read(rd, kTestPeriod, b0.data(), 1, true);
      pl.timeline(1).read(rd, kTestPeriod, b1.data(), 1, true);
      for (size_t i = 0; i < kTestPeriod; ++i) {
        const uint64_t a = rd + i + lead;  // back on the input's own index
        if (a < base || a - base >= r.got0.size()) continue;
        r.got0[a - base] = b0[i];
        r.got1[a - base] = b1[i];
      }
      eng_n += kTestPeriod;
    }
  }
  // Nothing was written while the axis was not held.
  for (size_t a = 0; a < unheld; ++a) r.unheld_silent &= r.got0[a] == 0.0f && r.got1[a] == 0.0f;
  // Channel 1's attenuation before and after the step (ch0 is the same noise, raw, unstepped).
  auto atten = [&](size_t from, size_t to) {
    std::vector<double> v;
    const size_t w = rate / 20;
    for (size_t s = from; s + w <= to; s += w) {
      const size_t a = s - 300;  // after the restart
      v.push_back(20.0 * std::log10(rms(r.got1.data() + a, w) /
                                    (rms(r.got0.data() + a, w) * (s >= step_at ? step : 1.0f))));
    }
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  };
  r.before_db = atten(8ull * rate + rate / 4, step_at);
  r.after_db = atten(step_at + rate / 5, len - rate / 4);
  return r;
}

void test_device_placer(unsigned rate) {
  const size_t N = denoise_fft_size(rate);
  for (const auto [lead, queue] : {std::pair{0.0, 0.01}, std::pair{kSinkResyncS, 0.01}}) {
    const Run r = run(rate, lead, queue);
    // The input placed: position s at s, until the restart at 7 s moved it back 300.
    const size_t restart = 7ull * rate - (7ull * rate) % (rate / 100);
    const size_t unheld = rate * 3 / 10;
    const size_t held_from = (unheld + rate / 100 - 1) / (rate / 100) * (rate / 100);
    std::mt19937 rng(42);
    std::normal_distribution<float> nd(0.0f, 0.01f);
    std::vector<float> src(10ull * rate);
    for (float& v : src) {
      v = nd(rng);
      if (v == 0.0f) v = 1e-9f;
    }
    for (const size_t c : {2ull * rate, 5ull * rate, 8ull * rate}) src[c] = 0.5f;
    auto want0 = [&](size_t a) { return a < restart - 300 ? src[a] : src[a + 300]; };
    const size_t end = src.size() - 300 - N - rate / 2;
    bool exact0 = true, no_hole1 = true;
    for (size_t a = held_from; a < end; ++a) {
      exact0 &= r.got0[a] == want0(a);
      no_hole1 &= r.got1[a] != 0.0f;
    }
    std::printf("  %u Hz, %.0f ms early: ch0 exact %d, ch1 has no hole %d, late %d\n", rate,
                lead * 1000, exact0, no_hole1, r.late);
    CHECK(exact0);
    CHECK(no_hole1);
    CHECK(!r.late);
    CHECK(r.unheld_silent);
    // Each click on the same index on both channels.
    for (const size_t c : {2ull * rate, 5ull * rate, 8ull * rate - 300}) {
      size_t a0 = c - N, a1 = c - N;
      for (size_t a = c - N; a < c + N; ++a) {
        if (std::fabs(r.got0[a]) > std::fabs(r.got0[a0])) a0 = a;
        if (std::fabs(r.got1[a]) > std::fabs(r.got1[a1])) a1 = a;
      }
      CHECK_EQ(a0, c);
      CHECK_EQ(a1, c);
    }
    std::printf("  %u Hz: Medium before a +12 dB hardware step %.1f dB, after %.1f dB\n", rate,
                r.before_db, r.after_db);
    CHECK(r.before_db <= -(kDenoiseDepthDb[2] - 1.5));
    CHECK(std::fabs(r.after_db - r.before_db) <= 3.0);
  }
}

}  // namespace

int main() {
  ChannelLayout l = channels();
  l.device = 2;
  set_channels(l);
  for (const unsigned rate : kTestRates) test_device_placer(rate);
  return report("test_device_placer");
}
