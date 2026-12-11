#include "device_placer.h"

#include <algorithm>
#include <cmath>

namespace st {

DevicePlacer::DevicePlacer(unsigned channels, unsigned first_column, size_t timeline_frames,
                           std::shared_ptr<const DenoisePlan> plan)
    : channels_(channels), first_(first_column), chan_(kChunk, 0.0f), out_(kChunk, 0.0f) {
  timelines_.reserve(channels_);
  dn_.reserve(channels_);
  for (unsigned c = 0; c < channels_; ++c) {
    timelines_.push_back(std::make_unique<NetTimeline>(timeline_frames));
    dn_.emplace_back(plan);
  }
}

void DevicePlacer::restart_at(uint64_t at, bool continuous) {
  for (Denoiser& d : dn_) d.restart_at(at, continuous);
}

bool DevicePlacer::write(const float* in, size_t m, uint64_t at, Control& ctl, bool axis_held,
                         uint64_t reader, uint64_t guard, uint64_t max_lead) {
  bool late = false;
  for (size_t o = 0; o < m; o += kChunk) {
    const size_t mm = std::min(kChunk, m - o);
    for (unsigned c = 0; c < channels_; ++c) {
      for (size_t i = 0; i < mm; ++i) chan_[i] = in[(o + i) * channels_ + c];
      const unsigned col = first_ + c;
      uint8_t packed = pack_denoise(Denoise::Off, kMainsDefaultHz);
      if (col < kMaxInputs) {
        InputControl& ic = ctl.inputs[col];
        packed = ic.denoise.load(std::memory_order_relaxed);
        if (ic.level_step_db.load(std::memory_order_relaxed) != 0.0f) {
          const float db = ic.level_step_db.exchange(0.0f, std::memory_order_relaxed);
          dn_[c].rescale(std::pow(10.0f, db / 10.0f));
        }
      }
      Denoiser::Span sp[3];
      const unsigned k = dn_[c].place(chan_.data(), mm, at + o, packed, out_.data(), sp);
      if (!axis_held) continue;
      for (unsigned s = 0; s < k; ++s)
        late |= timelines_[c]->write(sp[s].at, sp[s].data, sp[s].frames, reader, guard, max_lead) !=
                NetTimeline::Write::Ok;
    }
  }
  return late;
}

}  // namespace st
