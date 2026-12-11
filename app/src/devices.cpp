#include "devices.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "audio_engine.h"
#include "channel_layout.h"
#include "util/log.h"

namespace st {

SinkStart sink_start(const SinkDevice& d, const SinkConfig& saved) {
  SinkStart st;
  st.layout = d.default_layout();
  if (SinkLayout l; parse_sink_layout(saved.layout, &l) && d.offers(l)) st.layout = l;
  st.rate = saved.sample_rate && d.offers_rate(saved.sample_rate) ? saved.sample_rate
                                                                  : d.default_rate();
  if (!surround_rate_ok(st.layout, st.rate)) st.rate = kSinkRateDefault;
  return st;
}

unsigned input_columns(const PcmCaps& caps) {
  return std::max(caps.min_channels, std::min(2u, caps.max_channels));
}

Devices::Devices(Control& ctl, AudioEngine& engine, const Board& board,
                 std::string engine_device, std::vector<std::string> extra_sinks,
                 std::vector<std::string> extra_inputs, bool hw_gain_restore)
    : ctl_(ctl),
      engine_(engine),
      board_(board),
      engine_card_(pcm_card_id(pcm_device_id(engine_device))),
      hw_gain_restore_(hw_gain_restore) {
  // A hardware device named here is one the scan finds anyway, and two slots on one PCM would
  // leave one of them unable to open it. Without a scan it is found only by being named.
  auto add = [this](const std::string& name, bool capture) {
    const std::string hw = pcm_device_id(name);
    if (board_.scan && !hw.empty()) return;
    const std::string id = hw.empty() ? name : hw;
    auto it = std::find_if(extra_.begin(), extra_.end(), [&](const Extra& x) { return x.id == id; });
    if (it == extra_.end()) it = extra_.insert(extra_.end(), Extra{id, name});
    (capture ? it->capture : it->playback) = true;
  };
  for (const std::string& name : extra_sinks) add(name, false);
  for (const std::string& name : extra_inputs) add(name, true);
}

Devices::~Devices() { stop(); }

void Devices::add_fixed_sink(SinkDevice d) {
  std::lock_guard<std::mutex> lk(m_);
  fixed_.push_back(std::move(d));
}

bool Devices::retarget(const std::string& id, const std::string& alsa) {
  SinkOutput* out = nullptr;
  SinkDevice d;
  {
    std::lock_guard<std::mutex> lk(m_);
    for (SinkDevice& f : fixed_)
      if (f.id == id) f.alsa = alsa;
    for (unsigned s = 0; s < kMaxSinks && !out; ++s) {
      if (!used_[s] || bound_[s].device.id != id) continue;
      bound_[s].device.alsa = alsa;
      d = bound_[s].device;
      out = outputs_[s].get();
    }
  }
  if (!out) return false;
  // Outside the lock: a running output stops and starts again, which can take a moment.
  out->bind(d, out->sample_rate());
  LOG_INFO("sink {}: now {}", id, alsa);
  return true;
}

int Devices::slot_of(const std::string& id) const {
  std::lock_guard<std::mutex> lk(m_);
  for (unsigned s = 0; s < kMaxSinks; ++s)
    if (used_[s] && bound_[s].device.id == id) return static_cast<int>(s);
  return -1;
}

void Devices::start(const std::map<std::string, SinkConfig>& saved,
                    const std::map<std::string, float>& input_sync_ms,
                    const std::map<std::string, HwGainLevel>& input_hw_gain) {
  {
    std::lock_guard<std::mutex> lk(m_);
    saved_ = saved;
    input_sync_ = input_sync_ms;
    input_hw_gain_ = input_hw_gain;
  }
  scan();
  std::lock_guard<std::mutex> lk(wake_m_);
  if (running_) return;
  running_ = true;
  thread_ = std::thread([this] { loop(); });
}

void Devices::stop() {
  {
    std::lock_guard<std::mutex> lk(wake_m_);
    running_ = false;
  }
  wake_.notify_all();
  if (thread_.joinable()) thread_.join();
  std::vector<HwGain*> hws;
  {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& o : outputs_)
      if (o) o->stop();
    for (Input& in : inputs_) {
      in.in->stop();
      if (in.hw) hws.push_back(in.hw.get());
    }
    for (auto& h : sink_hw_)
      if (h) hws.push_back(h.get());
  }
  for (HwGain* h : hws) h->close();
}

