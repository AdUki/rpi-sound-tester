#pragma once

#include <array>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "alsa_devices.h"
#include "alsa_mixer.h"
#include "board.h"
#include "config.h"
#include "device_input.h"
#include "sink_out.h"

namespace st {

class AudioEngine;

// What a slot bound to `d` opens with: `saved`'s layout and rate where the device offers them, else
// the device's defaults, and never HDMI surround above 48 kHz.
struct SinkStart {
  SinkLayout layout = kSinkLayoutDefault;
  unsigned rate = kSinkRateDefault;
};
SinkStart sink_start(const SinkDevice& d, const SinkConfig& saved);

// How many ring columns a capture device takes: stereo where it can do two, else what it must.
unsigned input_columns(const PcmCaps& caps);

// A PCM device as the API lists it: what ALSA reports, and what the daemon does with it.
struct DeviceStatus {
  PcmDevice pcm;
  std::string label;
  bool engine = false;  // the engine card's own
  bool hidden = false;  // board.json says the board wires it to nothing
  int sink = -1;        // the sink slot its playback is on
  int input = -1;       // the first ring column its capture is on
  unsigned input_channels = 0;
  std::string note;     // why it is not used, when it could be ("no free sink slot")
};

// Finds the sound cards ALSA has, at startup and every kScanIntervalMs after, and puts every
// device other than the engine card's to use: its playback on a sink slot (HDMI, a Pi's 3.5 mm
// jack, a USB interface's outputs), its capture on device-input columns (a USB interface's inputs,
// the VIM3L's HDMI loopback). Nothing about a board's devices is compiled in; board.json can only
// name one, mark it HDMI or hide it.
//
// A device keeps its slot and its columns for the life of the process, so one that is unplugged
// and plugged back in finds its routing where it left it: its threads just cannot open it in
// between. A slot's output and ring, and an input's timelines, are made on this thread when the
// device is found and handed to the engine by an atomic store, so a device found later never
// makes the audio thread allocate or wait; nothing is freed before the engine has stopped.
class Devices {
 public:
  // `engine_device` is the engine card's ALSA name, "" for none; every PCM on that card is the
  // engine's. `extra_sinks` and `extra_inputs` are ALSA names to play to and capture from although
  // no scan finds them: a desktop's "pipewire", say. A name in both is one device.
  // `hw_gain_restore`: an appliance, where each device's saved volume is set again and its switch
  // turned on whenever it is found. A workstation's mixers are only read until a PUT sets one.
  Devices(Control& ctl, AudioEngine& engine, const Board& board, std::string engine_device,
          std::vector<std::string> extra_sinks, std::vector<std::string> extra_inputs = {},
          bool hw_gain_restore = false);
  ~Devices();
  Devices(const Devices&) = delete;
  Devices& operator=(const Devices&) = delete;

  // A sink no scan finds, under an id of its own and with what it offers already decided: the
  // Bluetooth output, on a bluez-alsa PCM, which ALSA lists nowhere. It is bound by the first scan
  // like any device, and is always present. Before start().
  void add_fixed_sink(SinkDevice d);
  // Points fixed sink `id` at another ALSA name: the Bluetooth output at another speaker. A running
  // output reopens on it. False when there is no such sink.
  bool retarget(const std::string& id, const std::string& alsa);
  // The bound slot of the sink with device id `id`, or -1.
  int slot_of(const std::string& id) const;

  struct SyncDelay {
    float ms = 0.0f;       // the operator's
    float builtin = 0.0f;  // board.json's
  };
  // Takes the saved settings of every sink and the saved sync delay of every capture device, binds
  // every device present now, and keeps looking for devices that come and go until stop().
  void start(const std::map<std::string, SinkConfig>& saved,
             const std::map<std::string, float>& input_sync_ms = {},
             const std::map<std::string, HwGainLevel>& input_hw_gain = {});
  // What the devices' own controls are opened with: ALSA's, unless a test stands in. Before
  // start().
  void set_mixer_factory(std::function<std::unique_ptr<MixerBackend>()> f) {
    mixer_factory_ = std::move(f);
  }

  // A device's sync delay: latency it adds that its driver does not report, in ms. The operator's
  // part, which adds to board.json's (builtin), and is kept for a save. A sink is fed that much
  // earlier, a capture device's audio placed that much earlier. False for no such device.
  bool set_sink_sync_delay(const std::string& id, float ms);
  bool set_input_sync_delay(const std::string& id, float ms);
  SyncDelay sink_sync_delay(const std::string& id) const;
  SyncDelay input_sync_delay(const std::string& id) const;
  // For a save: every capture device's operator sync delay ever set.
  std::map<std::string, float> input_sync_configs() const;

  // A device's own volume (HwGain): its controls, the one in use and its level. A device with no
  // ALSA card of its own (Bluetooth, a plugin) has none: hw_gain() is then {} and has_hw false.
  HwGainInfo sink_hw_gain(unsigned slot, bool* has_hw = nullptr) const;
  enum class HwSet { Ok, NoDevice, Unavailable, NoControl, Failed };
  // Picks the control and/or sets the level of device `id`'s own capture or playback volume. Runs
  // on the caller's thread, outside every lock of Devices: a USB control can take a while.
  HwSet set_input_hw_gain(const std::string& id, const HwGainRequest& r, std::string* err);
  HwSet set_sink_hw_gain(const std::string& id, const HwGainRequest& r, std::string* err);
  // For a save: every capture device's own volume, bound ones as they are now.
  std::map<std::string, HwGainLevel> input_hw_gain_configs() const;
  void stop();

