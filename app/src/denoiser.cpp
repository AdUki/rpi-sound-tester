#include "denoiser.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <random>

#include "util/clock.h"
#include "util/dsp.h"

namespace st {

unsigned denoise_fft_size(unsigned rate) {
  const long up = std::lround(std::log2(std::max(1u, rate) / 48000.0));
  return kDenoiseFftAt48k << std::max(0L, std::min(up, 4L));
}

DenoisePlan::DenoisePlan(unsigned r)
    : rate(r),
      n(denoise_fft_size(r)),
      hop(n / kDenoiseOverlap),
      bins(n / 2 + 1),
      sub_len(static_cast<unsigned>(
          std::max(1L, std::lround(kDenoiseSubWindowS * r / static_cast<double>(n / kDenoiseOverlap))))),
      fade(static_cast<unsigned>(std::max(1L, std::lround(kDenoiseFadeMs * r / 1000.0)))),
      fft(n) {
  const double hop_s = static_cast<double>(hop) / r;
  a_up = static_cast<float>(1.0 - std::exp(-hop_s / kDenoiseTauUpS));
  a_down = static_cast<float>(1.0 - std::exp(-hop_s / kDenoiseTauDownS));
  window.resize(n);
  synth.resize(n);
  // Hann analysis times Hann synthesis at 75 % overlap sums to 1.5; the inverse FFT is n/2 times.
  for (unsigned i = 0; i < n; ++i) {
    const double w = 0.5 - 0.5 * std::cos(2.0 * M_PI * i / n);
    window[i] = static_cast<float>(w);
    synth[i] = static_cast<float>(w / 1.5 * 2.0 / n);
  }
  lo.resize(bins);
  hi.resize(bins);
  inv_width.resize(bins);
  const double bin_hz = static_cast<double>(r) / n;
  const double k0 = kDenoiseSmoothFromHz / bin_hz;
  const double rr = std::pow(2.0, kDenoiseSmoothOctave / 2.0);
  for (unsigned k = 0; k < bins; ++k) {
    // Below 2 kHz only the immediate neighbours; above, the width grows smoothly from there, so
    // there is no step at the boundary.
    const long w = k <= k0 ? 1
                           : std::max(1L, std::lround(k * (rr - 1.0) * std::min(1.0, (k - k0) / k0)));
    const long l = std::max(0L, static_cast<long>(k) - w);
    const long h = std::min(static_cast<long>(bins) - 1, static_cast<long>(k) + w);
    lo[k] = static_cast<uint16_t>(l);
    hi[k] = static_cast<uint16_t>(h);
    inv_width[k] = static_cast<float>(1.0 / static_cast<double>(h - l + 1));
  }
  floor[0] = 1.0f;
  k[0] = 1.0f;
  for (unsigned d = 1; d < 4; ++d) {
    floor[d] = static_cast<float>(std::pow(10.0, -kDenoiseDepthDb[d] / 20.0));
    k[d] = kDenoiseBias * kDenoiseOversub[d];
  }
}

Denoiser::Denoiser(std::shared_ptr<const DenoisePlan> plan, unsigned phase)
    : plan_(std::move(plan)),
      n_(plan_->n),
      hop_(plan_->hop),
      bins_(plan_->bins),
      phase_(phase % plan_->hop) {
  step_ = 1.0f / static_cast<float>(plan_->fade);
  hist_.assign(n_, 0.0f);
  frame_in_.assign(n_, 0.0f);
  ola_.assign(n_, 0.0f);
  outq_.assign(hop_, 0.0f);
  tbuf_.assign(n_, 0.0f);
  re_.assign(bins_, 0.0f);
  im_.assign(bins_, 0.0f);
  psd_.assign(bins_, 0.0f);
  cur_min_.assign(bins_, FLT_MAX);
  sub_mins_.assign(static_cast<size_t>(kDenoiseSubWindows) * bins_, FLT_MAX);
  sub_min_all_.assign(bins_, FLT_MAX);
  prev_clean_.assign(bins_, 0.0f);
  gain_.assign(bins_, 1.0f);
  gain_t_.assign(bins_, 1.0f);
  cum_.assign(bins_ + 1, 0.0);
  tail_.assign(n_, 0.0f);
  flush_.assign(n_, 0.0f);
  reset();
}

void Denoiser::fresh_estimate() {
  std::fill(psd_.begin(), psd_.end(), 0.0f);
  std::fill(cur_min_.begin(), cur_min_.end(), FLT_MAX);
  std::fill(sub_mins_.begin(), sub_mins_.end(), FLT_MAX);
  std::fill(sub_min_all_.begin(), sub_min_all_.end(), FLT_MAX);
  std::fill(prev_clean_.begin(), prev_clean_.end(), 0.0f);
  std::fill(gain_t_.begin(), gain_t_.end(), 1.0f);
  sub_pos_ = sub_count_ = valid_frames_ = 0;
  seeded_ = false;
}

void Denoiser::reset() {
  running_ = false;
  wet_ = 0.0f;
  hold_ = 0;
  std::fill(hist_.begin(), hist_.end(), 0.0f);
  hpos_ = 0;
  std::fill(frame_in_.begin(), frame_in_.end(), 0.0f);
  std::fill(ola_.begin(), ola_.end(), 0.0f);
  std::fill(outq_.begin(), outq_.end(), 0.0f);
  fill_ = phase_;
  fresh_estimate();
  // The history is all zeros: as if a long gap had just ended.
  zero_run_ = n_;
  clean_ = 0;
  asleep_ = false;
}

void Denoiser::prime(const float* in, size_t frames, uint64_t at) {
  reset();
  fill_ = static_cast<unsigned>((at + phase_) % hop_);
  frames = std::min<size_t>(frames, n_);
  zero_run_ = n_ - static_cast<unsigned>(frames);
  clean_ = 0;
  const unsigned mask = n_ - 1;
  for (size_t i = 0; i < frames; ++i) {
    const float x = in[i];
    hist_[hpos_] = x;
    hpos_ = (hpos_ + 1) & mask;
    if (x == 0.0f) {
      zero_run_ = std::min(zero_run_ + 1, 2 * n_);
      clean_ = zero_run_ >= kDenoiseGapFrames ? 0 : std::min(clean_ + 1, n_);
    } else {
      zero_run_ = 0;
      clean_ = std::min(clean_ + 1, n_);
    }
  }
}

void Denoiser::history(float* dst) const {
  std::memcpy(dst, hist_.data() + hpos_, (n_ - hpos_) * sizeof(float));
  std::memcpy(dst + (n_ - hpos_), hist_.data(), hpos_ * sizeof(float));
}

void Denoiser::start() {
  running_ = true;
  wet_ = 0.0f;
  hold_ = n_;  // the overlap-add is whole once a frame's length has gone through it
  fresh_estimate();
  // fill_ is where reset() or prime() put it (or a release left it). The frame being gathered
  // starts with the newest history in it, so the first one is whole.
  const unsigned have = n_ - hop_ + fill_;
  history(tbuf_.data());
  std::memcpy(frame_in_.data(), tbuf_.data() + (n_ - have), have * sizeof(float));
  std::fill(frame_in_.begin() + have, frame_in_.end(), 0.0f);
  std::fill(ola_.begin(), ola_.end(), 0.0f);
  std::fill(outq_.begin(), outq_.end(), 0.0f);
  asleep_ = false;
}

void Denoiser::rescale(float power_ratio) {
  const float r = std::clamp(power_ratio, 1e-6f, 1e6f);
  if (r == 1.0f) return;
  for (unsigned k = 0; k < bins_; ++k) {
    psd_[k] *= r;
    prev_clean_[k] *= r;
    if (cur_min_[k] < FLT_MAX) cur_min_[k] *= r;
    if (sub_min_all_[k] < FLT_MAX) sub_min_all_[k] *= r;
  }
  for (float& m : sub_mins_)
    if (m < FLT_MAX) m *= r;
}

void Denoiser::frame() {
  const DenoisePlan& p = *plan_;
  const unsigned B = bins_;
  float* __restrict re = re_.data();
  float* __restrict im = im_.data();
  float* __restrict psd = psd_.data();
  float* __restrict cur_min = cur_min_.data();
  bool first_gain = false;

  {
    const float* __restrict w = p.window.data();
    const float* __restrict x = frame_in_.data();
    float* __restrict t = tbuf_.data();
    for (unsigned i = 0; i < n_; ++i) t[i] = x[i] * w[i];
  }
  p.fft.forward(tbuf_.data(), re, im);

  // Only a frame whose every sample was captured (no run of exact zeros in it: a hole, a cold
  // start) feeds the estimate, or a gap would read as a noise floor of nothing.
  if (clean_ >= n_) {
    if (valid_frames_ <= kDenoiseWarmFrames) ++valid_frames_;
    if (valid_frames_ == 1) {
      for (unsigned k = 0; k < B; ++k) psd[k] = std::max(re[k] * re[k] + im[k] * im[k], kDenoisePowerMin);
    } else {
      for (unsigned k = 0; k < B; ++k) {
        const float pw = re[k] * re[k] + im[k] * im[k];
        psd[k] = std::max(kDenoisePsdAlpha * psd[k] + (1.0f - kDenoisePsdAlpha) * pw, kDenoisePowerMin);
      }
    }
    // The first few only seed the smoothed power: the minimum of a barely smoothed start would sit
    // far below the noise's mean.
    if (valid_frames_ > kDenoiseWarmFrames) {
      for (unsigned k = 0; k < B; ++k) cur_min[k] = std::min(cur_min[k], psd[k]);
      first_gain = !seeded_;
      seeded_ = true;
      if (++sub_count_ == p.sub_len) {
        std::memcpy(sub_mins_.data() + static_cast<size_t>(sub_pos_) * B, cur_min, B * sizeof(float));
        sub_pos_ = (sub_pos_ + 1) % kDenoiseSubWindows;
        float* __restrict all = sub_min_all_.data();
        std::memcpy(all, sub_mins_.data(), B * sizeof(float));
        for (unsigned u = 1; u < kDenoiseSubWindows; ++u) {
          const float* __restrict s = sub_mins_.data() + static_cast<size_t>(u) * B;
          for (unsigned k = 0; k < B; ++k) all[k] = std::min(all[k], s[k]);
        }
        std::fill(cur_min_.begin(), cur_min_.end(), FLT_MAX);
        sub_count_ = 0;
      }
    }
  }

  if (seeded_) {
    float* __restrict gain = gain_.data();
    float* __restrict prev = prev_clean_.data();
    const float* __restrict all = sub_min_all_.data();
    const float kk = k_, fl = floor_g_;
    for (unsigned k = 0; k < B; ++k) {
      const float pw = re[k] * re[k] + im[k] * im[k];
      // The minimum of a noise-only bin sits well below its mean; BIAS puts the estimate back on
      // the mean, oversub counts it that many times over.
      const float m = std::min(cur_min[k], all[k]);
      const float inv = 1.0f / std::max(m * kk, kDenoiseNoiseMin);
      const float post = pw * inv;
      const float prior =
          kDenoisePriorKeep * prev[k] * inv + (1.0f - kDenoisePriorKeep) * std::max(post - 1.0f, 0.0f);
      const float g = std::max(prior / (1.0f + prior), fl);
      gain[k] = g;
      prev[k] = std::max(g * g * pw, kDenoisePowerMin);
    }
    // Across frequency: a lone bin opening among closed ones is a short sine burst, heard as a
    // tick.
    double* cum = cum_.data();
    cum[0] = 0.0;
    for (unsigned k = 0; k < B; ++k) cum[k + 1] = cum[k] + gain[k];
    const uint16_t* lo = p.lo.data();
    const uint16_t* hi = p.hi.data();
    const float* iw = p.inv_width.data();
    for (unsigned k = 0; k < B; ++k)
      gain[k] = static_cast<float>((cum[hi[k] + 1] - cum[lo[k]]) * iw[k]);
    // And across time: opens fast (keeps attacks), closes slowly (no cracks). The first estimate
    // starts there rather than closing from 1 over ~0.4 s (mic-radio's start, which at Hard took
    // ~0.5 s to reach its depth): the overlap-add still fades it in over a frame.
    float* __restrict gt = gain_t_.data();
    const float up = p.a_up, down = p.a_down;
    if (first_gain) {
      std::memcpy(gt, gain, B * sizeof(float));
    } else {
      for (unsigned k = 0; k < B; ++k) {
        const float g = gain[k], t = gt[k];
        gt[k] = t + (g > t ? up : down) * (g - t);
      }
    }
    for (unsigned k = 0; k < B; ++k) {
      re[k] *= gt[k];
      im[k] *= gt[k];
    }
  }

  p.fft.inverse(re, im, tbuf_.data());
  {
    const float* __restrict s = p.synth.data();
    const float* __restrict t = tbuf_.data();
    float* __restrict o = ola_.data();
    for (unsigned i = 0; i < n_; ++i) o[i] += t[i] * s[i];
  }
  std::memcpy(outq_.data(), ola_.data(), hop_ * sizeof(float));
  std::memmove(ola_.data(), ola_.data() + hop_, (n_ - hop_) * sizeof(float));
  std::fill(ola_.begin() + (n_ - hop_), ola_.end(), 0.0f);
  std::memmove(frame_in_.data(), frame_in_.data() + hop_, (n_ - hop_) * sizeof(float));
}

void Denoiser::process(const float* in, size_t in_stride, float* out, size_t out_stride,
                       size_t frames, uint8_t packed) {
  const Denoise level = denoise_level(packed);
  const bool target = level != Denoise::Off;
  if (target) {
    if (!running_) start();
    k_ = plan_->k[static_cast<unsigned>(level)];
    floor_g_ = plan_->floor[static_cast<unsigned>(level)];
  }
  const unsigned mask = n_ - 1;
  const unsigned sleep_after = 2 * n_;
  for (size_t i = 0; i < frames; ++i) {
    const float x = in[i * in_stride];
    const float raw_d = hist_[hpos_];
    hist_[hpos_] = x;
    hpos_ = (hpos_ + 1) & mask;
    if (x == 0.0f) {
      zero_run_ = std::min(zero_run_ + 1, sleep_after);
      clean_ = zero_run_ >= kDenoiseGapFrames ? 0 : std::min(clean_ + 1, n_);
    } else {
      zero_run_ = 0;
      clean_ = std::min(clean_ + 1, n_);
    }
    if (!running_) {
      out[i * out_stride] = raw_d;
      continue;
    }
    if (asleep_) {
      if (x != 0.0f) asleep_ = false;
    } else if (zero_run_ >= sleep_after) {
      // Silence for two frames: everything in flight is zero. Skip the frames until it ends; the
      // estimate is kept.
      asleep_ = true;
      std::fill(frame_in_.begin(), frame_in_.end(), 0.0f);
      std::fill(ola_.begin(), ola_.end(), 0.0f);
      std::fill(outq_.begin(), outq_.end(), 0.0f);
    }
    frame_in_[n_ - hop_ + fill_] = x;
    const float w = outq_[fill_];
    if (++fill_ == hop_) {
      fill_ = 0;
      if (!asleep_) frame();
    }
    if (hold_) {
      --hold_;
      out[i * out_stride] = raw_d;
      continue;
    }
    wet_ = target ? std::min(1.0f, wet_ + step_) : std::max(0.0f, wet_ - step_);
    float y = wet_ >= 1.0f ? w : raw_d + wet_ * (w - raw_d);
    if (wet_ <= 0.0f && !target) {
      running_ = false;  // idle: bit-exact delayed raw from here
      y = raw_d;
    }
    out[i * out_stride] = clampf(y, -1.0f, 1.0f);
  }
}

bool Denoiser::clip(int64_t at, const float* data, size_t frames, Span* s) const {
  const int64_t fl = static_cast<int64_t>(floor_);
  if (at + static_cast<int64_t>(frames) <= fl) return false;
  if (at < fl) {
    const size_t cut = static_cast<size_t>(fl - at);
    data += cut;
    frames -= cut;
    at = fl;
  }
  if (frames == 0) return false;
  *s = Span{static_cast<uint64_t>(at), data, frames};
  return true;
}

unsigned Denoiser::place(const float* in, size_t frames, uint64_t at, uint8_t packed,
                         float* scratch, Span out[3]) {
  unsigned k = 0;
  if (flush_pending_) {
    out[k++] = Span{flush_at_, flush_.data(), flush_len_};
    flush_pending_ = false;
  }
  const bool was = running_;
  process(in, 1, scratch, 1, frames, packed);
  const int64_t l = n_;
  if (!was && !running_) {
    if (clip(static_cast<int64_t>(at), in, frames, &out[k])) ++k;
  } else {
    if (clip(static_cast<int64_t>(at) - l, scratch, frames, &out[k])) ++k;
    if (!running_) {
      // Fell idle in this chunk: from the next one the raw input goes straight to its index, so
      // the last latency() inputs, which the output has not reached yet, go now.
      history(tail_.data());
      if (clip(static_cast<int64_t>(at + frames) - l, tail_.data(), n_, &out[k])) ++k;
    }
  }
  next_ = at + frames;
  return k;
}

void Denoiser::restart_at(uint64_t at, bool flush) {
  if (!flush) flush_pending_ = false;
  if (running_ && flush) {
    history(flush_.data());
    Span s{};
    if (clip(static_cast<int64_t>(next_) - static_cast<int64_t>(n_), flush_.data(), n_, &s)) {
      // clip() may have cut the front: keep the span's own data, moved to the start of flush_.
      if (s.data != flush_.data()) std::memmove(flush_.data(), s.data, s.frames * sizeof(float));
      flush_at_ = s.at;
      flush_len_ = s.frames;
      flush_pending_ = true;
    }
  }
  reset();
  floor_ = next_ = at;
}

const char* denoise_refusal(const Control& ctl, unsigned ch, Denoise d) {
  static const std::string net = "a network input is digital: it has no mains hum or room noise to remove";
  static const std::string adc = "at most " + std::to_string(kDenoiseAdcMax) +
                                 " analog inputs can be denoised at once";
  static const std::string all = "at most " + std::to_string(kDenoiseMaxColumns) +
                                 " inputs can be denoised at once";
  const ChannelLayout& lay = channels();
  if (d == Denoise::Off) return nullptr;
  if (lay.is_net(ch)) return net.c_str();
  unsigned local_on = 0, all_on = 0;
  for (unsigned c = 0; c < lay.total() && c < kMaxInputs; ++c) {
    if (c == ch) continue;
    if (denoise_level(ctl.inputs[c].denoise.load(std::memory_order_relaxed)) == Denoise::Off) continue;
    ++all_on;
    if (c < lay.local) ++local_on;
  }
  if (ch < lay.local && local_on >= kDenoiseAdcMax) return adc.c_str();
  if (all_on >= kDenoiseMaxColumns) return all.c_str();
  return nullptr;
}

DenoiseBench denoise_bench(unsigned rate, unsigned hops) {
  auto plan = std::make_shared<const DenoisePlan>(rate);
  const unsigned n = plan->n, hop = plan->hop;
  hops = std::max(hops, 2u);  // the seeding below cycles through all but the last hop of the input
  std::mt19937 rng(1);
  std::normal_distribution<float> nd(0.0f, 0.03f);
  std::vector<float> in(static_cast<size_t>(hops) * hop), out(in.size());
  for (float& v : in) v = nd(rng);
  Denoiser dn(plan);
  const uint8_t hard = pack_denoise(Denoise::Hard, 50);
  // Seed it: three seconds of the same noise.
  for (unsigned s = 0; s < 3 * rate; s += hop) dn.process(in.data() + s % (in.size() - hop), 1, out.data(), 1, hop, hard);

  std::vector<float> x(n), re(n / 2 + 1), im(n / 2 + 1), re0, im0, y(n);
  for (unsigned i = 0; i < n; ++i) x[i] = in[i % in.size()];
  DenoiseBench b{};
  uint64_t t0 = mono_ns();
  for (unsigned r = 0; r < hops; ++r) plan->fft.forward(x.data(), re.data(), im.data());
  b.fft_us = (mono_ns() - t0) / 1000.0 / hops;
  re0 = re;
  im0 = im;
  t0 = mono_ns();
  for (unsigned r = 0; r < hops; ++r) {
    // inverse() clobbers its bins: start each from the same spectrum (two short copies).
    std::copy(re0.begin(), re0.end(), re.begin());
    std::copy(im0.begin(), im0.end(), im.begin());
    plan->fft.inverse(re.data(), im.data(), y.data());
  }
  b.ifft_us = (mono_ns() - t0) / 1000.0 / hops;
  t0 = mono_ns();
  dn.process(in.data(), 1, out.data(), 1, in.size(), hard);
  b.frame_us = (mono_ns() - t0) / 1000.0 / hops;
  return b;
}

}  // namespace st