std::unique_ptr<HwGain> Devices::make_hw_gain(const std::string& who, const std::string& alsa,
                                              MixerDir dir,
                                              std::optional<HwGainLevel> saved) const {
  // Only a hardware device has a card of its own: not Bluetooth, not a plugin ("pipewire"). The
  // constructor does no I/O: the scan opens it, outside m_.
  const std::string card = pcm_card_id(pcm_device_id(alsa));
  if (card.empty()) return nullptr;
  return std::make_unique<HwGain>(who, card, dir, hw_gain_restore_, std::move(saved),
                                  mixer_factory_());
}

void Devices::loop() {
  std::unique_lock<std::mutex> lk(wake_m_);
  while (running_) {
    wake_.wait_for(lk, std::chrono::milliseconds(kScanIntervalMs), [this] { return !running_; });
    if (!running_) break;
    lk.unlock();
    scan();
    lk.lock();
  }
}

std::string Devices::label(const PcmDevice& pcm, unsigned pcms_on_card) const {
  if (const DeviceHint* hint = board_.hint(pcm.id); hint && !hint->label.empty()) return hint->label;
  if (pcms_on_card > 1 && !pcm.pcm_name.empty()) return pcm.card_name + ": " + pcm.pcm_name;
  return pcm.card_name.empty() ? pcm.id : pcm.card_name;
}

SinkDevice Devices::sink_device(const PcmDevice& pcm, unsigned pcms_on_card) const {
  const DeviceHint* hint = board_.hint(pcm.id);
  SinkDevice d;
  d.id = pcm.id;
  d.alsa = pcm.alsa;
  d.usb = pcm.usb;
  d.hdmi = (hint && hint->hdmi) || pcm_looks_hdmi(pcm);
  d.label = label(pcm, pcms_on_card);
  // Opens the device for a moment, so only for one no sink is playing on. HDMI offers its speaker
  // layouts whatever the probe says: what an HDMI driver accepts follows the display attached at
  // the time, and one that cannot take a layout says so when it is opened.
  const PcmCaps caps = probe_pcm(pcm.alsa, false);
  const unsigned wired = hint && hint->channels ? hint->channels : kMaxSinkWidth;
  d.layouts = d.hdmi ? sink_layouts(true, 1, std::min(wired, kMaxSinkWidth))
                     : sink_layouts(false, std::min(caps.min_channels, wired),
                                    std::min(caps.max_channels, wired));
  d.rates = caps.rates;
  d.probed = caps.probed;
  return d;
}

int Devices::free_columns_locked(unsigned count) const {
  const ChannelLayout& lay = channels();
  for (unsigned c = lay.device_base(); c + count <= lay.total(); ++c) {
    bool free = true;
    for (unsigned k = 0; k < count && free; ++k) free = !column_used_[c + k];
    if (free) return static_cast<int>(c);
  }
  return -1;
}

