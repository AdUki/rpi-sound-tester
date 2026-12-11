// A device's own volume: which control it gets, how a level maps onto the control's steps, and how
// HwGain follows a card that comes, goes, changes under it or refuses.

#include <errno.h>

#include <string>
#include <vector>

#include "alsa_mixer.h"
#include "check.h"
#include "fake_mixer.h"

using namespace st;
using namespace st::test;

namespace {

MixerElemInfo pv(const std::string& name, unsigned index = 0) {
  MixerElemInfo e;
  e.name = name;
  e.index = index;
  e.playback_volume = true;
  return e;
}
MixerElemInfo cv(const std::string& name, unsigned index = 0) {
  MixerElemInfo e;
  e.name = name;
  e.index = index;
  e.capture_volume = true;
  return e;
}
MixerElemInfo both(const std::string& name) {
  MixerElemInfo e = pv(name);
  e.capture_volume = true;
  return e;
}
MixerElemInfo common(const std::string& name) {
  MixerElemInfo e = both(name);
  e.common_volume = true;
  return e;
}

std::string picked(const std::vector<MixerElemInfo>& v, MixerDir d, bool usb) {
  const int i = pick_mixer_elem(v, d, usb);
  return i < 0 ? std::string("-") : mixer_control_name(v[static_cast<size_t>(i)]);
}

std::vector<MixerElemInfo> elems_of(FakeCard c) {
  FakeWorld w;
  w.cards["X"] = c;
  FakeMixer m(w);
  m.open("X");
  return m.elements();
}

void test_pick() {
  const auto cap = MixerDir::Capture, play = MixerDir::Playback;
  // The C-Media: Mic captures, Speaker plays; Mic's playback volume is the sidetone.
  std::vector<MixerElemInfo> cm = elems_of(cmedia());
  CHECK_EQ(picked(cm, cap, true), std::string("Mic"));
  CHECK_EQ(picked(cm, play, true), std::string("Speaker"));
  std::reverse(cm.begin(), cm.end());
  CHECK_EQ(picked(cm, cap, true), std::string("Mic"));
  CHECK_EQ(picked(cm, play, true), std::string("Speaker"));
  CHECK_EQ(picked({both("Mic")}, play, true), std::string("-"));
  CHECK_EQ(picked({pv("Mic")}, play, true), std::string("-"));
  CHECK_EQ(picked({pv("Sidetone")}, play, true), std::string("-"));
  // bcm2835 at 5.15: no PCM, the card's own name, and not USB.
  CHECK_EQ(picked(elems_of(bcm("Headphone", 1)), play, false), std::string("Headphone"));
  CHECK_EQ(picked(elems_of(bcm("HDMI", 0)), play, false), std::string("HDMI"));
  CHECK_EQ(picked({pv("PCM"), pv("Master")}, play, false), std::string("Master"));
  // An unknown name: the only one, or on USB the first.
  CHECK_EQ(picked({pv("Foo")}, play, false), std::string("Foo"));
  CHECK_EQ(picked({pv("Foo"), pv("Bar")}, play, false), std::string("-"));
  CHECK_EQ(picked({pv("Foo"), pv("Bar")}, play, true), std::string("Foo"));
  CHECK_EQ(picked({pv("Line")}, play, true), std::string("-"));
  CHECK_EQ(picked({common("Master")}, play, true), std::string("-"));
  CHECK_EQ(picked({}, play, true), std::string("-"));
  // A laptop's HDA card.
  const std::vector<MixerElemInfo> p = elems_of(pch());
  CHECK_EQ(picked(p, cap, false), std::string("Capture"));
  CHECK_EQ(picked(p, play, false), std::string("Master"));
  CHECK_EQ(picked({cv("Capture", 1), cv("Capture", 0)}, cap, false), std::string("Capture"));
  CHECK_EQ(picked({cv("Line"), cv("Mic")}, cap, false), std::string("Mic"));
  CHECK_EQ(picked({cv("Foo")}, cap, false), std::string("Foo"));
  CHECK_EQ(picked({pv("Speaker")}, cap, true), std::string("-"));

  CHECK(mixer_elem_is_monitor(both("Mic")));
  CHECK(!mixer_elem_is_monitor(pv("Speaker")));
  CHECK_EQ(mixer_control_name(cv("Capture", 1)), std::string("Capture,1"));
  // What the picker offers: every volume in the direction, common ones in both.
  CHECK(mixer_elem_has_volume(common("Mic Boost"), cap));
  CHECK(mixer_elem_has_volume(common("Mic Boost"), play));
  CHECK(!mixer_elem_has_volume(pv("Speaker"), cap));
}

void test_scale() {
  MixerScale s = mixer_scale(0, 7680, true, 0, 3000, 0, MixerDir::Capture);
  CHECK(s.usable && s.db);
  CHECK_NEAR(s.min, 0.0, 1e-6);
  CHECK_NEAR(s.max, 30.0, 1e-6);
  // bcm2835: the bottom step is mute, the top +4 dB, which a playback control never reaches.
  s = mixer_scale(-10239, 400, true, kFakeMute, 400, -10238, MixerDir::Playback);
  CHECK(s.usable && s.db);
  CHECK_EQ(s.raw_min, -10238L);
  CHECK_NEAR(s.min, -102.38, 1e-4);
  CHECK_NEAR(s.max, 0.0, 1e-6);
  CHECK_EQ(s.raw_max, 400L);
  s = mixer_scale(-10239, 400, true, kFakeMute, 400, -10238, MixerDir::Capture);
  CHECK_NEAR(s.max, 4.0, 1e-6);
  // No dB scale, or nothing but mute at the bottom: percent of the raw range.
  s = mixer_scale(0, 31, false, 0, 0, 0, MixerDir::Playback);
  CHECK(s.usable && !s.db);
  CHECK_EQ(s.raw_min, 0L);
  CHECK_NEAR(s.max, 100.0, 1e-6);
  // A mute bottom step is never 0 %: percent starts above it, and mute plus one step is no range.
  s = mixer_scale(0, 4, true, kFakeMute, 0, kFakeMute, MixerDir::Playback);
  CHECK(s.usable && !s.db);
  CHECK_EQ(s.raw_min, 1L);
  CHECK(!mixer_scale(0, 1, true, kFakeMute, 0, 0, MixerDir::Playback).usable);
  CHECK(!mixer_scale(0, 1, true, kFakeMute, 0, kFakeMute, MixerDir::Playback).usable);
  CHECK(!mixer_scale(5, 5, true, 0, 100, 0, MixerDir::Playback).usable);

  CHECK_NEAR(mixer_percent(-11520, -11520, 0), 0.0, 1e-6);
  CHECK_NEAR(mixer_percent(-5760, -11520, 0), 50.0, 1e-6);
  CHECK_NEAR(mixer_percent(0, -11520, 0), 100.0, 1e-6);
  CHECK_NEAR(mixer_percent(9, -11520, 0), 100.0, 1e-6);
  CHECK_EQ(mixer_raw_of_percent(0, -11520, 0), -11520L);
  CHECK_EQ(mixer_raw_of_percent(50, -11520, 0), -5760L);
  CHECK_EQ(mixer_raw_of_percent(100, -11520, 0), 0L);
  CHECK_EQ(mixer_raw_of_percent(170, -11520, 0), 0L);
  CHECK_EQ(mixer_raw_of_percent(-3, -11520, 0), -11520L);

  CHECK_EQ(mixer_pick_raw(-1040, 34, -1100, 35, -1000, 0), 35L);  // nearer
  CHECK_EQ(mixer_pick_raw(-1050, 34, -1100, 35, -1000, 0), 34L);  // a tie goes down
  CHECK_EQ(mixer_pick_raw(-10, 0, -50, 1, 20, 0), 0L);            // never above the top
}

struct Rig {
  FakeWorld w;
  std::unique_ptr<HwGain> make(const std::string& card, MixerDir d, bool writes,
                               std::optional<HwGainLevel> saved = std::nullopt) {
    return std::make_unique<HwGain>("test " + card, card, d, writes, saved, fake_mixer(w));
  }
  FakeDir& play(const std::string& card, const std::string& name) {
    return w.cards[card].find(name, 0)->play;
  }
  FakeDir& cap(const std::string& card, const std::string& name, unsigned i = 0) {
    return w.cards[card].find(name, i)->cap;
  }
};

HwGainRequest value(float v) {
  HwGainRequest r;
  r.has_value = true;
  r.value = v;
  return r;
}
HwGainRequest control(const std::string& c) {
  HwGainRequest r;
  r.has_control = true;
  r.control = c;
  return r;
}

// (a) An appliance: both directions of one device restored, switches on, the sidetone left be.
void test_restore_both_directions() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  auto in = r.make("Device", MixerDir::Capture, true, HwGainLevel{"Mic", "dB", 12.0f});
  auto out = r.make("Device", MixerDir::Playback, true, HwGainLevel{"Speaker", "dB", -10.0f});
  CHECK(!in->info().available);
  in->service(true);
  out->service(true);
  const HwGainInfo gi = in->info(), go = out->info();
  CHECK(gi.available);
  CHECK_EQ(gi.control, std::string("Mic"));
  CHECK_NEAR(gi.value, 12.0, 0.01);
  CHECK_EQ(gi.unit, std::string("dB"));
  CHECK(!gi.muted);
  CHECK_EQ(go.control, std::string("Speaker"));
  CHECK_NEAR(go.value, -10.0, 0.01);
  CHECK_NEAR(go.min, -45.0, 0.01);
  CHECK_NEAR(go.max, 0.0, 0.01);
  CHECK(r.cap("Device", "Mic").sw);
  CHECK(r.play("Device", "Speaker").sw);
  CHECK_EQ(r.play("Device", "Mic").raw, -3840L);  // the sidetone
  // What the picker offers: capture volumes for the input, playback ones (sidetone too) for the
  // output.
  CHECK_EQ(gi.controls.size(), 1u);
  CHECK_EQ(go.controls.size(), 2u);
}

