#include <CLI11.hpp>
#include <alsa/asoundlib.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "analysis.h"
#include "audio_engine.h"
#include "bluetooth.h"
#include "bt_input.h"
#include "bt_player.h"
#include "board.h"
#include "build_info.h"
#include "capture.h"
#include "channel_layout.h"
#include "config.h"
#include "constants.h"
#include "control.h"
#include "denoiser.h"
#include "devices.h"
#include "kmsg_watch.h"
#include "ring_buffer.h"
#include "util/log.h"
#include "util/sysinfo.h"
#include "webserver.h"

namespace {
st::WebServer* g_server = nullptr;
std::atomic<bool> g_stopping{false};

void on_signal(int) {
  g_stopping.store(true);
  if (g_server) g_server->stop();
}

// alsa-lib prints its own line to stderr for every failed lookup, and a device that is not there
// yet (the Octo early in boot) or any more (a USB interface unplugged) is looked up every few
// seconds for as long as that lasts. The daemon says once, in its own words, what failed; alsa-lib's
// version is for --verbose.
void alsa_lib_message(const char* file, int line, const char* function, int err, const char* fmt,
                      ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  LOG_DEBUG("alsa-lib {}:{} {}: {}{}{}", file ? file : "?", line, function ? function : "?", msg,
            err ? ": " : "", err ? snd_strerror(err) : "");
}

// Bound how long a stop can take. Each WebSocket connection has a reader thread parked in a
// blocking recv (see WsReadPump in webserver.cpp); a client still attached when we are asked to
// stop leaves that recv blocked until the socket's read timeout, and the clean path joins it. The
// daemon holds nothing a teardown must flush — config saves are explicit — so once a stop is
// requested, give the clean path a moment and then hard-exit. The kernel reclaims the ALSA handle,
// the mlock'd ring and the threads. Without this, a reboot from the web console would stall until
// systemd's stop timeout fired SIGKILL.
void start_shutdown_watchdog() {
  std::thread([] {
    using namespace std::chrono_literals;
    while (!g_stopping.load()) std::this_thread::sleep_for(100ms);
    std::this_thread::sleep_for(3s);
    std::_Exit(0);
  }).detach();
}
// The longest ring, kRingFramesMin..kRingFrames, whose `columns` this machine has the RAM for, or
// 0 if not even the shortest fits. Every column is pinned whether or not anything is ever sent to
// it, and a freeze copies each one too, so a column costs the ring's frames plus a default analyze
// buffer's, and something has to be left over for everything else. `avail` 0 (no /proc/meminfo)
// is no opinion: the full ring.
size_t ring_frames_for(unsigned columns, unsigned rate, uint64_t avail) {
  constexpr uint64_t kKeepFree = 128ull * 1024 * 1024;
  if (avail == 0) return st::kRingFrames;
  const uint64_t analyze = static_cast<uint64_t>(st::kCaptureDefaultSeconds * rate);
  for (size_t frames = st::kRingFrames; frames >= st::kRingFramesMin; frames >>= 1) {
    const uint64_t need = uint64_t{columns} * (frames + analyze) * sizeof(float) + kKeepFree;
    if (need <= avail) return frames;
  }
  return 0;
}

// The most network inputs this machine has the RAM for, at the shortest ring. Never fewer than the
// default count, which every supported board has always run with: this only stops a raised count
// from pinning the board into the OOM killer.
unsigned net_inputs_that_fit(const st::ChannelLayout& l, unsigned rate, uint64_t avail) {
  const unsigned fixed = l.local + l.device;
  unsigned fit = st::kNetInputsDefault;
  while (fixed + fit < st::kMaxInputs && ring_frames_for(fixed + fit + 1, rate, avail)) ++fit;
  return fit;
}
}  // namespace

