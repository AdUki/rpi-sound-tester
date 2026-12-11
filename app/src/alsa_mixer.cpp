#include "alsa_mixer.h"

#include <alsa/asoundlib.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

#include "util/log.h"

#include "util/strings.h"

namespace st {

namespace {

bool has_any(const std::string& s, std::initializer_list<const char*> words) {
  for (const char* w : words)
    if (s.find(w) != std::string::npos) return true;
  return false;
}

// Words in a playback volume's name that make it an input's: what it plays is the input.
bool input_like(const std::string& name) {
  return has_any(ascii_lower(name), {"mic", "capture", "sidetone", "monitor", "loopback", "input"});
}

constexpr long kMuteMdb = -9999999;  // SND_CTL_TLV_DB_GAIN_MUTE

const char* dir_name(MixerDir d) { return d == MixerDir::Capture ? "capture" : "playback"; }

std::string fmt_value(float v, bool db) {
  char b[32];
  if (db)
    std::snprintf(b, sizeof b, "%.1f dB", static_cast<double>(v));
  else
    std::snprintf(b, sizeof b, "%.0f%%", static_cast<double>(v));
  return b;
}

std::string range_text(const MixerScale& s) {
  char b[64];
  if (s.db)
    std::snprintf(b, sizeof b, "%.1f..%.1f dB", static_cast<double>(s.min),
                  static_cast<double>(s.max));
  else
    std::snprintf(b, sizeof b, "0..100%%");
  return b;
}

std::string err_text(int err) { return snd_strerror(err); }

}  // namespace

std::string mixer_control_name(const MixerElemInfo& e) {
  return e.index ? e.name + "," + std::to_string(e.index) : e.name;
}

bool mixer_elem_has_volume(const MixerElemInfo& e, MixerDir dir) {
  return dir == MixerDir::Capture ? e.capture_volume || e.common_volume
                                  : e.playback_volume || e.common_volume;
}

bool mixer_elem_is_monitor(const MixerElemInfo& e) {
  return e.playback_volume && !e.common_volume && input_like(e.name);
}

int pick_mixer_elem(const std::vector<MixerElemInfo>& elems, MixerDir dir, bool usb) {
  auto candidate = [dir](const MixerElemInfo& e) {
    if (e.common_volume) return false;
    if (dir == MixerDir::Capture) return e.capture_volume;
    if (!e.playback_volume || e.capture_volume || input_like(e.name)) return false;
    const std::string n = ascii_lower(e.name);
    return n != "line" && n != "cd" && n != "aux" && n != "phone" && n != "video";
  };
  static const char* const kCapture[] = {"Mic", "Capture", "Headset", "Line"};
  static const char* const kPlayback[] = {"Master",  "Speaker", "Headphone", "HDMI",
                                          "Headset", "PCM",     "Line Out"};
  auto prefer = [&](const char* name) {
    int best = -1;
    for (size_t i = 0; i < elems.size(); ++i)
      if (candidate(elems[i]) && elems[i].name == name &&
          (best < 0 || elems[i].index < elems[static_cast<size_t>(best)].index))
        best = static_cast<int>(i);
    return best;
  };
  if (dir == MixerDir::Capture) {
    for (const char* n : kCapture)
      if (const int i = prefer(n); i >= 0) return i;
  } else {
    for (const char* n : kPlayback)
      if (const int i = prefer(n); i >= 0) return i;
  }
  std::vector<int> cands;
  for (size_t i = 0; i < elems.size(); ++i)
    if (candidate(elems[i])) cands.push_back(static_cast<int>(i));
  if (cands.size() == 1 || (usb && !cands.empty())) return cands.front();
  return -1;
}

MixerScale mixer_scale(long lo, long hi, bool has_db, long mdb_lo, long mdb_hi, long mdb_lo_next,
                       MixerDir dir) {
  MixerScale s;
  s.raw_min = lo;
  s.raw_max = hi;
  if (hi <= lo) return s;
  if (has_db && mdb_hi > mdb_lo) {
    long bottom = mdb_lo;
    long raw_min = lo;
    bool ok = true;
    if (mdb_lo <= kMuteMdb) {
      // The bottom step is mute: the quietest one the slider reaches is the next.
      ok = lo + 1 <= hi && mdb_lo_next > kMuteMdb && mdb_lo_next < mdb_hi;
      bottom = mdb_lo_next;
      raw_min = lo + 1;
    }
    if (ok) {
      s.db = true;
      s.raw_min = raw_min;
      s.min = static_cast<float>(bottom) / 100.0f;
      s.max = static_cast<float>(mdb_hi) / 100.0f;
      if (dir == MixerDir::Playback && s.min < 0.0f && s.max > 0.0f) s.max = 0.0f;
      s.usable = s.max > s.min;
      return s;
    }
  }
  // Percent of the raw range, from above a bottom step the dB scale says is mute.
  s.db = false;
  s.raw_min = has_db && mdb_lo <= kMuteMdb ? lo + 1 : lo;
  s.min = 0.0f;
  s.max = 100.0f;
  s.usable = hi > s.raw_min;
  return s;
}

float mixer_percent(long raw, long lo, long hi) {
  if (hi <= lo) return 0.0f;
  const double p = 100.0 * static_cast<double>(raw - lo) / static_cast<double>(hi - lo);
  return static_cast<float>(std::clamp(p, 0.0, 100.0));
}

long mixer_raw_of_percent(float pct, long lo, long hi) {
  const double p = std::clamp(static_cast<double>(pct), 0.0, 100.0);
  return std::clamp(lo + std::lround(p / 100.0 * static_cast<double>(hi - lo)), lo, hi);
}

long mixer_pick_raw(long want, long raw_down, long mdb_down, long raw_up, long mdb_up,
                    long mdb_max) {
  if (mdb_up > mdb_max) return raw_down;
  return std::labs(mdb_up - want) < std::labs(want - mdb_down) ? raw_up : raw_down;
}

// ---- ALSA ------------------------------------------------------------------------------------

namespace {

class AlsaMixer : public MixerBackend {
 public:
  ~AlsaMixer() override { close(); }

