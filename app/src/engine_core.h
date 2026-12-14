#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "constants.h"
#include "control.h"
#include "denoiser.h"
#include "generators.h"
#include "ring_buffer.h"
#include "util/clock.h"

namespace st {

class NetAudioServer;
class NetTimeline;

// Everything the engine does with a block once a backend has captured it: the network channels
// read in, input gain, the capture-axis delay, the ring write, the generators and every output and
// sink rendered at the block's n. It owns no thread and no device. AudioEngine calls it once per
// block from its audio thread, and a test can call it with no audio thread at all.
class EngineCore {
 public:
  // `generation` is the engine's discontinuity counter, bumped here when the capture axis moves,
  // just as an xrun bumps it, storing first in `generation_at` the ring sample it moved at.
  // `clock` stamps the anchor each block publishes.
  EngineCore(Control& ctl, RingBuffer& ring, Clock& clock, unsigned rate,
             std::atomic<uint32_t>& generation, std::atomic<uint64_t>& generation_at);

  // Wired in by main() before the engine starts: the core reads its network channels each block.
  void set_net(NetAudioServer* net) { net_.store(net, std::memory_order_relaxed); }
  // The backend's capture_lag() for the block about to be processed; 0 is "unknown" and kept out.
  void note_capture_lag(uint32_t frames);
  // The ring sink slot `slot`'s channels are handed over through: before start(), or from any
  // thread while the engine runs, once, when a device is found for the slot. From the next block
  // on it is written every block at the block's n, its sink on or off, so its counter is the
  // capture ring's and an index in it means the same sample as everywhere else. The ring must
  // outlive the engine.
  //
  // A sink's block is rendered kMaxSinkWidth wide and copied into the ring at the ring's own
  // width, so the two must be the same. A ring of any other width is refused with an error in the
  // log, and the sink gets no audio: a wider one would have the audio thread read past the end of
  // its block, a narrower one would hand the sink misframed audio. False when refused.
  bool set_sink_ring(unsigned slot, RingBuffer* ring);
  // The timeline device-input column `column` is read from, wired in the same way when its device
  // is found. The timeline must outlive the engine.
  void set_input_timeline(unsigned column, NetTimeline* timeline);

  // Sizes every block buffer for `period` frames, and starts the capture delay line and the
  // generators afresh. `output_latency` is the engine card's (BackendShape::output_latency).
  // Allocates, so never while a stream runs.
  void size_buffers(unsigned period, unsigned output_latency = 0);

  // Publishes one captured block to the ring and produces the output block that sits on the same
  // sample axis, whichever backend captured it.
  // `in_all` is channels().total() wide: the backend fills the local channels with card audio and
  // process_block fills the network ones from their timelines. It is modified in place — input
  // gain is applied to it before anything else reads it.
  void process_block(uint64_t n, size_t frames, float* in_all, float* out8);

  // The block buffers size_buffers() made, for the engine to hand its backend: in() is
  // channels().total() wide, out8() kOutputs.
  float* in() { return in_.data(); }
  float* out8() { return out8_.data(); }
  uint64_t identify_frames() const { return identify_frames_; }
  // The spectral denoiser's plan at the engine's rate, for the threads that run one of their own
  // (a device input's). Built with the core, never changes.
  const std::shared_ptr<const DenoisePlan>& denoise_plan() const { return dn_plan_; }

 private:
  friend struct EngineTestAccess;

  // Picks up a change to ctl_.net.delay_frames, to whether any device input is bound, or to
  // whether any analog input's Denoise runs (it needs a delay of at least its latency), and
  // returns the delay now in force.
  unsigned sync_capture_delay(bool device_inputs, bool adc_denoise);
  // Writes the local channels of `ring_out` from `live` delayed by cap_delay_frames_, so that
  // ring index n means the same real-world instant on an ADC channel as on a network channel.
  void apply_capture_delay(size_t frames, const float* live, float* ring_out);
  // Denoise from Soft up: column `c` of a `stride`-wide block, `col` its first sample, through
  // the mains-hum comb notch in place (kHumCombPole). Its state is that column's, so it must see
  // every sample of the column exactly once, upstream of the ring: the live ADC block (which the
  // capture delay line then carries into the ring) or the device column read off its timeline
  // (before it is copied to the live block).
  void hum_filter(unsigned c, float* col, size_t stride, size_t frames);
  // Denoise's spectral stage on the ADC columns of `ring_out` (the capture axis), after
  // apply_capture_delay() has pushed this block: each running column's denoiser reads the delay line
  // its latency L ahead of the capture read (d - L behind live), so its output, L late, lands on the
  // very index the raw read would have. `dz`: each column's InputControl::denoise, loaded once.
  void denoise_adc(size_t frames, const uint8_t* dz, float* ring_out);
  // An ADC column's gain for the block at live index `n`: a change (or a hardware step via
  // level_step_db) is queued for its denoiser, to be applied when the changed audio reaches the
  // denoiser's input.
  void note_adc_level(unsigned c, float g, uint64_t n);
  // The product of column `c`'s queued steps whose audio reaches its denoiser's input (d - L behind
  // live) by the end of the block at `n`, taken off its queue: 1 when there are none.
  float take_adc_steps(unsigned c, uint64_t n, size_t frames);