void Devices::scan() {
  std::vector<PcmDevice> found = board_.scan ? scan_pcm_devices() : std::vector<PcmDevice>();
  for (const Extra& x : extra_) {
    PcmDevice d;
    d.id = x.id;
    d.alsa = d.card_name = x.alsa;
    d.playback = x.playback;
    d.capture = x.capture;
    found.push_back(d);
  }
  std::vector<SinkDevice> fixed;
  {
    std::lock_guard<std::mutex> lk(m_);
    fixed = fixed_;
  }
  for (const SinkDevice& f : fixed) {
    PcmDevice d;
    d.id = f.id;
    d.alsa = f.alsa;
    d.card_name = f.label;
    d.playback = true;
    found.push_back(d);
  }
  auto fixed_of = [&fixed](const std::string& id) -> const SinkDevice* {
    for (const SinkDevice& f : fixed)
      if (f.id == id) return &f;
    return nullptr;
  };
  std::map<std::string, unsigned> per_card;
  for (const PcmDevice& d : found) ++per_card[d.card_id];

  auto is_engine = [this](const PcmDevice& d) {
    return !engine_card_.empty() && d.card_id == engine_card_;
  };
  auto is_hidden = [this](const PcmDevice& d) {
    const DeviceHint* h = board_.hint(d.id);
    return h && h->hidden;
  };

  // What is new, and which bound sinks are worth probing again. Probed outside the lock: opening a
  // device can take a moment, and the web server reads the tables meanwhile.
  std::vector<std::string> sink_ids, input_ids;
  std::vector<std::pair<unsigned, PcmDevice>> reprobe;
  {
    std::lock_guard<std::mutex> lk(m_);
    for (unsigned s = 0; s < kMaxSinks; ++s)
      if (used_[s]) sink_ids.push_back(bound_[s].device.id);
    for (const Input& in : inputs_) input_ids.push_back(in.id);
    for (const PcmDevice& d : found)
      for (unsigned s = 0; s < kMaxSinks; ++s)
        if (used_[s] && bound_[s].device.id == d.id && !bound_[s].device.probed &&
            !outputs_[s]->running())
          reprobe.emplace_back(s, d);
  }
  auto known = [](const std::vector<std::string>& ids, const std::string& id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
  };
  std::vector<SinkDevice> fresh_sinks;
  std::vector<std::pair<PcmDevice, PcmCaps>> fresh_inputs;
  for (const PcmDevice& d : found) {
    if (is_engine(d) || is_hidden(d)) continue;
    if (d.playback && !known(sink_ids, d.id)) {
      const SinkDevice* f = fixed_of(d.id);
      fresh_sinks.push_back(f ? *f : sink_device(d, per_card[d.card_id]));
    }
    if (d.capture && !known(input_ids, d.id)) fresh_inputs.emplace_back(d, probe_pcm(d.alsa, true));
  }
  std::vector<std::pair<unsigned, SinkDevice>> reprobed;
  for (const auto& [s, d] : reprobe) {
    SinkDevice sd = sink_device(d, per_card[d.card_id]);
    if (sd.probed) reprobed.emplace_back(s, sd);
  }

  // Each device's own volume is looked at once the tables are up to date, outside m_: a USB
  // control can take a while to answer, and the web server reads the tables meanwhile.
  std::vector<HwJob> hw_jobs;
  {
    std::lock_guard<std::mutex> lk(m_);
    for (const SinkDevice& d : fresh_sinks) {
      unsigned s = 0;
      while (s < kMaxSinks && used_[s]) ++s;
      if (s == kMaxSinks) break;
      bind_sink_locked(s, d);
    }
    for (const auto& [s, d] : reprobed) {
      // Its first probe could not open it; now it has said what it takes. Nothing plays on it.
      if (outputs_[s]->running()) continue;
      const auto it = saved_.find(d.id);
      const SinkStart start = sink_start(d, it == saved_.end() ? SinkConfig{} : it->second);
      bound_[s].device = d;
      ctl_.sinks[s].layout.store(static_cast<uint8_t>(start.layout));
      outputs_[s]->bind(d, start.rate);
    }
    for (const auto& [d, caps] : fresh_inputs) {
      const unsigned count = input_columns(caps);
      const int first = free_columns_locked(count);
      if (first < 0) continue;
      Input in;
      in.id = d.id;
      in.label = label(d, per_card[d.card_id]);
      in.first = static_cast<unsigned>(first);
      in.present = true;
      in.in = std::make_unique<DeviceInput>(d.id, d.alsa, count, in.first, ctl_, engine_);
      {
        const auto it = input_hw_gain_.find(d.id);
        in.hw = make_hw_gain("input " + d.id, d.alsa, MixerDir::Capture,
                             it == input_hw_gain_.end() ? std::nullopt
                                                        : std::optional<HwGainLevel>(it->second));
      }
      {
        const DeviceHint* h = board_.hint(d.id);
        const auto it = input_sync_.find(d.id);
        in.in->set_sync_delay(sync_frames_locked(h ? h->input_delay_ms : 0.0f,
                                                 it == input_sync_.end() ? 0.0f : it->second));
      }
      for (unsigned c = 0; c < count; ++c) {
        column_used_[in.first + c] = true;
        engine_.set_input_timeline(in.first + c, &in.in->timeline(c));
      }
      note_device_columns(in.first + count - channels().device_base());
      in.in->start();
      LOG_INFO("input: {} ({}, {}) on columns {}-{}", in.id, in.label, d.alsa, in.first,
               in.first + count - 1);
      inputs_.push_back(std::move(in));
    }

    std::array<bool, kMaxSinks> seen{};
    std::vector<bool> seen_input(inputs_.size(), false);
    devices_.clear();
    for (const PcmDevice& d : found) {
      DeviceStatus st;
      st.pcm = d;
      st.label = label(d, per_card[d.card_id]);
      st.engine = is_engine(d);
      st.hidden = is_hidden(d);
      if (!st.engine && !st.hidden) {
        for (unsigned s = 0; s < kMaxSinks; ++s) {
          if (used_[s] && bound_[s].device.id == d.id) {
            st.sink = static_cast<int>(s);
            seen[s] = true;
          }
        }
        for (size_t i = 0; i < inputs_.size(); ++i) {
          if (inputs_[i].id == d.id) {
            st.input = static_cast<int>(inputs_[i].first);
            st.input_channels = inputs_[i].in->channels();
            seen_input[i] = true;
          }
        }
        if (d.playback && st.sink < 0) st.note = "no free sink slot";
        if (d.capture && st.input < 0) st.note = "no free input columns";
      }
      devices_.push_back(st);
    }
    for (unsigned s = 0; s < kMaxSinks; ++s) {
      if (!used_[s] || bound_[s].present == seen[s]) continue;
      bound_[s].present = seen[s];
      LOG_INFO("sink {}: {} ({}) {}", s, bound_[s].device.id, bound_[s].device.label,
               seen[s] ? "is back" : "is gone");
    }
    for (size_t i = 0; i < inputs_.size(); ++i) {
      if (inputs_[i].present == seen_input[i]) continue;
      inputs_[i].present = seen_input[i];
      LOG_INFO("input: {} ({}) {}", inputs_[i].id, inputs_[i].label,
               seen_input[i] ? "is back" : "is gone");
    }
    for (const Input& in : inputs_)
      if (in.hw) hw_jobs.push_back({in.hw.get(), in.present, in.first, in.in->channels()});
    for (unsigned s = 0; s < kMaxSinks; ++s)
      if (used_[s] && sink_hw_[s]) hw_jobs.push_back({sink_hw_[s].get(), bound_[s].present, 0, 0});
  }
  for (const HwJob& j : hw_jobs) {
    // A capture volume moved elsewhere (alsamixer) steps the input's level like a PUT does.
    const HwGainInfo before = j.columns ? j.hw->info() : HwGainInfo{};
    j.hw->service(j.present);
    if (j.columns) note_level_step(before, j.hw->info(), j.first, j.columns);
  }
}