// (b) A workstation: read, never written until asked.
void test_read_only_until_asked() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  r.cap("Device", "Mic").raw = 2560;  // 10 dB
  auto in = r.make("Device", MixerDir::Capture, false, HwGainLevel{"Mic", "dB", 20.0f});
  in->service(true);
  CHECK_EQ(r.w.writes, 0);
  CHECK(!r.cap("Device", "Mic").sw);
  CHECK(in->level() == (HwGainLevel{"Mic", "dB", 10.0f}));
  std::string err;
  CHECK(in->apply(value(15.0f), &err) == HwGain::Set::Ok);
  CHECK(r.w.writes > 0);
  CHECK_NEAR(in->info().value, 15.0, 0.01);
  CHECK(r.cap("Device", "Mic").sw);
  // A level set here is put back when the device returns, even on a workstation.
  r.cap("Device", "Mic").raw = 0;
  in->service(false);
  in->service(true);
  CHECK_NEAR(in->info().value, 15.0, 0.01);
}

// (c) A card with two capture PCMs: no control of its own accord, but one can be picked.
void test_no_default_on_a_shared_card() {
  Rig r;
  r.w.cards["PCH"] = pch();
  auto in = r.make("PCH", MixerDir::Capture, true);
  in->service(true);
  HwGainInfo g = in->info();
  CHECK(!g.available);
  CHECK(g.why.find("2 capture devices") != std::string::npos);
  CHECK_EQ(g.controls.size(), 5u);  // Line, Capture, Capture,1, and both boosts
  const int opens = r.w.opens;
  in->service(true);
  CHECK_EQ(r.w.opens, opens);  // open, not opened again
  CHECK_EQ(r.w.writes, 0);

  std::string err;
  CHECK(in->apply(value(3.0f), &err) == HwGain::Set::Unavailable);
  CHECK(in->apply(control("Nope"), &err) == HwGain::Set::NoControl);
  CHECK(in->apply(control("Capture,1"), &err) == HwGain::Set::Ok);
  g = in->info();
  CHECK(g.available);
  CHECK_EQ(g.control, std::string("Capture,1"));
  CHECK_EQ(r.w.writes, 0);  // a pick alone writes nothing
  CHECK(in->level() == (HwGainLevel{"Capture,1", "dB", g.value}));
  HwGainRequest both_at_once = control("Capture");
  both_at_once.has_value = true;
  both_at_once.value = 6.0f;
  CHECK(in->apply(both_at_once, &err) == HwGain::Set::Ok);
  CHECK_EQ(in->info().control, std::string("Capture"));
  CHECK_NEAR(in->info().value, 6.0, 0.75);  // 0.75 dB steps

  // The pick survives an unplug, and the operator's "none" is a pick too.
  in->service(false);
  CHECK(!in->info().available);
  CHECK_EQ(in->info().why, std::string("unplugged"));
  in->service(true);
  CHECK_EQ(in->info().control, std::string("Capture"));
  CHECK(in->apply(control(""), &err) == HwGain::Set::Ok);
  CHECK(!in->info().available);
  CHECK(in->level() == HwGainLevel{});
  in->service(false);
  r.w.cards["PCH"].pcms_cap = 1;  // even where there would be a default now
  in->service(true);
  CHECK(!in->info().available);
  CHECK_EQ(in->info().why, std::string("no control picked"));

  // A playback output on the same card: the same.
  auto out = r.make("PCH", MixerDir::Playback, true);
  out->service(true);
  CHECK(!out->info().available);
  CHECK(out->info().why.find("6 playback devices") != std::string::npos);
  CHECK(out->apply(control("Master"), &err) == HwGain::Set::Ok);
}