int main(int argc, char** argv) {
  CLI::App app{"soundtesterd — multichannel audio test appliance"};

  bool sim = false;
  bool bluetooth = false;
  bool no_bluetooth = false;
  bool desktop = false;
  bool verbose = false;
  bool bench_denoise = false;
  unsigned sim_stagger = 0;
  std::string board_path = "/etc/soundtester/board.json";
  std::string device;
  unsigned rate = 0;
  unsigned period = 0;
  int port = 80;
  int net_port = 0;  // 0 = whatever the config says
  unsigned net_inputs = 0;  // 0 = whatever the config says
  std::vector<std::string> extra_sinks;
  std::vector<std::string> extra_inputs;
  std::string bt_adapter;
  std::string www = "/usr/share/soundtester/www";
  std::string config_path = "/etc/soundtester/config.json";
  std::string data_dir = "/data";

  app.add_option("--board", board_path,
                 "What the image says about the board: its engine card, rate and period, and "
                 "names for its devices (default /etc/soundtester/board.json; none is a desktop)");
  app.add_flag("--sim", sim, "Run without hardware: a simulated card loops each output back to its input");
  app.add_option("--sim-stagger", sim_stagger,
                 "Simulator: extra delay per input channel, in frames (channel c is delayed c x N)");
  app.add_option("--device", device,
                 "The engine card: capture paces the engine, playback is linked to it (default "
                 "board.json's; none means a timer paces it)");
  app.add_option("--rate", rate, "Sample rate (default board.json's)");
  app.add_option("--period", period, "Period size in frames (default board.json's)");
  app.add_option("--port", port, "HTTP port (default 80)");
  app.add_option("--net-port", net_port, "TCP port for network audio input (default 4010)");
  app.add_option("--net-inputs", net_inputs,
                 "How many network inputs to have (default config.json's net.inputs, 6)");
  app.add_option("--sink", extra_sinks,
                 "Also offer this ALSA device as a sink, e.g. default to hear it through a "
                 "desktop's speakers (repeatable; hardware devices are found without it)");
  app.add_option("--input", extra_inputs,
                 "Also record from this ALSA device, e.g. pipewire for a desktop's default "
                 "source (repeatable; hardware devices are found without it, unless board.json "
                 "has \"scan\": false)");
  app.add_flag("--bluetooth", bluetooth,
               "Run the Bluetooth manager even where board.json says there is no radio, or under "
               "--sim. It takes over the adapter of the machine it runs on, so on a desktop point "
               "it at tools/fake-bluez instead (make run BT=fake)");
  app.add_flag("--no-bluetooth", no_bluetooth,
               "Leave the radio alone even where board.json has one: a board's profile run on a "
               "desktop (make run DEVICE=...)")
      ->excludes("--bluetooth");
  app.add_flag("--desktop", desktop,
               "Run as on a workstation whatever board.json says: its devices' own volumes are "
               "read and set only when asked, reboot and shutdown do nothing, Bluetooth pairings "
               "stay with its bluetoothd (a board's profile run on a desktop: make run DEVICE=...)");
  app.add_option("--bt-adapter", bt_adapter,
                 "The Bluetooth adapter to run, as hciN or its address, where the machine has "
                 "others that are not the tester's: a desktop whose own radio PipeWire uses "
                 "(default: hci0, or the only one)");
  app.add_option("--www", www, "Directory of static web files");
  app.add_option("--config", config_path, "Path to the default config");
  app.add_option("--data-dir", data_dir, "Where saved settings live (the writable partition)");
  app.add_flag("-v,--verbose", verbose, "Debug logging");
  app.add_flag("--bench-denoise", bench_denoise,
               "Time Denoise's spectral stage on this CPU at --rate (default 96000), print it and "
               "exit. Opens no device, so it can run beside the service");
  CLI11_PARSE(app, argc, argv);

  if (bench_denoise) {
    const unsigned r = rate ? rate : 96000;
    const st::DenoisePlan plan(r);
    const st::DenoiseBench b = st::denoise_bench(r, 2000);
    const double frames_per_s = static_cast<double>(r) / plan.hop;
    std::printf("denoise at %u Hz (frame %u, hop %u): fft %.1f us, ifft %.1f us, per-bin %.1f us, "
                "whole frame %.1f us = %.1f %% of one core per denoised input\n",
                r, plan.n, plan.hop, b.fft_us, b.ifft_us, b.frame_us - b.fft_us - b.ifft_us,
                b.frame_us, 100.0 * b.frame_us * frames_per_s / 1e6);
    return 0;
  }

  st::init_logging(verbose);
  snd_lib_error_set_handler(alsa_lib_message);

  st::Board board;
  std::string berr;
  if (!st::load_board(board_path, &board, &berr)) {
    // A board file the image ships and cannot read is a broken image, not a desktop.
    LOG_ERROR("{}", berr);
    return 1;
  }
  // No file is a desktop. On a board it is a daemon copied without the /etc files that came with
  // it: the engine card goes unused, so say so where it will be seen.
  if (!sim && board.engine_device.empty() && device.empty() && access(board_path.c_str(), F_OK) != 0)
    LOG_WARN("no {}: running with no engine card, as on a desktop", board_path);

  // Command-line overrides win over the board file.
  if (desktop) board.desktop = true;
  st::EngineOptions eopt;
  eopt.sim = sim;
  eopt.device = device.empty() ? board.engine_device : device;
  eopt.rate = rate ? rate : board.rate;
  eopt.period = period ? period : board.period;
  eopt.periods = board.periods;
  eopt.capture_channels = board.capture_channels;
  eopt.sim_stagger = sim_stagger;

  // Before the layout: how many network inputs there are is a setting.
  st::ConfigStore store(config_path, data_dir);
  st::Config cfg = store.load();

  // The ring's columns, fixed from here on: the engine card's own channels, if it has one (the
  // simulator is an Octo), then the network inputs, then the device inputs.
  st::ChannelLayout layout;
  if (eopt.timer() && !sim) {
    layout.local = 0;
    layout.outputs = 0;
  }
  // The network inputs are a setting and come first, leaving the device inputs at least one stereo
  // interface's worth; then the device inputs take every column left that RAM still has a ring for
  // (no fixed count: plug in another card and it gets columns), or at most board.json's cap.
  const unsigned device_cap = board.device_inputs ? board.device_inputs : st::kMaxInputs;
  layout.device = std::min({device_cap, st::kDeviceInputsMin,
                            st::kMaxInputs - layout.local - st::kNetInputsMin});
  const unsigned net_max = st::kMaxInputs - layout.local - layout.device;
  const unsigned net_want =
      std::clamp(net_inputs ? net_inputs : cfg.net_inputs, st::kNetInputsMin, net_max);
  const uint64_t mem_avail = st::meminfo_bytes("MemAvailable:");
  const unsigned net_fit = net_inputs_that_fit(layout, eopt.rate, mem_avail);
  layout.net = std::min(net_want, net_fit);
  if (layout.net < net_want) {
    LOG_WARN("{} network inputs asked for, {} fit in this machine's RAM: running with {}",
             net_want, net_fit, layout.net);
  }
  const unsigned default_columns = layout.local + st::kNetInputsDefault + layout.device;
  while (layout.total() < st::kMaxInputs && layout.device < device_cap &&
         ring_frames_for(layout.total() + 1, eopt.rate, mem_avail))
    ++layout.device;
  st::set_channels(layout);
  LOG_INFO("soundtesterd {} (built {})", st::kBuildGit, st::kBuildTime);
  LOG_INFO("board: {}; {} Hz, period {}; {} local inputs, {} outputs, {} network inputs, {} for "
           "device inputs",
           sim ? std::string("simulated Octo")
               : eopt.device.empty() ? std::string("no engine card") : eopt.device,
           eopt.rate, eopt.period, layout.local, layout.outputs, layout.net, layout.device);
  // Saved gains, names and routes follow their inputs to wherever this layout put them.
  cfg.remap_columns(layout);
  if (net_inputs) cfg.net_inputs = net_inputs;

  // A tmpfs on /data means the real partition never mounted. The box still runs and stays
  // reachable, but nothing can be saved — say so at startup rather than letting the first
  // "Save as boot defaults" discover it.
  if (!store.is_persistent()) {
    LOG_ERROR("{} is a RAM filesystem: the data partition did not mount. The appliance runs "
              "normally, but settings cannot be saved as boot defaults.",
              data_dir);
  }

  if (net_port > 0) cfg.net_port = net_port;
  // Bluetooth is the board's own radio. A simulated run leaves the workstation's alone unless
  // asked, and so does --no-bluetooth (a board's profile on a desktop), and with it the audio
  // paths that would go looking for bluez-alsa.
  const bool run_bt = !no_bluetooth && (bluetooth || (!sim && board.bluetooth));
  if (!run_bt) cfg.bluetooth.input = false;

  st::Control ctl;
  cfg.apply_to(ctl, eopt.rate);

  // As long as RAM allows with these columns: the full ring unless the inputs leave no room for
  // it. A layout no wider than the default always gets the full one, as it always has.
  size_t ring_frames = ring_frames_for(layout.total(), eopt.rate, mem_avail);
  if (ring_frames == 0 || layout.total() <= default_columns) ring_frames = st::kRingFrames;
  if (ring_frames < st::kRingFrames) {
    LOG_INFO("ring shortened to {:.1f} s to fit {} inputs in RAM", ring_frames / double(eopt.rate),
             layout.total());
  }
  st::RingBuffer ring(ring_frames, layout.total(), 2ull * eopt.period);
  st::AudioEngine engine(ctl, ring, eopt);

  // Wired in before start(), so the audio thread never sees a half-constructed server. A bind
  // failure is reported through /api/net, not fatal — same reasoning as a card that will not
  // open: taking the console down removes the only way to find out what went wrong.
  st::NetAudioServer net(ctl, engine.rate(), st::kNetGuardPeriod, engine.clock());
  engine.set_net(&net);
  if (cfg.net_enabled) net.start(ctl.net.port.load());

  // Sinks are found at runtime, and each hands the engine its ring when it is: see Devices. Their
  // own volumes are set again when found only on the appliance: a workstation's mixers are read,
  // never set behind its back.
  st::Devices devices(ctl, engine, board, sim ? std::string() : eopt.device, extra_sinks,
                      extra_inputs, !sim && !board.desktop);
  // The Bluetooth output: a sink on bluez-alsa's playback PCM, which no scan finds. Stereo, as A2DP
  // is, at whichever of SBC's rates the speaker agreed to.
  if (run_bt) {
    st::SinkDevice d;
    d.id = st::kBtSinkId;
    d.alsa = cfg.bluetooth.output_device;
    d.label = "Bluetooth";
    d.layouts = {st::SinkLayout::Stereo};
    d.rates = {44100, 48000};
    d.probed = true;
    d.local_queue = true;
    devices.add_fixed_sink(d);
  }

  st::BtSettings bt_settings;
  bt_settings.enabled = cfg.bluetooth.enabled;
  bt_settings.name = cfg.bluetooth.name;
  bt_settings.pairable = cfg.bluetooth.pairable;
  bt_settings.discoverable_timeout_s = cfg.bluetooth.discoverable_timeout_s;
  st::BtManager bt(bt_settings);
  bt.set_adapter(bt_adapter);
  // BlueZ keeps its pairing keys in /var/lib/bluetooth, which on the read-only image is RAM. They
  // are copied to the data partition whenever the set of paired devices changes, and the boot
  // script (soundtester-bluetooth) puts them back before bluetoothd starts. Not in a simulated run
  // or on a desktop: those keys are the workstation's, or the fake's.
  if (!sim && !board.desktop) {
    bt.on_bonds_changed([&store] {
      std::string err;
      if (!store.save_dir("/var/lib/bluetooth", "bluetooth", &err))
        LOG_WARN("bluetooth: pairings not saved: {}", err);
    });
  }
  st::BtInput bt_in(ctl, net, bt);

  // A card that will not open is never fatal: the audio thread keeps retrying and the web
  // console comes up regardless, reporting the failure in /api/state. Only a thread that
  // cannot be created is fatal.
  if (!engine.start()) {
    LOG_ERROR("could not create the audio thread");
    return 1;
  }

  devices.start(cfg.sinks, cfg.input_sync_ms, cfg.input_hw_gain);

  // What a speaker the output plays to is told it is playing, and what its buttons do: the same
  // switch, mutes and routing as the console's (bt_player.h). The sink is bound by the first scan,
  // which start() has just run.
  std::unique_ptr<st::BtTesterPlayer> bt_player;
  if (const int slot = devices.slot_of(st::kBtSinkId); slot >= 0) {
    st::SinkOutput& out = devices.output(static_cast<unsigned>(slot));
    bt_player = std::make_unique<st::BtTesterPlayer>(ctl, out.control(), [&out](bool on) {
      if (on) {
        out.control().enabled.store(true);
        out.start();
      } else {
        out.stop();
        out.control().enabled.store(false);
      }
    });
    bt.set_local_player({[p = bt_player.get()](uint64_t now_ns) { return p->poll(now_ns); },
                         [p = bt_player.get()](const std::string& cmd) { return p->command(cmd); }});
  }
  if (run_bt) {
    bt.start();
  } else {
    bt.set_not_running_reason(
        sim ? "the simulator leaves this machine's Bluetooth alone — run it with --bluetooth, or "
              "make run BT=fake"
            : board.desktop ? "not started: run it with a free adapter (make pc BT=hci1; "
                              "make pc-bt-adapters lists them)"
                            : "this board has no Bluetooth (board.json)");
  }
  if (ctl.net.bt_input.load()) bt_in.start();

  st::Analysis analysis(ring, engine.rate());
  analysis.start();

  st::CaptureStore capture(ring, engine.rate(), engine.period());

  // I2S sync errors are the engine card's: nothing to watch for without one.
  st::KmsgWatch kmsg;
  if (layout.local) kmsg.start();

  st::WebOptions wopt;
  wopt.www_dir = www;
  wopt.port = port;
  // A simulated run, or any run on a desktop, is someone's workstation: its reboot/shutdown
  // buttons must not systemctl the host.
  wopt.allow_reboot = !sim && !board.desktop;
  wopt.net_inputs_max = std::min(net_max, net_fit);
  wopt.version_git = st::kBuildGit;
  wopt.build_time = st::kBuildTime;

  st::Deps deps{ctl, net, devices, bt, bt_in, ring, engine, analysis, capture, kmsg, store, cfg};
  st::WebServer server(deps, wopt);
  g_server = &server;

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  std::signal(SIGPIPE, SIG_IGN);
  start_shutdown_watchdog();

  const bool ok = server.start();

  LOG_INFO("shutting down");
  kmsg.stop();
  analysis.stop();
  bt_in.stop();
  bt.stop();  // before the sinks: a speaker's play button would start the output again
  devices.stop();
  engine.stop();
  g_server = nullptr;
  return ok ? 0 : 1;
}