  int card_index(const std::string& card) override {
    return snd_card_get_index(card.c_str());
  }

  int card(const std::string& card, MixerDir dir, MixerCard* out) override {
    snd_ctl_t* ctl = nullptr;
    const std::string hw = "hw:CARD=" + card;
    if (const int err = snd_ctl_open(&ctl, hw.c_str(), 0); err < 0) return err;
    snd_ctl_card_info_t* info;
    snd_ctl_card_info_alloca(&info);
    if (const int err = snd_ctl_card_info(ctl, info); err < 0) {
      snd_ctl_close(ctl);
      return err;
    }
    MixerCard c;
    c.index = snd_ctl_card_info_get_card(info);
    c.usb = access(("/proc/asound/card" + std::to_string(c.index) + "/usbid").c_str(), F_OK) == 0;
    const snd_pcm_stream_t stream =
        dir == MixerDir::Capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK;
    snd_pcm_info_t* pi;
    snd_pcm_info_alloca(&pi);
    int dev = -1;
    while (snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev >= 0) {
      snd_pcm_info_set_device(pi, static_cast<unsigned>(dev));
      snd_pcm_info_set_subdevice(pi, 0);
      snd_pcm_info_set_stream(pi, stream);
      if (snd_ctl_pcm_info(ctl, pi) == 0) ++c.pcms;
    }
    snd_ctl_close(ctl);
    *out = c;
    return 0;
  }