void Devices::note_level_step(const HwGainInfo& before, const HwGainInfo& after, unsigned first,
                              unsigned columns) {
  // Only a dB control says how far the level moved; a percent one, a new pick or a (un)mute leaves
  // the denoiser to find the new noise floor on its own (~2 s).
  if (!before.available || !after.available || before.control != after.control ||
      before.unit != "dB" || after.unit != "dB" || before.muted || after.muted)
    return;
  const float db = after.value - before.value;
  if (std::fabs(db) < 0.01f) return;
  for (unsigned c = first; c < first + columns && c < kMaxInputs; ++c)
    add_level_step_db(ctl_.inputs[c], db);
}

void Devices::bind_sink_locked(unsigned slot, const SinkDevice& d) {
  const auto it = saved_.find(d.id);
  const SinkConfig cfg = it == saved_.end() ? SinkConfig{} : it->second;
  SinkControl& sc = ctl_.sinks[slot];
  for (unsigned c = 0; c < kMaxSinkWidth; ++c) apply_output(cfg.outputs[c], sc.outputs[c]);
  const SinkStart start = sink_start(d, cfg);
  sc.layout.store(static_cast<uint8_t>(start.layout));
  {
    const DeviceHint* h = board_.hint(d.id);
    sc.sync_delay_frames.store(sync_frames_locked(h ? h->output_delay_ms : 0.0f, cfg.sync_delay_ms));
  }

  used_[slot] = true;
  bound_[slot] = {slot, d, true};
  outputs_[slot] = std::make_unique<SinkOutput>(slot, sc, ctl_, engine_);
  sink_hw_[slot] = make_hw_gain("sink " + d.id, d.alsa, MixerDir::Playback, cfg.hw_gain);
  outputs_[slot]->bind(d, start.rate);
  engine_.set_sink_ring(slot, &outputs_[slot]->ring());
  LOG_INFO("sink {}: {} ({}, {}){}", slot, d.id, d.label, d.alsa, cfg.enabled ? ", on" : "");
  // The audio thread renders the channels before the sink's thread goes looking for them.
  if (cfg.enabled) {
    sc.enabled.store(true);
    outputs_[slot]->start();
  }
}

