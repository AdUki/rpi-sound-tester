#pragma once

#include <atomic>
#include <array>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "constants.h"
#include "sink_layout.h"
#include "util/clock.h"

namespace st {

enum class SourceType : uint8_t { Silence = 0, Input = 1, Gen = 2 };
enum class GenId : uint8_t { Sine = 0, Noise = 1, Ping = 2, Music = 3, Count = 4 };
enum class NoiseMode : uint8_t { White = 0, Pink = 1 };
enum class PingVariant : uint8_t { Tick = 0, Bing = 1, Bong = 2, Buk = 3 };
enum class Denoise : uint8_t { Off = 0, Soft = 1, Medium = 2, Hard = 3 };

// InputControl::denoise: the level in the low two bits, bit 7 set for 60 Hz mains (else 50).
inline constexpr uint8_t pack_denoise(Denoise d, unsigned mains_hz) {
  return static_cast<uint8_t>((static_cast<uint8_t>(d) & 3u) | (mains_hz == 60 ? 0x80u : 0u));
}
inline constexpr Denoise denoise_level(uint8_t packed) { return static_cast<Denoise>(packed & 3u); }
inline constexpr unsigned denoise_mains_hz(uint8_t packed) { return (packed & 0x80u) ? 60 : 50; }
// The noise weighting a delay measurement applies for a level (CaptureStore::xcorr's
// over-subtraction factor): 0 = none. Soft: no xcorr weighting (the ring is still denoised).
inline constexpr float denoise_strength(Denoise d) {
  return d == Denoise::Hard ? kDenoiseHardStrength
         : d == Denoise::Medium ? kDenoiseMediumStrength : 0.0f;
}

// An output's source is a compound {type, index}. Kept in ONE atomic: two separate atomics
// could be observed torn (type already Gen while index is still 5 from an Input source),
// which would index out of bounds in the audio thread.
inline constexpr uint32_t pack_source(SourceType t, uint8_t index) {
  return (static_cast<uint32_t>(t) << 8) | index;
}
inline constexpr SourceType source_type(uint32_t packed) {
  return static_cast<SourceType>((packed >> 8) & 0xff);
}
inline constexpr uint8_t source_index(uint32_t packed) { return packed & 0xff; }

struct InputControl {
  std::atomic<float> gain_db{0.0f};
  // Silences the channel before it reaches the ring, so the meters, the scope and anything
  // routed from it all agree it is off — the same "one version of the truth" the gain follows.
  // This is the switch an ALSA mixer pairs with the volume.
  std::atomic<bool> mute{false};
  // Set while a sender that declared its stream un-mixable (`mixer off`) holds a network channel:
  // the gain and the mute above are then ignored for it. Belongs to the stream, so it is never
  // persisted, and never set on an ADC channel.
  std::atomic<bool> bypass{false};
  // Denoise, for a microphone on this input (local ADC or capture device, never a network
  // channel). From Soft up: the mains comb on the live path, then mic-radio's spectral denoiser
  // on the capture axis (denoiser.h); Medium/Hard also weight xcorr. Packed so the level and the
  // mains frequency are one atomic (pack_denoise); Off keeps the frequency.
  std::atomic<uint8_t> denoise{pack_denoise(Denoise::Off, kMainsDefaultHz)};
  // A hardware gain change of this input that the engine's own gain does not see (an ALSA capture
  // volume): added by whoever moves it, taken (exchange 0) by the thread running the column's
  // denoiser, which rescales its noise estimate instead of letting the noise swell back for ~2 s.
  std::atomic<float> level_step_db{0.0f};
};

// Records a hardware level step of `db` on an input for its denoiser (InputControl::level_step_db):
// steps add up until the denoiser's thread takes them.
inline void add_level_step_db(InputControl& in, float db) {
  float cur = in.level_step_db.load(std::memory_order_relaxed);
  while (!in.level_step_db.compare_exchange_weak(cur, cur + db, std::memory_order_relaxed)) {
  }
}

// The xcorr weighting an input's Denoise asks for (0 = none).
inline float denoise_strength(const InputControl& in) {
  return denoise_strength(denoise_level(in.denoise.load(std::memory_order_relaxed)));
}

struct OutputControl {
  std::atomic<uint32_t> source{pack_source(SourceType::Silence, 0)};
  std::atomic<float> gain_db{0.0f};
  std::atomic<bool> mute{false};
  std::atomic<uint64_t> identify_until{0};  // absolute sample index
};

struct SineControl {
  std::atomic<float> freq_hz{440.0f};
  std::atomic<float> level_db{-20.0f};
};

struct NoiseControl {
  std::atomic<uint8_t> mode{static_cast<uint8_t>(NoiseMode::White)};
  std::atomic<float> level_db{-20.0f};
};

struct PingControl {
  std::atomic<uint8_t> variant{static_cast<uint8_t>(PingVariant::Tick)};
  std::atomic<float> interval_s{2.0f};
  std::atomic<float> level_db{-20.0f};
  // Bumped on every change so the generator knows to reschedule its next emission.
  std::atomic<uint32_t> epoch{0};
};

// A short melody in a loop, for listening rather than measuring: a sink that plays this is
// visibly and audibly alive. The tune itself is fixed (generators.cpp); only the level is live.
struct MusicControl {
  std::atomic<float> level_db{-20.0f};
};

// Default listen codec and per-channel Opus bitrate. Not read by the audio thread — these live
// here (rather than on the web server) only so they ride the Config<->Control save/restore path
// like every other persisted live setting. `codec` is only the frontend's preference (it opts into
// Opus explicitly with ?codec=opus); the raw /api/listen wire default stays PCM regardless.
struct ListenControl {
  std::atomic<uint8_t> codec{static_cast<uint8_t>(ListenCodec::Opus)};
  std::atomic<int> bitrate_kbps{kListenBitrateDefaultKbps};
};

struct PingEvent {
  uint64_t sample;
  uint8_t variant;
};

// Lock-free log of recent ping emissions. The audio thread must never take a lock, so each
// entry packs sample and variant into a single atomic word (sample stays well under 2^56:
// 2^56 frames at 96 kHz is ~23000 years).
class PingLog {
 public:
  void push(uint64_t sample, uint8_t variant) {
    const uint64_t c = count_.load(std::memory_order_relaxed);
    entries_[c % kPingLogEntries].store(
        (static_cast<uint64_t>(variant) << 56) | (sample & kSampleMask), std::memory_order_release);
    count_.store(c + 1, std::memory_order_release);
  }

