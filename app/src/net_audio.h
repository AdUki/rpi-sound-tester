#pragma once

#include <netinet/in.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "constants.h"
#include "control.h"
#include "net_rate.h"
#include "util/asrc.h"
#include "util/clock.h"
#include "vorbis_decode.h"

namespace st {

// One network input channel's timeline: a ring indexed by ABSOLUTE sample number rather than by
// arrival order. A packet is placed at the index its sender asked for, which is what makes the
// whole feature work — out-of-order and duplicate packets land correctly by construction, a lost
// packet leaves a hole rather than shifting everything after it, and there is no jitter-buffer
// state machine to get wrong. The timeline *is* the jitter buffer.
//
// Exactly one writer (that channel's connection thread) and one reader (the audio thread), and
// they are kept apart in the index space rather than by a lock: a write is only accepted well
// ahead of where the reader is, so the two never touch the same frames.
class NetTimeline {
 public:
  enum class Write { Ok, Late, OutOfRange };

  explicit NetTimeline(size_t frames);

  // Connection thread. `reader_n` is where the audio thread currently is; `guard` is how far
  // ahead of it a packet must land to be safe from the reader, and `max_lead` how far ahead is
  // still plausible rather than a bug or a hostile sender.
  Write write(uint64_t at, const float* samples, size_t frames, uint64_t reader_n, uint64_t guard,
              uint64_t max_lead);

  // Audio thread only. Copies [n, n+frames) into `out` at `stride`. With `clear`, also zeroes
  // the region it just consumed — which is what makes "never arrived" mean silence: nothing has
  // to track which individual frames are present, because unwritten frames are already zero.
  // Only the trailing of the two readers clears, or the other would find the data gone.
  void read(uint64_t n, size_t frames, float* out, size_t stride, bool clear);

  // Highest (target + frames) ever accepted. The reader compares against it to notice that it
  // has run past the end of what the sender has supplied.
  uint64_t write_end() const { return write_end_.load(std::memory_order_acquire); }
  void reset();

 private:
  const size_t frames_;
  const size_t mask_;
  std::vector<float> buf_;
  std::atomic<uint64_t> write_end_{0};
};

struct NetChannelStatus {
  unsigned channel = 0;
  bool connected = false;
  std::string peer;   // ip:port of the live connection
  std::string name;   // what the sender called itself in its HELLO
  // Which of the sender's outputs this is ("main", "notif"): the PCM's `name` setting, empty when
  // it has none. last_stream is kept past the disconnect, like last_device.
  std::string stream;
  std::string last_stream;
  std::string host;   // reverse-resolved hostname, when the network can supply one
  // The MAC the sender gave in its HELLO ("aa:bb:cc:dd:ee:ff"), kept past the disconnect like
  // last_device; empty for a sender that sends none.
  std::string mac;
  // "net" for a sender on the LAN, "bluetooth" for the Bluetooth input. Kept after a disconnect,
  // with last_device, so the console can still say what kind of thing the channel was used by.
  std::string transport = "net";
  // The one string worth showing: the sender's own name, else its hostname, else its address.
  std::string device;
  // Whose it was last, even after it disconnected — so an operator can see that NET 3 is "the
  // one the laptop uses" while the laptop is off.
  std::string last_device;
  // Where this channel sits in its sender's stream: 1-based index and total. Both 1 for the
  // ordinary mono case; a stereo sender's pair reads 1/2 and 2/2.
  unsigned stream_index = 1;
  unsigned stream_count = 1;
  // "streaming" while audio is arriving, "connected" with a sender that is silent on the wire (its
  // PCM open and not playing), "disconnected" once it has gone, "" on a channel never used.
  std::string state;
  // What the sender declared, while it is connected: its own rate (0 until it has said), the
  // sample format on the wire ("S16_LE"), and how it is carried ("pcm", "vorbis").
  unsigned rate = 0;
  std::string format;
  std::string encoding;
  uint64_t frames_received = 0;
  uint64_t late_drops = 0;
  uint64_t range_drops = 0;
  // Engine blocks (engine.period frames each) in which playout ran past the end of what the
  // sender had supplied while its run was streaming (audio within kNetStreamingNs), and how many
  // separate times that started. Decided once per run per block, so every member of a run reads
  // the same. A sender that stops (pause, close) adds nothing.
  uint64_t underruns = 0;
  uint64_t underrun_events = 0;
  uint64_t resyncs = 0;
  uint64_t last_target = 0;
  uint64_t write_end = 0;
  // How far ahead of playout the sender's packets are landing, and where the device wants that
  // to be. The gap between them is what the device's converter trim is closing.
  int64_t lead_frames = 0;
  bool lead_valid = false;
  uint64_t target_lead_frames = 0;
  // Linear max of |sample| since the channel was last claimed, measured as packets arrive (a
  // delay ahead of playout) after the converter, so it can exceed 1.0. Not a level meter.
  float peak = 0.0f;
  // Claims of this channel since the daemon started (or the channel was forgotten), and the wall
  // clock of the current one (0: none).
  uint64_t connects = 0;
  int64_t connected_since_unix_ms = 0;
  // How long ago audio last arrived on the current connection, in ms; empty before any has, or
  // with no sender on the channel.
  std::optional<uint64_t> last_audio_ms_ago;
  // frames_received per second (engine-rate frames, after the converter) over the last >= 1 s;
  // empty until the channel has been watched that long.
  std::optional<double> frames_per_s;
};

// Accepts connections from the soundtester ALSA plugin and turns them into input channels.
//
// Threading mirrors the listen streams: one accept thread, then one thread parked per connection
// for its whole life. Nothing here ever blocks the audio thread — read_block() only copies out of
// preallocated timelines.
class NetAudioServer {
 public:
  // The configured base port is ctl.net.port, remembered even while the server is stopped so
  // that enabling it later binds where the operator asked rather than falling back to a default.
  // `rate` is the engine's, the sample rate every sender is converted to. `period` is the block
  // the write guard is counted in (see guard_frames()). `clock` is the engine's, the one its
  // anchors are stamped with: a session reads the time from it to place the reader between them.
  NetAudioServer(Control& ctl, double rate, unsigned period, Clock& clock = monotonic_clock());
  ~NetAudioServer();