  int open(const std::string& card) override {
    close();
    const std::string hw = "hw:CARD=" + card;
    int err = snd_mixer_open(&m_, 0);
    if (err < 0) {
      m_ = nullptr;
      return err;
    }
    if ((err = snd_mixer_attach(m_, hw.c_str())) < 0 ||
        (err = snd_mixer_selem_register(m_, nullptr, nullptr)) < 0 ||
        (err = snd_mixer_load(m_)) < 0) {
      snd_mixer_close(m_);
      m_ = nullptr;
      return err;
    }
    return 0;
  }

  void close() override {
    deselect();
    if (m_) snd_mixer_close(m_);
    m_ = nullptr;
    lost_ = false;
  }

  std::vector<MixerElemInfo> elements() override {
    std::vector<MixerElemInfo> v;
    if (!m_) return v;
    for (snd_mixer_elem_t* e = snd_mixer_first_elem(m_); e; e = snd_mixer_elem_next(e)) {
      if (!snd_mixer_selem_is_active(e)) continue;
      MixerElemInfo i;
      i.name = snd_mixer_selem_get_name(e);
      i.index = snd_mixer_selem_get_index(e);
      i.common_volume = snd_mixer_selem_has_common_volume(e);
      i.playback_volume = snd_mixer_selem_has_playback_volume(e);
      i.capture_volume = snd_mixer_selem_has_capture_volume(e);
      int sw = 0;
      i.playback_switch_on =
          snd_mixer_selem_has_playback_switch(e) &&
          snd_mixer_selem_get_playback_switch(e, SND_MIXER_SCHN_FRONT_LEFT, &sw) == 0 && sw;
      v.push_back(i);
    }
    return v;
  }

  bool select(const std::string& name, unsigned index) override {
    deselect();
    if (!m_) return false;
    snd_mixer_selem_id_t* sid;
    snd_mixer_selem_id_alloca(&sid);
    snd_mixer_selem_id_set_name(sid, name.c_str());
    snd_mixer_selem_id_set_index(sid, index);
    snd_mixer_elem_t* e = snd_mixer_find_selem(m_, sid);
    if (!e) return false;
    elem_ = e;
    lost_ = false;
    common_vol_ = snd_mixer_selem_has_common_volume(e);
    common_sw_ = snd_mixer_selem_has_common_switch(e);
    // alsa-lib frees an element it removes right after telling it so: forget it then, and treat
    // a change of shape (INFO) the same, since it rebuilds the element.
    snd_mixer_elem_set_callback_private(e, this);
    snd_mixer_elem_set_callback(e, &AlsaMixer::elem_cb);
    return true;
  }

  void deselect() override {
    if (elem_) {
      snd_mixer_elem_set_callback(elem_, nullptr);
      snd_mixer_elem_set_callback_private(elem_, nullptr);
    }
    elem_ = nullptr;
  }

  int range(MixerDir dir, Range* out) override {
    if (!elem_) return -ENODEV;
    Range r;
    int err;
    if (play(dir, true)) {
      if ((err = snd_mixer_selem_get_playback_volume_range(elem_, &r.lo, &r.hi)) < 0) return err;
      r.has_db = snd_mixer_selem_get_playback_dB_range(elem_, &r.mdb_lo, &r.mdb_hi) == 0;
      if (r.has_db && r.lo < r.hi &&
          snd_mixer_selem_ask_playback_vol_dB(elem_, r.lo + 1, &r.mdb_lo_next) < 0)
        r.mdb_lo_next = kMuteMdb;
    } else {
      if ((err = snd_mixer_selem_get_capture_volume_range(elem_, &r.lo, &r.hi)) < 0) return err;
      r.has_db = snd_mixer_selem_get_capture_dB_range(elem_, &r.mdb_lo, &r.mdb_hi) == 0;
      if (r.has_db && r.lo < r.hi &&
          snd_mixer_selem_ask_capture_vol_dB(elem_, r.lo + 1, &r.mdb_lo_next) < 0)
        r.mdb_lo_next = kMuteMdb;
    }
    *out = r;
    return 0;
  }

