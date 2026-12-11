#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

#include "alsa_devices.h"
#include "channel_layout.h"
#include "denoiser.h"
#include "util/log.h"

using json = nlohmann::json;

namespace st {

namespace {

// fsync a directory, so a rename inside it is on the medium; best effort, as there is no undoing
// the rename by then.
void fsync_dir(const std::string& path) {
  const int dir = open(path.c_str(), O_RDONLY | O_DIRECTORY);
  if (dir >= 0) {
    fsync(dir);
    close(dir);
  }
}

std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// One output's routing, shared by the engine card's outputs and every sink's so they cannot come
// to disagree on the file format, the clamps or what an unknown source falls back to.
json output_to_json(const OutputConfig& o) {
  return {{"source", {{"type", o.source_type}, {"index", o.source_index}}},
          {"gain_db", o.gain_db},
          {"mute", o.mute}};
}

OutputConfig output_from_json(const json& o) {
  OutputConfig c;
  if (o.contains("source")) {
    const json& src = o["source"];
    c.source_type = src.value("type", std::string("silence"));
    if (src.contains("index")) {
      const auto& idx = src["index"];
      c.source_index = idx.is_string() ? idx.get<std::string>() : std::to_string(idx.get<int>());
    }
  }
  c.gain_db = o.value("gain_db", 0.0f);
  c.mute = o.value("mute", false);
  return c;
}

json level_to_json(const HwGainLevel& l) {
  if (l.control.empty()) return {{"control", ""}};
  return {{"control", l.control}, {"unit", l.unit}, {"value", l.value}};
}

// False, and `out` untouched, for anything but a control with a known unit and a finite level, or
// the operator's "none": a bad entry is skipped, never the whole file.
bool level_from_json(const json& j, HwGainLevel* out) {
  if (!j.is_object() || !j.contains("control") || !j["control"].is_string()) return false;
  HwGainLevel l;
  l.control = j["control"].get<std::string>();
  if (!l.control.empty()) {
    if (!j.contains("unit") || !j["unit"].is_string() || !j.contains("value") ||
        !j["value"].is_number())
      return false;
    l.unit = j["unit"].get<std::string>();
    const double v = j["value"].get<double>();
    if ((l.unit != "dB" && l.unit != "%") || !std::isfinite(v)) return false;
    l.value = static_cast<float>(v);
  }
  *out = l;
  return true;
}

json sink_to_json(const SinkConfig& c) {
  json outs = json::array();
  for (const auto& o : c.outputs) outs.push_back(output_to_json(o));
  json j{{"enabled", c.enabled},
         {"sample_rate", c.sample_rate},
         {"layout", c.layout},
         {"outputs", outs},
         {"names", c.names}};
  // Only once calibrated, so a file from before calibration existed is written back as it was.
  if (c.sync_delay_ms != 0.0f) j["sync_delay_ms"] = c.sync_delay_ms;
  if (c.hw_gain) j["hw_gain"] = level_to_json(*c.hw_gain);
  return j;
}

void sink_from_json(const json& j, SinkConfig* c) {
  c->enabled = j.value("enabled", c->enabled);
  c->sample_rate = j.value("sample_rate", c->sample_rate);
  c->layout = j.value("layout", c->layout);
  c->sync_delay_ms = j.value("sync_delay_ms", c->sync_delay_ms);
  if (HwGainLevel l; j.contains("hw_gain") && level_from_json(j["hw_gain"], &l)) c->hw_gain = l;
  if (j.contains("outputs")) {
    const auto& arr = j.at("outputs");
    for (size_t i = 0; i < arr.size() && i < c->outputs.size(); ++i)
      c->outputs[i] = output_from_json(arr[i]);
  }
  if (j.contains("names")) {
    const auto v = j.at("names").get<std::vector<std::string>>();
    for (size_t i = 0; i < v.size() && i < c->names.size(); ++i) c->names[i] = v[i];
  }
}

}  // namespace

bool operator==(const HwGainLevel& a, const HwGainLevel& b) {
  return a.control == b.control && a.unit == b.unit && a.value == b.value;
}

void apply_output(const OutputConfig& o, OutputControl& oc) {
  SourceType type = SourceType::Silence;
  uint8_t index = 0;
  if (o.source_type == "input") {
    type = SourceType::Input;
    index = static_cast<uint8_t>(std::clamp(std::atoi(o.source_index.c_str()), 0,
                                            static_cast<int>(kMaxInputs) - 1));
  } else if (o.source_type == "gen") {
    GenId g = GenId::Sine;
    if (parse_gen(o.source_index, &g)) {
      type = SourceType::Gen;
      index = static_cast<uint8_t>(g);
    }
  }
  oc.source.store(pack_source(type, index));
  oc.gain_db.store(std::clamp(o.gain_db, kLevelMinDb, kLevelMaxDb));
  oc.mute.store(o.mute);
}

OutputConfig output_from_control(const OutputControl& oc) {
  OutputConfig c;
  const uint32_t packed = oc.source.load();
  const SourceType t = source_type(packed);
  const uint8_t idx = source_index(packed);
  c.source_type = to_string(t);
  if (t == SourceType::Input) {
    c.source_index = std::to_string(idx);
  } else if (t == SourceType::Gen) {
    c.source_index = gen_name(static_cast<GenId>(idx));
  }
  c.gain_db = oc.gain_db.load();
  c.mute = oc.mute.load();
  return c;
}

std::string Config::to_json() const {
  // A config holds its per-column arrays in the layout it says, and is written out in that one.
  const ChannelLayout cols = has_columns ? columns : channels();
  const unsigned total = std::min(cols.total(), kMaxInputs);
  json j;
  j["inputs"] = json::array();
  for (unsigned c = 0; c < total; ++c)
    j["inputs"].push_back({{"gain_db", inputs[c].gain_db},
                           {"mute", inputs[c].mute},
                           {"denoise", inputs[c].denoise},
                           {"mains_hz", inputs[c].mains_hz}});

  j["outputs"] = json::array();
  for (const auto& o : outputs) j["outputs"].push_back(output_to_json(o));

  j["generators"]["sine"] = {{"freq_hz", sine_freq_hz}, {"level_db", sine_level_db}};
  j["generators"]["noise"] = {{"mode", noise_mode}, {"level_db", noise_level_db}};
  j["generators"]["ping"] = {
      {"variant", ping_variant}, {"interval_s", ping_interval_s}, {"level_db", ping_level_db}};
  j["generators"]["music"] = {{"level_db", music_level_db}};

  j["input_map"] = input_map;
  j["output_map"] = output_map;
  j["input_names"] =
      std::vector<std::string>(input_names.begin(), input_names.begin() + total);
  j["output_names"] = output_names;
  j["loopback_offset_samples"] = loopback_offset_samples;
  j["listen"] = {{"codec", listen_codec}, {"bitrate_kbps", listen_bitrate_kbps}};
  j["net"] = {{"enabled", net_enabled},
              {"port", net_port},
              {"delay_ms", net_delay_ms},
              {"forget_after_min", net_forget_after_min},
              {"inputs", net_inputs}};
  // What the per-column arrays above are laid out as: the running layout, which is not
  // necessarily net.inputs' (a count changed and saved, but not yet restarted into).
  j["columns"] = {{"local", cols.local}, {"net", cols.net}, {"device", cols.device}};
  j["sinks"] = json::object();
  for (const auto& [id, sc] : sinks) j["sinks"][id] = sink_to_json(sc);
  if (!input_sync_ms.empty()) j["input_sync_ms"] = input_sync_ms;
  if (!input_hw_gain.empty()) {
    json g = json::object();
    for (const auto& [id, l] : input_hw_gain) g[id] = level_to_json(l);
    j["input_hw_gain"] = g;
  }
  j["bluetooth"] = {{"enabled", bluetooth.enabled},
                    {"name", bluetooth.name},
                    {"pairable", bluetooth.pairable},
                    {"discoverable_timeout_s", bluetooth.discoverable_timeout_s},
                    {"input", {{"enabled", bluetooth.input}}},
                    {"output", {{"device", bluetooth.output_device}}}};
  return j.dump(2);
}

bool Config::from_json(const std::string& text, Config* out, std::string* err) {
  Config c;
  try {
    const json j = json::parse(text);
    if (j.contains("inputs")) {
      const auto& arr = j.at("inputs");
      for (size_t i = 0; i < arr.size() && i < kMaxInputs; ++i) {
        c.inputs[i].gain_db = arr[i].value("gain_db", 0.0f);
        c.inputs[i].mute = arr[i].value("mute", false);
        c.inputs[i].denoise = arr[i].value("denoise", std::string("off"));
        c.inputs[i].mains_hz = arr[i].value("mains_hz", kMainsDefaultHz);
      }
    }

    if (j.contains("outputs")) {
      const auto& arr = j.at("outputs");
      for (size_t i = 0; i < arr.size() && i < kOutputs; ++i)
        c.outputs[i] = output_from_json(arr[i]);
    }

    if (j.contains("generators")) {
      const auto& g = j.at("generators");
      if (g.contains("sine")) {
        c.sine_freq_hz = g["sine"].value("freq_hz", c.sine_freq_hz);
        c.sine_level_db = g["sine"].value("level_db", c.sine_level_db);
      }
      if (g.contains("noise")) {
        c.noise_mode = g["noise"].value("mode", c.noise_mode);
        c.noise_level_db = g["noise"].value("level_db", c.noise_level_db);
      }
      if (g.contains("ping")) {
        c.ping_variant = g["ping"].value("variant", c.ping_variant);
        c.ping_interval_s = g["ping"].value("interval_s", c.ping_interval_s);
        c.ping_level_db = g["ping"].value("level_db", c.ping_level_db);
      }
      if (g.contains("music")) c.music_level_db = g["music"].value("level_db", c.music_level_db);
    }

    if (j.contains("input_map")) {
      const auto v = j.at("input_map").get<std::vector<uint8_t>>();
      for (size_t i = 0; i < v.size() && i < kInputs; ++i) c.input_map[i] = v[i];
    }
    if (j.contains("output_map")) {
      const auto v = j.at("output_map").get<std::vector<uint8_t>>();
      for (size_t i = 0; i < v.size() && i < kOutputs; ++i) c.output_map[i] = v[i];
    }
    if (j.contains("input_names")) c.input_names = j.at("input_names").get<std::vector<std::string>>();
    if (j.contains("output_names")) c.output_names = j.at("output_names").get<std::vector<std::string>>();
    c.loopback_offset_samples = j.value("loopback_offset_samples", c.loopback_offset_samples);
    if (j.contains("net")) {
      c.net_enabled = j["net"].value("enabled", c.net_enabled);
      c.net_port = j["net"].value("port", c.net_port);
      c.net_delay_ms = j["net"].value("delay_ms", c.net_delay_ms);
      c.net_forget_after_min = j["net"].value("forget_after_min", c.net_forget_after_min);
      c.net_inputs = j["net"].value("inputs", c.net_inputs);
    }
    if (j.contains("columns")) {
      const json& l = j.at("columns");
      c.columns.local = l.value("local", 0u);
      c.columns.net = l.value("net", 0u);
      c.columns.device = l.value("device", 0u);
      c.has_columns = c.columns.total() <= kMaxInputs;
    }
    if (j.contains("listen")) {
      c.listen_codec = j["listen"].value("codec", c.listen_codec);
      c.listen_bitrate_kbps = j["listen"].value("bitrate_kbps", c.listen_bitrate_kbps);
    }
    if (j.contains("sinks")) {
      for (const auto& [id, sj] : j.at("sinks").items()) sink_from_json(sj, &c.sinks[id]);
    }
    if (j.contains("input_sync_ms"))
      c.input_sync_ms = j.at("input_sync_ms").get<std::map<std::string, float>>();
    if (j.contains("input_hw_gain") && j["input_hw_gain"].is_object()) {
      for (const auto& [id, lj] : j["input_hw_gain"].items())
        if (HwGainLevel l; level_from_json(lj, &l)) c.input_hw_gain[id] = l;
    }
    // Before sinks were found at runtime, the Pi's two had keys of their own and named their
    // device. Read into the sink of that device, unless the file also has it under "sinks".
    for (const char* key : {"hdmi", "lineout"}) {
      if (!j.contains(key)) continue;
      const json& sj = j.at(key);
      const std::string id = pcm_device_id(sj.value("device", std::string()));
      if (id.empty() || c.sinks.count(id)) continue;
      sink_from_json(sj, &c.sinks[id]);
    }
    if (j.contains("bluetooth")) {
      const json& b = j.at("bluetooth");
      BtConfig& bt = c.bluetooth;
      bt.enabled = b.value("enabled", bt.enabled);
      bt.name = b.value("name", bt.name);
      bt.pairable = b.value("pairable", bt.pairable);
      bt.discoverable_timeout_s = b.value("discoverable_timeout_s", bt.discoverable_timeout_s);
      if (b.contains("input")) bt.input = b.at("input").value("enabled", bt.input);
      if (b.contains("output")) bt.output_device = b.at("output").value("device", bt.output_device);
    }
  } catch (const std::exception& e) {
    if (err) *err = e.what();
    return false;
  }

  c.input_names.resize(kMaxInputs);
  c.output_names.resize(kOutputs);
  c.bluetooth.discoverable_timeout_s =
      std::min(c.bluetooth.discoverable_timeout_s, kBtDiscoverableMaxS);
  *out = c;
  return true;
}

void Config::apply_to(Control& ctl, unsigned rate) const {
  for (unsigned i = 0; i < kMaxInputs; ++i) {
    ctl.inputs[i].gain_db.store(
        std::clamp(inputs[i].gain_db, channels().gain_min_db(i), channels().gain_max_db(i)));
    ctl.inputs[i].mute.store(inputs[i].mute);
    ctl.inputs[i].denoise.store(pack_denoise(Denoise::Off, inputs[i].mains_hz));
  }
  // Denoise in column order, each against those already on: a network channel is digital (no
  // mains to hum, nothing for Denoise to do), and past the caps (denoise_refusal) the rest stay off.
  for (unsigned i = 0; i < kMaxInputs; ++i) {
    Denoise d = Denoise::Off;
    if (!parse_denoise(inputs[i].denoise, &d)) d = Denoise::Off;
    if (const char* why = denoise_refusal(ctl, i, d)) {
      if (!channels().is_net(i))
        LOG_WARN("input {}: Denoise {} not applied: {}", i + 1, inputs[i].denoise, why);
      d = Denoise::Off;
    }
    ctl.inputs[i].denoise.store(pack_denoise(d, inputs[i].mains_hz));
  }

  for (unsigned i = 0; i < kOutputs; ++i) apply_output(outputs[i], ctl.outputs[i]);

  ctl.sine.freq_hz.store(std::clamp(sine_freq_hz, kSineFreqMinHz, kSineFreqMaxHz));
  ctl.sine.level_db.store(std::clamp(sine_level_db, kLevelMinDb, kLevelMaxDb));

  NoiseMode nm = NoiseMode::White;
  parse_noise(noise_mode, &nm);
  ctl.noise.mode.store(static_cast<uint8_t>(nm));
  ctl.noise.level_db.store(std::clamp(noise_level_db, kLevelMinDb, kLevelMaxDb));

  PingVariant pv = PingVariant::Tick;
  parse_ping(ping_variant, &pv);
  ctl.ping.variant.store(static_cast<uint8_t>(pv));
  ctl.ping.interval_s.store(std::clamp(ping_interval_s, kPingIntervalMinS, kPingIntervalMaxS));
  ctl.ping.level_db.store(std::clamp(ping_level_db, kLevelMinDb, kLevelMaxDb));
  ctl.ping.epoch.fetch_add(1);
  ctl.music.level_db.store(std::clamp(music_level_db, kLevelMinDb, kLevelMaxDb));

  ListenCodec lc = ListenCodec::Opus;
  parse_codec(listen_codec, &lc);
  ctl.listen.codec.store(static_cast<uint8_t>(lc));
  ctl.listen.bitrate_kbps.store(
      std::clamp(listen_bitrate_kbps, kListenBitrateMinKbps, kListenBitrateMaxKbps));

  // The delay is derived once, here and in the live PUT handlers, so the audio thread reads a
  // frame count instead of recomputing one per block — and so it is unambiguously zero while
  // neither network input nor the Bluetooth input is on.
  const unsigned dms = static_cast<unsigned>(std::clamp(
      net_delay_ms, static_cast<int>(kNetDelayMinMs), static_cast<int>(kNetDelayMaxMs)));
  ctl.net.enabled.store(net_enabled);
  ctl.net.bt_input.store(bluetooth.input);
  ctl.net.port.store(static_cast<uint16_t>(std::clamp(net_port, kNetPortMin, kNetPortMax)));
  ctl.net.delay_ms.store(dms);
  ctl.net.forget_after_min.store(static_cast<uint32_t>(
      std::clamp(net_forget_after_min, 0, static_cast<int>(kNetForgetMaxMin))));
  ctl.net.delay_frames.store(net_delay_frames(ctl.net, rate));
  ctl.net.inputs.store(net_inputs);

  // A saved map that is not a permutation (see is_slot_permutation) is rejected wholesale.
  if (is_slot_permutation(input_map, kTdmSlots)) {
    for (unsigned i = 0; i < kInputs; ++i) ctl.input_map[i].store(input_map[i]);
  } else {
    LOG_WARN("input_map is not a permutation — falling back to identity");
    for (unsigned i = 0; i < kInputs; ++i) ctl.input_map[i].store(static_cast<uint8_t>(i));
  }

  if (is_slot_permutation(output_map, kOutputs)) {
    for (unsigned i = 0; i < kOutputs; ++i) ctl.output_map[i].store(output_map[i]);
  } else {
    LOG_WARN("output_map is not a permutation — falling back to identity");
    for (unsigned i = 0; i < kOutputs; ++i) ctl.output_map[i].store(static_cast<uint8_t>(i));
  }
}

void Config::remap_columns(const ChannelLayout& to) {
  ChannelLayout from = to;
  if (has_columns) {
    from = columns;
  } else {
    from.net = kNetInputsDefault;
  }
  columns = to;
  has_columns = true;
  if (from.local == to.local && from.net == to.net && from.device == to.device) return;

  // Where column `c` of `from` lands in `to`, or -1: the same section, the same place in it.
  auto map = [&](unsigned c) -> int {
    if (c < from.local) return c < to.local ? static_cast<int>(c) : -1;
    if (from.is_net(c)) {
      const unsigned k = c - from.net_base();
      return k < to.net ? static_cast<int>(to.net_base() + k) : -1;
    }
    const unsigned k = c - from.device_base();
    return k < to.device ? static_cast<int>(to.device_base() + k) : -1;
  };

  const std::array<InputConfig, kMaxInputs> old_inputs = inputs;
  const std::vector<std::string> old_names = input_names;
  inputs = {};
  std::fill(input_names.begin(), input_names.end(), std::string());
  for (unsigned c = 0; c < from.total() && c < kMaxInputs; ++c) {
    const int n = map(c);
    if (n < 0) continue;
    inputs[n] = old_inputs[c];
    if (c < old_names.size()) input_names[n] = old_names[c];
  }

  auto reroute = [&](OutputConfig& o) {
    if (o.source_type != "input") return;
    const int c = std::atoi(o.source_index.c_str());
    const int n = c >= 0 && static_cast<unsigned>(c) < from.total() ? map(c) : -1;
    if (n < 0) {
      o.source_type = "silence";
      o.source_index.clear();
    } else {
      o.source_index = std::to_string(n);
    }
  };
  for (OutputConfig& o : outputs) reroute(o);
  for (auto& [id, sc] : sinks)
    for (OutputConfig& o : sc.outputs) reroute(o);
  LOG_INFO("config: inputs moved from {} local + {} net + {} device columns to {} + {} + {}",
           from.local, from.net, from.device, to.local, to.net, to.device);
}

Config Config::from_control(const Control& ctl, const Config& base) {
  Config c = base;
  for (unsigned i = 0; i < kMaxInputs; ++i) {
    c.inputs[i].gain_db = ctl.inputs[i].gain_db.load();
    c.inputs[i].mute = ctl.inputs[i].mute.load();
    const uint8_t d = ctl.inputs[i].denoise.load();
    c.inputs[i].denoise = denoise_name(denoise_level(d));
    c.inputs[i].mains_hz = denoise_mains_hz(d);
  }

  for (unsigned i = 0; i < kOutputs; ++i) c.outputs[i] = output_from_control(ctl.outputs[i]);
  c.bluetooth.input = ctl.net.bt_input.load();

  c.sine_freq_hz = ctl.sine.freq_hz.load();
  c.sine_level_db = ctl.sine.level_db.load();
  c.noise_mode = noise_name(static_cast<NoiseMode>(ctl.noise.mode.load()));
  c.noise_level_db = ctl.noise.level_db.load();
  c.ping_variant = ping_name(static_cast<PingVariant>(ctl.ping.variant.load()));
  c.ping_interval_s = ctl.ping.interval_s.load();
  c.ping_level_db = ctl.ping.level_db.load();
  c.music_level_db = ctl.music.level_db.load();

  for (unsigned i = 0; i < kInputs; ++i) c.input_map[i] = ctl.input_map[i].load();
  for (unsigned i = 0; i < kOutputs; ++i) c.output_map[i] = ctl.output_map[i].load();

  c.listen_codec = codec_name(static_cast<ListenCodec>(ctl.listen.codec.load()));
  c.listen_bitrate_kbps = ctl.listen.bitrate_kbps.load();
  c.net_enabled = ctl.net.enabled.load();
  c.net_port = ctl.net.port.load();
  c.net_delay_ms = static_cast<int>(ctl.net.delay_ms.load());
  c.net_forget_after_min = static_cast<int>(ctl.net.forget_after_min.load());
  c.net_inputs = ctl.net.inputs.load();
  return c;
}

ConfigStore::ConfigStore(std::string defaults_path, std::string data_dir)
    : defaults_path_(std::move(defaults_path)), data_dir_(std::move(data_dir)) {
  saved_path_ = data_dir_ + "/config.json";
}

bool ConfigStore::has_saved() const {
  struct stat st{};
  return stat(saved_path_.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool ConfigStore::is_mountpoint() const {
  struct stat a{}, b{};
  if (stat(data_dir_.c_str(), &a) != 0) return false;
  if (stat((data_dir_ + "/..").c_str(), &b) != 0) return false;
  return a.st_dev != b.st_dev;
}

bool ConfigStore::is_persistent() const {
  // The /data entry in fstab carries nofail, so a missing or unreadable data partition does not
  // stop the boot, and soundtester-sshkeys.sh then mounts a tmpfs at /data so that sshd still
  // gets host keys. That leaves a /data that looks completely normal and is RAM: a save would
  // report success and be gone at the next power cycle. So look for a RAM filesystem mounted
  // *at* the data directory. A plain directory on a dev box is not a mountpoint at all, so this
  // stays out of the way there.
  constexpr decltype(statfs::f_type) kTmpfsMagic = 0x01021994;
  constexpr decltype(statfs::f_type) kRamfsMagic = 0x858458f6;

  if (!is_mountpoint()) return true;
  struct statfs sf{};
  if (statfs(data_dir_.c_str(), &sf) != 0) return true;  // cannot tell — do not block the save
  return sf.f_type != kTmpfsMagic && sf.f_type != kRamfsMagic;
}

bool ConfigStore::remount(bool writable, std::string* err) const {
  // On a dev box the data directory is a plain directory, not a mount: nothing to flip.
  if (!is_mountpoint()) return true;

  const unsigned long flags =
      static_cast<unsigned long>(MS_REMOUNT) | (writable ? 0UL : static_cast<unsigned long>(MS_RDONLY));
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (mount(nullptr, data_dir_.c_str(), nullptr, flags, nullptr) == 0) return true;
    if (errno != EBUSY) break;
    usleep(100 * 1000);
  }
  if (err) {
    *err = std::string("remount ") + (writable ? "rw" : "ro") + " " + data_dir_ + ": " +
           strerror(errno);
  }
  return false;
}

Config ConfigStore::load() {
  Config cfg;
  std::string err;
  // A text that is there and parses; "" (missing or empty) leaves err empty.
  const auto parse = [&](const std::string& path) {
    const std::string text = read_file(path);
    err.clear();
    return !text.empty() && Config::from_json(text, &cfg, &err);
  };

  if (parse(saved_path_)) {
    LOG_INFO("loaded saved config from {}", saved_path_);
    return cfg;
  }
  if (!err.empty()) LOG_WARN("ignoring invalid saved config {}: {}", saved_path_, err);

  if (parse(defaults_path_)) {
    LOG_INFO("loaded defaults from {}", defaults_path_);
    return cfg;
  }
  if (!err.empty()) {
    LOG_WARN("invalid defaults {}: {} — using built-ins", defaults_path_, err);
  } else {
    LOG_WARN("no config at {} — using built-ins", defaults_path_);
  }
  return Config{};
}

bool ConfigStore::save(const Config& cfg, std::string* err) {
  std::lock_guard<std::mutex> lk(write_m_);
  if (!is_persistent()) {
    if (err) {
      *err = "the data partition is not mounted (" + data_dir_ +
             " is a RAM fallback) — settings cannot be saved as boot defaults";
    }
    LOG_ERROR("refusing to save: {} is a tmpfs, so nothing written there would survive a reboot",
              data_dir_);
    return false;
  }
  return while_writable(err, [&] {
    bool ok = false;
    const std::string tmp = saved_path_ + ".tmp";
    const std::string text = cfg.to_json();

    // Durability order matters: the data must be on the medium before the rename publishes
    // it, and the rename itself must be on the medium before power can be pulled.
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      if (err) *err = std::string("open ") + tmp + ": " + strerror(errno);
    } else {
      ssize_t written = write(fd, text.data(), text.size());
      if (written != static_cast<ssize_t>(text.size())) {
        if (err) *err = std::string("write: ") + strerror(errno);
        close(fd);
      } else if (fsync(fd) != 0) {
        if (err) *err = std::string("fsync: ") + strerror(errno);
        close(fd);
      } else {
        close(fd);
        if (rename(tmp.c_str(), saved_path_.c_str()) != 0) {
          if (err) *err = std::string("rename: ") + strerror(errno);
        } else {
          fsync_dir(data_dir_);
          ok = true;
        }
      }
    }

    if (!ok) unlink(tmp.c_str());
    if (ok) LOG_INFO("saved boot defaults to {}", saved_path_);
    return ok;
  });
}

bool ConfigStore::reset(std::string* err) {
  std::lock_guard<std::mutex> lk(write_m_);
  if (!has_saved()) return true;
  return while_writable(err, [&] {
    if (unlink(saved_path_.c_str()) != 0 && errno != ENOENT) {
      if (err) *err = std::string("unlink: ") + strerror(errno);
      return false;
    }
    LOG_INFO("removed {} — next boot uses the image defaults", saved_path_);
    return true;
  });
}

bool ConfigStore::while_writable(std::string* err, const std::function<bool()>& work) const {
  if (!remount(true, err)) return false;
  const bool ok = work();
  std::string rerr;
  if (!remount(false, &rerr)) LOG_ERROR("{} — data partition left writable!", rerr);
  return ok;
}

namespace {

// fsync every file and directory under `root`, deepest first, so the rename that publishes the
// tree cannot reach the medium ahead of what it publishes. False on the first failure.
bool fsync_tree(const std::filesystem::path& root, std::string* err) {
  namespace fs = std::filesystem;
  std::vector<std::string> paths{root.string()};
  std::error_code ec;
  for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::end(it);
       it.increment(ec)) {
    paths.push_back(it->path().string());
  }
  if (ec) {
    if (err) *err = "walk " + root.string() + ": " + ec.message();
    return false;
  }
  for (auto p = paths.rbegin(); p != paths.rend(); ++p) {
    const int fd = open(p->c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fsync(fd) != 0) {
      if (err) *err = "fsync " + *p + ": " + strerror(errno);
      if (fd >= 0) close(fd);
      return false;
    }
    close(fd);
  }
  return true;
}

}  // namespace