// (d) Controls that will not open now are tried again next scan.
void test_busy_retries() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  r.w.cards["Device"].open_err = -EBUSY;
  auto in = r.make("Device", MixerDir::Capture, false);
  in->service(true);
  CHECK(!in->info().available);
  CHECK(in->info().why.find("will not open") != std::string::npos);
  r.w.cards["Device"].open_err = 0;
  in->service(true);
  CHECK(in->info().available);
}

// (e) Another card under the same id between two scans: looked at afresh.
void test_renumbered_card() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  auto out = r.make("Device", MixerDir::Playback, false);
  out->service(true);
  CHECK_EQ(out->info().control, std::string("Speaker"));
  FakeCard other = bcm("Headset", 5);
  other.usb = true;
  r.w.cards["Device"] = other;
  out->service(true);
  CHECK_EQ(out->info().control, std::string("Headset"));
}

// (f) The control removed under it, (h) changed elsewhere.
void test_removed_and_changed_elsewhere() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  auto out = r.make("Device", MixerDir::Playback, false);
  out->service(true);
  r.play("Device", "Speaker").raw = -2560;  // alsamixer: -10 dB
  out->service(true);
  CHECK_NEAR(out->info().value, -10.0, 0.01);
  CHECK(out->level() == (HwGainLevel{"Speaker", "dB", -10.0f}));
  r.play("Device", "Speaker").sw = false;
  out->service(true);
  CHECK(out->info().muted);

  r.w.cards["Device"].lost = true;
  out->service(true);
  CHECK(!out->info().available);
  r.w.cards["Device"].lost = false;
  out->service(true);
  CHECK_EQ(out->info().control, std::string("Speaker"));

  // Gone for good: its pick is not there, so nothing is (the sidetone is never a default).
  auto& el = r.w.cards["Device"].elems;
  el.erase(std::remove_if(el.begin(), el.end(), [](const FakeElem& e) { return e.name == "Speaker"; }),
           el.end());
  out->service(true);
  CHECK(!out->info().available);
  out->service(true);
  CHECK(!out->info().available);
  CHECK_EQ(out->info().why, std::string("no control picked"));
}