  NetAudioServer(const NetAudioServer&) = delete;
  NetAudioServer& operator=(const NetAudioServer&) = delete;

  // Binds and starts accepting. A failure to bind is reported, not fatal — the same philosophy
  // as a card that will not open: the web console has to stay up to explain why. `port` becomes
  // the configured port whether or not the bind succeeds.
  bool start(uint16_t port);
  void stop();
  // Changes the configured port without binding it: what a stopped server starts on next, and
  // what a save writes. A running server keeps listening where it is until restarted.
  void set_port(uint16_t port) { ctl_.net.port.store(port); }

  // Audio thread. Fills the network channels of two blocks that sit on two different axes:
  //
  //   `live`  — the timeline at n. This is what gets ROUTED to an output, so it is emitted at
  //             exactly the instant the sender asked for.
  //   `ring`  — the timeline at n - delay. This is what enters the ring, and it is delayed for
  //             the same reason local capture is: ring index n has to mean one instant on every
  //             channel. A network sample emitted at real time T is heard at T, and a local mic
  //             hearing it lands at T + delay — so the network channel must land there too, or
  //             an xcorr between the two would read a whole delay too high.
  void read_block(uint64_t n, size_t frames, uint64_t delay, float* live, float* ring);

  std::vector<NetChannelStatus> status() const;

  // How many network channels this run has: channels().net when the server was built.
  unsigned count() const { return static_cast<unsigned>(chans_.size()); }

  // Claims `count` ADJACENT channels for `ip` and returns the first, or -1 if the run will not
  // fit. Adjacent because a stereo sender's two channels should read as one source — NET 3+4, not
  // NET 3 and NET 6 — and all-or-nothing, because a half-claimed run would strand one channel of
  // a pair owned by nobody. `want` < count() pins the run explicitly; anything else prefers
  // wherever this address and `stream` were last time, so routing survives a reconnect and two
  // named streams from one machine keep to their own channels. A sender with nowhere of its own
  // takes channels nobody remembers first, then the ones freed longest ago, so it does not land on
  // the place of a machine that is only switched off.
  //
  // `mac` is the HELLO's MAC (empty: none). With one, it is what the machine is known by instead
  // of `ip`, which a new DHCP lease changes.
  //
  // `instance` is the HELLO's instance id (0: none), and `holder_fd` the socket of the session
  // making the claim. A claim with the instance of a run still held is that same PCM back on a new
  // connection while the device still thinks the old one is alive; one with the MAC and stream
  // name of a run still held (no name: the MAC alone) is that machine's same output opened again
  // while its old connection lingers. Either way the old socket is shut down and that same run
  // handed over: one output never holds two. The stream that lost its run that way is refused
  // with kClaimTaken for as long as the newer open holds it.
  static constexpr int kClaimBusy = -1;   // no room, or the pinned channel is taken
  static constexpr int kClaimTaken = -2;  // a newer open of this very output holds its run
  int claim_channels(unsigned want, const std::string& ip, unsigned count,
                     const std::string& stream = {}, uint64_t instance = 0, int holder_fd = -1,
                     const std::string& mac = {});
  void release_channels(unsigned base, unsigned count);