  std::vector<PingEvent> recent() const {
    const uint64_t c = count_.load(std::memory_order_acquire);
    const uint64_t have = c < kPingLogEntries ? c : kPingLogEntries;
    std::vector<PingEvent> out;
    out.reserve(have);
    for (uint64_t i = c - have; i < c; ++i) {
      const uint64_t w = entries_[i % kPingLogEntries].load(std::memory_order_acquire);
      out.push_back({w & kSampleMask, static_cast<uint8_t>(w >> 56)});
    }
    return out;
  }

 private:
  static constexpr uint64_t kSampleMask = (1ull << 56) - 1;
  std::array<std::atomic<uint64_t>, kPingLogEntries> entries_{};
  std::atomic<uint64_t> count_{0};
};

// Maps the card's sample counter onto CLOCK_MONOTONIC, so a network client can aim a packet at
// an absolute sample index on the one axis that means anything here. The audio thread publishes
// one pair per block; readers extrapolate between them.
//
// A seqlock rather than two independent atomics: n and t_ns must be observed as a single reading.
// A reader that caught a new n against a stale t would compute an offset off by a whole block and
// aim every packet that client ever sends at the wrong place.
class TimeAnchor {
 public:
  // Audio thread only. Cheap by design — clock_gettime(CLOCK_MONOTONIC) resolves in the vDSO,
  // so this costs no syscall and no allocation.
  void publish(uint64_t n, uint64_t t_ns) {
    const uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1, std::memory_order_relaxed);  // odd: a write is in progress
    std::atomic_thread_fence(std::memory_order_release);
    n_.store(n, std::memory_order_relaxed);
    t_ns_.store(t_ns, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    seq_.store(s + 2, std::memory_order_release);  // even again: consistent
  }

  // False only when nothing has been published yet. A writer caught mid-publish is waited out: an
  // interrupt can hold the audio thread between its two seq stores for longer than a few quick
  // retries take, and a reader that gave up there read "no anchor" from a running engine (a sink
  // took that 0 as its position and re-anchored, tens of seconds off).
  bool read(uint64_t* n, uint64_t* t_ns) const {
    for (unsigned attempt = 0;; ++attempt) {
      const uint32_t s1 = seq_.load(std::memory_order_acquire);
      if (s1 == 0) return false;
      if ((s1 & 1u) != 0) {
        if (attempt >= 16) std::this_thread::yield();
        continue;
      }
      const uint64_t rn = n_.load(std::memory_order_relaxed);
      const uint64_t rt = t_ns_.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      if (seq_.load(std::memory_order_relaxed) == s1) {
        *n = rn;
        *t_ns = rt;
        return true;
      }
    }
  }