// (g) A refused write closes it, keeps the level, and the next scan puts the level back.
void test_failed_set() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  auto out = r.make("Device", MixerDir::Playback, true, HwGainLevel{"Speaker", "dB", -20.0f});
  out->service(true);
  std::string err;
  r.w.cards["Device"].set_err = -EIO;
  CHECK(out->apply(value(-6.0f), &err) == HwGain::Set::Failed);
  CHECK(!err.empty());
  CHECK(!out->info().available);
  CHECK(out->level() == (HwGainLevel{"Speaker", "dB", -20.0f}));
  // (k) closed: nothing to set
  CHECK(out->apply(value(-6.0f), &err) == HwGain::Set::Unavailable);
  r.w.cards["Device"].set_err = 0;
  r.play("Device", "Speaker").raw = 0;
  out->service(true);
  CHECK_NEAR(out->info().value, -20.0, 0.01);
}

// (i) bcm2835: the mute step is never set, and nothing above 0 dB.
void test_mute_step_and_unity() {
  Rig r;
  r.w.cards["Headphones"] = bcm("Headphone", 1);
  auto out = r.make("Headphones", MixerDir::Playback, false);
  out->service(true);
  HwGainInfo g = out->info();
  CHECK_EQ(g.control, std::string("Headphone"));
  CHECK_NEAR(g.value, -102.38, 1e-3);
  CHECK(g.muted);
  CHECK_NEAR(g.min, -102.38, 1e-3);
  CHECK_NEAR(g.max, 0.0, 1e-6);
  std::string err;
  CHECK(out->apply(value(-200.0f), &err) == HwGain::Set::Ok);
  CHECK_EQ(r.play("Headphones", "Headphone").raw, -10238L);
  CHECK(!out->info().muted);
  CHECK(out->apply(value(3.0f), &err) == HwGain::Set::Ok);
  CHECK_EQ(r.play("Headphones", "Headphone").raw, 0L);
  CHECK_NEAR(out->info().value, 0.0, 1e-6);
  // Set to +4 dB elsewhere: shown as it is.
  r.play("Headphones", "Headphone").raw = 400;
  out->service(true);
  CHECK_NEAR(out->info().value, 4.0, 1e-6);
}

