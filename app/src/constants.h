#pragma once

#include <cstddef>
#include <cstdint>

// Shared with the ALSA plugin. Including it here rather than restating the numbers is what keeps
// the two ends of the wire from drifting apart.
#include "net_proto.h"

namespace st {

// Physical CS42448 channels. kInputs is the *ADC* count specifically: the TDM de-interleave,
// input_map, the mixer and the 8->6 capture fallback all mean this one, and none of them grow
// when network inputs are added.
inline constexpr unsigned kInputs = 6;
inline constexpr unsigned kOutputs = 8;  // CS42448 DAC channels

// Network input channels — how many senders the device can take at once. A remote machine
// running the soundtester ALSA plugin lands on one of these, and from there it is an input like
// any other: routable, metered, in the scope, in a freeze, and a valid xcorr operand.
//
// How many is a setting (net.inputs in config.json, or --net-inputs), read once at startup since
// it decides the ring's columns. Each one costs (ring seconds + analyze seconds) x 384 kB of pinned
// RAM: about 37 MB at the 87 s ring and the 10 s analyze default, and it also adds one 8192-point
// FFT per 200 ms to the analysis thread. Twelve channels measured ~495 MB pinned (20 s analyze), a few
// percent of one Pi 3 core. When the ring would not fit in RAM, main() shortens it (down to
// kRingFramesMin), and only past that takes fewer inputs than asked.
inline constexpr unsigned kNetInputsDefault = 6;
inline constexpr unsigned kNetInputsMin = 1;

// The most columns the ring can have: what every per-channel array is sized for. How many a run
// actually has is channels().total() (channel_layout.h), decided once at startup. The telemetry
// mask is one bit per column in a u32, so this may not pass 32.
inline constexpr unsigned kMaxInputs = 32;
static_assert(kInputs + kNetInputsDefault <= kMaxInputs, "the Octo's layout must fit");

// The Octo machine driver raises capture channels_max to 8 while a stream runs
// (TDM frames carry 8 slots); slots 6..7 hold no ADC data.
inline constexpr unsigned kTdmSlots = 8;

// Digital make-up gain on the capture path, for devices whose output is too quiet to read.
// Amplification only: attenuating here cannot undo ADC clipping (the damage happened in the
// codec), it would just hide the clipped signal from the meters.
inline constexpr float kInputGainMinDb = 0.0f;
inline constexpr float kInputGainMaxDb = 40.0f;

// A network channel may be attenuated as well as amplified. The amplify-only rule above exists
// because attenuating after an ADC has clipped only hides the damage from the meters — and a
// network channel has no ADC. It is also what gives an ALSA mixer on the sending machine a
// playback volume worth the name, since a control that cannot go below unity is not one.
// It never amplifies: the stream is digital, so unity already is full scale, and the sender's
// ALSA mixer tops out at 0 dB too.
inline constexpr float kNetGainMinDb = -60.0f;
inline constexpr float kNetGainMaxDb = 0.0f;

// Shared clamp ranges, enforced both when a config file is applied (config.cpp) and on the
// live PUT handlers (webserver.cpp) so the two paths cannot drift.
inline constexpr float kLevelMinDb = -60.0f;  // output gain and generator levels
inline constexpr float kLevelMaxDb = 0.0f;
inline constexpr float kSineFreqMinHz = 1.0f;
inline constexpr float kSineFreqMaxHz = 40000.0f;
inline constexpr float kPingIntervalMinS = 0.5f;
inline constexpr float kPingIntervalMaxS = 60.0f;

// How long a device that would not open, or stopped, is left before it is opened again: the card
// by the audio thread, each SoC sink by its own. One open of the card also waits this long for its
// device node to appear, since the codec probes a few seconds into boot.
inline constexpr unsigned kReopenDelayS = 5;

// 2^23 frames = 87.4 s at 96 kHz, 192 MB of float32 x 6ch. Power of two: index by mask.
// This is the *ceiling*; how much of it a freeze actually copies is set at runtime by
// CaptureStore::set_analyze_frames (POST /api/capture/config). Note the true RAM cost is
// ~2x this: the live ring here plus a nearly ring-sized frozen snapshot in CaptureStore —
// ~380 MB pinned in total. Raise this exponent only with headroom to spare — 2^24 would be
// ~760 MB total, too tight on a 1 GB Pi.
inline constexpr size_t kRingFrames = 1u << 23;
// The shortest the ring is made to fit more network inputs into RAM: 2^22 = 43.7 s at 96 kHz. On a
// Pi the freeze is capped at about that by RAM already (CaptureStore), so a ring this long still
// covers the longest Analyze buffer it can be given.
inline constexpr size_t kRingFramesMin = 1u << 22;

// Freeze copies the ring minus a safety margin, so the copy has room to finish before the
// writer can lap its oldest sample. The margin is max(this many periods, kRingFrames/32):
// a fixed period count is too thin once the ring — and thus the memcpy — grows.
inline constexpr size_t kFreezeHeadroomPeriods = 8;

// Smallest analyze/snapshot length the config API will accept, so a fat-fingered 0 can't
// leave nothing to freeze. 4096 frames = ~43 ms at 96 kHz.
inline constexpr size_t kCaptureMinFrames = 4096;

// Default analyze/snapshot length on startup — a freeze grabs this much unless the config API
// changes it. Well under the ceiling so a fresh freeze is quick; raise it per-session as needed.
inline constexpr double kCaptureDefaultSeconds = 10.0;

// GET /api/capture/window: at most this many min/max columns; a window of len <= 2 x cols comes
// back raw, so raw tops out at twice this.
inline constexpr unsigned kWindowMaxCols = 2048;

// GET /api/capture/wav: the body is built in memory (so a lapped ring read is a clean 410, never a
// truncated file), so it is capped, and one is built at a time: a second waits up to
// kWavBuildWaitS for the first (then 429), so it checks MemAvailable with the first's pages
// resident. Read from the ring/snapshot in chunks of kWavChunkFrames frames (all channels), each
// post-validated.
inline constexpr uint64_t kWavMaxBytes = 256ull * 1024 * 1024;
inline constexpr unsigned kWavBuildWaitS = 10;
inline constexpr size_t kWavChunkFrames = 16384;
// A live span may not start within this many seconds of the ring's oldest sample: the writer
// would lap it while the body is read (a 410 every time).
inline constexpr double kWavLiveMarginS = 2.0;

// GET /api/genie/sync: calls are serialised (freeze to resume); a second waits this long, then 429.
inline constexpr unsigned kSyncWaitS = 10;

// The scope's envelope: 200 min/max columns per second of capture, 480 frames each at 96 kHz, and
// 60 s of history. Counted in seconds rather than frames so that every rate gets the same history.
inline constexpr unsigned kEnvColumnsPerS = 200;
inline constexpr size_t kEnvColumns = 12000;

// How many frames one envelope column covers at `rate`. Never zero, whatever a config file says the
// rate is: the analysis thread divides by it.
inline constexpr unsigned env_column_frames(unsigned rate) {
  return rate >= kEnvColumnsPerS ? rate / kEnvColumnsPerS : 1;
}

inline constexpr unsigned kSpectrumFft = 8192;
inline constexpr unsigned kSpectrumBins = 240;

inline constexpr size_t kXcorrMaxLen = 1u << 19;
inline constexpr size_t kXcorrMaxFft = 1u << 20;
// Share of the cross-spectrum magnitude within a few bins of its dominant partial's harmonic
// series above which xcorr treats the window as a steady tone (and weighs each crest by the energy
// it overlaps), unless both channels hold an onset: a level rise of kXcorrOnsetRiseDb.
inline constexpr float kXcorrTonalShare = 0.93f;
inline constexpr float kXcorrOnsetRiseDb = 10.0f;

// Denoise (a microphone on an input; InputControl::denoise). Two stages, from Soft up.
//
// First a comb notch at the mains frequency, on the live signal (zero latency, so an output routed
// from the input gets it too): H(z) = (1 - z^-N) / (1 - g z^-N) with N one mains period: zeros at
// DC and every harmonic, ~0.3 Hz wide at g = 0.98, +0.09 dB at most in between. On the bench's two
// USB mics (2026-11-30) hum was 99 % of the noise and this took it from -30 / -44 dBFS to -58: g
// 0.99 and up already lost the drifting mains (-54..-44), and the notch's echo of a stimulus one
// period later is 1 - g. Settles with a time constant of 1 / (1 - g) periods (1 s at 50 Hz): -40 dB
// ~4.6 s after it is switched on. A steady tone on a mains harmonic (1 kHz, 3 kHz) is notched out
// with the hum; 996.09375 Hz passes.
//
// Then mic-radio's spectral denoiser (denoiser.h), on the capture axis only: STFT with 2048-point
// Hann frames at 48 kHz (4096 at 96 kHz: 23.4 Hz bins either way), hop a quarter frame; the noise
// per bin is the minimum of the smoothed power over the last ~2 s (minimum statistics), a
// decision-directed Wiener gain floored at the level's depth, smoothed across frequency (widely
// above 2 kHz) and in time (opens in ~20 ms, closes in ~100 ms). Latency one frame (42.7 ms),
// which the engine compensates: an index is still one instant on every column.
//
//   level   depth  oversub   mic-radio README: steady hiss  speech
//   soft    12 dB  1.5                          -11 dB      -1.6 dB
//   medium  20 dB  2.5                          -20 dB      -2.4 dB
//   hard    36 dB  4                            -35 dB      -3.1 dB
//
// Anything steady is noise to it: a steady tone or the noise generator fades out within ~2 s.
inline constexpr float kHumCombPole = 0.98f;
inline constexpr unsigned kMainsDefaultHz = 50;
// From Medium up, xcorr weights each frequency by how far it rises above its own steady floor:
// G = max(0, 1 - k * median / mean) over overlapping segment spectra, per channel, k this
// strength. Stationary noise (hiss, hum, a fan) has median ~ 0.7 * mean and drops out; a ping or
// music lifts the mean over the median and stays. On those mics with the hum removed, a -35 dBFS
// tick 45 ms apart measured right 0/10 unweighted, 2/10 at k = 1, 10/10 at 1.5, 2 and 3.
inline constexpr float kDenoiseMediumStrength = 1.5f;
inline constexpr float kDenoiseHardStrength = 3.0f;
inline constexpr size_t kDenoiseSegMin = 256;   // segment length bounds (power of two); the
inline constexpr size_t kDenoiseSegMax = 8192;  // window is cut in ~31 overlapping segments
inline constexpr size_t kDenoiseMinSegments = 5;  // fewer and there is no floor to estimate

// The spectral stage's numbers, mic-radio's (denoise.js).
inline constexpr unsigned kDenoiseFftAt48k = 2048;  // doubled per doubling of the rate
inline constexpr unsigned kDenoiseOverlap = 4;      // hop = frame / 4
inline constexpr float kDenoisePsdAlpha = 0.7f;     // power smoothing per hop
inline constexpr float kDenoiseBias = 2.5f;         // the minimum's bias back up to the mean
inline constexpr float kDenoisePriorKeep = 0.98f;   // decision-directed a priori SNR
inline constexpr unsigned kDenoiseSubWindows = 8;   // the minimum over 8 sub-windows...
inline constexpr double kDenoiseSubWindowS = 0.25;  // ...of 0.25 s: the last ~2 s
inline constexpr double kDenoiseTauUpS = 0.02, kDenoiseTauDownS = 0.1;  // gain opens, closes
inline constexpr double kDenoiseSmoothOctave = 0.5;     // across frequency, up to half an octave
inline constexpr double kDenoiseSmoothFromHz = 2000.0;  // from here up (neighbours below)
inline constexpr float kDenoiseNoiseMin = 1e-20f, kDenoisePowerMin = 1e-30f;
// Switching fades over this; the first kDenoiseWarmFrames valid frames only seed the smoothed
// power; a run of kDenoiseGapFrames exact zeros (nothing captured: a hole, a cold start) keeps the
// frames around it out of the noise estimate.
inline constexpr unsigned kDenoiseFadeMs = 20, kDenoiseWarmFrames = 4, kDenoiseGapFrames = 64;
inline constexpr float kDenoiseDepthDb[4] = {0.0f, 12.0f, 20.0f, 36.0f};  // by Denoise
inline constexpr float kDenoiseOversub[4] = {0.0f, 1.5f, 2.5f, 4.0f};
// How many columns may run the spectral stage at once. Analog (engine card) columns run on the
// audio thread, so their cap is its CPU: ~1 ms a frame per column on the Pi 3, one frame per block.
inline constexpr unsigned kDenoiseAdcMax = 2;
inline constexpr unsigned kDenoiseMaxColumns = 8;  // all threads together

inline constexpr unsigned kListenChunkFrames = 4096;
inline constexpr unsigned kMaxListenStreams = 12;

// Opus listen path. Opus only accepts 8/12/16/24/48 kHz input, so the 96 kHz ring is decimated
// to 48 kHz and encoded in 20 ms frames. One WebSocket message carries one frame:
// kOpusFrameFrames * (rate / kOpusRate) ring frames -> decimation -> one opus_encode. 4096 was
// never a legal Opus frame size; 960 (@48 kHz) is, which is why the encoded path uses its own
// chunk length rather than kListenChunkFrames.
inline constexpr unsigned kOpusRate = 48000;
inline constexpr unsigned kOpusFrameFrames = 960;  // 20 ms @ 48 kHz — a legal Opus frame size

// Per-mono-channel Opus bitrate. The multichannel stream.ogg scales this by the channel count.
inline constexpr int kListenBitrateDefaultKbps = 96;
inline constexpr int kListenBitrateMinKbps = 16;
inline constexpr int kListenBitrateMaxKbps = 256;

// stream.ogg runs kInputs encoders on one worker thread; cap concurrent multichannel streams
// well below kMaxListenStreams so a handful of them cannot starve the audio/analysis threads.
inline constexpr unsigned kMaxOggStreams = 2;

enum class ListenCodec : uint8_t { Pcm = 0, Opus = 1 };

// Opus needs an integer decimation from the engine rate down to 48 kHz (factor 1 or 2 here).
inline constexpr bool opus_rate_supported(unsigned rate) {
  return rate == kOpusRate || rate == 2 * kOpusRate;
}

inline constexpr size_t kPingLogEntries = 64;

// ---- Network audio input -------------------------------------------------------------------
//
// A remote packet carries the absolute sample index it should be heard at, and the receiver
// writes it into a per-channel timeline at exactly that index. Ordering and duplication sort
// themselves out; loss is a hole; a packet that misses its slot is dropped and counted.
inline constexpr uint16_t kNetPort = ST_DEFAULT_PORT;
// The base port, clamped so that base + the most network inputs a run can have, the last
// per-channel port, still exists.
inline constexpr int kNetPortMin = 1;
inline constexpr int kNetPortMax = 65535 - static_cast<int>(kMaxInputs);
inline constexpr uint32_t kNetProtoVersion = ST_NET_PROTO_VERSION;

// Every local capture frame is held back by this much before entering the ring, so that ring
// index n means the same real-world instant on a network channel as on an ADC channel. Zero
// when no network input is enabled, which keeps the local-only device bit-identical to before.
inline constexpr unsigned kNetDelayDefaultMs = 1000;
inline constexpr unsigned kNetDelayMinMs = 0;
inline constexpr unsigned kNetDelayMaxMs = 2000;

// The block the network write guard is counted in: two of these ahead of the reader (see
// NetAudioServer::guard_frames), whatever period the engine runs. A guard that grew with the
// period would drop every packet of a short net.delay_ms (21 to 43 ms) as late.
inline constexpr unsigned kNetGuardPeriod = 1024;

// Longest a reconnecting sender waits for the stale connection holding its run to let go, once that
// connection has been shut down. Well inside the plugin's 2 s wait for its HELLO_ACK.
inline constexpr int kNetTakeBackMs = 1000;
// A connected stream reads as "streaming" while its last audio is no older than this.
inline constexpr uint64_t kNetStreamingNs = 1000000000ull;
// A stream that has sent no audio for this long is disconnected and its inputs freed.
inline constexpr uint64_t kNetIdleDropMs = 30ull * 60 * 1000;
// A channel no sender has been on for this long is forgotten (net.forget_after_min; 0 = never),
// as DELETE /api/net/channels/{n} would. The longest it can be set to is a week.
inline constexpr unsigned kNetForgetDefaultMin = 30;
inline constexpr unsigned kNetForgetMaxMin = 7 * 24 * 60;
// How many displaced streams (live ones whose run a newer open took over) are remembered.
inline constexpr size_t kNetDisplacedMax = 64;

// Per-channel timeline depth. Two readers sit in it at once — the playout read at n and the
// trailing ring read at n - delay — while the sender writes a delay ahead of playout, so the
// live span is about twice the delay. This has to clear 2 * kNetDelayMaxMs with room over.
inline constexpr unsigned kNetTimelineMs = 6000;
// That depth in frames at `rate`, rounded up to a power of two (the timeline indexes by mask).
inline size_t net_timeline_frames(double rate) {
  const size_t want = static_cast<size_t>(rate * kNetTimelineMs / 1000.0);
  size_t p = 1;
  while (p < want) p <<= 1;
  return p;
}
// The furthest ahead of playout a write may land: half the timeline, the other half being the
// trailing ring read's.
inline uint64_t net_timeline_max_lead(double rate) {
  return static_cast<uint64_t>(rate * kNetTimelineMs / 2000.0);
}

// How long the lead measurement is averaged over before it steers the converter, and how far the
// lead may wander before the stream is simply re-anchored instead. At the trim's authority a
// quarter-second offset would take two minutes to walk off; past that, one discontinuity now is
// better than being wrong for the next two minutes.
inline constexpr double kNetLeadFilterTauS = 2.0;
inline constexpr double kNetResyncS = 0.25;

// How quickly a converter's ratio trim closes a residual offset, and how far it may stray from
// nominal. 0.2% is far more than two crystals can differ by, and small enough that the audio does
// not audibly change pitch while it is being applied. Shared by every clock this device has to
// follow: a network sender's, and every sink's.
inline constexpr double kAsrcTauS = 5.0;
inline constexpr double kAsrcTrimMax = 0.002;

// Frames per audio packet. Small on purpose: a clock probe queued behind one of these on a
// 100 Mbit link waits under ~80 us, i.e. under ten samples of timing error at 96 kHz.
inline constexpr unsigned kNetPacketFrames = ST_PACKET_FRAMES;
inline constexpr unsigned kNetMaxPacketFrames = 4096;

// ---- Sinks: every playback device other than the engine card ------------------------------
//
// HDMI, a Pi's 3.5 mm jack, a USB interface: each plays the same buses and routed inputs as the
// engine card's outputs, rendered by the audio thread at the same n and handed to a thread of its
// own through a ring. None of them runs on the engine's clock, so that thread follows it with a
// trimmed sample-rate converter, as a network input does.
//
// A sink has up to 8 channels: all HDMI carries as plain PCM (7.1). Its ring and routing are always
// that wide, so a change of layout only reopens its PCM; the audio thread renders the channels in
// play into their PCM slots and zeroes the rest. There are up to kMaxSinks of them, each made when
// a device is found for it and kept for the life of the process.
inline constexpr unsigned kMaxSinkWidth = 8;
inline constexpr unsigned kMaxSinks = 8;

// The rate a PCM is opened at unless its config says otherwise. 48 kHz because every HDMI sink and
// nearly every USB device accepts it: HDMI drivers advertise anything up to 192 kHz whatever the
// TV can actually play, so asking for more "succeeds" even when the sink then resamples or drops it
// out of sight. The choices are HDMI's own audio rates; the converter takes the engine's rate to
// any of them, and a device is offered those of them it accepts.
inline constexpr unsigned kSinkRateDefault = 48000;
inline constexpr unsigned kSinkRates[] = {32000, 44100, 48000, 88200, 96000, 176400, 192000};

// Handoff ring, in engine frames: 2^16 is 0.68 s at 96 kHz, 2 MB pinned at 8 channels. The reader
// sits a few periods behind the writer, so this only has to outlast a stall of its thread.
inline constexpr size_t kSinkRingFrames = 1u << 16;

// The PCM's own buffering. The Pi's firmware driver reports its position in coarse steps, so
// generous periods are worth more than a few milliseconds of latency: what a delay measurement needs is for
// the latency to be constant, not small.
inline constexpr unsigned kSinkPeriodMs = 20;
inline constexpr unsigned kSinkPeriods = 4;

// How far behind the card's current sample the reader aims, in engine periods, on top of the
// PCM's buffer itself. The engine publishes a whole period at a time, so the reader needs at least
// one period of slack to never find its next chunk not yet written; three leaves room for
// scheduling jitter.
inline constexpr unsigned kSinkRingLagPeriods = 3;

// Past this much latency error the output is re-anchored rather than walked back by the trim.
inline constexpr double kSinkResyncS = 0.05;

// How long after an anchor the latency readings are ignored. A driver that has just started
// reports its queue in a transient way for the first few periods — measured under PipeWire at
// 70 ms short — and letting that prime the filter trips a resync against nothing.
inline constexpr double kSinkSettleS = 0.5;

// Below the audio thread (80): a hiccup on a sink must never cost the engine a block.
inline constexpr int kSinkRtPriority = 60;

// ---- Device inputs: every capture device other than the engine card ----------------------------
//
// A USB interface's inputs, the VIM3L's HDMI loopback: captured on the device's own thread and
// clock, and placed on the engine's axis through a trimmed converter, into ring columns reserved for
// them at startup: every column the network inputs leave, as far as RAM goes. Analysis skips the
// ones no device has been on yet.
//
// While any is bound the capture axis is held back at least this much, so a frame captured now has
// arrived before the ring reads it: the driver's period and queue, the converter's chunk and the
// timeline's guard of two engine blocks all fit in it. The engine holds the axis back this much plus
// the denoiser's latency (denoise_fft_size), so a device channel written that much earlier while
// denoised keeps the same margin.
inline constexpr unsigned kDeviceInputDelayMs = 150;
// Device-input columns the network inputs always leave free, one stereo interface's worth. How many
// there are past that is down to RAM (main.cpp) and board.json's optional device_inputs cap.
inline constexpr unsigned kDeviceInputsMin = 2;
// The capture PCM's own buffering: short periods, so a frame waits in the driver as little as
// possible, and enough of them to ride out a stall of its thread.
inline constexpr unsigned kInputPeriodMs = 10;
inline constexpr unsigned kInputPeriods = 8;

// ---- Bluetooth --------------------------------------------------------------------------------
//
// The Pi's own radio in both A2DP roles, with BlueZ running it and bluez-alsa carrying the audio.
// A speaker is a sink (sink_out.h) on bluez-alsa's playback PCM; a phone playing to the device is a
// sender on the network channels, read from bluez-alsa's capture PCM. A2DP is
// stereo both ways.
inline constexpr unsigned kBtChannels = 2;

// The bluez-alsa PCM for "the most recently connected device" of whichever direction it is opened
// in. An output pointed at a particular speaker names its address instead.
inline constexpr const char* kBtDefaultDevice = "bluealsa:DEV=00:00:00:00:00:00,PROFILE=a2dp";

// The Bluetooth output is a sink like any other, under this id: in /api/sinks, in config.json's
// "sinks", and in the console. It is not a hardware device the scan finds, so it is added by name.
inline constexpr const char* kBtSinkId = "bluetooth";

// How long the device stays visible to a phone's scan once made discoverable. 0 means until it is
// turned off, which BlueZ allows; the ceiling only keeps a typo from leaving it visible for days.
inline constexpr unsigned kBtDiscoverableDefaultS = 180;
inline constexpr unsigned kBtDiscoverableMaxS = 3600;

// A scan stops by itself after this long. Inquiry shares the radio with any running A2DP link, and
// on a Pi 3 with Wi-Fi as well, so one left running by a forgotten browser tab would cost audio.
inline constexpr unsigned kBtScanS = 60;

// BlueZ gives an agent about a minute to answer before it gives up on the pairing itself. Ours
// expires a little sooner, so the console never offers an answer nobody is waiting for.
inline constexpr unsigned kBtRequestTimeoutS = 55;

// How long a pairing or a connection may take before it is reported as failed. Pairing includes
// the time the other side's user takes to tap "Pair".
inline constexpr unsigned kBtPairTimeoutS = 60;
inline constexpr unsigned kBtConnectTimeoutS = 30;

// The bluez-alsa capture PCM's own buffering, for a phone's audio coming in. The input thread reads
// it as soon as anything arrives, so this only has to outlast that thread being late; the radio's
// jitter is absorbed downstream, by the alignment delay.
inline constexpr unsigned kBtInputPeriodMs = 20;
inline constexpr unsigned kBtInputPeriods = 10;

// "Genie" convenience helpers (GET /api/genie/sound, GET /api/genie/sync).
inline constexpr float kGenieSoundThresholdDb = -60.0f;  // peak_db above this reads as "sound"
// genie/sound `playing` also needs the 100 ms RMS above this: an idle analog input's noise floor
// peaks above kGenieSoundThresholdDb with its RMS far below.
inline constexpr float kGeniePlayingRmsDb = -60.0f;
// genie/sound tone.match: how far tone.freq_hz may sit from expect_hz.
inline constexpr double kGenieToneTolHz = 5.0;

// GET /api/genie/wait: how long a condition must hold by default, the default and longest wait,
// how often it looks (the analysis refresh), and how many may block at once. Each pending wait
// parks one web worker; the pool has kThreadsMin..kThreadsMax (webserver.cpp), so a capped few
// can never starve the console and the other requests.
inline constexpr uint64_t kGenieWaitHoldMs = 300;
inline constexpr double kGenieWaitTimeoutS = 20.0;
inline constexpr double kGenieWaitMaxTimeoutS = 120.0;
inline constexpr unsigned kGenieWaitTickMs = 100;
inline constexpr unsigned kGenieMaxWaits = 8;

// GET /api/genie/watch: the span's analysis defaults, its limits and how many may run at once.
// A watch reads up to (ring - margin) seconds per input and, for from=now, parks a web worker for
// up to kGenieWatchNowMaxS; two at once keep a Pi 3's cores for the audio and analysis threads.
inline constexpr double kGenieWatchSeconds = 10.0;
inline constexpr double kGenieWatchMarginS = 3.0;   // kept between the span's start and the ring's oldest
inline constexpr double kGenieWatchNowMaxS = 60.0;
inline constexpr unsigned kGenieMaxWatches = 2;
inline constexpr unsigned kGenieWatchMaxInputs = 16;
inline constexpr size_t kGenieWatchMaxEvents = 200;
inline constexpr double kGenieWatchBlockMs = 10.0;
inline constexpr size_t kGenieWatchChunkFrames = 8192;  // ring read per chunk, all channels
inline constexpr double kGenieWatchMergeMs = 2.0;  // one sender's channels: events this close are one

// Per-ping xcorr window for GET /api/genie/sync, mirroring the console's Scope auto-measure
// (app.js PING_* constants): the window runs from a ping's emission up to just before the next, so
// it holds exactly one arrival wherever the loopback delay lands it — a fixed window centred on the
// emission misses the arrival once the loopback exceeds it.
inline constexpr uint64_t kPingWinGuard = 64;      // trim off the next emission -> one ping per window
inline constexpr uint64_t kPingMinWindow = 4096;   // a ping this near the buffer end can't be trusted
inline constexpr float kPingMinPeak = 0.05f;       // below this the correlation is noise, not an arrival
inline constexpr double kSpeedOfSound = 343.0;     // m/s: a measured lag as a distance (lag_m)

// GET /api/genie/sync mode=sliding (music, radio, anything that is not the tester's ping): windows
// across the snapshot, each xcorr'd on its own. At most this many per call, spread evenly, so a
// long snapshot stays a ~1 s call on a Pi 3 (one 16384-sample window is a 32768-point FFT set).
inline constexpr size_t kSyncMaxWindows = 200;
inline constexpr uint64_t kSyncMinWindow = 256;
inline constexpr double kSyncQuietDb = -60.0;       // a window with either channel's RMS below: skipped
inline constexpr double kSyncMinConfidence = 1.5;   // default min_confidence for a window to count
inline constexpr int kSyncTrustMinWindows = 10;    // sliding: kept windows a trusted summary needs
// mode=auto uses the pings when at least this many arrive on the pair with confidence >=
// min_confidence, else the sliding windows.
inline constexpr size_t kSyncAutoMinPings = 3;

// The Octo's playback queue: the engine primes it with this many periods of silence before the
// first read returns, so a block written for ring index n leaves the DAC that many periods later.
inline constexpr unsigned kOctoPrefillPeriods = 3;
// What the CS42448's digital filters add on top, DAC and ADC together, in frames: an OUT looped
// into an IN shows up kOctoPrefillPeriods periods plus this after the block was rendered
// (measured on the bench at 96 kHz: 3090 frames at period 1024).
inline constexpr unsigned kOctoConverterFrames = 18;
// How far ahead of the engine card the generators may be rendered for a sink that holds more
// latency than the card (HDMI ~112 ms against the Octo's ~32): a sink further behind than this
// is aligned only this far.
inline constexpr double kGenAheadMaxS = 1.0;
// A device's sync delay (board.json's plus the operator's, PUT /api/sinks/{id} or
// /api/sources/{id}): latency it adds that its driver does not report, in ms, within this either way.
inline constexpr float kSyncDelayMaxMs = 1000.0f;

}  // namespace st
