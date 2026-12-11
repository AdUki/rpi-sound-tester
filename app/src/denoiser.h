#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "channel_layout.h"
#include "constants.h"
#include "control.h"
#include "util/real_fft.h"

namespace st {

// Denoise's spectral stage: a port of mic-radio's SpectralDenoiser (denoise.js), the levels and
// numbers unchanged (constants.h, kDenoise*). Each frequency bin is turned down by however much of
// it is noise right now: a noise-only bin drops by the level's full depth, a bin with a voice or a
// ping well above the noise passes almost untouched.
//
//   STFT    Hann frames of denoise_fft_size(rate) (23.4 Hz bins), hop a quarter of that.
//   noise   per bin, the minimum of the smoothed power over the last ~2 s (minimum statistics,
//           Martin 2001): speech comes and goes, the noise is what is always there.
//   gain    decision-directed Wiener gain (Ephraim-Malah) floored at the depth, then smoothed
//           across frequency (neighbours below 2 kHz, widening to half an octave) and in time
//           (opens over ~20 ms, closes over ~100 ms), so bands never flick open and shut.
//
// The output is the input exactly latency() samples late, through the denoiser or not, so a
// caller that writes it latency() earlier keeps every sample on its index.

// The frame length at `rate`: 2048 at 48 kHz (and 44.1), doubled per doubling of the rate, so the
// bins stay ~23 Hz wide and the latency ~43 ms.
unsigned denoise_fft_size(unsigned rate);

// Everything about the stage that depends on the rate only: built once per rate (allocates), then
// const and shared by any number of Denoisers on any threads.
struct DenoisePlan {
  explicit DenoisePlan(unsigned rate);

  unsigned rate, n, hop, bins, sub_len, fade;
  float a_up, a_down;                        // the gain's time smoothing, per hop
  std::vector<float> window, synth;          // analysis Hann; synthesis Hann * OLA * FFT scale
  std::vector<float> inv_width;              // 1 / (hi - lo + 1)
  std::vector<uint16_t> lo, hi;              // each bin's frequency-smoothing span
  RealFft fft;
  std::array<float, 4> floor, k;             // by Denoise: the gain floor, BIAS * oversub

  unsigned latency() const { return n; }
  double latency_ms() const { return 1000.0 * n / rate; }
};

// One channel. Never allocates after construction: every buffer is sized for the plan up front.
class Denoiser {
 public:
  // `phase` in [0, hop): where in the hop of the stream (prime()'s `at`) this one's frames fall, so
  // columns switched on at any time do not all run a frame on the same block. Only a hop longer
  // than a period has blocks without one: at hop == period (the Pi's 96 kHz / 1024) every block
  // runs a frame on every running column whatever its phase.
  explicit Denoiser(std::shared_ptr<const DenoisePlan> plan, unsigned phase = 0);

  unsigned latency() const { return n_; }
  // Not running: the output is the input exactly latency() late, bit for bit.
  bool idle() const { return !running_; }
  // Running on >= 2 latency() exact zeros: frames are skipped (the output is zero).
  bool asleep() const { return running_ && asleep_; }
  // Has a noise estimate.
  bool seeded() const { return seeded_; }

  // Idle, with no history: frame, OLA and estimate gone.
  void reset();
  // reset(), then the newest `frames` (<= latency()) inputs as its history. `at`: the stream index
  // of the next input, which sets where its frames fall.
  void prime(const float* in, size_t frames, uint64_t at = 0);
  // `frames` samples in, as many out (latency() late), each at its stride. `packed` is the
  // column's InputControl::denoise, loaded once by the caller: Off releases (a fade, then idle),
  // anything else runs at that level, fading in from idle.
  void process(const float* in, size_t in_stride, float* out, size_t out_stride, size_t frames,
               uint8_t packed);
  // The input's level just stepped by this power ratio (a gain change): the estimate follows at
  // once instead of the noise swelling back (or the signal ducking) for ~2 s.
  void rescale(float power_ratio);

  // For a writer that places what it captures at its ring index (DevicePlacer): `in` holds the
  // `frames` samples for [at, at + frames). Fills `out` with up to three spans to write there, in
  // order, and returns how many: raw where it is idle; while it runs, its output latency() earlier
  // (which puts every sample where the raw one would have gone); when it falls idle, its last
  // latency() inputs too, so no index is left unwritten. `scratch` holds `frames` samples. Nothing
  // lands below the floor the last restart_at() set.
  struct Span {
    uint64_t at;
    const float* data;
    size_t frames;
  };
  unsigned place(const float* in, size_t frames, uint64_t at, uint8_t packed, float* scratch,
                 Span out[3]);
  // The writer re-anchored: what comes next is for `at`. A running denoiser's last latency()
  // inputs, never placed yet, go out raw first (the next place() returns them), then it starts
  // over from idle. Without `flush` (a fresh stream: those inputs are from before a gap, long
  // read past) they are dropped instead.
  void restart_at(uint64_t at, bool flush = true);

 private:
  void start();
  void fresh_estimate();
  void frame();
  void history(float* dst) const;  // hist_, oldest first
  bool clip(int64_t at, const float* data, size_t frames, Span* s) const;

  std::shared_ptr<const DenoisePlan> plan_;
  unsigned n_, hop_, bins_, phase_;

  bool running_ = false;
  float wet_ = 0.0f;
  float step_ = 1.0f;
  unsigned hold_ = 0;
  float k_ = 1.0f, floor_g_ = 1.0f;

  std::vector<float> hist_;  // the last n_ inputs, ring
  unsigned hpos_ = 0;
  std::vector<float> frame_in_, ola_, outq_, tbuf_, re_, im_;
  unsigned fill_ = 0;
  std::vector<float> psd_, cur_min_, sub_mins_, sub_min_all_, prev_clean_, gain_, gain_t_;
  std::vector<double> cum_;
  unsigned sub_pos_ = 0, sub_count_ = 0, valid_frames_ = 0;
  bool seeded_ = false;
  unsigned zero_run_ = 0, clean_ = 0;
  bool asleep_ = false;

  // place()
  uint64_t floor_ = 0, next_ = 0;
  std::vector<float> tail_, flush_;
  uint64_t flush_at_ = 0;
  size_t flush_len_ = 0;
  bool flush_pending_ = false;
};

// Why column `ch` may not be set to `d` now (nullptr: it may): a network column is digital, and
// the spectral stage is capped at kDenoiseAdcMax analog columns (the audio thread's CPU) and
// kDenoiseMaxColumns in all. Re-setting a column that is already on, or Off, is always allowed.
const char* denoise_refusal(const Control& ctl, unsigned ch, Denoise d);

// Times the stage at `rate` on seeded noise at Hard: `hops` frames' worth of process(), and as many
// forward and inverse FFTs. Microseconds per operation, and per frame.
struct DenoiseBench {
  double fft_us, ifft_us, frame_us;
};
DenoiseBench denoise_bench(unsigned rate, unsigned hops);

}  // namespace st