std::vector<Devices::Sink> Devices::sinks() const {
  std::lock_guard<std::mutex> lk(m_);
  std::vector<Sink> v;
  for (unsigned s = 0; s < kMaxSinks; ++s)
    if (used_[s]) v.push_back(bound_[s]);
  return v;
}

std::vector<Devices::Source> Devices::sources() const {
  std::lock_guard<std::mutex> lk(m_);
  std::vector<Source> v;
  for (const Input& in : inputs_) {
    SyncDelay d;
    const auto it = input_sync_.find(in.id);
    if (it != input_sync_.end()) d.ms = it->second;
    if (const DeviceHint* h = board_.hint(in.id)) d.builtin = h->input_delay_ms;
    Source src;
    src.id = in.id;
    src.label = in.label;
    src.first = in.first;
    src.channels = in.in->channels();
    src.present = in.present;
    src.status = in.in->status();
    src.sync = d;
    if (in.hw) {
      src.has_hw = true;
      src.hw_gain = in.hw->info();
    }
    v.push_back(std::move(src));
  }
  std::sort(v.begin(), v.end(), [](const Source& a, const Source& b) { return a.first < b.first; });
  return v;
}

std::string Devices::channel_name(unsigned slot, unsigned ch) const {
  std::lock_guard<std::mutex> lk(m_);
  if (slot >= kMaxSinks || !used_[slot] || ch >= kMaxSinkWidth) return {};
  const auto it = saved_.find(bound_[slot].device.id);
  return it == saved_.end() ? std::string() : it->second.names[ch];
}

std::vector<DeviceStatus> Devices::devices() const {
  std::lock_guard<std::mutex> lk(m_);
  return devices_;
}

std::map<std::string, SinkConfig> Devices::sink_configs() const {
  std::lock_guard<std::mutex> lk(m_);
  std::map<std::string, SinkConfig> out = saved_;
  for (unsigned s = 0; s < kMaxSinks; ++s) {
    if (!used_[s]) continue;
    const SinkControl& sc = ctl_.sinks[s];
    const bool had = out.count(bound_[s].device.id) != 0;
    SinkConfig& c = out[bound_[s].device.id];
    c.enabled = sc.enabled.load();
    // A device that could not yet be asked what it takes runs on guesses: keep what was saved.
    if (bound_[s].device.probed || !had) {
      c.layout = sink_layout_name(sink_layout(sc));
      c.sample_rate = outputs_[s]->sample_rate();
    }
    for (unsigned ch = 0; ch < kMaxSinkWidth; ++ch)
      c.outputs[ch] = output_from_control(sc.outputs[ch]);
    if (sink_hw_[s])
      if (auto l = sink_hw_[s]->level()) c.hw_gain = *l;
  }
  return out;
}

HwGainInfo Devices::sink_hw_gain(unsigned slot, bool* has_hw) const {
  std::lock_guard<std::mutex> lk(m_);
  const bool has = slot < kMaxSinks && used_[slot] && sink_hw_[slot];
  if (has_hw) *has_hw = has;
  return has ? sink_hw_[slot]->info() : HwGainInfo{};
}

HwGain* Devices::input_hw_locked(const std::string& id, bool* found) const {
  for (const Input& in : inputs_) {
    if (in.id != id) continue;
    *found = true;
    return in.hw.get();
  }
  *found = false;
  return nullptr;
}

HwGain* Devices::sink_hw_locked(const std::string& id, bool* found) const {
  for (unsigned s = 0; s < kMaxSinks; ++s) {
    if (!used_[s] || bound_[s].device.id != id) continue;
    *found = true;
    return sink_hw_[s].get();
  }
  *found = false;
  return nullptr;
}