  // The sample index the card is expected to be at right now, extrapolated from the last block
  // boundary. Returns 0 while no anchor exists, which callers must treat as "not ready".
  uint64_t estimate(uint64_t t_now_ns, double rate) const {
    uint64_t n = 0, t = 0;
    if (!read(&n, &t)) return 0;
    if (t_now_ns <= t) return n;
    const double dt_s = static_cast<double>(t_now_ns - t) * 1e-9;
    return n + static_cast<uint64_t>(dt_s * rate);
  }

 private:
  std::atomic<uint32_t> seq_{0};
  std::atomic<uint64_t> n_{0};
  std::atomic<uint64_t> t_ns_{0};
};

// Network audio input. `delay_frames` is the one the audio thread reads: local capture is held
// back by exactly this much before entering the ring, so that ring index n means the same real
// instant on a network channel as on an ADC channel. It is derived from the switches and delay_ms
// by net_delay_frames() rather than recomputed per block, and is 0 while nothing that lands on a
// network channel is switched on — which is what keeps a local-only device bit-identical to how it
// behaved before any of this existed.
//
// `port` is the configured base port, whether or not anything is bound to it: the server reads it
// when it starts, the API writes it, and a save takes it from here like every other setting. The
// audio thread never reads it.
//
// `bt_input` is the Bluetooth input: a phone playing to the device lands on network channels too,
// read at the same two positions, so it needs the same delay. Either switch turns the delay on.
struct NetControl {
  std::atomic<bool> enabled{false};
  std::atomic<bool> bt_input{false};
  std::atomic<uint32_t> delay_ms{kNetDelayDefaultMs};
  std::atomic<uint32_t> delay_frames{0};
  std::atomic<uint16_t> port{kNetPort};
  // How many network inputs the NEXT start gives the ring (net.inputs). Read by a save and the
  // API only: the running count is channels().net, fixed at startup.
  std::atomic<uint32_t> inputs{kNetInputsDefault};
  // Minutes a channel stays remembered after its sender has gone, before it is forgotten; 0 keeps
  // it until it is forgotten by hand.
  std::atomic<uint32_t> forget_after_min{kNetForgetDefaultMin};
};

// The delay_frames that the switches and delay_ms above imply. There is one expression for it, here,
// so the config-apply path and every PUT that touches a switch cannot come to disagree about when the
// delay is on.
inline uint32_t net_delay_frames(const NetControl& n, double rate) {
  const bool on = n.enabled.load() || n.bt_input.load();
  return on ? static_cast<uint32_t>(1ull * n.delay_ms.load() * static_cast<uint64_t>(rate) / 1000)
            : 0u;
}

// One sink slot: a playback device other than the engine card (HDMI, a USB interface). The audio
// thread reads all of it: while `enabled` is off the slot's channels are neither rendered nor keep
// the melody alive, and `layout` says which channels are rendered and into which PCM slots. The
// sink's thread reads `layout` when it opens its PCM, so a change needs that thread restarted.
// Whoever stores a layout stores only one the slot's device offers (sink_layouts()). The device
// and its rate are not live values; they belong to the sink's thread and the config.
struct SinkControl {
  std::atomic<bool> enabled{false};
  std::atomic<uint8_t> layout{static_cast<uint8_t>(kSinkLayoutDefault)};
  // Indexed by channel: HDMI's speakers (L R C LFE Ls Rs Lb Rb), any other device's channels in
  // its own order. All eight keep their routing whatever the layout; only the layout's are played.
  std::array<OutputControl, kMaxSinkWidth> outputs;
  // The latency the sink's servo holds, in engine frames: what is played at n leaves the device at
  // n + this. 0 while the device is not open. Written by the sink's thread, read by the audio
  // thread to log a ping played only here where it will arrive, not where it was rendered.
  std::atomic<uint32_t> latency_frames{0};
  // What the device adds beyond that, unreported (board.json's calibration plus the operator's),
  // in engine frames; negative for one that reports more than it holds. Written by Devices.
  std::atomic<int32_t> sync_delay_frames{0};
};

// The layout in force on a sink, whatever was stored: the audio thread and the sink's thread both
// index the slot table with it, so a value outside the table must never reach them.
inline SinkLayout sink_layout(const SinkControl& s) {
  const uint8_t l = s.layout.load(std::memory_order_relaxed);
  return l < static_cast<uint8_t>(SinkLayout::Count) ? static_cast<SinkLayout>(l)
                                                      : kSinkLayoutDefault;
}

// Written by web handlers, read by the audio thread at the top of each block. Scalars are
// independent atomics; tearing across a block boundary there is benign.
struct Control {
  // Every column the ring can have; channels() says how many a run uses.
  std::array<InputControl, kMaxInputs> inputs;
  // The engine card's outputs: the Octo's DACs. A board without an engine card has none.
  std::array<OutputControl, kOutputs> outputs;
  // Routed exactly like the engine card's outputs, and on the same sample axis.
  std::array<SinkControl, kMaxSinks> sinks;
  SineControl sine;
  NoiseControl noise;
  PingControl ping;
  MusicControl music;
  ListenControl listen;
  NetControl net;

