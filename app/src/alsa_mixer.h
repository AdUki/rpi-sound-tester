#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "config.h"

namespace st {

// A device's own volume: the ALSA simple control on its card that sets how loud it captures (a
// USB mic's preamp) or plays (a USB interface's or the Pi's output level), ahead of or after
// everything the tester does digitally. The engine card's codec is never one: it is held at 0 dB.

enum class MixerDir { Capture, Playback };

// One simple control as ALSA lists it.
struct MixerElemInfo {
  std::string name;
  unsigned index = 0;
  bool common_volume = false;  // one volume for both directions ("Mic Boost")
  bool playback_volume = false;
  bool capture_volume = false;
  bool playback_switch_on = false;  // for the sidetone log
};

// What the API and config call a control: "Mic", or "Capture,1" past the first of a name.
std::string mixer_control_name(const MixerElemInfo& e);
// Whether the control has a volume in `dir`: what the console offers to pick from.
bool mixer_elem_has_volume(const MixerElemInfo& e, MixerDir dir);
// The control a device gets when nobody has picked one: one of a few names a driver uses for its
// level, else the only candidate, else on a USB device the first. -1 for none. A capture control
// has a capture volume; a playback one only a playback volume and a name that is not an input's
// (a USB mic's "Mic" Playback Volume is its sidetone, not the output).
int pick_mixer_elem(const std::vector<MixerElemInfo>& elems, MixerDir dir, bool usb);
// A playback volume that plays an input back (sidetone, loopback): never written, logged when on.
bool mixer_elem_is_monitor(const MixerElemInfo& e);

// A control's range as the slider has it: dB where the driver has a scale, else % of the raw
// range. `raw_min` is the quietest step that is not mute: the daemon never sets the mute step.
struct MixerScale {
  bool usable = false;
  bool db = false;
  long raw_min = 0, raw_max = 0;
  float min = 0.0f, max = 0.0f;
};
// lo..hi is the raw range, mdb_* its dB in 1/100 dB (mdb_lo_next: of lo + 1). A playback control
// stops at 0 dB: above it a digital volume clips.
MixerScale mixer_scale(long lo, long hi, bool has_db, long mdb_lo, long mdb_hi, long mdb_lo_next,
                       MixerDir dir);
float mixer_percent(long raw, long lo, long hi);         // clamped 0..100
long mixer_raw_of_percent(float pct, long lo, long hi);  // clamped, rounded
// The nearer of the two raw steps around a wanted dB, a tie going down; never one above mdb_max.
long mixer_pick_raw(long want, long raw_down, long mdb_down, long raw_up, long mdb_up,
                    long mdb_max);

// A device's control as the API reports it.
struct HwGainInfo {
  std::vector<std::string> controls;  // every one with a volume in this direction
  std::string control;                // the one in use, "" for none
  bool available = false;             // `control` is open: the rest is its state
  std::string unit;                   // "dB" | "%"
  float value = 0.0f, min = 0.0f, max = 0.0f;
  bool muted = false;  // at the mute step, or switched off
  std::string why;     // why there is no control in use
};

// How far a dB control moved the level between two reports, for an input's Denoise
// (InputControl::level_step_db): 0 where that cannot be told (a percent control, another pick, a
// (un)mute, nothing open).
float hw_gain_step_db(const HwGainInfo& before, const HwGainInfo& after);

// The level steps one service() or apply() saw. Each change is read, and so counted, by exactly one
// call: the one holding the card when it was read.
struct HwGainMove {
  float outside_db = 0.0f;  // made elsewhere (alsamixer), seen only now
  float own_db = 0.0f;      // the request's own
};

// What a PUT asks: pick a control ("" for none), set its level, or both, in that order.
struct HwGainRequest {
  bool has_control = false;
  std::string control;
  bool has_value = false;
  float value = 0.0f;
};

// What HwGain asks of ALSA; a test stands in for the card.
struct MixerCard {
  int index = -1;
  int pcms = 0;  // PCM devices in the direction asked
  bool usb = false;
};
class MixerBackend {
 public:
  virtual ~MixerBackend() = default;
  virtual int card_index(const std::string& card) = 0;                  // < 0: no such card
  virtual int card(const std::string& card, MixerDir dir, MixerCard* out) = 0;  // < 0 errno
  virtual int open(const std::string& card) = 0;                        // < 0 errno
  virtual void close() = 0;
  virtual std::vector<MixerElemInfo> elements() = 0;
  // Selects the control every call below is about, and watches it for removal. False: not there.
  virtual bool select(const std::string& name, unsigned index) = 0;
  virtual void deselect() = 0;
  struct Range {
    long lo = 0, hi = 0;
    bool has_db = false;
    long mdb_lo = 0, mdb_hi = 0, mdb_lo_next = 0;
  };
  virtual int range(MixerDir dir, Range* out) = 0;
  virtual int db_to_raw(MixerDir dir, long mdb, int rounding, long* raw) = 0;
  virtual int raw_to_db(MixerDir dir, long raw, long* mdb) = 0;
  virtual bool has_switch(MixerDir dir) = 0;  // capture: and not an exclusive one
  virtual int get(MixerDir dir, long* raw, bool* switch_on) = 0;  // the first channel
  virtual int set(MixerDir dir, long raw) = 0;                    // every channel
  virtual int switch_on(MixerDir dir) = 0;
  // Takes the card's pending events. < 0: the card is gone, or the selected control was removed
  // or changed shape.
  virtual int events() = 0;
};
std::unique_ptr<MixerBackend> make_alsa_mixer();

// One bound device's control in one direction. Opened, refreshed and closed by the Devices scan,
// set from the web thread; every ALSA call runs under one mutex, so the last one wins, and nothing
// here is ever on the audio thread's path.
class HwGain {
 public:
  // `who` names it in the log ("input Device,0"). `writes`: an appliance, where the saved level
  // is restored and the switch turned on whenever the device is found; elsewhere only a PUT writes.
  // `saved` is the operator's pick and level from config.json.
  HwGain(std::string who, std::string card, MixerDir dir, bool writes,
         std::optional<HwGainLevel> saved, std::unique_ptr<MixerBackend> backend);
  ~HwGain();
  HwGain(const HwGain&) = delete;
  HwGain& operator=(const HwGain&) = delete;