  int db_to_raw(MixerDir dir, long mdb, int rounding, long* raw) override {
    if (!elem_) return -ENODEV;
    return play(dir, true) ? snd_mixer_selem_ask_playback_dB_vol(elem_, mdb, rounding, raw)
                           : snd_mixer_selem_ask_capture_dB_vol(elem_, mdb, rounding, raw);
  }

  int raw_to_db(MixerDir dir, long raw, long* mdb) override {
    if (!elem_) return -ENODEV;
    return play(dir, true) ? snd_mixer_selem_ask_playback_vol_dB(elem_, raw, mdb)
                           : snd_mixer_selem_ask_capture_vol_dB(elem_, raw, mdb);
  }

  bool has_switch(MixerDir dir) override {
    if (!elem_) return false;
    if (play(dir, false)) return snd_mixer_selem_has_playback_switch(elem_);
    return snd_mixer_selem_has_capture_switch(elem_) &&
           !snd_mixer_selem_has_capture_switch_exclusive(elem_);
  }

  int get(MixerDir dir, long* raw, bool* switch_on) override {
    if (!elem_) return -ENODEV;
    int err = play(dir, true)
                  ? snd_mixer_selem_get_playback_volume(elem_, SND_MIXER_SCHN_FRONT_LEFT, raw)
                  : snd_mixer_selem_get_capture_volume(elem_, SND_MIXER_SCHN_FRONT_LEFT, raw);
    if (err < 0) return err;
    *switch_on = true;
    if (has_switch(dir)) {
      int sw = 1;
      err = play(dir, false)
                ? snd_mixer_selem_get_playback_switch(elem_, SND_MIXER_SCHN_FRONT_LEFT, &sw)
                : snd_mixer_selem_get_capture_switch(elem_, SND_MIXER_SCHN_FRONT_LEFT, &sw);
      if (err < 0) return err;
      *switch_on = sw != 0;
    }
    return 0;
  }

  int set(MixerDir dir, long raw) override {
    if (!elem_) return -ENODEV;
    return play(dir, true) ? snd_mixer_selem_set_playback_volume_all(elem_, raw)
                           : snd_mixer_selem_set_capture_volume_all(elem_, raw);
  }

  int switch_on(MixerDir dir) override {
    if (!elem_) return -ENODEV;
    return play(dir, false) ? snd_mixer_selem_set_playback_switch_all(elem_, 1)
                            : snd_mixer_selem_set_capture_switch_all(elem_, 1);
  }

  int events() override {
    if (!m_) return -ENODEV;
    const int n = snd_mixer_poll_descriptors_count(m_);
    if (n < 0) return n;
    if (n > 0) {
      std::vector<pollfd> fds(static_cast<size_t>(n));
      const int got = snd_mixer_poll_descriptors(m_, fds.data(), static_cast<unsigned>(n));
      if (got < 0) return got;
      if (poll(fds.data(), static_cast<nfds_t>(got), 0) < 0) return -errno;
      unsigned short rev = 0;
      int err =
          snd_mixer_poll_descriptors_revents(m_, fds.data(), static_cast<unsigned>(got), &rev);
      if (err < 0) return err;
      if (rev & (POLLERR | POLLHUP | POLLNVAL)) return -ENODEV;
      if (rev & POLLIN) {
        if ((err = snd_mixer_handle_events(m_)) < 0) return err;
      }
    }
    return lost_ ? -ENODEV : 0;
  }

 private:
  // Whether `dir` goes through alsa-lib's playback calls: a common volume (or switch) answers only
  // to those.
  bool play(MixerDir dir, bool volume) const {
    return dir == MixerDir::Playback || (volume ? common_vol_ : common_sw_);
  }

  static int elem_cb(snd_mixer_elem_t* e, unsigned int mask) {
    auto* self = static_cast<AlsaMixer*>(snd_mixer_elem_get_callback_private(e));
    if (!self || self->elem_ != e) return 0;
    if (mask == SND_CTL_EVENT_MASK_REMOVE) {
      self->elem_ = nullptr;
      self->lost_ = true;
    } else if (mask & SND_CTL_EVENT_MASK_INFO) {
      self->lost_ = true;
    }
    return 0;
  }