bool ConfigStore::save_dir(const std::string& src, const std::string& name, std::string* err) {
  std::lock_guard<std::mutex> lk(write_m_);
  namespace fs = std::filesystem;
  if (!is_persistent()) {
    if (err) *err = data_dir_ + " is a RAM fallback — " + name + " cannot be kept";
    return false;
  }
  std::error_code ec;
  if (!fs::is_directory(src, ec)) {
    if (err) *err = src + " is not a directory";
    return false;
  }
  return while_writable(err, [&] {
    // Copied beside the old tree and swapped in by rename, so a power cut leaves either the old
    // pairings or the new ones, never half of each. The .old step exists because a directory cannot
    // be renamed over a non-empty one.
    const fs::path dst = fs::path(data_dir_) / name;
    const fs::path tmp = fs::path(data_dir_) / (name + ".new");
    const fs::path old = fs::path(data_dir_) / (name + ".old");
    bool ok = false;
    fs::remove_all(tmp, ec);
    fs::remove_all(old, ec);
    fs::copy(src, tmp, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
    if (ec) {
      if (err) *err = "copy " + src + ": " + ec.message();
    } else if (fsync_tree(tmp, err)) {
      if (fs::exists(dst, ec)) fs::rename(dst, old, ec);
      if (!ec) fs::rename(tmp, dst, ec);
      if (ec) {
        if (err) *err = "rename into " + dst.string() + ": " + ec.message();
      } else {
        fs::remove_all(old, ec);
        fsync_dir(data_dir_);
        ok = true;
      }
    }
    if (!ok) fs::remove_all(tmp, ec);
    if (ok) LOG_INFO("saved {} to {}", src, dst.string());
    return ok;
  });
}

}  // namespace st