  // The run of channels one mixer connection drives: the whole of whatever `ip` is streaming.
  //
  // Call it again rather than caching the answer. alsamixer is normally opened before anything
  // plays, when the address owns one channel; a mixer still holding that answer once a stereo
  // sender has taken NET 1+2 would turn down only the left. `want` < count() pins a channel
  // explicitly (a `channel` argument or a per-channel port); anything else follows the sender,
  // and its stream called `stream` when the mixer names one.
  struct MixRun {
    unsigned base = 0;
    unsigned count = 1;
  };
  MixRun mixer_run(const std::string& ip, uint16_t want, const std::string& stream = {}) const;

  // What a run's audio is, for the console: the sample format ("S16_LE") and the encoding ("pcm").
  // The rate comes from the Feed.
  void describe_channels(unsigned base, unsigned count, const std::string& format,
                         const std::string& encoding);
  // Names a run, for a HELLO and for a sender that lives in this process (the Bluetooth input):
  // `peer` is its address, `name` what it is called, `transport` what it came over. Clears the
  // run's timelines and mixer bypass. claim_channels() keys the run's stickiness on whatever it
  // was given as `ip`.
  void label_channels(unsigned base, unsigned count, const std::string& peer,
                      const std::string& name, const std::string& transport);

  // The part of a sender that does not care where its audio comes from: the anchor, the lead
  // servo, the converter and the write into the run's timelines. A network session owns one, and
  // so does the Bluetooth input, which is a sender that happens to live in this process.
  //
  // Where the audio is heard is decided here, not by the sender. The stream is anchored the moment
  // its first audio arrives — at the reader's position plus the alignment delay — and everything
  // after it follows on contiguously, so the sender never needs to know the card's clock.
  class Feed {
   public:
    explicit Feed(NetAudioServer& srv) : srv_(srv) {}

    // The run to write and the rate the audio arrives at. Always restarts the stream: the anchor
    // belongs to the old one. The converter keeps its state when the shape is unchanged, so a
    // repeated format is not a glitch.
    bool configure(int base, unsigned channels, unsigned src_rate, std::string* err);
    // The next push anchors afresh.
    void restart();
    // How the log names this sender.
    void set_who(std::string who) { who_ = std::move(who); }
    // Converts `frames` interleaved frames and writes them after the previous push. `jumped` says
    // the source skipped, so the stream is re-anchored rather than continued. `heard_ns` is when
    // their first frame reached this device, on its clock; 0 means now.
    void push(const float* il, size_t frames, bool jumped, uint64_t heard_ns = 0);
    // True once the stream has fallen so far behind its own playout that what it writes next
    // would land after its slot: the source paused, or stalled longer than the alignment delay.
    // A source that can tell a pause from jitter re-anchors on this rather than wait for the lead
    // filter to notice.
    bool behind() const;

   private:
    friend struct NetTestAccess;
    void distribute(const float* src, size_t frames, uint64_t at, uint64_t reader,
                    uint64_t max_lead);

    NetAudioServer& srv_;
    std::string who_;
    int base_ = -1;
    unsigned channels_ = 0;
    unsigned src_rate_ = 0;
    Asrc asrc_;
    LeadFilter lead_;
    uint64_t out_next_ = 0;  // device index for the next converted frame; 0 = unanchored
    std::vector<float> out_il_, chan_;
  };

  // Whether a network channel is worth showing. Sticky for the session on purpose: a sender that
  // has been and gone leaves audio in the ring, and a freeze taken after it disconnected has to
  // stay analysable. A channel nobody has ever used stays out of the way entirely.
  bool channel_in_use(unsigned c) const;
  // A sender is on the channel right now.
  bool channel_connected(unsigned c) const;
  // Puts a channel with no sender back as it was before anyone used it: out of channel_in_use(),
  // its counters and whose it was forgotten, so a returning sender is no longer steered back to
  // it. False, and nothing changed, while a sender is on it.
  bool forget_channel(unsigned c);
  // Forgets every channel whose sender went at least net.forget_after_min ago (none while that is
  // 0). The accept loop calls it; returns how many it forgot.
  unsigned forget_released();
  uint16_t port() const { return ctl_.net.port.load(); }
  bool listening() const { return listening_.load(); }
  std::string last_error() const;

  // How far ahead of the audio thread a packet must land: two blocks of the period the server was
  // built with. One would be the bare minimum; two keeps the writer clear of the reader even if the
  // audio thread advances while the check is in flight.
  uint64_t guard_frames() const { return guard_frames_; }
  // How far a stream's filtered lead may stray from the delay before it is re-anchored instead of
  // walked back by the converter's trim: kNetResyncS, in frames.
  double resync_frames() const { return kNetResyncS * rate_; }

