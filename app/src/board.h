#pragma once

#include <map>
#include <string>

namespace st {

// What the image says about a device the daemon will find on this board: the rest of what it
// knows about a device comes from ALSA when it is found.
struct DeviceHint {
  std::string label;    // what the console calls it, instead of the driver's name for the card
  bool hdmi = false;    // offer HDMI's speaker layouts: needed only where the driver's names do
                        // not say HDMI
  bool hidden = false;  // not offered at all: a PCM the board wires to nothing
  // The device's own calibration, in ms: latency its playback (output) or capture (input) adds
  // that its driver does not report, measured once for the board's built-in devices (the Pi's
  // HDMI and line out). The operator's sync delay adds to it.
  float output_delay_ms = 0.0f;
  float input_delay_ms = 0.0f;
  // The most playback channels the board wires out, 0 for what the driver offers: the Pi's 3.5 mm
  // jack is stereo, though bcm2835 accepts up to eight.
  unsigned channels = 0;
};

// The board, as /etc/soundtester/board.json describes it: the part of the setup that belongs to
// the image rather than to the operator, so it is never saved over.
//
// The engine card is the one exception to finding every device at runtime. Its capture paces the
// engine and its playback is snd_pcm_link()ed to it, so it is decided before anything starts: the
// Octo on a Pi. A board without one leaves engine_device empty, a timer paces the engine, and
// every device it has is a sink.
struct Board {
  std::string engine_device;
  unsigned capture_channels = 8;  // TDM slots in one capture frame on the engine card
  unsigned rate = 48000;
  unsigned period = 1024;
  unsigned periods = 4;
  // Most ring columns kept for capture devices found at runtime (a USB interface's inputs), each
  // costing a ring's worth of pinned RAM whether or not anything is plugged in. 0: no cap, every
  // column the network inputs leave (up to kMaxInputs) that RAM still has a ring for.
  unsigned device_inputs = 0;
  // The board has a Bluetooth radio, and the image BlueZ and bluez-alsa to run it: the daemon then
  // manages it and offers the Bluetooth sink and input.
  bool bluetooth = false;
  // A general-purpose machine rather than the appliance (a PC, profile "pc"): the console's reboot
  // and shutdown buttons do nothing, and Bluetooth pairings are left where its own bluetoothd
  // keeps them.
  bool desktop = false;
  // Put every sound card ALSA lists to use. False where something else owns them — a desktop's
  // PipeWire: the daemon then opens only what it is named (--sink, --input), and a hardware
  // device only when it is named that way too.
  bool scan = true;
  std::map<std::string, DeviceHint> devices;  // by device id: "<card id>,<device>"

  // The hint for device `id`, or nullptr.
  const DeviceHint* hint(const std::string& id) const;
};

// Reads a board file. A missing file is a board with no engine card and no hints — a desktop — and
// only a file that exists but cannot be parsed is an error.
bool load_board(const std::string& path, Board* out, std::string* err);

}  // namespace st