  Control& ctl_;
  double capture_lag_avg_ = 0.0;
  RingBuffer& ring_;
  Clock& clock_;
  const unsigned rate_;
  std::atomic<uint32_t>& generation_;
  std::atomic<uint64_t>& generation_at_;
  Generators gen_;

  uint64_t identify_frames_ = 0;

  // Set once before start(). The engine does not own it; a null pointer just means the network
  // channels stay silent.
  std::atomic<NetAudioServer*> net_{nullptr};
  std::array<std::atomic<RingBuffer*>, kMaxSinks> sink_rings_{};
  std::array<std::atomic<NetTimeline*>, kMaxInputs> input_timelines_{};  // by ring column
  const unsigned device_delay_;  // kDeviceInputDelayMs + the denoiser's latency, in frames
  const std::shared_ptr<const DenoisePlan> dn_plan_;

  // Two views of the same block, on the two axes this device has. `in_` is LIVE — what the card
  // just captured and what the network sender wants heard now — and is what outputs are routed
  // from, so a passthrough keeps its near-zero latency. `ring_block_` is the same audio on the
  // CAPTURE axis, every channel delayed alike, and is the only thing the ring ever sees. The ring's
  // ADC columns are also through the spectral denoiser while it runs, read L ahead out of the line;
  // outputs keep the live, combed block.
  // With no delay configured the two are the same buffer and none of this costs anything.
  std::vector<float> in_;
  std::vector<float> ring_block_;
  std::vector<float> cap_delay_;   // the local channels, power-of-two frames, mask-indexed
  size_t cap_delay_len_ = 0;
  size_t cap_delay_mask_ = 0;
  size_t cap_delay_pos_ = 0;
  unsigned cap_delay_frames_ = 0;  // currently in force; a change resets the line
  std::vector<float> out8_;
  std::vector<float> sink_block_;  // kMaxSinkWidth wide, one sink at a time
  std::vector<float> gen_sine_, gen_noise_, gen_ping_, gen_music_;
  // Every output sounds together. The engine card plays ring index n output_latency_ frames
  // after rendering it, a sink latency_frames after; a sink holding more is fed the generators
  // that much early. So the generators are rendered gen_ahead_ frames ahead (the most any open
  // sink needs) into gen_hist_, and each output reads its own index out of it: the card n, a sink
  // n + its latency - output_latency_ (behind the card for a faster one). gen_hist_ is the four
  // buses one after another, gen_hist_len_ frames each (a power of two), indexed by ring index.
  // Live inputs cannot be played early: routed to a sink they stay that sink's latency late.
  unsigned output_latency_ = 0;
  unsigned gen_ahead_ = 0;
  unsigned gen_ahead_max_ = 0;
  std::vector<float> gen_hist_;
  size_t gen_hist_len_ = 0;
  std::vector<float> gen_view_;  // one output's four buses, one period each
  // The four buses at ring index `at` for `frames` frames, in gens[]: the block just rendered
  // when `at` is its index, else gathered from gen_hist_ into gen_view_.
  void gen_view(uint64_t at, uint64_t rendered_at, size_t frames, const float** gens);

  // The hum comb's delay lines: per column, hum_max_ frames of input then hum_max_ of output
  // (one 50 Hz period; 60 Hz uses the first rate/60 of each). Allocated once, for every column,
  // so turning Denoise on never allocates on the audio thread.
  struct HumState {
    unsigned period = 0;  // in force: rate / mains Hz; 0 = off, the lines are stale
    unsigned pos = 0;
    bool idle = true;     // the lines are all zero (a silent column: nothing to decay into denormals)
  };
  std::array<HumState, kMaxInputs> hum_{};
  std::vector<float> hum_lines_;
  unsigned hum_max_ = 0;

  // The spectral stage of the ADC columns (denoise_adc), one per local column, each with its own
  // frame phase within the hop of the delay line's position.
  std::vector<Denoiser> adc_dn_;
  std::vector<float> dn_in_, dn_prime_;
  std::array<float, kMaxInputs> dn_gain_{};  // the last nonzero gain each column had
  std::array<float, kMaxInputs> dn_due_{};   // this block's take_adc_steps(), per column
  // Each column's level steps waiting for their audio to reach its denoiser: the live index each
  // came at and its power ratio, oldest first, a ring of kDnSteps per column. A dragged slider is a
  // step every block, all of them inside the capture delay, and each has to reach the estimate with
  // its own audio: all at once with the last would let the noise swell for the whole drag going up,
  // and going down lower an estimate that has already followed the quieter noise on its own. A step
  // within dn_step_merge_ frames of the newest is folded into it (applied at most that early), so a
  // whole delay line's worth fits.
  struct DnStep {
    uint64_t at;
    float ratio;
  };
  static constexpr unsigned kDnSteps = 128;
  std::vector<DnStep> dn_steps_;
  std::array<unsigned, kMaxInputs> dn_step_first_{}, dn_step_count_{};
  uint64_t dn_step_merge_ = 1;
};

}  // namespace st
