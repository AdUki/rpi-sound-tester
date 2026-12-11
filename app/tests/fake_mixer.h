#pragma once

// A stand-in for the ALSA cards HwGain opens: elements as the real drivers list them, with a dB
// scale that is linear between the ends of the raw range.

#include <errno.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "alsa_mixer.h"

namespace st::test {

constexpr long kFakeMute = -9999999;

struct FakeDir {
  bool vol = false;
  long lo = 0, hi = 0;
  long cdb_lo = 0, cdb_hi = 0;  // 1/100 dB at lo and hi
  bool db = true;
  bool mute_bottom = false;     // lo is mute (bcm2835's TLV)
  bool has_sw = false;
  bool sw = true;
  long raw = 0;
  bool exclusive = false;

  long mdb(long r) const {
    if (mute_bottom && r == lo) return kFakeMute;
    if (hi == lo) return cdb_lo;
    return cdb_lo + std::lround(static_cast<double>(r - lo) * (cdb_hi - cdb_lo) / (hi - lo));
  }
};

struct FakeElem {
  std::string name;
  unsigned index = 0;
  bool common = false;  // one volume for both directions: lives in `play`
  FakeDir play, cap;
};

struct FakeCard {
  int index = 0;
  bool usb = false;
  int pcms_play = 1, pcms_cap = 1;
  int open_err = 0;
  int set_err = 0;
  bool lost = false;  // the selected element changed shape (INFO)
  std::vector<FakeElem> elems;

  FakeElem* find(const std::string& name, unsigned index) {
    for (FakeElem& e : elems)
      if (e.name == name && e.index == index) return &e;
    return nullptr;
  }
};

struct FakeWorld {
  std::map<std::string, FakeCard> cards;
  int writes = 0;
  int opens = 0;
};

class FakeMixer : public MixerBackend {
 public:
  explicit FakeMixer(FakeWorld& w) : w_(w) {}

  int card_index(const std::string& card) override {
    const auto it = w_.cards.find(card);
    return it == w_.cards.end() ? -ENODEV : it->second.index;
  }
  int card(const std::string& card, MixerDir dir, MixerCard* out) override {
    const auto it = w_.cards.find(card);
    if (it == w_.cards.end()) return -ENODEV;
    if (it->second.open_err) return it->second.open_err;
    out->index = it->second.index;
    out->usb = it->second.usb;
    out->pcms = dir == MixerDir::Capture ? it->second.pcms_cap : it->second.pcms_play;
    return 0;
  }
  int open(const std::string& card) override {
    const auto it = w_.cards.find(card);
    if (it == w_.cards.end()) return -ENODEV;
    if (it->second.open_err) return it->second.open_err;
    card_ = card;
    index_ = it->second.index;
    open_ = true;
    selected_ = false;
    ++w_.opens;
    return 0;
  }
  void close() override {
    open_ = false;
    selected_ = false;
  }
  std::vector<MixerElemInfo> elements() override {
    std::vector<MixerElemInfo> v;
    FakeCard* c = card_p();
    if (!c) return v;
    for (const FakeElem& e : c->elems) {
      MixerElemInfo i;
      i.name = e.name;
      i.index = e.index;
      i.common_volume = e.common;
      i.playback_volume = e.play.vol || e.common;
      i.capture_volume = e.cap.vol || e.common;
      i.playback_switch_on = e.play.has_sw && e.play.sw;
      v.push_back(i);
    }
    return v;
  }
  bool select(const std::string& name, unsigned index) override {
    selected_ = false;
    FakeCard* c = card_p();
    if (!c || !c->find(name, index)) return false;
    sel_name_ = name;
    sel_index_ = index;
    selected_ = true;
    return true;
  }
  void deselect() override { selected_ = false; }
  int range(MixerDir dir, Range* out) override {
    FakeDir* d = dir_p(dir);
    if (!d) return -ENODEV;
    out->lo = d->lo;
    out->hi = d->hi;
    out->has_db = d->db;
    out->mdb_lo = d->mdb(d->lo);
    out->mdb_hi = d->cdb_hi;
    out->mdb_lo_next = d->mdb(d->lo + 1);
    return 0;
  }
  int db_to_raw(MixerDir dir, long mdb, int rounding, long* raw) override {
    FakeDir* d = dir_p(dir);
    if (!d) return -ENODEV;
    const double x = d->lo + static_cast<double>(mdb - d->cdb_lo) * (d->hi - d->lo) /
                                 static_cast<double>(d->cdb_hi - d->cdb_lo);
    long r = static_cast<long>(rounding < 0 ? std::floor(x + 1e-9) : std::ceil(x - 1e-9));
    r = std::clamp(r, d->lo, d->hi);
    // alsa-lib never rounds up onto the mute step.
    if (d->mute_bottom && rounding > 0 && r == d->lo) r = d->lo + 1;
    *raw = r;
    return 0;
  }
  int raw_to_db(MixerDir dir, long raw, long* mdb) override {
    FakeDir* d = dir_p(dir);
    if (!d) return -ENODEV;
    *mdb = d->mdb(raw);
    return 0;
  }
  bool has_switch(MixerDir dir) override {
    FakeDir* d = dir_p(dir);
    return d && d->has_sw && (dir == MixerDir::Playback || !d->exclusive);
  }
  int get(MixerDir dir, long* raw, bool* sw) override {
    FakeDir* d = dir_p(dir);
    if (!d) return -ENODEV;
    *raw = d->raw;
    *sw = !d->has_sw || d->sw;
    return 0;
  }
  int set(MixerDir dir, long raw) override {
    FakeDir* d = dir_p(dir);
    if (!d) return -ENODEV;
    if (card_p()->set_err) return card_p()->set_err;
    d->raw = std::clamp(raw, d->lo, d->hi);
    ++w_.writes;
    return 0;
  }
  int switch_on(MixerDir dir) override {
    FakeDir* d = dir_p(dir);
    if (!d) return -ENODEV;
    d->sw = true;
    ++w_.writes;
    return 0;
  }
  int events() override {
    FakeCard* c = card_p();
    if (!c) return -ENODEV;
    if (selected_ && (!c->find(sel_name_, sel_index_) || c->lost)) return -ENODEV;
    return 0;
  }

