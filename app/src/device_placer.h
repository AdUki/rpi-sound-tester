#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "control.h"
#include "denoiser.h"
#include "net_audio.h"

namespace st {

// The write side of a device input, with no ALSA: each chunk the converter produced (engine rate,
// interleaved) goes per channel through that channel's Denoiser and into its NetTimeline at the
// chunk's ring index, latency() earlier while the denoiser runs, which its delay makes the same
// instant.
class DevicePlacer {
 public:
  // `first_column`: the ring column of channel 0, whose InputControl it follows. Allocates
  // everything it will ever need.
  DevicePlacer(unsigned channels, unsigned first_column, size_t timeline_frames,
               std::shared_ptr<const DenoisePlan> plan);

  NetTimeline& timeline(unsigned c) { return *timelines_[c]; }
  unsigned channels() const { return channels_; }

  // Every (re)anchor: what the next write() carries is for `at`. `continuous`: the same stream as
  // the last write() (an xrun, a resync), so a running denoiser's last inputs are still written;
  // false after a gap (a reopen, the engine stopped), when they would only be refused as late.
  void restart_at(uint64_t at, bool continuous = true);
  // `in`: m interleaved frames for [at, at + m). `axis_held` is false while capture_delay is 0:
  // the denoisers advance, nothing is written. `reader`, `guard` and `max_lead` are the
  // timelines' (NetTimeline::write). True if any write was refused. Never allocates: a long
  // chunk is split into kChunk pieces.
  bool write(const float* in, size_t m, uint64_t at, Control& ctl, bool axis_held, uint64_t reader,
             uint64_t guard, uint64_t max_lead);

 private:
  static constexpr size_t kChunk = 2048;
  unsigned channels_, first_;
  std::vector<std::unique_ptr<NetTimeline>> timelines_;
  std::vector<Denoiser> dn_;
  std::vector<float> chan_, out_;  // kChunk each
};

}  // namespace st