// (j) A saved level in another unit, or for a control this device lacks, is not applied.
void test_saved_level_must_match() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  r.cap("Device", "Mic").raw = 1280;  // 5 dB
  auto in = r.make("Device", MixerDir::Capture, true, HwGainLevel{"Mic", "%", 50.0f});
  in->service(true);
  CHECK_EQ(r.w.writes, 0);
  CHECK(in->level() == (HwGainLevel{"Mic", "dB", 5.0f}));

  auto out = r.make("Device", MixerDir::Playback, true, HwGainLevel{"Master", "dB", -30.0f});
  out->service(true);
  CHECK_EQ(out->info().control, std::string("Speaker"));  // the default instead
  CHECK_EQ(r.w.writes, 0);
  CHECK_NEAR(out->info().value, 0.0, 1e-6);
}

// (l) A wanted level lands on the nearer step; (m) a scan keeps what was set.
void test_nearest_step() {
  Rig r;
  r.w.cards["Device"] = cmedia(true);
  auto out = r.make("Device", MixerDir::Playback, false);
  out->service(true);
  std::string err;
  const float want[] = {-10.4f, -10.5f, -10.6f};
  const float got[] = {-10.0f, -11.0f, -11.0f};
  for (int i = 0; i < 3; ++i) {
    CHECK(out->apply(value(want[i]), &err) == HwGain::Set::Ok);
    CHECK_NEAR(out->info().value, got[i], 1e-6);
  }
  out->service(true);
  CHECK(out->level() == (HwGainLevel{"Speaker", "dB", -11.0f}));
}

// A refused request changes nothing: not the pick, not the level, not the card.
void test_refused_request_changes_nothing() {
  Rig r;
  FakeCard c = cmedia();
  FakeElem dead{"Dead", 0, false, {}, {}};
  dead.cap = vol(5, 5, 0, 0, 5);  // one step: no range to set
  c.elems.push_back(dead);
  r.w.cards["Device"] = c;
  r.cap("Device", "Mic").raw = 2560;  // 10 dB
  auto in = r.make("Device", MixerDir::Capture, false);
  in->service(true);
  CHECK_EQ(in->info().control, std::string("Mic"));
  const auto level = in->level();
  std::string err;

  // "none" and a level in one body: the level has no control to go to.
  HwGainRequest none_and_level = control("");
  none_and_level.has_value = true;
  none_and_level.value = 20.0f;
  CHECK(in->apply(none_and_level, &err) == HwGain::Set::Unavailable);
  CHECK_EQ(in->info().control, std::string("Mic"));
  CHECK(in->level() == level);

  // A control with no usable range: the one in use stays in use.
  CHECK(in->apply(control("Dead"), &err) == HwGain::Set::Unavailable);
  CHECK(err.find("no usable range") != std::string::npos);
  CHECK_EQ(in->info().control, std::string("Mic"));
  CHECK(in->info().available);
  CHECK(in->level() == level);
  HwGainRequest dead_and_level = control("Dead");
  dead_and_level.has_value = true;
  dead_and_level.value = 20.0f;
  CHECK(in->apply(dead_and_level, &err) == HwGain::Set::Unavailable);
  CHECK_EQ(in->info().control, std::string("Mic"));
  CHECK_EQ(r.w.writes, 0);
  CHECK_EQ(r.cap("Device", "Mic").raw, 2560L);
}

// On a workstation, a replug puts back a level a PUT set, but not on a control picked after it.
void test_replug_restores_only_what_was_set() {
  Rig r;
  r.w.cards["PCH"] = pch();
  auto in = r.make("PCH", MixerDir::Capture, false);
  in->service(true);
  std::string err;
  HwGainRequest set = control("Capture");
  set.has_value = true;
  set.value = 6.0f;
  CHECK(in->apply(set, &err) == HwGain::Set::Ok);
  CHECK(in->apply(control("Capture,1"), &err) == HwGain::Set::Ok);
  r.cap("PCH", "Capture", 1).sw = false;  // muted elsewhere
  const int writes = r.w.writes;
  in->service(false);
  in->service(true);
  CHECK_EQ(in->info().control, std::string("Capture,1"));
  CHECK_EQ(r.w.writes, writes);
  CHECK(in->info().muted);
}

