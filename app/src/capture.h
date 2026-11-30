#pragma once

#include <complex>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "constants.h"
#include "control.h"
#include "ring_buffer.h"

namespace st {

struct CaptureStatus {
  bool frozen = false;
  uint64_t freeze_sample = 0;
  uint64_t valid_start = 0;
  uint64_t valid_len = 0;
  uint32_t generation = 0;
};

struct WindowResult {
  bool ok = false;
  std::string error;
  bool raw = false;             // true: `samples` holds one value per point
  uint64_t start = 0;
  uint64_t len = 0;
  unsigned cols = 0;            // the columns asked for, as served (raw: len <= 2 x cols)
  std::vector<float> samples;   // raw mode
  std::vector<float> mins;      // column mode
  std::vector<float> maxs;
};

struct XcorrResult {
  bool ok = false;
  std::string error;
  int64_t lag_samples = 0;
  double lag_ms = 0.0;
  double confidence = 0.0;
  double peak = 0.0;
};

// Holds the frozen copy of the ring used for all sync measurements.
class CaptureStore {
 public:
  CaptureStore(const RingBuffer& ring, double rate, unsigned period);

  // `pings`: the ping log as it stands (chronological). Those inside the copy are kept with it, so
  // a snapshot frozen for longer than the log reaches back still has its markers.
  CaptureStatus freeze(uint32_t generation, const std::vector<PingEvent>& pings = {});
  void resume();
  CaptureStatus status() const;
  // The pings kept by the current freeze, chronological; empty while live.
  std::vector<PingEvent> snapshot_pings() const;

  // How many recent frames the next freeze will copy. Clamped to [kCaptureMinFrames,
  // max_frames()]. Live-settable; not persisted, so it resets to the kCaptureDefaultSeconds
  // default (capped at max_frames()) on restart. Changing it does not affect an
  // already-frozen snapshot.
  //
  // This is also the snapshot's *allocation* size, which is what makes it a real memory
  // control rather than just a copy length: the buffer is resized to match. Returns false
  // with *err set when the new size cannot be allocated or pinned, leaving the existing
  // snapshot untouched — a refused change must not cost the operator the capture they had.
  // While frozen the resize is deferred (see pending_frames_) so an in-flight measurement
  // keeps its data.
  bool set_analyze_frames(uint64_t frames, std::string* err = nullptr);
  uint64_t analyze_frames() const;
  // The largest a freeze can be: the ring minus the copy safety margin. Fixed at construction.
  uint64_t max_frames() const { return max_frames_; }
  // Currently pinned snapshot bytes. The ring's own footprint is reported separately.
  uint64_t pinned_bytes() const;

  // start/len are absolute sample indices on the shared counter axis. Serves the frozen
  // snapshot when frozen, otherwise best-effort from the live ring.
  WindowResult window(unsigned ch, uint64_t start, uint64_t len, unsigned cols) const;

  // Frozen snapshot only: every channel of [start, start+len) interleaved into `out`
  // (len x channels().total() floats), provided the snapshot is still the one frozen at
  // `freeze_sample`. False when it was resumed, re-frozen or resized since, or the span is outside
  // it. Takes the lock per call, so a long export reads in chunks without holding it throughout.
  bool snapshot_frames(uint64_t freeze_sample, uint64_t start, uint64_t len, float* out) const;

  // Frozen snapshot only: the RMS of one channel over [start, start+len) with its DC removed (so
  // an offset is not "sound"), in dBFS, floored at -120. False when not frozen, out of range, or
  // (freeze_sample != 0) no longer the snapshot frozen at `freeze_sample`.
  bool rms_db(unsigned ch, uint64_t start, uint64_t len, double* out,
              uint64_t freeze_sample = 0) const;

  // Frozen snapshot only: a live read of up to 2^19 frames would race the writer. With
  // freeze_sample != 0 it reads only the snapshot frozen at that sample, else an error that
  // starts with kSnapshotLost — so a measurement of many windows is never two snapshots.
  //
  // denoise_a/_b > 0 (a microphone's Denoise, denoise_strength()): that channel's spectrum is
  // first weighted by how far each frequency rises above its own steady floor in the window, a
  // real, zero-phase gain, so the lag is not biased. Stationary noise (hiss, hum, a fan) drops
  // out and the transients a delay is read from stay. `peak` is then the correlation of the
  // weighted signals. The tonal test still reads the unweighted window's onsets.
  XcorrResult xcorr(unsigned ch_a, unsigned ch_b, uint64_t start, uint64_t len,
                    uint64_t freeze_sample = 0, float denoise_a = 0.0f, float denoise_b = 0.0f);
  static constexpr const char* kSnapshotLost = "the snapshot was resumed or replaced";

 private:
  bool snapshot_read(unsigned ch, uint64_t start, uint64_t len, float* out) const;
  std::string frozen_range_error() const;  // caller holds m_
  // Reallocates and re-pins snap_ to `frames`. Caller holds m_. Allocates the replacement
  // before releasing the old buffer, so a failure is recoverable — at the cost of both being
  // resident for the moment of the swap.
  bool resize_snapshot(uint64_t frames, std::string* err);

  const RingBuffer& ring_;
  const double rate_;
  const unsigned period_;

  mutable std::mutex m_;
  std::vector<float> snap_;  // interleaved, channels().total() channels; snap_[0] is at valid_start
  uint64_t max_frames_ = 0;      // ring minus copy safety margin
  uint64_t analyze_frames_ = 0;  // recent frames the next freeze copies (<= max_frames_)
  uint64_t pending_frames_ = 0;  // resize requested while frozen; applied on resume/freeze
  CaptureStatus status_;
  std::vector<PingEvent> snap_pings_;

  std::mutex fft_m_;
  std::vector<float> fa_, fb_, corr_, env_;
  std::vector<double> cum_a_, cum_b_;  // running energy of each window, for the steady-tone test
  std::vector<std::complex<float>> ca_, cb_, analytic_;
  // Denoise: the n/2 + 1 bin weights of each channel, and their segment-spectra scratch.
  void denoise_weights(const float* x, size_t len, float strength, size_t n, std::vector<float>& g);
  std::vector<float> ga_, gb_, dn_seg_, dn_pow_, dn_col_, dn_gain_;
  std::vector<std::complex<float>> dn_spec_;
};

}  // namespace st