  struct Sink {
    unsigned slot = 0;
    SinkDevice device;
    bool present = false;  // found by the last scan
  };
  // The bound slots, in slot order.
  std::vector<Sink> sinks() const;
  // A bound slot's output: one of sinks()'s, which is what makes it exist.
  SinkOutput& output(unsigned slot) { return *outputs_[slot]; }
  // The name config.json gives channel `ch` of slot `slot`'s device.
  std::string channel_name(unsigned slot, unsigned ch) const;

  struct Source {
    std::string id;
    std::string label;
    unsigned first = 0;  // its first ring column
    unsigned channels = 0;
    bool present = false;
    DeviceInputStatus status;
    SyncDelay sync;
    bool has_hw = false;  // it has an ALSA card whose controls hw_gain is about
    HwGainInfo hw_gain;
  };
  // The bound device inputs, in column order.
  std::vector<Source> sources() const;

  // Every PCM device the last scan found.
  std::vector<DeviceStatus> devices() const;
  // For a save: the settings of every sink ever configured, bound ones as they are now.
  std::map<std::string, SinkConfig> sink_configs() const;
  uint64_t pinned_bytes() const;

  static constexpr unsigned kScanIntervalMs = 2000;

 private:
  // A device's volume for the scan to look at outside m_; columns 0 for a sink.
  struct HwJob {
    HwGain* hw;
    bool present;
    unsigned first, columns;
  };
  // A capture volume that moved by a known dB tells each of the input's columns
  // (InputControl::level_step_db), so its Denoise keeps its noise estimate.
  void note_level_step(const HwGainMove& moved, unsigned first, unsigned columns);

  struct Input {
    std::string id, label;
    unsigned first = 0;
    bool present = false;
    std::unique_ptr<DeviceInput> in;
    std::unique_ptr<HwGain> hw;  // its card's capture volume; none without a card
  };

  // A device named on the command line.
  struct Extra {
    std::string id;    // its device id when it is a hardware device, else the name itself
    std::string alsa;
    bool playback = false;
    bool capture = false;
  };

  void loop();
  void scan();
  // Puts `d` on free slot `slot` with its saved settings. m_ held.
  void bind_sink_locked(unsigned slot, const SinkDevice& d);
  SinkDevice sink_device(const PcmDevice& pcm, unsigned pcms_on_card) const;
  std::string label(const PcmDevice& pcm, unsigned pcms_on_card) const;
  // The first of `count` adjacent free device-input columns, or -1. m_ held.
  int free_columns_locked(unsigned count) const;

  Control& ctl_;
  AudioEngine& engine_;
  const Board& board_;
  const std::string engine_card_;  // card id; "" for none
  const bool hw_gain_restore_;
  std::function<std::unique_ptr<MixerBackend>()> mixer_factory_ = make_alsa_mixer;
  std::vector<Extra> extra_;
  std::vector<SinkDevice> fixed_;  // under m_ once started

  mutable std::mutex m_;  // guards everything below; outputs_[s] is written once, under it
  std::array<std::unique_ptr<SinkOutput>, kMaxSinks> outputs_;
  std::array<Sink, kMaxSinks> bound_{};
  std::array<bool, kMaxSinks> used_{};
  std::vector<Input> inputs_;
  std::array<bool, kMaxInputs> column_used_{};
  std::map<std::string, SinkConfig> saved_;
  std::map<std::string, float> input_sync_;
  // A bound slot's card's playback volume, made with the slot and never freed before ~Devices, so
  // a pointer taken under m_ stays good once it is released. None without a card.
  std::array<std::unique_ptr<HwGain>, kMaxSinks> sink_hw_;
  // config.json's capture volumes; the bound devices' own are in their HwGain.
  std::map<std::string, HwGainLevel> input_hw_gain_;
  std::vector<DeviceStatus> devices_;
  // The HwGain of device `id` in one direction, or nullptr; *found: the device is bound. m_ held.
  HwGain* input_hw_locked(const std::string& id, bool* found) const;
  HwGain* sink_hw_locked(const std::string& id, bool* found) const;
  // A HwGain for the card of `alsa`, or nullptr for a name that is no card's.
  std::unique_ptr<HwGain> make_hw_gain(const std::string& who, const std::string& alsa,
                                       MixerDir dir, std::optional<HwGainLevel> saved) const;
  static HwSet hw_set(HwGain* hw, bool found, const HwGainRequest& r, std::string* err,
                      HwGainMove* moved = nullptr);
  // board.json's calibration plus the operator's, as engine frames. m_ held.
  int32_t sync_frames_locked(float builtin_ms, float ms) const;

  std::thread thread_;
  bool running_ = false;  // under wake_m_
  std::mutex wake_m_;
  std::condition_variable wake_;
};

}  // namespace st