  // input_map[logical] = physical TDM slot to capture from.
  // output_map[logical] = physical TDM slot to play into.
  std::array<std::atomic<uint8_t>, kInputs> input_map;
  std::array<std::atomic<uint8_t>, kOutputs> output_map;

  PingLog ping_log;
  TimeAnchor anchor;
  // How far the capture axis is held back right now, in frames: the network delay, or at least
  // kDeviceInputDelayMs + the denoiser's latency while a device input is bound, at least that
  // latency while an analog input's Denoise runs. Written by the audio thread only; a device
  // input's thread reads it to know where the ring will read its frames.
  std::atomic<uint32_t> capture_delay{0};

  Control() {
    for (unsigned i = 0; i < kInputs; ++i) input_map[i].store(static_cast<uint8_t>(i));
    for (unsigned i = 0; i < kOutputs; ++i) output_map[i].store(static_cast<uint8_t>(i));
  }
};

inline const char* to_string(SourceType t) {
  switch (t) {
    case SourceType::Input: return "input";
    case SourceType::Gen: return "gen";
    default: return "silence";
  }
}

inline const char* gen_name(GenId g) {
  switch (g) {
    case GenId::Sine: return "sine";
    case GenId::Noise: return "noise";
    case GenId::Ping: return "ping";
    case GenId::Music: return "music";
    default: return "?";
  }
}

inline bool parse_gen(const std::string& s, GenId* out) {
  if (s == "sine") { *out = GenId::Sine; return true; }
  if (s == "noise") { *out = GenId::Noise; return true; }
  if (s == "ping") { *out = GenId::Ping; return true; }
  if (s == "music") { *out = GenId::Music; return true; }
  return false;
}

inline const char* ping_name(PingVariant v) {
  switch (v) {
    case PingVariant::Bing: return "bing";
    case PingVariant::Bong: return "bong";
    case PingVariant::Buk: return "buk";
    default: return "tick";
  }
}

inline bool parse_ping(const std::string& s, PingVariant* out) {
  if (s == "tick") { *out = PingVariant::Tick; return true; }
  if (s == "bing") { *out = PingVariant::Bing; return true; }
  if (s == "bong") { *out = PingVariant::Bong; return true; }
  if (s == "buk") { *out = PingVariant::Buk; return true; }
  return false;
}

inline const char* denoise_name(Denoise d) {
  switch (d) {
    case Denoise::Soft: return "soft";
    case Denoise::Medium: return "medium";
    case Denoise::Hard: return "hard";
    default: return "off";
  }
}

inline bool parse_denoise(const std::string& s, Denoise* out) {
  if (s == "off") { *out = Denoise::Off; return true; }
  if (s == "soft") { *out = Denoise::Soft; return true; }
  if (s == "medium") { *out = Denoise::Medium; return true; }
  if (s == "hard") { *out = Denoise::Hard; return true; }
  return false;
}

inline const char* noise_name(NoiseMode m) {
  return m == NoiseMode::Pink ? "pink" : "white";
}

inline bool parse_noise(const std::string& s, NoiseMode* out) {
  if (s == "white") { *out = NoiseMode::White; return true; }
  if (s == "pink") { *out = NoiseMode::Pink; return true; }
  return false;
}

inline const char* codec_name(ListenCodec c) {
  return c == ListenCodec::Opus ? "opus" : "pcm";
}

inline bool parse_codec(const std::string& s, ListenCodec* out) {
  if (s == "pcm") { *out = ListenCodec::Pcm; return true; }
  if (s == "opus") { *out = ListenCodec::Opus; return true; }
  return false;
}

// The audio loop writes each physical slot exactly once, via the channel maps. A map that is
// not a permutation would leave one slot never written (stale audio) and let two logical
// channels fight over another, so both the config loader and the web handler reject it.
template <class Vec>
inline bool is_slot_permutation(const Vec& v, unsigned limit) {
  bool seen[kTdmSlots] = {false};
  for (const auto& e : v) {
    const long x = static_cast<long>(e);
    if (x < 0 || x >= static_cast<long>(limit) || seen[x]) return false;
    seen[x] = true;
  }
  return true;
}

}  // namespace st
