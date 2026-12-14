#include "engine_core.h"

#include "net_audio.h"

#include <algorithm>
#include <cmath>

#include "channel_layout.h"
#include "sink_layout.h"
#include "output_route.h"
#include "util/dsp.h"
#include "util/log.h"

namespace st {

namespace {

// A sink slot, as the audio thread sees it for one block.
struct SinkFeed {
  RingBuffer* ring;           // null until main() wires it in
  const SinkLayoutInfo* lay;  // puts each channel in its PCM slot
  unsigned speakers;          // how many are rendered: none while the sink is off
};

SinkFeed sink_feed(const std::atomic<RingBuffer*>& ring, const SinkControl& sc) {
  // Acquire: the ring was built on another thread, perhaps while this one was running.
  RingBuffer* const r = ring.load(std::memory_order_acquire);
  const SinkLayoutInfo& lay = sink_layout_info(sink_layout(sc));
  const bool on = r && sc.enabled.load(std::memory_order_relaxed);
  return {r, &lay, on ? lay.speakers : 0u};
}

// A sink's channels, rendered at the same n by the same code as the engine card's outputs, each
// into its layout's PCM slot of a kMaxSinkWidth-wide block, then handed to the sink's thread.
// Written at n whether or not anything is playing them, so the handoff ring's counter is the capture
// ring's from the first block the slot is wired in; that write is a memcpy and an atomic store.
// Slots no channel of the layout uses stay silent.
void feed_sink(const SinkFeed& f, const OutputControl* outs, uint64_t n, size_t frames,
               const float* in_all, unsigned in_stride, const float* const* gens,
               const Generators& gen, uint64_t identify_frames, float* block) {
  if (!f.ring) return;
  if (f.speakers < kMaxSinkWidth) std::fill(block, block + frames * kMaxSinkWidth, 0.0f);
  for (unsigned s = 0; s < f.speakers; ++s) {
    route_output<kMaxSinkWidth>(outs[s], n, frames, in_all, in_stride, gens, gen,
                                identify_frames, block + f.lay->slot[s]);
  }
  f.ring->write_at(n, block, frames);
}

}  // namespace

EngineCore::EngineCore(Control& ctl, RingBuffer& ring, Clock& clock, unsigned rate,
                       std::atomic<uint32_t>& generation,
                       std::atomic<uint64_t>& generation_at)
    : ctl_(ctl),
      ring_(ring),
      clock_(clock),
      rate_(rate),
      generation_(generation),
      generation_at_(generation_at),
      device_delay_(static_cast<unsigned>(1ull * kDeviceInputDelayMs * rate / 1000) +
                    denoise_fft_size(rate)),
      dn_plan_(std::make_shared<const DenoisePlan>(rate)) {}

void EngineCore::set_input_timeline(unsigned column, NetTimeline* timeline) {
  if (column < kMaxInputs) input_timelines_[column].store(timeline, std::memory_order_release);
}

bool EngineCore::set_sink_ring(unsigned slot, RingBuffer* ring) {
  if (slot >= kMaxSinks) return false;
  // No ring is always taken: the slot is simply not wired in.
  const bool ok = !ring || ring->channels() == kMaxSinkWidth;
  if (!ok) {
    LOG_ERROR("sink {}: its handoff ring is {} channels wide, but the engine renders it {} wide — "
              "the sink gets no audio",
              slot, ring->channels(), kMaxSinkWidth);
  }
  // Release: what the ring's constructor wrote is visible to the audio thread that loads it.
  sink_rings_[slot].store(ok ? ring : nullptr, std::memory_order_release);
  return ok;
}

void EngineCore::size_buffers(unsigned period, unsigned output_latency) {
  // The driver may have renegotiated the period, so size the DSP buffers only once it has
  // agreed to something.
  const unsigned total = channels().total();
  in_.assign(static_cast<size_t>(period) * total, 0.0f);
  ring_block_.assign(static_cast<size_t>(period) * total, 0.0f);

  // Sized for the maximum delay plus a block of slack, rounded up to a power of two so the
  // circular index is a mask rather than a modulo in a per-sample loop.
  {
    cap_delay_len_ = next_pow2(static_cast<size_t>(kNetDelayMaxMs / 1000.0 * rate_) + period + 16);
    cap_delay_mask_ = cap_delay_len_ - 1;
    cap_delay_pos_ = 0;
    cap_delay_frames_ = 0;
    cap_delay_.assign(cap_delay_len_ * std::max(channels().local, 1u), 0.0f);
  }
  out8_.assign(static_cast<size_t>(period) * kOutputs, 0.0f);
  sink_block_.assign(static_cast<size_t>(period) * kMaxSinkWidth, 0.0f);
  gen_sine_.assign(period, 0.0f);
  gen_noise_.assign(period, 0.0f);
  gen_ping_.assign(period, 0.0f);
  gen_music_.assign(period, 0.0f);
  gen_.init(rate_);
  output_latency_ = output_latency;
  gen_ahead_ = 0;
  gen_ahead_max_ = static_cast<unsigned>(kGenAheadMaxS * rate_);
  {
    // Ahead up to gen_ahead_max_, behind up to output_latency_ (a sink faster than the card), and
    // the block being rendered.
    gen_hist_len_ = next_pow2(static_cast<size_t>(gen_ahead_max_) + output_latency + 2 * period);
    gen_hist_.assign(4 * gen_hist_len_, 0.0f);
  }
  gen_view_.assign(4 * static_cast<size_t>(period), 0.0f);
  hum_max_ = static_cast<unsigned>(std::lround(rate_ / 50.0));
  hum_lines_.assign(static_cast<size_t>(kMaxInputs) * 2 * hum_max_, 0.0f);
  hum_.fill(HumState{});
  identify_frames_ = static_cast<uint64_t>(kIdentifySeconds * rate_);
  {
    const unsigned local = channels().local;
    adc_dn_.clear();
    adc_dn_.reserve(local);
    for (unsigned c = 0; c < local; ++c)
      adc_dn_.emplace_back(dn_plan_, (c * dn_plan_->hop) / std::max(local, 1u));
    dn_in_.assign(period, 0.0f);
    dn_prime_.assign(dn_plan_->latency(), 0.0f);
    dn_gain_.fill(1.0f);
    dn_due_.fill(1.0f);
    dn_steps_.assign(static_cast<size_t>(local) * kDnSteps, DnStep{0, 1.0f});
    dn_step_first_.fill(0);
    dn_step_count_.fill(0);
    // What is waiting spans less than the line (the delay is clamped below its length), so steps
    // this far apart leave room for the next one.
    dn_step_merge_ = std::max<uint64_t>(1, cap_delay_len_ / (kDnSteps - 2));
  }
}

void EngineCore::hum_filter(unsigned c, float* col, size_t stride, size_t frames) {
  HumState& h = hum_[c];
  const uint8_t d = ctl_.inputs[c].denoise.load(std::memory_order_relaxed);
  if (denoise_level(d) == Denoise::Off || hum_max_ == 0) {
    h.period = 0;
    return;
  }
  // 96000, 48000 and 44100 all hold a whole number of 50 and 60 Hz periods.
  const unsigned period = std::min(
      hum_max_, static_cast<unsigned>(std::lround(rate_ / static_cast<double>(denoise_mains_hz(d)))));
  float* const xh = hum_lines_.data() + static_cast<size_t>(c) * 2 * hum_max_;
  float* const yh = xh + hum_max_;
  if (h.period != period) {  // just switched on, or to the other mains: start from silence
    if (!h.idle) std::fill(xh, xh + 2 * static_cast<size_t>(hum_max_), 0.0f);
    h = HumState{period, 0, true};
  }
  // y[n] = x[n] - x[n - N] + g y[n - N]
  unsigned pos = h.pos;
  bool any = false;
  for (size_t i = 0; i < frames; ++i) {
    float& s = col[i * stride];
    const float x = s;
    const float y = x - xh[pos] + kHumCombPole * yh[pos];
    xh[pos] = x;
    yh[pos] = y;
    s = y;
    any |= x != 0.0f;
    if (++pos == period) pos = 0;
  }
  h.pos = pos;
  // A column gone silent (a device unplugged) would ring its last echoes down into denormals over
  // a minute or so: once a whole block is zero, drop them. Its output is that silence anyway.
  if (any) {
    h.idle = false;
  } else if (!h.idle) {
    std::fill(xh, xh + 2 * static_cast<size_t>(hum_max_), 0.0f);
    h.idle = true;
  }
}

void EngineCore::note_capture_lag(uint32_t frames) {
  if (frames == 0) return;
  // The wake-up jitter moves a single reading by a fraction of a period; a sender wants the mean.
  capture_lag_avg_ = capture_lag_avg_ == 0.0 ? frames : capture_lag_avg_ + (frames - capture_lag_avg_) / 64.0;
  ctl_.capture_lag.store(static_cast<uint32_t>(capture_lag_avg_ + 0.5), std::memory_order_relaxed);
}

void EngineCore::process_block(uint64_t n, size_t frames, float* in_all, float* out8) {
  // Publish where the sample counter is right now, so a network client can aim a packet at an
  // absolute index. This is the only place the card's clock is tied to CLOCK_MONOTONIC (clock_,
  // which is that everywhere but in a test), and it is deliberately the same n that generators
  // render at.
  //
  // n corresponds to audio the card captured a moment before this call, so the anchor carries a
  // small systematic offset (a period plus the driver's own buffering). It is constant, so it
  // shifts network audio uniformly rather than smearing it — loopback_offset_samples is the
  // existing knob for taking it out.
  ctl_.anchor.publish(n, clock_.now_ns());

  const ChannelLayout& lay = channels();
  const unsigned total = lay.total();
  NetTimeline* dev_tl[kMaxInputs] = {};
  bool any_device = false;
  for (unsigned c = lay.device_base(); c < total; ++c) {
    dev_tl[c] = input_timelines_[c].load(std::memory_order_acquire);
    any_device |= dev_tl[c] != nullptr;
  }
  // Each ADC column's Denoise, once for the block. One still fading out counts as running: the
  // delay it needs is held until it is idle.
  uint8_t dz[kMaxInputs] = {};
  bool adc_dn = false;
  for (unsigned c = 0; c < lay.local && c < adc_dn_.size(); ++c) {
    dz[c] = ctl_.inputs[c].denoise.load(std::memory_order_relaxed);
    adc_dn |= denoise_level(dz[c]) != Denoise::Off || !adc_dn_[c].idle();
  }
  const unsigned delay = sync_capture_delay(any_device, adc_dn);

  // Outputs are routed from the live block, so a passthrough keeps its near-zero latency; the
  // ring gets the delayed one, so every channel in it shares a single axis. With no delay the
  // two are literally the same buffer and the whole mechanism disappears.
  float* ring_block = delay == 0 ? in_all : ring_block_.data();

  if (NetAudioServer* net = net_.load(std::memory_order_relaxed)) {
    net->read_block(n, frames, delay, in_all, ring_block);
  } else {
    for (unsigned c = lay.net_base(); c < lay.device_base(); ++c) {
      for (size_t i = 0; i < frames; ++i) in_all[i * total + c] = 0.0f;
      if (ring_block != in_all)
        for (size_t i = 0; i < frames; ++i) ring_block[i * total + c] = 0.0f;
    }
  }

  // A device input's frames are placed where they were captured, so they are read a capture delay
  // behind, where every other column of the ring block is. Routed from that same place: a device
  // input has no live audio to pass through undelayed.
  for (unsigned c = lay.device_base(); c < total; ++c) {
    if (dev_tl[c] && n >= delay) {
      dev_tl[c]->read(n - delay, frames, ring_block + c, total, true);
    } else {
      for (size_t i = 0; i < frames; ++i) ring_block[i * total + c] = 0.0f;
    }
    hum_filter(c, ring_block + c, total, frames);
    if (ring_block != in_all)
      for (size_t i = 0; i < frames; ++i) in_all[i * total + c] = ring_block[i * total + c];
  }

  // Input gain lands here, upstream of the ring, so there is one version of the truth: meters,
  // spectrum, THD+N, the scope, listen streams, cross-correlation and anything routed to an
  // output all see the amplified signal. Gaining further downstream (say, only in the listen
  // path) would make the number on the meter disagree with what the operator hears.
  //
  // Clamped to full scale on the way in, because every consumer of the ring assumes |x| <= 1:
  // the envelope columns and the listen stream both convert to int16, and letting a sample past
  // 0 dBFS through would wrap into loud garbage. Clamping instead flat-tops the waveform on the
  // scope and pins the peak meter at 0.0 dBFS.
  //
  // A sender that declared its stream un-mixable is left at unity: no slider, here or in
  // alsamixer, may touch a reference stimulus.
  // Denoise on an ADC channel, Soft and up: the comb here, on the live block (zero latency), which
  // the outputs are routed from and the capture delay line carries into the ring; the spectral
  // stage in denoise_adc(), on the capture axis only. (Device columns were filtered above, as they
  // were read; network channels have no mains to hum.)
  for (unsigned c = 0; c < lay.local; ++c) hum_filter(c, in_all + c, total, frames);

  auto input_gain = [this](unsigned c) {
    const InputControl& in = ctl_.inputs[c];
    if (in.bypass.load(std::memory_order_relaxed)) return 1.0f;
    return in.mute.load(std::memory_order_relaxed)
               ? 0.0f
               : db_to_lin(in.gain_db.load(std::memory_order_relaxed));
  };

  for (unsigned c = 0; c < total; ++c) {
    const float g = input_gain(c);
    if (c < adc_dn_.size()) {
      note_adc_level(c, g, n);
      dn_due_[c] = take_adc_steps(c, n, frames);
    }
    if (g == 1.0f) continue;  // unity: the common case, and bit-exact — do not touch the samples
    for (size_t i = 0; i < frames; ++i) {
      in_all[i * total + c] = clampf(g * in_all[i * total + c], -1.0f, 1.0f);
    }
  }

  if (delay != 0) {
    // Local audio reaches the ring through the delay line; the network channels reach it from the
    // trailing timeline read, which has not been through the gain loop above, so it gets the same
    // treatment here rather than a second version of the truth.
    apply_capture_delay(frames, in_all, ring_block);
    if (adc_dn) denoise_adc(frames, dz, ring_block);
    for (unsigned c = lay.net_base(); c < total; ++c) {
      const float g = input_gain(c);
      if (g == 1.0f) continue;
      for (size_t i = 0; i < frames; ++i)
        ring_block[i * total + c] = clampf(g * ring_block[i * total + c], -1.0f, 1.0f);
    }
  }

  ring_.write(ring_block, frames);

  SinkFeed sinks[kMaxSinks];
  for (unsigned s = 0; s < kMaxSinks; ++s) sinks[s] = sink_feed(sink_rings_[s], ctl_.sinks[s]);

  // Every output sounds together: the sinks are fed the generators early by whatever latency they
  // hold beyond the engine card's (see gen_hist_). A closed sink (latency 0) or one switched off
  // plays nothing, and needs nothing.
  int64_t sink_ahead[kMaxSinks] = {};
  unsigned ahead = 0;
  for (unsigned s = 0; s < kMaxSinks; ++s) {
    if (!sinks[s].ring || sinks[s].speakers == 0) continue;
    const uint32_t l = ctl_.sinks[s].latency_frames.load(std::memory_order_relaxed);
    if (l == 0) continue;
    const int64_t held = static_cast<int64_t>(l) +
                         ctl_.sinks[s].sync_delay_frames.load(std::memory_order_relaxed);
    sink_ahead[s] = std::clamp<int64_t>(held - output_latency_,
                                        -static_cast<int64_t>(output_latency_), gen_ahead_max_);
    ahead = std::max<unsigned>(ahead, static_cast<unsigned>(std::max<int64_t>(0, sink_ahead[s])));
  }
  if (ahead > gen_ahead_) {
    // Further ahead now: the indices between the old horizon and the new one were never rendered.
    // Silence them, rather than play whatever a lap of the history left there.
    for (uint64_t t = n + gen_ahead_; t < n + ahead; ++t)
      for (size_t b = 0; b < 4; ++b) gen_hist_[b * gen_hist_len_ + (t & (gen_hist_len_ - 1))] = 0.0f;
  }
  // Nearer: the generators render indices again that they already did. The tone carries on, a
  // ping already scheduled comes that much later.
  gen_ahead_ = ahead;

  // A ping is logged where it will APPEAR in the ring: the engine card plays the index it was
  // rendered for output_latency_ after it is written (a loopback of it reads 0 from its marker),
  // and capture is held back by cap_delay_frames_ on top, or the scope's ping markers and
  // genie/sync would both aim a full second wide of the arrival the moment a network channel is
  // in use. Every sink plays it then too.
  //
  // The melody is rendered only while something plays it. It is a pure function of n, so the
  // blocks it skips cost it nothing: it picks up at the right place in the tune on its own.
  bool want_music = false;
  for (unsigned o = 0; o < lay.outputs; ++o) want_music |= routes_gen(ctl_.outputs[o], GenId::Music);
  for (unsigned s = 0; s < kMaxSinks; ++s)
    for (unsigned c = 0; c < sinks[s].speakers; ++c)
      want_music |= routes_gen(ctl_.sinks[s].outputs[c], GenId::Music);
  if (!want_music) std::fill(gen_music_.begin(), gen_music_.begin() + frames, 0.0f);
  const uint64_t rendered_at = n + gen_ahead_;
  gen_.render(rendered_at, frames, ctl_, gen_sine_.data(), gen_noise_.data(), gen_ping_.data(),
              want_music ? gen_music_.data() : nullptr, ctl_.ping_log,
              uint64_t{cap_delay_frames_} + output_latency_);
  {
    const float* bus[4] = {gen_sine_.data(), gen_noise_.data(), gen_ping_.data(), gen_music_.data()};
    const size_t mask = gen_hist_len_ - 1;
    for (size_t b = 0; b < 4; ++b) {
      float* h = gen_hist_.data() + b * gen_hist_len_;
      for (size_t i = 0; i < frames; ++i) h[(rendered_at + i) & mask] = bus[b][i];
    }
  }

  const float* gens[static_cast<size_t>(GenId::Count)];
  gen_view(n, rendered_at, frames, gens);
  // A board with no engine card has no outputs of its own; out8 stays silent.
  for (unsigned o = 0; o < lay.outputs; ++o) {
    route_output<kOutputs>(ctl_.outputs[o], n, frames, in_all, total, gens, gen_,
                           identify_frames_, out8 + o);
  }

  for (unsigned s = 0; s < kMaxSinks; ++s) {
    if (sinks[s].ring && sinks[s].speakers != 0)
      gen_view(static_cast<uint64_t>(static_cast<int64_t>(n) + sink_ahead[s]), rendered_at, frames, gens);
    feed_sink(sinks[s], ctl_.sinks[s].outputs.data(), n, frames, in_all, total, gens, gen_,
              identify_frames_, sink_block_.data());
  }
}

void EngineCore::gen_view(uint64_t at, uint64_t rendered_at, size_t frames, const float** gens) {
  if (at == rendered_at) {
    gens[0] = gen_sine_.data();
    gens[1] = gen_noise_.data();
    gens[2] = gen_ping_.data();
    gens[3] = gen_music_.data();
    return;
  }
  const size_t mask = gen_hist_len_ - 1;
  const size_t period = gen_view_.size() / 4;
  for (size_t b = 0; b < 4; ++b) {
    const float* h = gen_hist_.data() + b * gen_hist_len_;
    float* v = gen_view_.data() + b * period;
    for (size_t i = 0; i < frames; ++i) v[i] = h[(at + i) & mask];
    gens[b] = v;
  }
}

unsigned EngineCore::sync_capture_delay(bool device_inputs, bool adc_denoise) {
  unsigned want = ctl_.net.delay_frames.load(std::memory_order_relaxed);
  if (device_inputs) want = std::max(want, device_delay_);
  if (adc_denoise) want = std::max<unsigned>(want, dn_plan_->latency());
  want = std::min<unsigned>(want, static_cast<unsigned>(cap_delay_len_ ? cap_delay_len_ - 1 : 0));
  if (want != cap_delay_frames_) {
    // The capture axis just moved. Anything already frozen was measured against the old one, so
    // this is a discontinuity in exactly the way an xrun is.
    std::fill(cap_delay_.begin(), cap_delay_.end(), 0.0f);
    cap_delay_pos_ = 0;
    cap_delay_frames_ = want;
    // What the denoisers had in flight was read out of the old line, and so was the audio any
    // queued level step applied to.
    for (Denoiser& d : adc_dn_) d.reset();
    dn_step_count_.fill(0);
    generation_at_.store(ring_.counter());
    generation_.fetch_add(1);
    ctl_.capture_delay.store(want, std::memory_order_relaxed);
    LOG_INFO("capture delay now {} frames ({:.0f} ms)", want, 1000.0 * want / rate_);
  }
  return want;
}

void EngineCore::apply_capture_delay(size_t frames, const float* live, float* ring_out) {
  const unsigned d = cap_delay_frames_;
  const unsigned local = channels().local;
  const unsigned total = channels().total();
  // Read the delayed frames out before pushing the new ones in. That order is what makes this
  // correct for any delay, including one shorter than a single block.
  for (size_t i = 0; i < frames; ++i) {
    const size_t rd = (cap_delay_pos_ + i - d) & cap_delay_mask_;
    for (unsigned c = 0; c < local; ++c)
      ring_out[i * total + c] = cap_delay_[rd * local + c];
  }
  for (size_t i = 0; i < frames; ++i) {
    const size_t wr = (cap_delay_pos_ + i) & cap_delay_mask_;
    for (unsigned c = 0; c < local; ++c)
      cap_delay_[wr * local + c] = live[i * total + c];
  }
  cap_delay_pos_ = (cap_delay_pos_ + frames) & cap_delay_mask_;
}

void EngineCore::note_adc_level(unsigned c, float g, uint64_t n) {
  float r = 1.0f;
  if (g != 0.0f && g != dn_gain_[c]) {
    const float q = g / dn_gain_[c];
    r = q * q;
    dn_gain_[c] = g;
  }
  InputControl& in = ctl_.inputs[c];
  r *= take_level_step_ratio(in);
  if (r == 1.0f) return;
  DnStep* const q = dn_steps_.data() + static_cast<size_t>(c) * kDnSteps;
  unsigned& count = dn_step_count_[c];
  if (count > 0) {
    DnStep& last = q[(dn_step_first_[c] + count - 1) % kDnSteps];
    if (n < last.at + dn_step_merge_ || count == kDnSteps) {
      last.ratio *= r;
      return;
    }
  }
  q[(dn_step_first_[c] + count) % kDnSteps] = DnStep{n, r};
  ++count;
}

float EngineCore::take_adc_steps(unsigned c, uint64_t n, size_t frames) {
  unsigned& count = dn_step_count_[c];
  if (count == 0) return 1.0f;
  const uint64_t L = dn_plan_->latency(), d = cap_delay_frames_;
  const uint64_t behind = d > L ? d - L : 0;  // how far behind live the denoiser reads
  const DnStep* const q = dn_steps_.data() + static_cast<size_t>(c) * kDnSteps;
  unsigned& first = dn_step_first_[c];
  float r = 1.0f;
  while (count > 0 && q[first].at + behind < n + frames) {
    r *= q[first].ratio;
    first = (first + 1) % kDnSteps;
    --count;
  }
  return r;
}

void EngineCore::denoise_adc(size_t frames, const uint8_t* dz, float* ring_out) {
  const unsigned local = channels().local, total = channels().total();
  const size_t L = dn_plan_->latency(), d = cap_delay_frames_;
  if (d < L) return;  // cannot happen: sync_capture_delay holds d >= L while any runs
  const size_t base = cap_delay_pos_ - frames;  // the slot this block's first frame went into
  auto slot = [&](size_t s, unsigned c) { return cap_delay_[(s & cap_delay_mask_) * local + c]; };
  for (unsigned c = 0; c < local && c < adc_dn_.size(); ++c) {
    Denoiser& dn = adc_dn_[c];
    if (denoise_level(dz[c]) == Denoise::Off && dn.idle()) continue;  // ring_out holds the raw read
    if (dn.idle()) {
      // Switched on: its history is the L frames before its first input, out of the line.
      for (size_t j = 0; j < L; ++j) dn_prime_[j] = slot(base - d + j, c);
      dn.prime(dn_prime_.data(), L, base);
    } else if (dn_due_[c] != 1.0f) {
      // A level step's audio reaches its input in this block (take_adc_steps). A fresh one has
      // no estimate to move yet.
      dn.rescale(dn_due_[c]);
    }
    for (size_t i = 0; i < frames; ++i) dn_in_[i] = slot(base + i - (d - L), c);
    dn.process(dn_in_.data(), 1, ring_out + c, total, frames, dz[c]);
  }
}

}  // namespace st
