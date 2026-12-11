// Devices and the devices' own volumes: one id with a capture and a playback control keeps the two
// apart, a PUT reaches the right one, and a save takes each as it is now. The card is a fake; ALSA
// complains on stderr that it cannot open hw:Fake,0 for audio, which is expected.

#include <map>
#include <string>

#include "audio_engine.h"
#include "board.h"
#include "channel_layout.h"
#include "check.h"
#include "control.h"
#include "devices.h"
#include "fake_mixer.h"
#include "ring_buffer.h"

using namespace st;
using namespace st::test;

namespace {

HwGainRequest r15() {
  HwGainRequest r;
  r.has_value = true;
  r.value = 15.0f;
  return r;
}

void test_one_device_both_directions() {
  ChannelLayout lay;
  lay.device = 2;
  set_channels(lay);
  Control ctl;
  RingBuffer ring(1u << 16, channels().total(), 2048);
  EngineOptions o;
  o.sim = true;
  AudioEngine engine(ctl, ring, o);
  Board b;
  b.scan = false;

  FakeWorld w;
  w.cards["Fake"] = cmedia();
  Devices d(ctl, engine, b, "", {"hw:Fake,0", "null"}, {"hw:Fake,0"}, true);
  d.set_mixer_factory([&w] { return fake_mixer(w); });
  std::map<std::string, SinkConfig> sinks;
  sinks["Fake,0"].hw_gain = HwGainLevel{"Speaker", "dB", -10.0f};
  d.start(sinks, {}, {{"Fake,0", HwGainLevel{"Mic", "dB", 12.0f}}});

  const auto src = d.sources();
  CHECK_EQ(src.size(), 1u);
  if (src.size() == 1) {
    CHECK(src[0].has_hw);
    CHECK_EQ(src[0].hw_gain.control, std::string("Mic"));
    CHECK_NEAR(src[0].hw_gain.value, 12.0, 0.01);
  }
  const int slot = d.slot_of("Fake,0");
  CHECK(slot >= 0);
  bool has = false;
  HwGainInfo g = d.sink_hw_gain(static_cast<unsigned>(slot), &has);
  CHECK(has);
  CHECK_EQ(g.control, std::string("Speaker"));
  CHECK_NEAR(g.value, -10.0, 0.01);
  // Bluetooth, a plugin: no card, no volume.
  d.sink_hw_gain(static_cast<unsigned>(d.slot_of("null")), &has);
  CHECK(!has);

  HwGainRequest r;
  r.has_value = true;
  r.value = 20.0f;
  std::string err;
  const unsigned col = channels().device_base();
  CHECK_NEAR(ctl.inputs[col].level_step_db.load(), 0.0, 1e-6);
  CHECK(d.set_input_hw_gain("Fake,0", r, &err) == Devices::HwSet::Ok);
  // 12 -> 20 dB on the card: each of the device's columns hears of it, for its Denoise.
  CHECK_NEAR(ctl.inputs[col].level_step_db.load(), 8.0, 0.01);
  CHECK_NEAR(ctl.inputs[col + 1].level_step_db.load(), 8.0, 0.01);
  r.value = -20.0f;
  CHECK(d.set_sink_hw_gain("Fake,0", r, &err) == Devices::HwSet::Ok);
  CHECK(d.set_sink_hw_gain("nope", r, &err) == Devices::HwSet::NoDevice);
  CHECK(d.set_input_hw_gain("nope", r, &err) == Devices::HwSet::NoDevice);
  CHECK(d.set_sink_hw_gain("null", r, &err) == Devices::HwSet::Unavailable);
  HwGainRequest pick;
  pick.has_control = true;
  pick.control = "Speaker";
  CHECK(d.set_input_hw_gain("Fake,0", pick, &err) == Devices::HwSet::NoControl);

  // What a save writes: each direction its own.
  const auto in_cfg = d.input_hw_gain_configs();
  CHECK_EQ(in_cfg.size(), 1u);
  if (in_cfg.count("Fake,0")) CHECK(in_cfg.at("Fake,0") == (HwGainLevel{"Mic", "dB", 20.0f}));
  const auto sink_cfg = d.sink_configs();
  CHECK(sink_cfg.count("Fake,0") && sink_cfg.at("Fake,0").hw_gain.has_value());
  if (sink_cfg.count("Fake,0") && sink_cfg.at("Fake,0").hw_gain)
    CHECK(*sink_cfg.at("Fake,0").hw_gain == (HwGainLevel{"Speaker", "dB", -20.0f}));
  CHECK(sink_cfg.count("null") && !sink_cfg.at("null").hw_gain.has_value());

  // Moved down elsewhere (alsamixer) to 10 dB: the denoiser has followed that on its own by the
  // time anyone sees it, so only the PUT's own 10 -> 15 dB reaches it.
  FakeDir& mic = w.cards["Fake"].find("Mic", 0)->cap;
  mic.raw = 2560;
  CHECK(d.set_input_hw_gain("Fake,0", r15(), &err) == Devices::HwSet::Ok);
  CHECK_NEAR(ctl.inputs[col].level_step_db.load(), 13.0, 0.01);
  // Up elsewhere to 20 dB, then back to 15: the swell it has not followed yet, and the PUT's step.
  mic.raw = 5120;
  CHECK(d.set_input_hw_gain("Fake,0", r15(), &err) == Devices::HwSet::Ok);
  CHECK_NEAR(ctl.inputs[col].level_step_db.load(), 13.0, 0.01);
  d.stop();
  CHECK(!d.sink_hw_gain(static_cast<unsigned>(slot)).available);
}

}  // namespace

int main() {
  test_one_device_both_directions();
  return report("test_devices");
}