// A control without a dB scale is set in percent.
void test_percent_control() {
  Rig r;
  FakeCard c = cmedia();
  c.elems[1].play.db = false;
  r.w.cards["Device"] = c;
  auto out = r.make("Device", MixerDir::Playback, false);
  out->service(true);
  CHECK_EQ(out->info().unit, std::string("%"));
  CHECK_NEAR(out->info().value, 100.0, 1e-6);
  std::string err;
  CHECK(out->apply(value(50.0f), &err) == HwGain::Set::Ok);
  CHECK_EQ(r.play("Device", "Speaker").raw, -5760L);
  CHECK(out->level() == (HwGainLevel{"Speaker", "%", 50.0f}));
}

// Each level step is counted once, by the call that read it, and one made elsewhere is kept apart
// from a request's own.
void test_level_moves() {
  Rig r;
  r.w.cards["Device"] = cmedia();
  auto in = r.make("Device", MixerDir::Capture, false);
  in->service(true);
  std::string err;
  HwGainMove m;
  CHECK(in->apply(value(12.0f), &err, &m) == HwGain::Set::Ok);
  CHECK_NEAR(m.own_db, 0.0, 1e-6);  // switched on: no step from mute
  m = {};
  CHECK(in->apply(value(20.0f), &err, &m) == HwGain::Set::Ok);
  CHECK_NEAR(m.own_db, 8.0, 0.01);
  CHECK_NEAR(m.outside_db, 0.0, 1e-6);
  m = {};
  in->service(true, &m);
  CHECK_NEAR(m.outside_db, 0.0, 1e-6);  // the PUT's step is not seen again
  r.cap("Device", "Mic").raw = 2560;    // alsamixer: 10 dB
  in->service(true, &m);
  CHECK_NEAR(m.outside_db, -10.0, 0.01);
  m = {};
  in->service(true, &m);
  CHECK_NEAR(m.outside_db, 0.0, 1e-6);
  // Moved elsewhere to 20 dB, then a PUT for 15 before a scan saw it.
  r.cap("Device", "Mic").raw = 5120;
  CHECK(in->apply(value(15.0f), &err, &m) == HwGain::Set::Ok);
  CHECK_NEAR(m.outside_db, 10.0, 0.01);
  CHECK_NEAR(m.own_db, -5.0, 0.01);
  // A pick alone is no step.
  m = {};
  CHECK(in->apply(control("Mic"), &err, &m) == HwGain::Set::Ok);
  CHECK_NEAR(m.own_db, 0.0, 1e-6);
  CHECK_NEAR(m.outside_db, 0.0, 1e-6);
}

// A percent control whose bottom step is mute never sets it, and reads it as muted.
void test_percent_above_mute() {
  Rig r;
  FakeCard c = cmedia();
  FakeDir& spk = c.elems[1].play;
  spk.mute_bottom = true;
  spk.lo = 0;
  spk.hi = 4;
  spk.cdb_lo = 4 * kFakeMute;  // lo + 1 reads as mute too: no dB scale to go by
  spk.cdb_hi = 0;
  spk.raw = 4;
  r.w.cards["Device"] = c;
  auto out = r.make("Device", MixerDir::Playback, false);
  out->service(true);
  CHECK_EQ(out->info().unit, std::string("%"));
  std::string err;
  CHECK(out->apply(value(0.0f), &err) == HwGain::Set::Ok);
  CHECK_EQ(r.play("Device", "Speaker").raw, 1L);
  CHECK(!out->info().muted);
  r.play("Device", "Speaker").raw = 0;  // alsamixer: the mute step
  out->service(true);
  CHECK(out->info().muted);
  CHECK_NEAR(out->info().value, 0.0, 1e-6);
}

}  // namespace

int main() {
  test_pick();
  test_scale();
  test_restore_both_directions();
  test_read_only_until_asked();
  test_no_default_on_a_shared_card();
  test_busy_retries();
  test_renumbered_card();
  test_removed_and_changed_elsewhere();
  test_failed_set();
  test_mute_step_and_unity();
  test_saved_level_must_match();
  test_nearest_step();
  test_percent_control();
  test_level_moves();
  test_percent_above_mute();
  test_refused_request_changes_nothing();
  test_replug_restores_only_what_was_set();
  return report("test_mixer");
}