Devices::HwSet Devices::hw_set(HwGain* hw, bool found, const HwGainRequest& r, std::string* err) {
  if (!found) return HwSet::NoDevice;
  if (!hw) {
    *err = "not an ALSA hardware device";
    return HwSet::Unavailable;
  }
  switch (hw->apply(r, err)) {
    case HwGain::Set::Ok: return HwSet::Ok;
    case HwGain::Set::Unavailable: return HwSet::Unavailable;
    case HwGain::Set::NoControl: return HwSet::NoControl;
    case HwGain::Set::Failed: break;
  }
  return HwSet::Failed;
}

Devices::HwSet Devices::set_input_hw_gain(const std::string& id, const HwGainRequest& r,
                                          std::string* err) {
  bool found = false;
  HwGain* hw;
  unsigned first = 0, columns = 0;
  {
    std::lock_guard<std::mutex> lk(m_);
    hw = input_hw_locked(id, &found);
    for (const Input& in : inputs_)
      if (in.id == id) {
        first = in.first;
        columns = in.in->channels();
      }
  }
  const HwGainInfo before = hw ? hw->info() : HwGainInfo{};
  const HwSet set = hw_set(hw, found, r, err);
  if (set == HwSet::Ok) note_level_step(before, hw->info(), first, columns);
  return set;
}

Devices::HwSet Devices::set_sink_hw_gain(const std::string& id, const HwGainRequest& r,
                                         std::string* err) {
  bool found = false;
  HwGain* hw;
  {
    std::lock_guard<std::mutex> lk(m_);
    hw = sink_hw_locked(id, &found);
  }
  return hw_set(hw, found, r, err);
}

std::map<std::string, HwGainLevel> Devices::input_hw_gain_configs() const {
  std::lock_guard<std::mutex> lk(m_);
  std::map<std::string, HwGainLevel> out = input_hw_gain_;
  for (const Input& in : inputs_)
    if (in.hw)
      if (auto l = in.hw->level()) out[in.id] = *l;
  return out;
}

int32_t Devices::sync_frames_locked(float builtin_ms, float ms) const {
  return static_cast<int32_t>(std::lround((builtin_ms + ms) * engine_.rate() / 1000.0));
}

bool Devices::set_sink_sync_delay(const std::string& id, float ms) {
  std::lock_guard<std::mutex> lk(m_);
  for (unsigned s = 0; s < kMaxSinks; ++s) {
    if (!used_[s] || bound_[s].device.id != id) continue;
    saved_[id].sync_delay_ms = ms;
    const DeviceHint* h = board_.hint(id);
    ctl_.sinks[s].sync_delay_frames.store(sync_frames_locked(h ? h->output_delay_ms : 0.0f, ms));
    return true;
  }
  return false;
}

bool Devices::set_input_sync_delay(const std::string& id, float ms) {
  std::lock_guard<std::mutex> lk(m_);
  for (Input& in : inputs_) {
    if (in.id != id) continue;
    input_sync_[id] = ms;
    const DeviceHint* h = board_.hint(id);
    in.in->set_sync_delay(sync_frames_locked(h ? h->input_delay_ms : 0.0f, ms));
    return true;
  }
  return false;
}

Devices::SyncDelay Devices::sink_sync_delay(const std::string& id) const {
  std::lock_guard<std::mutex> lk(m_);
  SyncDelay d;
  const auto it = saved_.find(id);
  if (it != saved_.end()) d.ms = it->second.sync_delay_ms;
  if (const DeviceHint* h = board_.hint(id)) d.builtin = h->output_delay_ms;
  return d;
}

Devices::SyncDelay Devices::input_sync_delay(const std::string& id) const {
  std::lock_guard<std::mutex> lk(m_);
  SyncDelay d;
  const auto it = input_sync_.find(id);
  if (it != input_sync_.end()) d.ms = it->second;
  if (const DeviceHint* h = board_.hint(id)) d.builtin = h->input_delay_ms;
  return d;
}

std::map<std::string, float> Devices::input_sync_configs() const {
  std::lock_guard<std::mutex> lk(m_);
  return input_sync_;
}

uint64_t Devices::pinned_bytes() const {
  std::lock_guard<std::mutex> lk(m_);
  uint64_t b = 0;
  for (const auto& o : outputs_)
    if (o) b += o->pinned_bytes();
  return b;
}

}  // namespace st