  // One scan's worth: opens the card when it is present, follows changes made elsewhere
  // (alsamixer), closes it when it is gone or fails. `moved`: the step made elsewhere.
  void service(bool present, HwGainMove* moved = nullptr);
  enum class Set { Ok, Unavailable, NoControl, Failed };
  // Unavailable: the card's controls are not open, or no control is picked for a level. NoControl:
  // the card has no such control. Failed: ALSA refused, and the card is closed until the next scan.
  // A level is set from the control as it is read just before, so `moved` keeps a step made
  // elsewhere since the last scan apart from the request's own.
  Set apply(const HwGainRequest& r, std::string* err, HwGainMove* moved = nullptr);
  void close();
  HwGainInfo info() const;
  // The pick and level a save keeps: the operator's, or what was read. Kept across a close.
  std::optional<HwGainLevel> level() const;

 private:
  enum class Open { Ok, Retry };
  void service_locked(bool present);
  // `seen`: the control as read before a level is written, where it was.
  Set apply_locked(const HwGainRequest& r, std::string* err, std::optional<HwGainInfo>* seen);
  Open open_locked();
  // Selects elems_[i] (-1: none). False when its range is of no use.
  bool select_locked(int i);
  int read_locked();
  int write_locked(float value);
  void close_locked(const std::string& why);
  void log_retry_locked();
  // Lists the card's controls again. False when the selected one is no longer among them.
  bool refresh_elements_locked();
  void publish_locked();
  int find_locked(const std::string& control) const;

  const std::string who_, card_;
  const MixerDir dir_;
  const bool writes_;
  std::unique_ptr<MixerBackend> be_;

  mutable std::mutex op_m_;  // every backend call, and the fields below up to info_m_
  bool open_ = false;
  bool user_set_ = false;  // a PUT set a level: put it back when the device returns, anywhere
  int card_index_ = -1;
  MixerCard card_info_;
  std::vector<MixerElemInfo> elems_;
  int sel_ = -1;
  MixerScale scale_;
  bool has_switch_ = false;
  std::string why_;
  std::string logged_why_;
  // What read_locked() found.
  float value_ = 0.0f;
  bool muted_ = false;

  mutable std::mutex info_m_;  // after op_m_ when both
  HwGainInfo info_;
  std::optional<HwGainLevel> level_;
};

}  // namespace st