 private:
  FakeCard* card_p() {
    if (!open_) return nullptr;
    const auto it = w_.cards.find(card_);
    if (it == w_.cards.end() || it->second.index != index_) return nullptr;
    return &it->second;
  }
  FakeDir* dir_p(MixerDir dir) {
    FakeCard* c = card_p();
    if (!c || !selected_) return nullptr;
    FakeElem* e = c->find(sel_name_, sel_index_);
    if (!e) return nullptr;
    return dir == MixerDir::Capture && !e->common ? &e->cap : &e->play;
  }

  FakeWorld& w_;
  std::string card_;
  int index_ = -1;
  bool open_ = false;
  bool selected_ = false;
  std::string sel_name_;
  unsigned sel_index_ = 0;
};

inline std::unique_ptr<MixerBackend> fake_mixer(FakeWorld& w) {
  return std::make_unique<FakeMixer>(w);
}

// ---- Real element lists ------------------------------------------------------------------------

inline FakeDir vol(long lo, long hi, long cdb_lo, long cdb_hi, long raw, bool sw = true) {
  FakeDir d;
  d.vol = true;
  d.lo = lo;
  d.hi = hi;
  d.cdb_lo = cdb_lo;
  d.cdb_hi = cdb_hi;
  d.raw = raw;
  d.has_sw = true;
  d.sw = sw;
  return d;
}

// The board's C-Media "USB Advanced Audio Device" (/proc/asound/card3/usbmixer), in ALSA order.
// Its "Mic" has a playback volume too: the sidetone, mic into the headphones.
inline FakeCard cmedia(bool coarse = false) {
  FakeCard c;
  c.index = 3;
  c.usb = true;
  FakeElem mic{"Mic", 0, false, {}, {}};
  mic.play = vol(-3840, 5632, -1500, 2200, -3840, true);
  mic.cap = vol(0, 7680, 0, 3000, 0, false);
  FakeElem spk{"Speaker", 0, false, {}, {}};
  spk.play = coarse ? vol(0, 45, -4500, 0, 45, false) : vol(-11520, 0, -4500, 0, 0, false);
  c.elems = {mic, spk};
  return c;
}

// bcm2835's Headphones or HDMI card at 5.15: raw -10239..400 in 1/100 dB, the bottom step mute.
inline FakeCard bcm(const std::string& name, int index) {
  FakeCard c;
  c.index = index;
  FakeElem e{name, 0, false, {}, {}};
  e.play = vol(-10239, 400, -10239, 400, -10239);
  e.play.mute_bottom = true;
  c.elems = {e};
  return c;
}

// A laptop's HDA card: two capture PCMs, six playback.
inline FakeCard pch() {
  FakeCard c;
  c.index = 0;
  c.pcms_cap = 2;
  c.pcms_play = 6;
  auto pv = [](const char* n, unsigned i = 0) {
    FakeElem e{n, i, false, {}, {}};
    e.play = vol(0, 87, -6525, 0, 60);
    return e;
  };
  auto cv = [](const char* n, unsigned i) {
    FakeElem e{n, i, false, {}, {}};
    e.cap = vol(0, 63, -1725, 3000, 40);
    return e;
  };
  auto boost = [](const char* n) {
    FakeElem e{n, 0, true, {}, {}};
    e.play = vol(0, 3, 0, 3600, 0);
    e.play.has_sw = false;
    return e;
  };
  FakeElem line = pv("Line");
  line.cap = vol(0, 31, -3450, 1200, 0);
  FakeElem iec{"IEC958", 0, false, {}, {}};
  iec.play.has_sw = true;
  c.elems = {pv("Master"), pv("Headphone"), pv("PCM"),     pv("Front"),    pv("Surround"),
             pv("Center"), pv("LFE"),       line,          pv("Front Mic"), cv("Capture", 0),
             cv("Capture", 1), boost("Front Mic Boost"), boost("Rear Mic Boost"), iec};
  return c;
}

}  // namespace st::test