 private:
  friend struct NetTestAccess;
  struct Channel;

  void accept_loop();

  // Everything one connected sender needs, with a method per message type.
  struct Session {
    explicit Session(NetAudioServer& s) : srv(s) {}
    NetAudioServer& srv;
    int fd = -1;
    std::string ip, peer;
    std::string stream;      // the stream name from the HELLO, or empty
    int port_channel = -1;   // channel implied by the port the sender chose, or -1

    int base = -1;           // first channel of the claimed run, or -1
    unsigned channels = 1;
    unsigned wire_fmt = 0;   // ST_FMT_*
    unsigned wire_bytes = 4;
    unsigned encoding = 0;   // ST_ENC_*
    unsigned src_rate = 0;   // the sender's own rate, once FORMAT has said

    VorbisDecoder vorbis;
    Feed feed{srv};
    uint64_t last_audio_ns = 0;  // when audio last arrived, or the run was claimed
    uint64_t expect_pos = 0; // where the sender's next packet should start, in its own frames
    uint64_t last_status_ns = 0;

    std::vector<float> in_il;
    std::thread lookup;  // the reverse lookup of the sender's address; joined by serve()

    // Each returns false to close the connection. The protocol is small enough that "this message
    // was wrong" and "hang up" are the same answer.
    bool hello(const uint8_t* p, uint32_t len, const sockaddr_in& addr);
    bool format(const uint8_t* p, uint32_t len);
    bool codec_init(const uint8_t* p, uint32_t len);
    bool audio(const uint8_t* p, uint32_t len, uint64_t heard_ns);
    bool status();
    // A HELLO_ACK saying `code`; ST_HELLO_OK also carries the run that was claimed.
    bool send_ack(uint32_t code);
  };

  // `port_channel` is the channel implied by the port the sender chose, or -1 for the base port,
  // which means "any". Choosing a port is as deliberate as passing a channel argument, so it wins
  // over the one in the HELLO.
  void serve(int fd, sockaddr_in peer, int port_channel);
  // A mixer connection. Deliberately not a claim on the channel: opening alsamixer must not cost
  // a network input slot, and closing it must not take the audio down with it.
  void serve_ctl(int fd, const std::string& ip, uint16_t want, const std::string& stream);
  int ctl_channel_for(const std::string& ip, uint16_t want, const std::string& stream) const;
  void set_error(const std::string& e);
  // The mixer bypass of a run's inputs.
  void set_bypass(unsigned base, unsigned count, bool v);

  Control& ctl_;
  const double rate_;
  const uint64_t guard_frames_;
  Clock& clock_;

  std::vector<std::unique_ptr<Channel>> chans_;
  std::atomic<uint64_t> reader_n_{0};
  // frames_received rate per channel, marked by status() and by the accept loop's 250 ms wake.
  mutable std::mutex rate_m_;
  mutable std::vector<RateMeter> rates_;
  void mark_rates() const;
  // forget_channel(), and with only_released, only if the channel was let go no later than
  // released_by_ns (checked once it is held).
  bool forget(unsigned c, uint64_t released_by_ns, bool only_released);
  // Counts releases, so a free channel can say how long ago it was let go.
  std::atomic<uint64_t> release_seq_{0};
  // Instance ids of live streams whose run a newer open of the same machine and stream took over,
  // newest last. Bounded: an id that has fallen off is one that has long since closed.
  std::mutex displaced_m_;
  std::deque<uint64_t> displaced_;
  // How long a stream may send no audio before its link is dropped.
  std::atomic<uint64_t> idle_drop_ns_{kNetIdleDropMs * 1000000ull};

  // The base port takes any channel; base + 1 + c is a direct line to channel c, so a sender can
  // be pinned by the one setting its .asoundrc already had. One socket each, all in one poll.
  std::vector<int> listen_fds_;
  std::vector<int> listen_channels_;  // parallel to listen_fds_; -1 = any
  std::atomic<bool> running_{false};
  std::atomic<bool> listening_{false};
  std::thread accept_thread_;

  // A finished thread is still joinable until it is joined, so "has it ended?" needs its own
  // flag — testing joinable() would reap nothing and leak a thread object per client.
  struct Conn {
    std::thread th;
    std::shared_ptr<std::atomic<bool>> done;
  };
  mutable std::mutex conn_m_;
  std::vector<Conn> conns_;

  mutable std::mutex err_m_;
  std::string last_error_;
};

}  // namespace st
