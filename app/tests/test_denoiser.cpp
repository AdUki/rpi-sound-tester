// Denoise's spectral stage on its own (denoiser.h): the FFT it runs on, its plan against
// mic-radio's numbers, what it does to steady noise and to what is not noise, that it is an exact
// delay of latency() when off and on, its switching, its sleep, how fast each way in reaches its
// depth, and that it never allocates.
#include "denoiser.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <random>
#include <thread>
#include <vector>

#include "check.h"
#include "generators.h"
#include "pocketfft_hdronly.h"
#include "rates.h"

// Counts allocations while armed, for never_allocates.
static std::atomic<bool> g_armed{false};
static std::atomic<long> g_allocs{0};
void* operator new(size_t n) {
  if (g_armed.load(std::memory_order_relaxed)) g_allocs.fetch_add(1);
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void* operator new[](size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

using namespace st;

namespace {

constexpr Denoise kLevels[] = {Denoise::Soft, Denoise::Medium, Denoise::Hard};
const char* lname(Denoise d) { return denoise_name(d); }
uint8_t pk(Denoise d) { return pack_denoise(d, 50); }
double db(double r) { return 20.0 * std::log10(std::max(r, 1e-12)); }

std::vector<float> noise(size_t len, float rms, unsigned seed) {
  std::mt19937 rng(seed);
  std::normal_distribution<float> nd(0.0f, rms);
  std::vector<float> v(len);
  for (float& x : v) {
    x = nd(rng);
    if (x == 0.0f) x = 1e-9f;  // never an exact zero: that is a gap to the denoiser
  }
  return v;
}

// Runs `in` through `dn` in chunks of `chunk` (0: random 1..1500), at `packed`.
std::vector<float> run(Denoiser& dn, const std::vector<float>& in, uint8_t packed, size_t chunk = 1024,
                       unsigned seed = 5) {
  std::vector<float> out(in.size());
  std::mt19937 rng(seed);
  std::uniform_int_distribution<size_t> cd(1, 1500);
  for (size_t o = 0; o < in.size();) {
    const size_t m = std::min(chunk ? chunk : cd(rng), in.size() - o);
    dn.process(in.data() + o, 1, out.data() + o, 1, m, packed);
    o += m;
  }
  return out;
}

double rms(const float* x, size_t n) {
  double s = 0.0;
  for (size_t i = 0; i < n; ++i) s += double(x[i]) * x[i];
  return std::sqrt(s / std::max<size_t>(n, 1));
}

// The median of 50 ms output/input RMS ratios over input [from, to), the output shifted by `lat`.
double median_ratio_db(const std::vector<float>& in, const std::vector<float>& out, size_t from,
                       size_t to, unsigned rate, size_t lat) {
  const size_t w = rate / 20;
  std::vector<double> r;
  for (size_t s = from; s + w <= to && s + w + lat <= out.size(); s += w)
    r.push_back(db(rms(out.data() + s + lat, w) / std::max(rms(in.data() + s, w), 1e-20)));
  std::sort(r.begin(), r.end());
  return r.empty() ? 0.0 : r[r.size() / 2];
}

// Amplitude of f in x[0, n).
double amp_at(const float* x, size_t n, double f, unsigned rate) {
  double re = 0.0, im = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const double a = 2.0 * kPi * f * static_cast<double>(i) / rate;
    re += x[i] * std::cos(a);
    im += x[i] * std::sin(a);
  }
  return 2.0 * std::hypot(re, im) / static_cast<double>(n);
}

void fft_matches_pocketfft() {
  for (const size_t n : {size_t{8}, size_t{16}, size_t{2048}, size_t{4096}}) {
    RealFft f(n);
    std::vector<float> x = noise(n, 0.3f, 7), re(n / 2 + 1), im(n / 2 + 1), y(n);
    std::vector<std::complex<float>> ref(n / 2 + 1);
    pocketfft::r2c(pocketfft::shape_t{n}, pocketfft::stride_t{sizeof(float)},
                   pocketfft::stride_t{sizeof(std::complex<float>)}, 0, pocketfft::FORWARD, x.data(),
                   ref.data(), 1.0f);
    f.forward(x.data(), re.data(), im.data());
    double mx = 0.0, err = 0.0;
    for (size_t k = 0; k <= n / 2; ++k) {
      mx = std::max(mx, double(std::abs(ref[k])));
      err = std::max(err, double(std::abs(ref[k] - std::complex<float>(re[k], im[k]))));
    }
    f.inverse(re.data(), im.data(), y.data());
    double back = 0.0;
    for (size_t i = 0; i < n; ++i) back = std::max(back, std::fabs(y[i] * 2.0 / n - x[i]));
    std::printf("  fft %zu: max |dX| %.2g of max |X| %.3g; round trip %.2g\n", n, err, mx, back);
    CHECK(err <= 1e-5 * mx);
    CHECK(back <= 1e-6);
  }
}

void plan_matches_mic_radio() {
  struct Want { unsigned rate, n, hop, sub_len; double ms; };
  for (const Want w : {Want{96000, 4096, 1024, 23, 42.67}, Want{48000, 2048, 512, 23, 42.67},
                       Want{44100, 2048, 512, 22, 46.44}}) {
    const DenoisePlan p(w.rate);
    CHECK_EQ(p.n, w.n);
    CHECK_EQ(p.hop, w.hop);
    CHECK_EQ(p.bins, w.n / 2 + 1);
    CHECK_EQ(p.sub_len, w.sub_len);
    CHECK_EQ(p.latency(), w.n);
    CHECK_NEAR(p.latency_ms(), w.ms, 0.01);
    // denoise.js updateCoefs(), in double.
    const double bin_hz = double(w.rate) / w.n, k0 = 2000.0 / bin_hz, r = std::pow(2.0, 0.25);
    bool same = true;
    for (unsigned k = 0; k < p.bins; ++k) {
      const double wd = k <= k0 ? 1.0 : std::max(1.0, std::round(k * (r - 1) * std::min(1.0, (k - k0) / k0)));
      same &= p.lo[k] == std::max(0.0, k - wd) && p.hi[k] == std::min(p.bins - 1.0, k + wd);
    }
    CHECK(same);
    const double hop_s = double(w.hop) / w.rate;
    CHECK_NEAR(p.a_up, 1.0 - std::exp(-hop_s / 0.02), 1e-6);
    CHECK_NEAR(p.a_down, 1.0 - std::exp(-hop_s / 0.1), 1e-6);
  }
  const DenoisePlan p(48000);
  CHECK_NEAR(p.floor[1], 0.25119, 1e-5);
  CHECK_NEAR(p.floor[2], 0.1, 1e-6);
  CHECK_NEAR(p.floor[3], 0.015849, 1e-6);
  CHECK_NEAR(p.k[1], 3.75, 1e-6);
  CHECK_NEAR(p.k[2], 6.25, 1e-6);
  CHECK_NEAR(p.k[3], 10.0, 1e-6);
}

void off_is_a_bit_exact_delay(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n;
  Denoiser dn(plan);
  const std::vector<float> in = noise(3 * rate, 0.1f, 3);
  const std::vector<float> out = run(dn, in, pk(Denoise::Off), 0);
  bool exact = true;
  for (size_t i = 0; i < in.size(); ++i) exact &= out[i] == (i < N ? 0.0f : in[i - N]);
  CHECK(exact);
  // A whole Hard -> Off cycle, then idle again: the same delay, bit for bit.
  Denoiser d2(plan);
  std::vector<float> o2(in.size());
  const size_t half = rate, off_at = 2 * rate;
  d2.process(in.data(), 1, o2.data(), 1, half, pk(Denoise::Hard));
  d2.process(in.data() + half, 1, o2.data() + half, 1, off_at - half, pk(Denoise::Off));
  CHECK(d2.idle());
  d2.process(in.data() + off_at, 1, o2.data() + off_at, 1, in.size() - off_at, pk(Denoise::Off));
  bool again = true;
  for (size_t i = off_at; i < in.size(); ++i) again &= o2[i] == in[i - N];
  CHECK(again);
}

void steady_noise_drops_by_depth(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const std::vector<float> in = noise(6 * rate, 0.0316f, 11);  // -30 dBFS
  for (const Denoise d : kLevels) {
    Denoiser dn(plan);
    const std::vector<float> out = run(dn, in, pk(d), 0);
    const double got = median_ratio_db(in, out, 4 * rate, 6 * rate - plan->n, rate, plan->n);
    const double depth = kDenoiseDepthDb[static_cast<unsigned>(d)];
    std::printf("  %u Hz %s: steady noise %.1f dB (depth %.0f)\n", rate, lname(d), got, depth);
    CHECK(got <= -(depth - 1.5));
    CHECK(got >= -(depth + 1.0));
  }
}

void bursts_are_kept(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n, len = 10 * rate;
  std::vector<float> in = noise(len, 0.01f, 12);  // -40 dBFS
  const double a = 0.2512;                         // -12 dBFS
  const size_t every = 2 * rate, burst = rate / 4;
  for (size_t t = 0; t < len; ++t)
    if (t % every < burst) in[t] += static_cast<float>(a * std::sin(2 * kPi * 1013.0 * t / rate));
  for (const Denoise d : kLevels) {
    Denoiser dn(plan);
    const std::vector<float> out = run(dn, in, pk(d), 0);
    double worst = 0.0;
    for (size_t b = 6 * rate; b + every <= len; b += every) {
      const size_t mid = b + burst / 2 - rate / 20;
      worst = std::min(worst, db(amp_at(out.data() + mid + N, rate / 10, 1013.0, rate) / a));
    }
    std::printf("  %u Hz %s: 1013 Hz bursts kept at %.2f dB (worst)\n", rate, lname(d), worst);
    CHECK(worst >= -1.5);
  }
}

void steady_tone_is_removed(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t len = 5 * rate;
  std::vector<float> in = noise(len, 0.001f, 13);  // -60 dBFS
  const double a = 0.1;                              // -20 dBFS
  for (size_t t = 0; t < len; ++t) in[t] += static_cast<float>(a * std::sin(2 * kPi * 1013.0 * t / rate));
  for (const Denoise d : kLevels) {
    Denoiser dn(plan);
    const std::vector<float> out = run(dn, in, pk(d), 0);
    const double got = db(amp_at(out.data() + 4 * rate, rate / 2, 1013.0, rate) / a);
    const double depth = kDenoiseDepthDb[static_cast<unsigned>(d)];
    std::printf("  %u Hz %s: steady 1013 Hz tone at %.1f dB after 4 s\n", rate, lname(d), got);
    CHECK(got <= -(depth - 1.5));
  }
}

void a_click_comes_out_exactly_latency_late(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n, len = 6 * rate;
  std::vector<float> in = noise(len, 3.16e-4f, 14);  // -70 dBFS
  const size_t p1 = 3 * rate + 777, p2 = 4 * rate + 1234, change = 4 * rate;
  in[p1] = 0.5f;
  in[p2] = 0.5f;
  auto argmax = [](const std::vector<float>& v, size_t from, size_t to) {
    size_t best = from;
    for (size_t i = from; i < to; ++i)
      if (std::fabs(v[i]) > std::fabs(v[best])) best = i;
    return best;
  };
  for (const Denoise d : kLevels) {
    Denoiser dn(plan);
    std::vector<float> out(len);
    dn.process(in.data(), 1, out.data(), 1, change, pk(d));
    // Right after a level change.
    const Denoise next = d == Denoise::Hard ? Denoise::Soft : Denoise::Hard;
    dn.process(in.data() + change, 1, out.data() + change, 1, len - change, pk(next));
    const size_t g1 = argmax(out, p1, p1 + 2 * N), g2 = argmax(out, p2, p2 + 2 * N);
    std::printf("  %u Hz %s: click at +%zd, after a change +%zd (want +%zu), peak %.3f\n", rate,
                lname(d), g1 - p1, g2 - p2, N, out[g1]);
    CHECK_EQ(g1, p1 + N);
    CHECK_EQ(g2, p2 + N);
  }
}

void switching_is_click_free(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n, len = 9 * rate;
  std::vector<float> in = noise(len, 0.003f, 15);
  for (size_t t = 0; t < len; ++t) in[t] += static_cast<float>(0.5 * std::sin(2 * kPi * 440.0 * t / rate));
  float max_step = 0.0f;
  for (size_t t = 1; t < len; ++t) max_step = std::max(max_step, std::fabs(in[t] - in[t - 1]));
  // Off -> Hard -> Medium -> Off -> Hard -> Off, each at an odd offset inside a chunk.
  const std::pair<size_t, Denoise> sched[] = {
      {0, Denoise::Off}, {rate + 333, Denoise::Hard}, {3 * rate + 71, Denoise::Medium},
      {5 * rate + 999, Denoise::Off}, {6 * rate + 17, Denoise::Hard}, {7 * rate + 555, Denoise::Off}};
  Denoiser dn(plan);
  std::vector<float> out(len);
  // A release is a fade: not idle before its fade is over, idle once it is.
  bool release_fades = true;
  unsigned releases = 0;
  size_t off_at = 0;
  bool releasing = false;
  size_t o = 0;
  const size_t chunk = 400;  // shorter than the fade at both rates
  while (o < len) {
    Denoise lv = Denoise::Off;
    size_t until = len;
    for (size_t s = 0; s < 6; ++s) {
      if (sched[s].first <= o) {
        lv = sched[s].second;
        if (lv == Denoise::Off && sched[s].first == o && !dn.idle()) {
          off_at = o;
          releasing = true;
        }
      } else {
        until = std::min(until, sched[s].first);
        break;
      }
    }
    const size_t m = std::min({chunk - o % chunk, until - o, len - o});
    dn.process(in.data() + o, 1, out.data() + o, 1, m, pk(lv));
    o += m;
    if (releasing && o < off_at + plan->fade) release_fades &= !dn.idle();
    if (releasing && o > off_at + plan->fade) {
      release_fades &= dn.idle();
      releasing = false;
      ++releases;
    }
  }
  CHECK(dn.idle());
  CHECK(release_fades);
  CHECK_EQ(releases, 2u);
  float worst = 0.0f;
  for (size_t t = 1; t < len; ++t) worst = std::max(worst, std::fabs(out[t] - out[t - 1]));
  std::printf("  %u Hz: largest output step %.4f, input %.4f\n", rate, worst, max_step);
  CHECK(worst <= max_step + 0.02f);
  // From the end of the last release on, bit-exact delayed raw.
  const size_t last_off = 7 * rate + 555 + plan->fade;
  bool exact = true;
  for (size_t t = last_off; t < len; ++t) exact &= out[t] == in[t - N];
  CHECK(exact);
}

void silence_sleeps_and_wakes(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n;
  const size_t a = 4 * rate, z = a + rate * 5 / 2, len = z + 2 * rate;
  std::vector<float> in = noise(len, 0.0316f, 16);
  std::fill(in.begin() + a, in.begin() + z, 0.0f);
  for (const Denoise d : kLevels) {
    Denoiser dn(plan);
    std::vector<float> out(len);
    dn.process(in.data(), 1, out.data(), 1, z - 1000, pk(d));
    CHECK(dn.asleep());
    dn.process(in.data() + z - 1000, 1, out.data() + z - 1000, 1, 1000, pk(d));
    CHECK(dn.asleep());
    dn.process(in.data() + z, 1, out.data() + z, 1, len - z, pk(d));
    CHECK(!dn.asleep());
    // Exactly zero from two frames into the silence until the noise comes back (a frame holding
    // its first samples spreads them over the whole frame: up to N - hop before it, on the output).
    bool zero = true;
    for (size_t t = a + 2 * N; t <= z; ++t) zero &= out[t] == 0.0f;
    CHECK(zero);
    const double got = median_ratio_db(in, out, z + rate / 20, z + rate * 3 / 10, rate, N);
    const double depth = kDenoiseDepthDb[static_cast<unsigned>(d)];
    std::printf("  %u Hz %s: after waking %.1f dB\n", rate, lname(d), got);
    CHECK(got <= -(depth - 1.5));
  }
}

// How deep it is in [s0 + 0.25 s, s0 + 0.75 s] after each way in. Noise starts at s0.
void every_entry_path_denoises_quickly(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n;
  const std::vector<float> nz = noise(3 * rate, 0.0316f, 17);
  for (const Denoise d : kLevels) {
    const double depth = kDenoiseDepthDb[static_cast<unsigned>(d)];
    auto judge = [&](const char* how, const std::vector<float>& in, const std::vector<float>& out, size_t s0) {
      const double got = median_ratio_db(in, out, s0 + rate / 4, s0 + rate * 3 / 4, rate, N);
      std::printf("  %u Hz %s, %s: %.1f dB\n", rate, lname(d), how, got);
      CHECK(got <= -(depth - 1.5));
    };
    {  // (i) primed with N zeros (an analog column switched on with no delay in force)
      Denoiser dn(plan);
      std::vector<float> z(N, 0.0f);
      dn.prime(z.data(), N);
      judge("primed with zeros", nz, run(dn, nz, pk(d)), 0);
    }
    {  // (ii) reset, then 1.5 N exact zeros
      Denoiser dn(plan);
      dn.reset();
      std::vector<float> in(N * 3 / 2, 0.0f);
      in.insert(in.end(), nz.begin(), nz.end());
      judge("after zeros", in, run(dn, in, pk(d)), N * 3 / 2);
    }
    {  // (iii) place() after restart_at()
      Denoiser dn(plan);
      dn.restart_at(1000000);
      std::vector<float> out(nz.size()), scratch(1024);
      // Gather the placed spans back into a stream on the input's axis.
      for (size_t o = 0; o < nz.size(); o += 1024) {
        Denoiser::Span sp[3];
        const unsigned k = dn.place(nz.data() + o, 1024, 1000000 + o, pk(d), scratch.data(), sp);
        for (unsigned s = 0; s < k; ++s)
          for (size_t i = 0; i < sp[s].frames; ++i) {
            const size_t at = sp[s].at - 1000000 + i;
            if (at < out.size()) out[at] = sp[s].data[i];
          }
      }
      std::vector<float> shifted(N, 0.0f);  // judge() shifts by N; place() already undid it
      shifted.insert(shifted.end(), out.begin(), out.end());
      judge("placed after a restart", nz, shifted, 0);
    }
    {  // (iv) waking from sleep, the estimate kept
      Denoiser dn(plan);
      std::vector<float> in = nz;
      in.insert(in.end(), 3 * N, 0.0f);
      const size_t s0 = in.size();
      in.insert(in.end(), nz.begin(), nz.end());
      judge("woken", in, run(dn, in, pk(d)), s0);
    }
  }
}

void rescale_follows_a_gain_step(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n, step = 6 * rate, len = step + 3 * rate;
  std::vector<float> in = noise(len, 0.01f, 18);
  for (size_t t = step; t < len; ++t) in[t] *= 3.981f;  // +12 dB
  const double depth = kDenoiseDepthDb[3];
  double with = 0.0, without = 0.0;
  for (const bool rescale : {true, false}) {
    Denoiser dn(plan);
    std::vector<float> out(len);
    dn.process(in.data(), 1, out.data(), 1, step, pk(Denoise::Hard));
    if (rescale) dn.rescale(std::pow(10.0f, 1.2f));
    dn.process(in.data() + step, 1, out.data() + step, 1, len - step, pk(Denoise::Hard));
    // The worst 50 ms window from 0.2 s after the step to 2 s after it.
    double worst = -200.0;
    const size_t w = rate / 20;
    for (size_t s = step + rate / 5; s + w <= step + 2 * rate; s += w)
      worst = std::max(worst, db(rms(out.data() + s + N, w) / rms(in.data() + s, w)));
    (rescale ? with : without) = worst;
  }
  std::printf("  %u Hz: +12 dB step, worst window %.1f dB rescaled, %.1f dB not\n", rate, with, without);
  CHECK(with <= -(depth - 1.5));
  CHECK(without >= with + 3.0);
}

// place()'s spans against a simulated timeline: every index written, and nothing written twice
// with different audio.
void placed_spans_cover_every_position_once(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const int64_t N = plan->n;
  const size_t len = 8 * rate;
  const std::vector<float> in = noise(len, 0.03f, 19);
  const uint64_t base = 1u << 20;
  std::vector<float> tl(len + 4 * N, NAN);  // index base + i -> tl[i]
  std::vector<float> scratch(1500);
  std::vector<int> writes(tl.size(), 0);
  Denoiser dn(plan);
  dn.restart_at(base);
  std::mt19937 rng(3);
  std::uniform_int_distribution<size_t> cd(1, 1500);
  // Toggles by input position, and restarts: forward 5000 at 3 s, back 3000 at 5.5 s.
  auto level_at = [&](size_t s) {
    if (s < rate) return Denoise::Off;
    if (s < 2 * rate) return Denoise::Hard;
    if (s < 2 * rate + rate / 2) return Denoise::Off;
    if (s < 4 * rate) return Denoise::Medium;
    if (s < 6 * rate) return Denoise::Hard;
    return Denoise::Off;
  };
  int64_t shift = 0;  // where input position s is placed: base + s + shift
  bool restarted_fwd = false, restarted_back = false;
  bool raw_ok = true, rewrite_ok = true, below_floor = false, flush_ok = true;
  int64_t floor_at = static_cast<int64_t>(base);
  int64_t gap_from = 0;  // the forward restart skips [gap_from, gap_from + 5000) on purpose
  size_t s = 0;
  while (s < len) {
    if (!restarted_fwd && s >= 3 * rate) {
      restarted_fwd = true;
      const int64_t old_next = static_cast<int64_t>(base) + static_cast<int64_t>(s) + shift;
      shift += 5000;
      gap_from = old_next;
      dn.restart_at(static_cast<uint64_t>(old_next + 5000));
      floor_at = old_next + 5000;
      // The flush must come at old_next - N.
      Denoiser::Span sp[3];
      const size_t m = std::min(cd(rng), len - s);
      const unsigned k = dn.place(in.data() + s, m, static_cast<uint64_t>(old_next + 5000),
                                  pk(level_at(s)), scratch.data(), sp);
      flush_ok &= k >= 1 && static_cast<int64_t>(sp[0].at) == old_next - N &&
                  sp[0].frames == static_cast<size_t>(N);
      for (unsigned j = 0; j < k; ++j)
        for (size_t i = 0; i < sp[j].frames; ++i) {
          const int64_t at = static_cast<int64_t>(sp[j].at) + static_cast<int64_t>(i);
          if (j > 0 && at < floor_at) below_floor = true;
          const size_t ix = static_cast<size_t>(at - static_cast<int64_t>(base));
          tl[ix] = sp[j].data[i];
          ++writes[ix];
        }
      s += m;
      continue;
    }
    if (!restarted_back && s >= 5 * rate + rate / 2) {
      restarted_back = true;
      const int64_t old_next = static_cast<int64_t>(base) + static_cast<int64_t>(s) + shift;
      shift -= 3000;
      dn.restart_at(static_cast<uint64_t>(old_next - 3000));
      floor_at = old_next - 3000;
    }
    const size_t m = std::min(cd(rng), len - s);
    const uint64_t at = static_cast<uint64_t>(static_cast<int64_t>(base) + static_cast<int64_t>(s) + shift);
    Denoiser::Span sp[3];
    const bool was_idle = dn.idle();
    const unsigned k = dn.place(in.data() + s, m, at, pk(level_at(s)), scratch.data(), sp);
    for (unsigned j = 0; j < k; ++j) {
      const bool is_flush = restarted_back && j == 0 && static_cast<int64_t>(sp[j].at) < floor_at &&
                            sp[j].data != scratch.data() && sp[j].data != in.data() + s;
      for (size_t i = 0; i < sp[j].frames; ++i) {
        const int64_t a = static_cast<int64_t>(sp[j].at) + static_cast<int64_t>(i);
        if (!is_flush && a < floor_at) below_floor = true;
        const size_t ix = static_cast<size_t>(a - static_cast<int64_t>(base));
        // Switching on rewrites the last N raw samples with themselves.
        if (was_idle && !dn.idle() && writes[ix] > 0 && a >= floor_at) rewrite_ok &= tl[ix] == sp[j].data[i];
        tl[ix] = sp[j].data[i];
        ++writes[ix];
      }
    }
    if (was_idle && dn.idle()) {
      for (size_t i = 0; i < m; ++i) raw_ok &= tl[at - base + i] == in[s + i];
    }
    s += m;
  }
  // Every index from base up to the last chunk's end - N has been written (the forward restart
  // skips 5000 on purpose).
  const int64_t end = static_cast<int64_t>(base) + static_cast<int64_t>(len) + shift - N;
  const int64_t gap_to = gap_from + 5000;
  size_t holes = 0;
  for (int64_t a = static_cast<int64_t>(base); a < end; ++a) {
    if (a >= gap_from && a < gap_to) continue;
    holes += std::isnan(tl[static_cast<size_t>(a - static_cast<int64_t>(base))]);
  }
  std::printf("  %u Hz: placed, %zu holes\n", rate, holes);
  CHECK_EQ(holes, size_t{0});
  CHECK(raw_ok);
  CHECK(rewrite_ok);
  CHECK(flush_ok);
  CHECK(!below_floor);
}

// After a gap (the device reopened, the engine stopped) a running denoiser's last inputs belong
// long before what the reader has reached: restart_at() without a flush drops them, a pending one
// from an earlier re-anchor too, and nothing lands below the new floor.
void a_fresh_stream_writes_no_flush(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t m = 1000;
  const std::vector<float> in = noise(m, 0.03f, 23);
  std::vector<float> scratch(m);
  Denoiser dn(plan);
  dn.restart_at(1u << 20);
  uint64_t at = 1u << 20;
  Denoiser::Span sp[3];
  for (int i = 0; i < 20; ++i, at += m) dn.place(in.data(), m, at, pk(Denoise::Hard), scratch.data(), sp);
  CHECK(!dn.idle());
  dn.restart_at(at + 7 * rate);   // a re-anchor: its flush is pending...
  const uint64_t fresh = at + 9 * rate;
  dn.restart_at(fresh, false);    // ...and a gap after it drops it
  bool above = true;
  for (int i = 0; i < 3; ++i) {
    const unsigned k = dn.place(in.data(), m, fresh + i * m, pk(Denoise::Hard), scratch.data(), sp);
    for (unsigned j = 0; j < k; ++j) above &= sp[j].at >= fresh;
  }
  CHECK(above);
}

void shared_plan_is_reentrant(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const std::vector<float> in = noise(4 * rate, 0.02f, 20);
  Denoiser ref_dn(plan);
  const std::vector<float> ref = run(ref_dn, in, pk(Denoise::Hard));
  std::vector<float> a, b;
  std::thread ta([&] { Denoiser d(plan); a = run(d, in, pk(Denoise::Hard)); });
  std::thread tb([&] { Denoiser d(plan); b = run(d, in, pk(Denoise::Hard)); });
  ta.join();
  tb.join();
  CHECK(a == ref);
  CHECK(b == ref);
}

void never_allocates(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const std::vector<float> in = noise(3 * rate, 0.02f, 21);
  std::vector<float> out(in.size()), scratch(2048);
  Denoiser dn(plan, 7);
  g_allocs = 0;
  g_armed = true;
  dn.prime(in.data(), plan->n);
  size_t o = 0;
  for (const Denoise d : {Denoise::Hard, Denoise::Soft, Denoise::Off, Denoise::Medium}) {
    dn.process(in.data() + o, 1, out.data() + o, 1, rate / 2, pk(d));
    o += rate / 2;
  }
  dn.rescale(2.0f);
  dn.restart_at(1000000);
  Denoiser::Span sp[3];
  for (size_t s = o; s + 1024 <= in.size(); s += 1024)
    dn.place(in.data() + s, 1024, 1000000 + s, pk(s < o + rate / 4 ? Denoise::Hard : Denoise::Off),
             scratch.data(), sp);
  dn.reset();
  g_armed = false;
  CHECK_EQ(g_allocs.load(), 0L);
}

void music_loss(unsigned rate) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const size_t N = plan->n, len = 6 * rate;
  Generators g;
  g.init(rate);
  std::vector<float> music(len);
  g.render_music(0, len, 0.3f, music.data());
  const std::vector<float> nz = noise(len, 0.00316f, 22);  // -50 dBFS
  for (const bool with_noise : {false, true}) {
    std::vector<float> in = music;
    if (with_noise) for (size_t i = 0; i < len; ++i) in[i] += nz[i];
    else for (float& x : in) if (x == 0.0f) x = 1e-9f;
    for (const Denoise d : kLevels) {
      Denoiser dn(plan);
      const std::vector<float> out = run(dn, in, pk(d));
      const double loss = db(rms(out.data() + 2 * rate + N, 4 * rate - N) / rms(music.data() + 2 * rate, 4 * rate - N));
      std::printf("  %u Hz %s: music%s %.1f dB\n", rate, lname(d), with_noise ? " over -50 dBFS noise" : "", loss);
      CHECK(loss > -10.0);  // only catches a broken stage: measured -0.3 / -0.5 / -0.7 dB
    }
  }
}

}  // namespace

int main() {
  fft_matches_pocketfft();
  plan_matches_mic_radio();
  for (const unsigned rate : kTestRates) {
    std::printf("at %u Hz\n", rate);
    off_is_a_bit_exact_delay(rate);
    steady_noise_drops_by_depth(rate);
    bursts_are_kept(rate);
    steady_tone_is_removed(rate);
    a_click_comes_out_exactly_latency_late(rate);
    switching_is_click_free(rate);
    silence_sleeps_and_wakes(rate);
    every_entry_path_denoises_quickly(rate);
    rescale_follows_a_gain_step(rate);
    placed_spans_cover_every_position_once(rate);
    a_fresh_stream_writes_no_flush(rate);
    shared_plan_is_reentrant(rate);
    never_allocates(rate);
    music_loss(rate);
  }
  for (const unsigned rate : {96000u, 48000u}) {
    const DenoiseBench b = denoise_bench(rate, 2000);
    std::printf("  bench %u Hz: fft %.1f us, ifft %.1f us, frame %.1f us (per-bin %.1f us)\n", rate,
                b.fft_us, b.ifft_us, b.frame_us, b.frame_us - b.fft_us - b.ifft_us);
  }
  return report("test_denoiser");
}