  snd_mixer_t* m_ = nullptr;
  snd_mixer_elem_t* elem_ = nullptr;
  bool common_vol_ = false, common_sw_ = false;
  bool lost_ = false;
};

}  // namespace

std::unique_ptr<MixerBackend> make_alsa_mixer() { return std::make_unique<AlsaMixer>(); }

// ---- HwGain ----------------------------------------------------------------------------------

HwGain::HwGain(std::string who, std::string card, MixerDir dir, bool writes,
               std::optional<HwGainLevel> saved, std::unique_ptr<MixerBackend> backend)
    : who_(std::move(who)),
      card_(std::move(card)),
      dir_(dir),
      writes_(writes),
      be_(std::move(backend)),
      why_("not looked at yet"),
      level_(std::move(saved)) {
  publish_locked();
}

HwGain::~HwGain() { close(); }

bool HwGain::refresh_elements_locked() {
  // The selected control keeps its place in elems_ by name: look it up again in the fresh list.
  std::string sel_name;
  if (sel_ >= 0) sel_name = mixer_control_name(elems_[static_cast<size_t>(sel_)]);
  elems_ = be_->elements();
  sel_ = sel_name.empty() ? -1 : find_locked(sel_name);
  return sel_name.empty() || sel_ >= 0;
}

int HwGain::find_locked(const std::string& control) const {
  for (size_t i = 0; i < elems_.size(); ++i)
    if (mixer_elem_has_volume(elems_[i], dir_) && mixer_control_name(elems_[i]) == control)
      return static_cast<int>(i);
  return -1;
}

void HwGain::publish_locked() {
  HwGainInfo g;
  if (open_) {
    for (const MixerElemInfo& e : elems_)
      if (mixer_elem_has_volume(e, dir_)) g.controls.push_back(mixer_control_name(e));
  }
  if (open_ && sel_ >= 0) {
    g.control = mixer_control_name(elems_[static_cast<size_t>(sel_)]);
    g.available = true;
    g.unit = scale_.db ? "dB" : "%";
    g.min = scale_.min;
    g.max = scale_.max;
    g.value = value_;
    g.muted = muted_;
  } else {
    g.why = why_;
  }
  std::lock_guard<std::mutex> lk(info_m_);
  info_ = std::move(g);
}

bool HwGain::select_locked(int i) {
  be_->deselect();
  sel_ = -1;
  scale_ = {};
  has_switch_ = false;
  if (i < 0) return true;
  const MixerElemInfo& e = elems_[static_cast<size_t>(i)];
  const std::string name = mixer_control_name(e);
  if (!be_->select(e.name, e.index)) {
    why_ = "'" + name + "' is gone";
    return false;
  }
  MixerBackend::Range r;
  if (const int err = be_->range(dir_, &r); err < 0) {
    be_->deselect();
    why_ = "'" + name + "': " + err_text(err);
    return false;
  }
  const MixerScale s = mixer_scale(r.lo, r.hi, r.has_db, r.mdb_lo, r.mdb_hi, r.mdb_lo_next, dir_);
  if (!s.usable) {
    be_->deselect();
    why_ = "'" + name + "' volume has no usable range";
    return false;
  }
  sel_ = i;
  scale_ = s;
  has_switch_ = be_->has_switch(dir_);
  return true;
}

// An open that keeps failing the same way is tried again every scan, but said once.
void HwGain::log_retry_locked() {
  if (why_ == logged_why_) return;
  LOG_INFO("{}: device gain closed: {}", who_, why_);
  logged_why_ = why_;
}

HwGain::Open HwGain::open_locked() {
  MixerCard c;
  int err = be_->card(card_, dir_, &c);
  if (err >= 0) err = be_->open(card_);
  if (err < 0) {
    why_ = "card " + card_ + ": its controls will not open: " + err_text(err);
    if (why_ != logged_why_) LOG_WARN("{}: {}", who_, why_);
    logged_why_ = why_;
    publish_locked();
    return Open::Retry;
  }
  open_ = true;
  card_index_ = c.index;
  card_info_ = c;
  sel_ = -1;
  value_ = 0.0f;
  muted_ = false;
  elems_ = be_->elements();

  if (dir_ == MixerDir::Playback) {
    for (const MixerElemInfo& e : elems_)
      if (mixer_elem_is_monitor(e) && e.playback_switch_on)
        LOG_INFO("{}: ALSA '{}' plays the device's input on this output (sidetone on); "
                 "left as found", who_, mixer_control_name(e));
  }

  // The operator's pick, kept from a save or from before an unplug, wins over the daemon's.
  std::optional<HwGainLevel> want;
  {
    std::lock_guard<std::mutex> lk(info_m_);
    want = level_;
  }
  int pick = -1;
  bool picked = false;
  if (want && want->control.empty()) {
    picked = true;
    why_ = "no control picked";
  } else if (want) {
    pick = find_locked(want->control);
    picked = pick >= 0;
    if (!picked)
      LOG_INFO("{}: saved control '{}' is not on this device: choosing one", who_, want->control);
  }
  if (!picked) {
    if (c.pcms != 1) {
      why_ = "card " + card_ + " has " + std::to_string(c.pcms) + " " + dir_name(dir_) +
             " devices: which control is whose is unknown; pick one";
    } else {
      pick = pick_mixer_elem(elems_, dir_, c.usb);
      bool any = false;
      for (const MixerElemInfo& e : elems_) any = any || mixer_elem_has_volume(e, dir_);
      if (pick < 0)
        why_ = any ? std::string("no control picked") : std::string("no ") + dir_name(dir_) +
                                                            " volume control";
    }
  }
  const bool selected = select_locked(pick) && sel_ >= 0;

  bool restored = false;
  if (selected) {
    const std::string name = mixer_control_name(elems_[static_cast<size_t>(sel_)]);
    const std::string unit = scale_.db ? "dB" : "%";
    if (want && want->control == name) {
      if (want->unit != unit) {
        LOG_INFO("{}: saved level for '{}' ({}) not applied: it is in {} now", who_, name,
                 want->unit, unit);
      } else if (writes_ || user_set_) {
        if ((err = write_locked(want->value)) < 0) {
          close_locked("setting '" + name + "' failed: " + err_text(err));
          log_retry_locked();
          return Open::Retry;
        }
        restored = true;
      }
    }
  }
  if ((err = read_locked()) < 0) {
    close_locked("reading it failed: " + err_text(err));
    log_retry_locked();
    return Open::Retry;
  }
  if (sel_ >= 0) {
    why_.clear();
    logged_why_.clear();
    LOG_INFO("{}: device {} on ALSA '{}' ({}), now {}{}", who_,
             dir_ == MixerDir::Capture ? "gain" : "volume",
             mixer_control_name(elems_[static_cast<size_t>(sel_)]), range_text(scale_),
             fmt_value(value_, scale_.db), restored ? ", restored" : " (left as found)");
  } else if (why_ != logged_why_) {
    LOG_INFO("{}: no device {}: {}", who_, dir_ == MixerDir::Capture ? "gain" : "volume", why_);
    logged_why_ = why_;
  }
  publish_locked();
  return Open::Ok;
}

int HwGain::read_locked() {
  if (!refresh_elements_locked()) return -ENODEV;
  if (sel_ >= 0) {
    long raw = 0;
    bool sw = true;
    if (const int err = be_->get(dir_, &raw, &sw); err < 0) return err;
    bool muted = !sw;
    float v;
    if (scale_.db) {
      long mdb = 0;
      if (raw < scale_.raw_min) {
        v = scale_.min;
        muted = true;
      } else if (const int err = be_->raw_to_db(dir_, raw, &mdb); err < 0) {
        return err;
      } else {
        v = static_cast<float>(mdb) / 100.0f;
      }
    } else {
      v = mixer_percent(raw, scale_.raw_min, scale_.raw_max);
      if (raw < scale_.raw_min) muted = true;
    }
    value_ = v;
    muted_ = muted;
    std::lock_guard<std::mutex> lk(info_m_);
    level_ = HwGainLevel{mixer_control_name(elems_[static_cast<size_t>(sel_)]),
                         scale_.db ? "dB" : "%", v};
  }
  publish_locked();
  return 0;
}

int HwGain::write_locked(float value) {
  const float v = std::clamp(value, scale_.min, scale_.max);
  long raw = 0;
  int err;
  if (scale_.db) {
    const long want = std::lround(static_cast<double>(v) * 100.0);
    long rd = 0, ru = 0, md = 0, mu = 0;
    if ((err = be_->db_to_raw(dir_, want, -1, &rd)) < 0) return err;
    if ((err = be_->db_to_raw(dir_, want, 1, &ru)) < 0) return err;
    rd = std::clamp(rd, scale_.raw_min, scale_.raw_max);
    ru = std::clamp(ru, scale_.raw_min, scale_.raw_max);
    if ((err = be_->raw_to_db(dir_, rd, &md)) < 0) return err;
    if ((err = be_->raw_to_db(dir_, ru, &mu)) < 0) return err;
    const long top = std::lround(static_cast<double>(scale_.max) * 100.0);
    raw = mixer_pick_raw(want, rd, md, ru, mu, top);
  } else {
    raw = mixer_raw_of_percent(v, scale_.raw_min, scale_.raw_max);
  }
  if ((err = be_->set(dir_, raw)) < 0) return err;
  if (has_switch_ && (err = be_->switch_on(dir_)) < 0) return err;
  // Our own write comes back as an event, on which alsa-lib reads the control from the driver
  // again: what is read next is what the device took.
  return be_->events();
}

void HwGain::close_locked(const std::string& why) {
  be_->close();
  open_ = false;
  sel_ = -1;
  scale_ = {};
  has_switch_ = false;
  card_index_ = -1;
  elems_.clear();
  why_ = why;
  publish_locked();
}

// How far a dB control moved the level between two reports, for an input's Denoise
// (InputControl::level_step_db): 0 where that cannot be told (a percent control, another pick, a
// (un)mute, nothing open).
static float hw_gain_step_db(const HwGainInfo& before, const HwGainInfo& after) {
  if (!before.available || !after.available || before.control != after.control ||
      before.unit != "dB" || after.unit != "dB" || before.muted || after.muted)
    return 0.0f;
  return after.value - before.value;
}

// Every change to info_ is made under op_m_, so what one call reads before and after is its own:
// a scan and a PUT never both count the same step.
void HwGain::service(bool present, HwGainMove* moved) {
  std::lock_guard<std::mutex> lk(op_m_);
  const HwGainInfo before = info();
  service_locked(present);
  if (moved) moved->outside_db = hw_gain_step_db(before, info());
}

void HwGain::service_locked(bool present) {
  if (!present) {
    if (open_ || why_ != "unplugged") close_locked("unplugged");
    logged_why_.clear();
    return;
  }
  if (open_) {
    // Another card under the same id (a dongle swapped faster than a scan) is another device.
    if (be_->card_index(card_) != card_index_) {
      close_locked("card renumbered");
      LOG_INFO("{}: card {} came back as another card: looking again", who_, card_);
    }
  }
  if (!open_) {
    open_locked();
    return;
  }
  int err = be_->events();
  if (err >= 0) err = read_locked();
  if (err < 0) {
    close_locked(err == -ENODEV ? "its control was removed or the card is gone"
                                : "reading it failed: " + err_text(err));
    LOG_INFO("{}: device gain closed: {}", who_, why_);
  }
}

HwGain::Set HwGain::apply(const HwGainRequest& r, std::string* err, HwGainMove* moved) {
  std::lock_guard<std::mutex> lk(op_m_);
  const HwGainInfo before = info();
  std::optional<HwGainInfo> seen;
  const Set set = apply_locked(r, err, &seen);
  if (moved) {
    const HwGainInfo& from = seen ? *seen : before;
    moved->outside_db = hw_gain_step_db(before, from);
    moved->own_db = hw_gain_step_db(from, info());
  }
  return set;
}

HwGain::Set HwGain::apply_locked(const HwGainRequest& r, std::string* err,
                                 std::optional<HwGainInfo>* seen) {
  if (!open_) {
    *err = why_;
    return Set::Unavailable;
  }
  // What is refused changes nothing: the pick and the level stay as they were.
  int i = -1;
  if (r.has_control && !r.control.empty()) {
    refresh_elements_locked();
    i = find_locked(r.control);
    if (i < 0) {
      *err = "no " + std::string(dir_name(dir_)) + " control '" + r.control + "' on card " +
             card_ + " (GET lists them under hw_gain.controls)";
      return Set::NoControl;
    }
  }
  if (r.has_value && (r.has_control ? i < 0 : sel_ < 0)) {
    *err = r.has_control || why_.empty() ? std::string("no control picked") : why_;
    return Set::Unavailable;
  }
  if (r.has_value && sel_ >= 0) {
    // Where the control is now, alsamixer's last move included: the request's step is from here.
    int e = be_->events();
    if (e >= 0) e = read_locked();
    if (e < 0) {
      *err = e == -ENODEV ? std::string("its control was removed or the card is gone")
                          : "reading it failed: " + err_text(e);
      close_locked(*err);
      LOG_INFO("{}: device gain closed: {}", who_, why_);
      return Set::Failed;
    }
    *seen = info();
  }
  if (r.has_control) {
    const int was = sel_;
    const std::string why_was = why_;
    if (!select_locked(i)) {
      *err = why_;
      if (select_locked(was)) why_ = why_was;  // back to the control in use before
      if (const int e = read_locked(); e < 0) close_locked("reading it failed: " + err_text(e));
      return Set::Unavailable;
    }
    // A level set on the control in use before is not this one's: a replug on a workstation puts
    // back only what a PUT set on the control picked now.
    if (i != was) user_set_ = false;
    if (i < 0) {
      why_ = "no control picked";
      std::lock_guard<std::mutex> lk2(info_m_);
      level_ = HwGainLevel{};
    } else {
      why_.clear();
    }
    LOG_INFO("{}: control {}", who_, i < 0 ? std::string("none") : "'" + r.control + "'");
  }
  if (r.has_value && sel_ >= 0) {
    if (const int e = write_locked(r.value); e < 0) {
      *err = "setting '" + mixer_control_name(elems_[static_cast<size_t>(sel_)]) +
             "' failed: " + err_text(e);
      close_locked(*err);
      LOG_INFO("{}: device gain closed: {}", who_, why_);
      return Set::Failed;
    }
    user_set_ = true;
  }
  if (const int e = read_locked(); e < 0) {
    *err = "reading it back failed: " + err_text(e);
    close_locked(*err);
    LOG_INFO("{}: device gain closed: {}", who_, why_);
    return Set::Failed;
  }
  return Set::Ok;
}

void HwGain::close() {
  std::lock_guard<std::mutex> lk(op_m_);
  if (open_) close_locked("closed");
}

HwGainInfo HwGain::info() const {
  std::lock_guard<std::mutex> lk(info_m_);
  return info_;
}

std::optional<HwGainLevel> HwGain::level() const {
  std::lock_guard<std::mutex> lk(info_m_);
  return level_;
}

}  // namespace st
