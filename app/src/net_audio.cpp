#include "net_audio.h"
#include "channel_layout.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "net_proto.h"
#include "util/dsp.h"
#include "util/log.h"

namespace st {

namespace {

// Reads exactly n bytes unless the connection dies or the server is stopping. The poll timeout is
// what lets a parked connection notice a shutdown instead of holding teardown open.
bool read_exact(int fd, void* buf, size_t n, const std::atomic<bool>& running) {
  auto* p = static_cast<uint8_t*>(buf);
  size_t got = 0;
  while (got < n) {
    if (!running.load()) return false;
    pollfd pfd{fd, POLLIN, 0};
    const int pr = poll(&pfd, 1, 250);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (pr == 0) continue;
    const ssize_t r = ::recv(fd, p + got, n - got, 0);
    if (r == 0) return false;  // clean close
    if (r < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  return true;
}

bool write_all(int fd, const void* buf, size_t n) {
  const auto* p = static_cast<const uint8_t*>(buf);
  size_t sent = 0;
  while (sent < n) {
    const ssize_t w = ::send(fd, p + sent, n - sent, MSG_NOSIGNAL);
    if (w <= 0) {
      if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
      return false;
    }
    sent += static_cast<size_t>(w);
  }
  return true;
}

bool send_msg(int fd, uint8_t type, const uint8_t* payload, uint32_t len) {
  uint8_t hdr[ST_NET_HEADER_BYTES];
  st_put_header(hdr, type, len);
  if (!write_all(fd, hdr, sizeof(hdr))) return false;
  return len == 0 || write_all(fd, payload, len);
}

// Asks the network what this address is called. Runs on the connection thread and only after the
// handshake has been answered: a resolver with nothing to talk to can block for seconds, and the
// sender is holding a timeout open waiting for its HELLO_ACK.
std::string reverse_lookup(const sockaddr_in& addr) {
  char host[NI_MAXHOST] = {0};
  const int rc = getnameinfo(reinterpret_cast<const sockaddr*>(&addr), sizeof(addr), host,
                             sizeof(host), nullptr, 0, NI_NAMEREQD);
  if (rc != 0) return {};
  std::string h(host);
  if (!h.empty() && h.back() == '.') h.pop_back();
  return h;
}

// "AA:BB:CC:DD:EE:FF", spelled like the Bluetooth addresses the console already shows.
std::string mac_string(const uint8_t* m) {
  char b[18];
  snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return b;
}

// A bench machine that is switched off mid-stream never closes its socket, and without this the
// channel it held would stay claimed until the daemon restarted. Keepalive is the only thing that
// notices, because an idle-but-open PCM legitimately sends nothing.
void enable_keepalive(int fd) {
  int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
#ifdef TCP_KEEPIDLE
  int idle = 20, intvl = 5, cnt = 3;  // dead peer detected in about 35 s
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
}

}  // namespace

// ---- NetTimeline ----------------------------------------------------------------------------

NetTimeline::NetTimeline(size_t frames) : frames_(frames), mask_(frames - 1), buf_(frames, 0.0f) {
  // Power of two: the index is a mask, exactly like RingBuffer.
}

NetTimeline::Write NetTimeline::write(uint64_t at, const float* samples, size_t frames,
                                      uint64_t reader_n, uint64_t guard, uint64_t max_lead) {
  if (frames == 0 || frames > frames_) return Write::OutOfRange;

  // Too late: its slot has gone past the reader, so playing it now would put the audio at the
  // wrong instant. Dropped rather than slid forward, which is what would corrupt a measurement.
  if (at < reader_n + guard) return Write::Late;
  if (at > reader_n + max_lead) return Write::OutOfRange;

  size_t idx = static_cast<size_t>(at & mask_);
  const size_t first = std::min(frames, frames_ - idx);
  memcpy(buf_.data() + idx, samples, first * sizeof(float));
  if (first < frames) memcpy(buf_.data(), samples + first, (frames - first) * sizeof(float));

  const uint64_t end = at + frames;
  uint64_t prev = write_end_.load(std::memory_order_relaxed);
  while (end > prev && !write_end_.compare_exchange_weak(prev, end, std::memory_order_release,
                                                         std::memory_order_relaxed)) {
  }
  return Write::Ok;
}

void NetTimeline::read(uint64_t n, size_t frames, float* out, size_t stride, bool clear) {
  size_t idx = static_cast<size_t>(n & mask_);
  const size_t first = std::min(frames, frames_ - idx);
  for (size_t i = 0; i < first; ++i) out[i * stride] = buf_[idx + i];
  for (size_t i = first; i < frames; ++i) out[i * stride] = buf_[i - first];

  if (!clear) return;
  // Clear behind us so an unwritten frame on the next lap reads as silence rather than as
  // whatever was here a ring ago.
  memset(buf_.data() + idx, 0, first * sizeof(float));
  if (first < frames) memset(buf_.data(), 0, (frames - first) * sizeof(float));
}

void NetTimeline::reset() {
  std::fill(buf_.begin(), buf_.end(), 0.0f);
  write_end_.store(0, std::memory_order_release);
}

// ---- NetAudioServer -------------------------------------------------------------------------

struct NetAudioServer::Channel {
  explicit Channel(size_t frames) : timeline(frames) {}

  NetTimeline timeline;
  std::atomic<bool> claimed{false};
  std::atomic<uint64_t> frames_received{0};
  std::atomic<uint64_t> late_drops{0};
  std::atomic<uint64_t> range_drops{0};
  std::atomic<uint64_t> underruns{0};
  std::atomic<uint64_t> underrun_events{0};
  std::atomic<uint64_t> resyncs{0};
  std::atomic<uint64_t> connects{0};
  std::atomic<int64_t> connected_unix_ms{0};
  // The first channel of the run this one belongs to, for the audio thread: it judges an underrun
  // once per run, on that channel, so the members of a stereo pair never disagree. Set by the claim
  // (took()), and back to the channel's own index while unclaimed, so the moment between a claim's
  // CAS and took() judges the channel on its own (no packet yet: no underrun).
  std::atomic<unsigned> run_base{0};
  // The audio thread's own: whether the last block was an underrun, for counting where one starts.
  bool under_prev = false;
  std::atomic<uint64_t> last_target{0};
  // The filtered lead the converter's ratio is steered by, which is also the honest thing to
  // report: a raw per-interval maximum reads about one audio block pessimistic.
  std::atomic<int64_t> lead_avg{0};
  std::atomic<bool> lead_valid{false};
  std::atomic<uint32_t> peak_milli{0};  // peak * 1000, so the meter needs no lock

  mutable std::mutex m;
  std::string peer;
  std::string name;
  std::string host;
  std::string transport = "net";
  // Survives the disconnect on purpose: it is what makes a returning sender land back here, and
  // what lets the console still say whose channel this is while the machine is switched off.
  std::string last_ip;
  std::string last_device;
  // The MAC the claim's HELLO gave, empty for none: the machine, where last_ip is only its lease.
  std::string last_mac;
  // The stream name the run was last claimed for ("main", "notif", or none): with last_ip, what a
  // returning sender is matched on.
  std::string last_stream;
  // The run this channel belongs to, remembered past the disconnect so a returning sender is
  // offered the same block and a mixer knows how many channels its one volume covers.
  unsigned stream_base = 0;
  unsigned stream_count = 1;
  unsigned stream_index = 1;  // 1-based position within that run
  // The HELLO instance id of the claim (0: none), and the socket of the session holding it (-1:
  // none, or a sender in this process). The fd is cleared under m before the claim is dropped and
  // closed only after, so whoever reads it under m while it is set has a live socket.
  uint64_t instance = 0;
  int holder_fd = -1;
  // What the stream on it is, declared by its sender and cleared with the claim: the rate of its
  // Feed, and under m the format and encoding. And when audio last arrived, for "streaming".
  std::atomic<unsigned> src_rate{0};
  std::atomic<uint64_t> last_audio_ns{0};
  std::string format, encoding;
  // The channel the claim pinned the run to (`channel N`, or a per-channel port), or -1.
  int pin = -1;
  // release_seq_ when the channel was last let go: the lower, the longer it has been free.
  uint64_t released_seq = 0;
  // The clock when it was last let go (0: never, or forgotten since), for forget_released().
  uint64_t released_ns = 0;

  // Caller holds m.
  std::string device_locked() const {
    if (!name.empty() && name != "alsa-plugin") return name;
    if (!host.empty()) return host;
    return last_ip;
  }
};

namespace {
size_t timeline_frames(double rate) {
  size_t want = static_cast<size_t>(rate * kNetTimelineMs / 1000.0);
  size_t p = 1;
  while (p < want) p <<= 1;
  return p;
}
}  // namespace

NetAudioServer::NetAudioServer(Control& ctl, double rate, unsigned period, Clock& clock)
    : ctl_(ctl), rate_(rate), guard_frames_(2ull * period), clock_(clock) {
  const size_t frames = timeline_frames(rate);
  const unsigned n = st::channels().net;
  chans_.reserve(n);
  for (unsigned c = 0; c < n; ++c) {
    chans_.push_back(std::make_unique<Channel>(frames));
    chans_[c]->run_base.store(c);  // an unclaimed channel is its own run (see run_base)
  }
  LOG_INFO("net: {} channels, {} frame timelines ({:.1f} s each)", n, frames, frames / rate);
}

NetAudioServer::~NetAudioServer() { stop(); }

bool NetAudioServer::start(uint16_t port) {
  if (running_.load()) return true;
  ctl_.net.port.store(port);

  // Bind on the caller's thread so start() can report a real result. Doing it inside the accept
  // thread would make listening() race every caller that checks it right after enabling.
  auto bind_one = [&](uint16_t p, int channel) -> bool {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(p);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(fd, 8) < 0) {
      ::close(fd);
      return false;
    }
    listen_fds_.push_back(fd);
    listen_channels_.push_back(channel);
    return true;
  };

  if (!bind_one(port, -1)) {
    set_error("bind port " + std::to_string(port) + ": " + strerror(errno));
    return false;
  }
  // The per-channel ports are a convenience, not the service: if one is taken, say so and carry
  // on rather than refusing to accept audio at all.
  unsigned pinned = 0;
  for (unsigned c = 0; c < count(); ++c) {
    if (bind_one(static_cast<uint16_t>(port + 1 + c), static_cast<int>(c))) ++pinned;
  }
  if (pinned != count()) {
    LOG_WARN("net: only {} of {} per-channel ports could be bound", pinned, count());
  }

  set_error({});
  listening_.store(true);
  running_.store(true);
  LOG_INFO("net: listening on {} (any channel) and {}..{} (NET 1..{})", port, port + 1,
           port + count(), count());
  accept_thread_ = std::thread([this] { accept_loop(); });
  return true;
}

void NetAudioServer::stop() {
  if (!running_.exchange(false)) return;
  for (int fd : listen_fds_) {
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
  }
  listen_fds_.clear();
  listen_channels_.clear();
  if (accept_thread_.joinable()) accept_thread_.join();
  std::vector<Conn> conns;
  {
    std::lock_guard<std::mutex> lock(conn_m_);
    conns.swap(conns_);
  }
  for (auto& c : conns)
    if (c.th.joinable()) c.th.join();
  listening_.store(false);
}

void NetAudioServer::set_error(const std::string& e) {
  std::lock_guard<std::mutex> lock(err_m_);
  last_error_ = e;
  if (!e.empty()) LOG_WARN("net: {}", e);
}

std::string NetAudioServer::last_error() const {
  std::lock_guard<std::mutex> lock(err_m_);
  return last_error_;
}

unsigned NetAudioServer::connected_count() const {
  unsigned n = 0;
  for (const auto& c : chans_)
    if (c->claimed.load()) ++n;
  return n;
}

int NetAudioServer::claim_channels(unsigned want, const std::string& ip, unsigned count,
                                   const std::string& stream, uint64_t instance, int holder_fd,
                                   const std::string& mac) {
  const unsigned total = this->count();
  if (count == 0 || count > total) return kClaimBusy;
  const int pin = want < total ? static_cast<int>(want) : -1;

  // Takes the whole run or nothing: a half-claimed stereo sender would leave one channel of a
  // pair stranded and claimed by no one.
  auto try_run = [&](unsigned base) -> bool {
    if (base + count > total) return false;
    for (unsigned i = 0; i < count; ++i) {
      bool expected = false;
      if (!chans_[base + i]->claimed.compare_exchange_strong(expected, true)) {
        for (unsigned j = 0; j < i; ++j) chans_[base + j]->claimed.store(false);
        return false;
      }
    }
    return true;
  };

  // Records who has the run and how wide it is, so that a later claim from the same address can
  // find it. Done here rather than by the caller: this is the function that decides the run, and
  // splitting the decision from the record of it left the stickiness depending on a caller
  // remembering to write down what had just been handed out.
  auto took = [&](unsigned b) {
    for (unsigned i = 0; i < count; ++i) {
      Channel& c = *chans_[b + i];
      std::lock_guard<std::mutex> lock(c.m);
      c.last_ip = ip;
      c.last_mac = mac;
      c.last_stream = stream;
      c.stream_base = b;
      c.stream_count = count;
      c.stream_index = i + 1;
      c.instance = instance;
      c.holder_fd = holder_fd;
      c.pin = pin;
    }
    const int64_t unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
    for (unsigned i = 0; i < count; ++i) {
      Channel& c = *chans_[b + i];
      c.run_base.store(b, std::memory_order_relaxed);
      c.connects.fetch_add(1, std::memory_order_relaxed);
      c.connected_unix_ms.store(unix_ms, std::memory_order_relaxed);
    }
    return static_cast<int>(b);
  };

  // Whether a channel was last this machine's: by MAC when both sides have one, since a laptop
  // back on the network with a new lease is still the same sender. Caller holds the channel's m.
  auto same_machine = [&](const Channel& ch) {
    if (!mac.empty() && !ch.last_mac.empty()) return ch.last_mac == mac;
    return ch.last_ip == ip;
  };

  // A run still held by this very stream. The same PCM back on a new connection (its instance
  // id): the plugin drops a link that stalls and reconnects at once, long before the device has
  // read the old socket's backlog to its end. Or the same output of the same machine opened again
  // (its MAC and stream name, which is empty for a PCM with no `name`: then the MAC alone): a
  // laptop back from suspend, or a player that opens its PCM again without closing the last one,
  // whose connection stays up and silent. Either way one output never holds two runs: our end of
  // the old connection is shut down without asking whether it is still alive, and this claim gets
  // that very run — the same NET inputs — when its session lets go. Two streams pinned to
  // different channels are told apart by that, as two that are named differently are.
  //
  // The stream that loses its run that way may be alive after all (one PCM open twice), and its
  // plugin reconnects. It is remembered, and for as long as the newer open holds the run it is
  // refused rather than given a second one, or the run back: the two would take it from each
  // other for as long as both played.
  if (instance != 0 || !mac.empty()) {
    bool displaced = false;
    if (instance != 0) {
      std::lock_guard<std::mutex> lock(displaced_m_);
      displaced = std::find(displaced_.begin(), displaced_.end(), instance) != displaced_.end();
    }
    int back = -1;  // the run to take over; -1: wait for the old ones to go, then place as usual
    bool back_same_open = false;
    bool taken = false;  // a newer open of this output holds its run
    std::vector<std::pair<unsigned, unsigned>> stale;  // every run shut down: base, count
    std::string from;
    for (unsigned c = 0; c < total; ++c) {
      Channel& ch = *chans_[c];
      std::lock_guard<std::mutex> lock(ch.m);
      if (ch.stream_base != c || ch.holder_fd < 0) continue;
      const bool same_open = instance != 0 && ch.instance == instance;
      const bool same_output = !mac.empty() && ch.last_mac == mac && ch.last_stream == stream &&
                               (ch.pin < 0 || pin < 0 || ch.pin == pin);
      if (!same_open && !same_output) continue;
      if (!same_open && displaced) {
        taken = true;
        continue;
      }
      if (!same_open && ch.instance != 0) {
        std::lock_guard<std::mutex> dlock(displaced_m_);
        displaced_.push_back(ch.instance);
        if (displaced_.size() > kNetDisplacedMax) displaced_.pop_front();
      }
      ::shutdown(ch.holder_fd, SHUT_RDWR);
      stale.emplace_back(c, ch.stream_count);
      from += (from.empty() ? "" : ", ") + ch.peer;
      // A run as wide as this one, where a pin allows: this PCM's own first, else the first found.
      if (ch.stream_count == count && (want >= total || c == want) &&
          (back < 0 || (same_open && !back_same_open))) {
        back = static_cast<int>(c);
        back_same_open = same_open;
      }
    }
    if (taken) return kClaimTaken;
    if (displaced) {
      // The open that displaced it has gone: an ordinary sender again, back to its own run.
      std::lock_guard<std::mutex> lock(displaced_m_);
      displaced_.erase(std::remove(displaced_.begin(), displaced_.end(), instance),
                       displaced_.end());
    }

    // Its session wakes on the shutdown at once; the bound is for one still busy elsewhere (its
    // reverse lookup), and stays inside the sender's wait for the HELLO_ACK.
    auto let_go = [&] {
      for (const auto& [b, n] : stale)
        for (unsigned i = 0; i < n; ++i)
          if (chans_[b + i]->claimed.load()) return false;
      return true;
    };
    bool gone = stale.empty();
    for (int i = 0; i < kNetTakeBackMs / 10 && !gone; ++i) {
      if (back >= 0 && try_run(static_cast<unsigned>(back))) {
        LOG_INFO("net: {} took channel(s) from {} over from its old connection {}", ip, back, from);
        return took(static_cast<unsigned>(back));
      }
      gone = back < 0 && let_go();
      if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Never a second run for one output: refused, and the sender's next try finds the run free.
    if (!gone) {
      LOG_WARN("net: {} would not let go; {} is refused until it does", from, ip);
      return kClaimBusy;
    }
  }

  // An explicit `channel N` (or a per-channel port) always wins — that is how you pin two streams
  // from one machine, which the address alone cannot tell apart.
  if (want < total) return try_run(want) ? took(want) : kClaimBusy;

  // Otherwise put a returning sender back where it was, provided the run still fits there. The
  // stream name is part of whose it is: a machine's "main" and "notif" are two senders.
  for (unsigned c = 0; c < total; ++c) {
    bool mine;
    {
      std::lock_guard<std::mutex> lock(chans_[c]->m);
      mine = same_machine(*chans_[c]) && chans_[c]->last_stream == stream &&
             chans_[c]->stream_base == c;
    }
    if (mine && try_run(c)) return took(c);
  }

  // Nowhere of its own: channels nobody remembers first, lowest first, then the run let go longest
  // ago. The lowest free channel may be the place of a machine that is only switched off, and
  // taking it would overwrite the memory that brings that machine back there.
  struct Free {
    bool remembered = false;
    uint64_t released = 0;  // the newest release in the run
    unsigned base = 0;
  };
  std::vector<Free> spare;
  for (unsigned b = 0; b + count <= total; ++b) {
    Free f;
    f.base = b;
    bool ok = true;
    for (unsigned i = 0; i < count && ok; ++i) {
      const Channel& ch = *chans_[b + i];
      if (ch.claimed.load()) {
        ok = false;
        break;
      }
      std::lock_guard<std::mutex> lock(ch.m);
      f.remembered = f.remembered || !ch.last_ip.empty();
      f.released = std::max(f.released, ch.released_seq);
    }
    if (ok) spare.push_back(f);
  }
  std::stable_sort(spare.begin(), spare.end(), [](const Free& a, const Free& b) {
    if (a.remembered != b.remembered) return !a.remembered;
    return a.remembered && a.released < b.released;
  });
  // Claimed in that order: one taken meanwhile by another sender just fails its CAS.
  for (const Free& f : spare)
    if (try_run(f.base)) return took(f.base);
  return kClaimBusy;
}

void NetAudioServer::release_channels(unsigned base, unsigned count) {
  for (unsigned i = 0; i < count; ++i) {
    Channel& c = *chans_[base + i];
    c.timeline.reset();
    c.peak_milli.store(0);
    c.lead_avg.store(0);
    c.resyncs.store(0);
    c.lead_valid.store(false);
    // The bypass went with the stream; the channel is ordinary again, and its gain applies.
    ctl_.inputs[st::channels().net_base() + base + i].bypass.store(false);
    {
      std::lock_guard<std::mutex> lock(c.m);
      c.last_device = c.device_locked();  // remembered for the console and for the next claim
      c.format.clear();
      c.encoding.clear();
      c.peer.clear();
      c.name.clear();
      c.host.clear();
      // Before the claim goes: nobody may shut the socket down once its session can close it.
      c.holder_fd = -1;
      c.released_seq = release_seq_.fetch_add(1) + 1;
      c.released_ns = clock_.now_ns();
    }
    c.src_rate.store(0);
    c.last_audio_ns.store(0);
    c.connected_unix_ms.store(0);
    // Its own run again before the claim goes: the next claim's CAS publishes `claimed` before
    // took() stores the new base, and meanwhile the audio thread must not copy another run's
    // verdict onto it.
    c.run_base.store(base + i, std::memory_order_relaxed);
    c.claimed.store(false);
  }
}

void NetAudioServer::describe_channels(unsigned base, unsigned count, const std::string& format,
                                       const std::string& encoding) {
  for (unsigned i = 0; i < count && base + i < this->count(); ++i) {
    Channel& c = *chans_[base + i];
    std::lock_guard<std::mutex> lock(c.m);
    c.format = format;
    c.encoding = encoding;
  }
}

void NetAudioServer::label_channels(unsigned base, unsigned count, const std::string& peer,
                                    const std::string& name, const std::string& transport) {
  for (unsigned i = 0; i < count && base + i < this->count(); ++i) {
    Channel& c = *chans_[base + i];
    {
      std::lock_guard<std::mutex> lock(c.m);
      c.peer = peer;
      c.name = name;
      c.host.clear();
      c.transport = transport;
    }
    c.timeline.reset();
    ctl_.inputs[st::channels().net_base() + base + i].bypass.store(false);
  }
}

void NetAudioServer::accept_loop() {
  while (running_.load()) {
    std::vector<pollfd> pfds;
    pfds.reserve(listen_fds_.size());
    for (int lfd : listen_fds_) pfds.push_back(pollfd{lfd, POLLIN, 0});
    const int pr = poll(pfds.data(), pfds.size(), 250);
    mark_rates();  // the frames_per_s cadence: see RateMeter
    forget_released();
    if (pr <= 0) continue;

    size_t which = pfds.size();
    for (size_t i = 0; i < pfds.size(); ++i) {
      if (pfds[i].revents & POLLIN) {
        which = i;
        break;
      }
    }
    if (which == pfds.size()) continue;
    const int port_channel = listen_channels_[which];

    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    const int fd = ::accept(pfds[which].fd, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (fd < 0) continue;

    // Reap the connections that have ended, so a server that has been up for weeks does not hold
    // a thread object for every client that ever came and went.
    {
      std::lock_guard<std::mutex> lock(conn_m_);
      for (size_t i = conns_.size(); i-- > 0;) {
        if (!conns_[i].done->load()) continue;
        conns_[i].th.join();
        conns_.erase(conns_.begin() + static_cast<long>(i));
      }
      auto done = std::make_shared<std::atomic<bool>>(false);
      conns_.push_back({std::thread([this, fd, peer, port_channel, done] {
                          serve(fd, peer, port_channel);
                          done->store(true);
                        }),
                        done});
    }
  }
}

void NetAudioServer::Session::reject(uint32_t code) {
  uint8_t ack[ST_HELLO_ACK_BYTES] = {0};
  st_put_u32(ack + ST_ACK_O_PROTO, kNetProtoVersion);
  st_put_u32(ack + ST_ACK_O_STATUS, code);
  st_put_u32(ack + ST_ACK_O_RATE, static_cast<uint32_t>(srv.rate_));
  send_msg(fd, ST_MSG_HELLO_ACK, ack, sizeof(ack));
}

bool NetAudioServer::Session::hello(const uint8_t* p, uint32_t len, const sockaddr_in& addr) {

      if (base >= 0 || len < ST_HELLO_FIXED) return false;
      if (st_get_u32(p + ST_HELLO_O_MAGIC) != ST_NET_MAGIC ||
          st_get_u32(p + ST_HELLO_O_PROTO) != kNetProtoVersion) {
        reject(ST_HELLO_BAD_PROTO);
        return false;
      }
      if (!srv.ctl_.net.enabled.load()) {
        reject(ST_HELLO_DISABLED);
        return false;
      }
      // 0 means "tell me yours" — the ack always carries the card's rate, and the sender's own
      // rate arrives later in FORMAT once its application has settled on one.
      const uint32_t rate = st_get_u32(p + ST_HELLO_O_RATE);
      if (rate != 0 && rate != static_cast<uint32_t>(srv.rate_)) {
        LOG_WARN("net: {} wants {} Hz, the card is at {} Hz", peer, rate, srv.rate_);
        reject(ST_HELLO_BAD_RATE);
        return false;
      }
      const uint16_t ch_count = st_get_u16(p + ST_HELLO_O_CHANNELS);
      if (st_get_u32(p + ST_HELLO_O_FORMAT) != ST_FMT_S32_LE || ch_count == 0 ||
          ch_count > srv.count()) {
        reject(ST_HELLO_BAD_FORMAT);
        return false;
      }
      channels = ch_count;

      std::string name;
      uint64_t instance = 0;
      std::string mac;
      const uint32_t nlen = st_get_u32(p + ST_HELLO_O_NAME_LEN);
      if (nlen && nlen <= len - ST_HELLO_FIXED) {
        name.assign(reinterpret_cast<const char*>(p + ST_HELLO_FIXED),
                    std::min<uint32_t>(nlen, ST_NET_MAX_NAME));
        // Before the claim: which stream this is decides where a returning one is put.
        char sname[ST_NET_MAX_STREAM_NAME + 1];
        if (st_get_trailing_str(p, len, ST_HELLO_FIXED + nlen, sname, sizeof(sname)))
          stream = sname;
        instance = st_get_hello_instance(p, len, ST_HELLO_FIXED + nlen);
        uint8_t m[ST_HELLO_MAC_BYTES];
        if (st_get_hello_mac(p, len, ST_HELLO_FIXED + nlen, m)) mac = mac_string(m);
      }

      const uint16_t want = port_channel >= 0
                                ? static_cast<uint16_t>(port_channel)
                                : st_get_u16(p + ST_HELLO_O_WANT_CH);
      base = srv.claim_channels(want, ip, channels, stream, instance, fd, mac);
      if (base < 0) {
        reject(base == kClaimTaken ? ST_HELLO_TAKEN : ST_HELLO_BUSY);
        base = -1;
        return false;
      }
      last_audio_ns = srv.clock_.now_ns();

      for (unsigned i = 0; i < channels; ++i) {
        NetAudioServer::Channel& c = *srv.chans_[base + i];
        {
          std::lock_guard<std::mutex> lock(c.m);
          c.peer = peer;
          c.name = name;
          c.host.clear();
          c.transport = "net";
        }
        c.timeline.reset();
        // Mixable until this stream's FORMAT says otherwise; the last holder may have declared
        // the opposite.
        srv.ctl_.inputs[st::channels().net_base() + base + i].bypass.store(false);
      }

      uint8_t ack[ST_HELLO_ACK_BYTES] = {0};
      st_put_u32(ack + ST_ACK_O_PROTO, kNetProtoVersion);
      st_put_u32(ack + ST_ACK_O_STATUS, ST_HELLO_OK);
      st_put_u32(ack + ST_ACK_O_RATE, static_cast<uint32_t>(srv.rate_));
      st_put_u32(ack + ST_ACK_O_CHANNEL, static_cast<uint32_t>(base));
      st_put_u32(ack + ST_ACK_O_MAX_LEAD, static_cast<uint32_t>(srv.rate_ * kNetTimelineMs / 2000.0));
      st_put_u32(ack + ST_ACK_O_COUNT, channels);
      if (!send_msg(fd, ST_MSG_HELLO_ACK, ack, sizeof(ack))) return false;

      LOG_INFO("net: {} ({}{}{}{}{}) took {} channel(s) from {} — input{} {}", peer,
               name.empty() ? "anonymous" : name, stream.empty() ? "" : ", stream ", stream,
               mac.empty() ? "" : ", ", mac, channels, base, channels > 1 ? "s" : "",
               st::channels().net_base() + base);

      // Ask who this address belongs to on a thread of its own. A resolver with nothing to talk
      // to blocks for seconds, and for all of them this session would not notice its socket being
      // shut down: a reopened output would wait on the run, or be refused it. The fd is closed only
      // after this thread is joined, so while it is still the run's holder the run is still ours.
      lookup = std::thread([this, addr] {
        const std::string host = reverse_lookup(addr);
        if (host.empty()) return;
        for (unsigned i = 0; i < channels; ++i) {
          NetAudioServer::Channel& c = *srv.chans_[base + i];
          std::lock_guard<std::mutex> lock(c.m);
          if (c.holder_fd == fd) c.host = host;
        }
      });
      return true;
}

bool NetAudioServer::Session::format(const uint8_t* p, uint32_t len) {

      if (len < ST_FORMAT_BYTES) return false;
      const uint32_t r = st_get_u32(p + ST_FMT_O_RATE);
      const uint32_t f = st_get_u32(p + ST_FMT_O_FORMAT);
      const uint32_t nch = st_get_u32(p + ST_FMT_O_CHANNELS);
      const uint32_t enc = st_get_u32(p + ST_FMT_O_ENCODING);
      const uint32_t sflags = st_get_u32(p + ST_FMT_O_FLAGS);
      if (r < ST_RATE_MIN || r > ST_RATE_MAX || st_fmt_bytes(f) == 0 || nch != channels ||
          (enc != ST_ENC_PCM && enc != ST_ENC_VORBIS)) {
        LOG_WARN("net: {} declared an unusable format ({} Hz, fmt {}, {} ch, enc {})", peer, r, f,
                 nch, enc);
        return false;
      }
      wire_fmt = f;
      wire_bytes = st_fmt_bytes(f);
      src_rate = r;
      encoding = enc;
      if (encoding != ST_ENC_VORBIS) vorbis.clear();
      // A rate or format change restarts the stream: the converter's history is of the old rate
      // and the output position no longer means anything.
      std::string aerr;
      if (!feed.configure(base, channels, src_rate, &aerr)) {
        LOG_WARN("net: {} cannot be resampled ({} Hz -> {} Hz): {}", peer, r, srv.rate_, aerr);
        return false;
      }
      expect_pos = 0;
      static const char* const kFmtNames[] = {"S32_LE", "S16_LE", "S24_3LE", "FLOAT_LE"};
      srv.describe_channels(static_cast<unsigned>(base), channels, f < 4 ? kFmtNames[f] : "",
                            encoding == ST_ENC_VORBIS ? "vorbis" : "pcm");

      // In FORMAT rather than the HELLO: it is a property of the stream, and one machine may
      // offer a volume-controlled PCM and an un-mixable one.
      const bool no_mixer = (sflags & ST_STREAM_F_NO_MIXER) != 0;
      for (unsigned i = 0; i < channels; ++i)
        srv.ctl_.inputs[st::channels().net_base() + base + i].bypass.store(no_mixer);

      LOG_INFO("net: {} sends {} Hz {} x{}ch{}{}", peer, r,
               encoding == ST_ENC_VORBIS ? "vorbis" : "pcm", nch,
               r == static_cast<uint32_t>(srv.rate_) ? "" : " (resampled)",
               no_mixer ? ", mixer bypassed" : "");
      return true;
}

bool NetAudioServer::Session::codec_init(const uint8_t* p, uint32_t len) {

      if (len < ST_CODEC_FIXED) return false;
      const uint32_t count = st_get_u32(p + ST_CODEC_O_COUNT);
      if (count == 0 || count > ST_CODEC_MAX_PACKETS) return false;

      std::vector<std::vector<uint8_t>> headers;
      size_t off = ST_CODEC_FIXED;
      bool bad = false;
      for (uint32_t i = 0; i < count; ++i) {
        if (off + 4 > len) { bad = true; break; }
        const uint32_t plen = st_get_u32(p + off);
        off += 4;
        if (plen > len || off + plen > len) { bad = true; break; }
        headers.emplace_back(p + off, p + off + plen);
        off += plen;
      }
      if (bad) {
        LOG_WARN("net: {} sent a malformed codec header block", peer);
        return false;
      }

      std::string verr;
      if (!vorbis.init(headers, &verr)) {
        LOG_WARN("net: {} — {}", peer, verr);
        return false;
      }
      if (vorbis.channels() != static_cast<int>(channels)) {
        LOG_WARN("net: {} encoded {} channels but base {}", peer, vorbis.channels(), channels);
        return false;
      }
      // The encoder's own rate is what the decoder emits, so it, not the declared one, is what
      // the converter has to be told about.
      src_rate = static_cast<unsigned>(vorbis.rate());
      std::string aerr;
      if (!feed.configure(base, channels, src_rate, &aerr)) {
        LOG_WARN("net: {} cannot be resampled from {} Hz: {}", peer, src_rate, aerr);
        return false;
      }
      expect_pos = 0;
      LOG_INFO("net: {} vorbis {} Hz x{}ch", peer, src_rate, vorbis.channels());
      return true;
}

bool NetAudioServer::Session::audio(const uint8_t* p, uint32_t len) {

      if (len < ST_AUDIO_FIXED) return false;
      const uint64_t pos = st_get_u64(p + ST_AUDIO_O_POS);
      const uint32_t frames = st_get_u32(p + ST_AUDIO_O_FRAMES);
      if (frames == 0 || frames > kNetMaxPacketFrames ||
          (encoding == ST_ENC_PCM &&
           ST_AUDIO_FIXED + 1ull * wire_bytes * frames * channels > len)) {
        LOG_WARN("net: {} sent a malformed audio packet ({} frames x {} ch x {} B, {} bytes)", peer,
                 frames, channels, wire_bytes, len);
        return false;
      }

      const uint8_t* samples = p + ST_AUDIO_FIXED;

      // Into interleaved float, which is what the converter wants and what the rest of the path
      // works in. Whether that means unpacking a wire format or running a decoder is the only
      // difference the encoding makes anywhere below this point.
      in_il.clear();
      if (encoding == ST_ENC_VORBIS) {
        if (!vorbis.ready()) return true;  // audio before CODEC_INIT: nothing to decode it with
        size_t off = 0;
        while (off + 4 <= len - ST_AUDIO_FIXED) {
          const uint32_t plen = st_get_u32(samples + off);
          off += 4;
          if (plen > len || off + plen > len - ST_AUDIO_FIXED) break;
          std::string verr;
          if (vorbis.decode(samples + off, plen, &in_il, &verr) == 0 && !verr.empty()) {
            LOG_WARN("net: {} — {}", peer, verr);
          }
          off += plen;
        }
        if (in_il.empty()) return true;  // the decoder is still priming
      } else {
        in_il.resize(static_cast<size_t>(frames) * channels);
        for (size_t i = 0; i < in_il.size(); ++i)
          in_il[i] = st_sample_to_float(samples + 1ull * wire_bytes * i, wire_fmt);
      }
      const size_t in_frames = in_il.size() / channels;

      const bool sender_jumped = expect_pos != 0 && pos != expect_pos;
      if (sender_jumped) {
        LOG_WARN("net: {} skipped {} frames — re-anchoring", peer,
                 static_cast<int64_t>(pos) - static_cast<int64_t>(expect_pos));
      }
      expect_pos = pos + frames;
      feed.push(in_il.data(), in_frames, sender_jumped);

      // Report on a fixed cadence. Audio packets arrive every few milliseconds, so hanging the
      // timer off them is both simple and reliable — no extra thread, and it stops on its own the
      // moment a sender goes quiet, which is when there is nothing to report anyway.
      const uint64_t now = srv.clock_.now_ns();
      last_audio_ns = now;
      if (now - last_status_ns >= ST_STATUS_INTERVAL_MS * 1000000ull) {
        last_status_ns = now;
        if (!status()) return false;
      }
      return true;
}

// ---- Feed: a sender's anchor, servo and converter -------------------------------------------

bool NetAudioServer::Feed::configure(int base, unsigned channels, unsigned src_rate,
                                     std::string* err) {
  if (!asrc_.configure(channels, src_rate, srv_.rate_, err)) return false;
  base_ = base;
  channels_ = channels;
  src_rate_ = src_rate;
  for (unsigned i = 0; i < channels; ++i)
    srv_.chans_[static_cast<unsigned>(base) + i]->src_rate.store(src_rate);
  restart();
  return true;
}

void NetAudioServer::Feed::restart() {
  out_next_ = 0;
  lead_.reset();
}

bool NetAudioServer::Feed::behind() const {
  if (out_next_ == 0) return false;
  const uint64_t reader = srv_.ctl_.anchor.estimate(srv_.clock_.now_ns(), srv_.rate_);
  return reader != 0 && out_next_ < reader + srv_.guard_frames_;
}

void NetAudioServer::Feed::push(const float* il, size_t frames, bool jumped) {
  if (base_ < 0 || channels_ == 0 || frames == 0) return;
  const uint64_t arrived = srv_.clock_.now_ns();
  for (unsigned i = 0; i < channels_; ++i)
    srv_.chans_[static_cast<unsigned>(base_) + i]->last_audio_ns.store(
        arrived, std::memory_order_relaxed);

  const uint64_t reader = srv_.reader_n_.load();
  const uint64_t max_lead = static_cast<uint64_t>(srv_.rate_ * kNetTimelineMs / 2000.0);
  const uint64_t delay = srv_.ctl_.net.delay_frames.load();

  // An INTERPOLATED reader position, not the raw one. reader_n_ only moves when the audio thread
  // finishes a block, so measuring against it quantises the error by up to a whole period — noise
  // worth half the trim's authority, and none of it drift.
  const uint64_t reader_now = srv_.ctl_.anchor.estimate(srv_.clock_.now_ns(), srv_.rate_);
  const uint64_t reader_pos = reader_now ? reader_now : reader;

  // Too far out to walk back: at the trim's authority a quarter second would take two minutes,
  // and being wrong for two minutes is worse than one discontinuity now. Judged on the filtered
  // value, so a moment's jitter cannot trigger it.
  const bool adrift = out_next_ != 0 && lead_.primed &&
                      std::fabs(lead_.avg - static_cast<double>(delay)) > srv_.resync_frames();

  if (out_next_ == 0 || jumped || adrift) {
    if (adrift) {
      LOG_WARN("{} drifted {:.0f} ms past what the ratio can pull back — re-anchoring", who_,
               1000.0 * (lead_.avg - static_cast<double>(delay)) / srv_.rate_);
      for (unsigned c = 0; c < channels_; ++c)
        srv_.chans_[base_ + c]->resyncs.fetch_add(1, std::memory_order_relaxed);
    }
    asrc_.reset();
    lead_.reset();
    out_next_ = reader_pos + delay;
  }

  // Measured only now, and never before the anchor above: until out_next_ means something,
  // "lead" is out_next_ minus the reader with out_next_ still zero, which is not a small error but
  // a nonsensical one — and priming the filter with it costs a spurious resync on every stream
  // that starts.
  const double lead_now = static_cast<double>(static_cast<int64_t>(out_next_) -
                                              static_cast<int64_t>(reader_pos));

  // The one control loop. out_next_ runs ahead of the reader by the alignment delay when the two
  // clocks agree; every way in which they do not — a crystal a hundred ppm out, a rate the card
  // does not run at — shows up here, and is taken out by nudging the converter's ratio rather than
  // by a correction applied anywhere as a step.
  const double dt_s = src_rate_ ? static_cast<double>(frames) / src_rate_ : 0.0;
  const double lead_avg = lead_.update(lead_now, dt_s, kNetLeadFilterTauS);
  const double trim =
      asrc_trim(lead_avg, static_cast<double>(delay), srv_.rate_, kAsrcTauS, kAsrcTrimMax);

  out_il_.clear();
  std::string aerr;
  const size_t out_frames = asrc_.process(il, frames, trim, &out_il_, &aerr);
  if (out_frames == 0) return;  // the converter is still priming
  const uint64_t write_at = out_next_;
  out_next_ += out_frames;
  distribute(out_il_.data(), out_frames, write_at, reader, max_lead);
}

// Splits converted interleaved audio across the run's timelines and keeps each channel's counters.
// Separate from push() because it is the only part that touches the channels the audio thread
// reads, and it reads better without the control loop above it.
void NetAudioServer::Feed::distribute(const float* src, size_t frames, uint64_t at,
                                      uint64_t reader, uint64_t max_lead) {
  chan_.resize(frames);
  for (unsigned c = 0; c < channels_; ++c) {
    NetAudioServer::Channel& ch = *srv_.chans_[base_ + c];
    float peak = 0.0f;
    for (size_t i = 0; i < frames; ++i) {
      const float v = src[i * channels_ + c];
      chan_[i] = v;
      peak = std::max(peak, std::fabs(v));
    }

    switch (ch.timeline.write(at, chan_.data(), frames, reader, srv_.guard_frames_, max_lead)) {
      case NetTimeline::Write::Ok: {
        ch.frames_received.fetch_add(frames, std::memory_order_relaxed);
        ch.last_target.store(at, std::memory_order_relaxed);
        ch.lead_avg.store(static_cast<int64_t>(lead_.avg), std::memory_order_relaxed);
        ch.lead_valid.store(true, std::memory_order_relaxed);
        {
          // Peak HOLD, not the last packet's peak: a tick train is mostly silence, so a
          // last-packet reading answers "is anything arriving?" with a confident no.
          const uint32_t pk = static_cast<uint32_t>(peak * 1000.0f);
          uint32_t pprev = ch.peak_milli.load(std::memory_order_relaxed);
          while (pk > pprev && !ch.peak_milli.compare_exchange_weak(pprev, pk,
                                                                    std::memory_order_relaxed)) {
          }
        }
        break;
      }
      case NetTimeline::Write::Late:
        ch.late_drops.fetch_add(1, std::memory_order_relaxed);
        break;
      case NetTimeline::Write::OutOfRange:
        ch.range_drops.fetch_add(1, std::memory_order_relaxed);
        break;
    }
  }
}

// What the device knows and the sender cannot: where its audio actually landed relative to
// playout. Nothing on the far end steers anything with it — the device disciplines its own
// converter — but snd_pcm_delay() needs it to tell an application the truth.
bool NetAudioServer::Session::status() {
  if (base < 0) return true;
  NetAudioServer::Channel& c = *srv.chans_[base];
  const bool have = c.lead_valid.load(std::memory_order_relaxed);
  const int64_t lead_now = c.lead_avg.load(std::memory_order_relaxed);

  uint8_t st[ST_STATUS_BYTES] = {0};
  st_put_u64(st + ST_STATUS_O_N_NOW, srv.reader_n_.load());
  st_put_u64(st + ST_STATUS_O_WRITE_END, c.timeline.write_end());
  st_put_u32(st + ST_STATUS_O_LATE, static_cast<uint32_t>(c.late_drops.load()));
  st_put_u32(st + ST_STATUS_O_RANGE, static_cast<uint32_t>(c.range_drops.load()));
  st_put_u32(st + ST_STATUS_O_UNDER, static_cast<uint32_t>(c.underruns.load()));
  st_put_u32(st + ST_STATUS_O_LEAD,
             static_cast<uint32_t>(static_cast<int32_t>(have ? lead_now : 0)));
  st_put_u32(st + ST_STATUS_O_TARGET_LEAD, srv.ctl_.net.delay_frames.load());
  st_put_u32(st + ST_STATUS_O_FLAGS, have ? ST_STATUS_F_LEAD : 0u);
  return send_msg(fd, ST_MSG_STATUS, st, sizeof(st));
}

void NetAudioServer::serve(int fd, sockaddr_in addr, int port_channel) {
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  enable_keepalive(fd);

  char ipbuf[INET_ADDRSTRLEN] = {0};
  inet_ntop(AF_INET, &addr.sin_addr, ipbuf, sizeof(ipbuf));

  Session s(*this);
  s.fd = fd;
  s.ip = ipbuf;
  s.peer = s.ip + ":" + std::to_string(ntohs(addr.sin_port));
  s.port_channel = port_channel;
  s.feed.set_who("net: " + s.peer);

  std::vector<uint8_t> payload;
  while (running_.load()) {
    // A stream that has sent no audio for half an hour gives its inputs up: a player that keeps
    // its PCM open and silent for good would otherwise hold them until it exits. The BYE tells the
    // plugin to stay away until it has audio again; its place is remembered, as for any sender
    // that has gone.
    bool idle = false;
    while (running_.load() && s.base >= 0) {
      pollfd pfd{fd, POLLIN, 0};
      if (poll(&pfd, 1, 250) != 0) break;
      idle = clock_.now_ns() - s.last_audio_ns >= idle_drop_ns_.load();
      if (idle) break;
    }
    if (idle) {
      LOG_INFO("net: {} sent nothing for {} s — dropping the link", s.peer,
               idle_drop_ns_.load() / 1000000000ull);
      send_msg(fd, ST_MSG_BYE, nullptr, 0);
      break;
    }

    uint8_t hdr[ST_NET_HEADER_BYTES];
    if (!read_exact(fd, hdr, sizeof(hdr), running_)) break;
    const uint8_t type = st_header_type(hdr);
    const uint32_t len = st_header_len(hdr);
    if (len > ST_NET_MAX_PAYLOAD) {
      LOG_WARN("net: {} sent an oversized {}-byte payload", s.peer, len);
      break;
    }
    payload.resize(len);
    if (len && !read_exact(fd, payload.data(), len, running_)) break;
    const uint8_t* p = payload.data();

    // A mixer is a different kind of connection and takes over the socket for its lifetime: it
    // must not consume one of the device's network inputs just to look at a volume.
    if (type == ST_MSG_CTL_HELLO) {
      if (s.base >= 0 || len < ST_CTL_HELLO_BYTES) break;
      if (st_get_u32(p + ST_CTLH_O_MAGIC) != ST_NET_MAGIC ||
          st_get_u32(p + ST_CTLH_O_PROTO) != kNetProtoVersion) {
        break;
      }
      char sname[ST_NET_MAX_STREAM_NAME + 1];
      st_get_trailing_str(p, len, ST_CTL_HELLO_BYTES, sname, sizeof(sname));
      serve_ctl(fd, s.ip,
                port_channel >= 0 ? static_cast<uint16_t>(port_channel)
                                  : st_get_u16(p + ST_CTLH_O_CHANNEL),
                sname);
      ::close(fd);
      return;
    }

    if (type == ST_MSG_HELLO) {
      if (!s.hello(p, len, addr)) break;
      continue;
    }
    // Nothing but a handshake is legal before a channel has been granted.
    if (s.base < 0) break;

    if (type == ST_MSG_FORMAT) {
      if (!s.format(p, len)) break;
    } else if (type == ST_MSG_CODEC_INIT) {
      if (!s.codec_init(p, len)) break;
    } else if (type == ST_MSG_AUDIO) {
      if (!s.audio(p, len)) break;
    } else if (type == ST_MSG_BYE) {
      break;
    }
    // Anything else is skipped rather than fatal, so a newer sender talking to an older device
    // degrades instead of disconnecting.
  }

  if (s.base >= 0) {
    LOG_INFO("net: {} released {} channel(s) from {}", s.peer, s.channels, s.base);
    release_channels(static_cast<unsigned>(s.base), s.channels);
  }
  // After the release, so a slow resolver never holds the run; before the close, see hello().
  if (s.lookup.joinable()) s.lookup.join();
  ::close(fd);
}

void NetAudioServer::read_block(uint64_t n, size_t frames, uint64_t delay, float* live,
                                float* ring) {
  // Publish the PLAYOUT position, not the trailing one: a packet is late once its slot has gone
  // past the point where it would have been emitted, whatever the ring is still catching up on.
  reader_n_.store(n, std::memory_order_release);
  // Once per block: whether a run is streaming decides whether running dry is an underrun.
  const uint64_t now_ns = clock_.now_ns();
  std::array<bool, kMaxInputs> under{};  // this block's verdict, per channel

  for (unsigned c = 0; c < count(); ++c) {
    Channel& ch = *chans_[c];
    float* lp = live + (st::channels().net_base() + c);
    float* rp = ring + (st::channels().net_base() + c);

    if (!ch.claimed.load(std::memory_order_relaxed)) {
      ch.under_prev = false;
      for (size_t i = 0; i < frames; ++i) lp[i * st::channels().total()] = 0.0f;
      if (ring != live)
        for (size_t i = 0; i < frames; ++i) rp[i * st::channels().total()] = 0.0f;
      continue;
    }

    // Judged once per run, on its first channel, and copied to the rest: the sender's write lands
    // in the run's timelines one after the other, and judging each against its own write_end let
    // this block catch L written and R not yet. A run's first channel comes before its members.
    const unsigned base = ch.run_base.load(std::memory_order_relaxed);
    if (base < c) {
      under[c] = under[base];
    } else {
      // Only once the sender has actually supplied something (the gap between the claim and the
      // first packet landing is the playout lead working as intended), and only while it is
      // streaming: a sender that pauses or keeps its PCM open and silent runs dry by design.
      const uint64_t end = ch.timeline.write_end();
      const uint64_t heard = ch.last_audio_ns.load(std::memory_order_relaxed);
      const bool streaming = heard != 0 && (heard >= now_ns || now_ns - heard < kNetStreamingNs);
      under[c] = streaming && end != 0 && n + frames > end;
    }
    if (under[c]) {
      ch.underruns.fetch_add(1, std::memory_order_relaxed);
      if (!ch.under_prev) ch.underrun_events.fetch_add(1, std::memory_order_relaxed);
    }
    ch.under_prev = under[c];

    // The live read must come first and must not clear, or the trailing read would find the
    // frames already gone.
    ch.timeline.read(n, frames, lp, st::channels().total(), delay == 0);
    if (ring == live) continue;

    if (n < delay) {
      for (size_t i = 0; i < frames; ++i) rp[i * st::channels().total()] = 0.0f;
    } else {
      ch.timeline.read(n - delay, frames, rp, st::channels().total(), true);
    }
  }
}

int NetAudioServer::ctl_channel_for(const std::string& ip, uint16_t want,
                                    const std::string& stream) const {
  if (want < count()) return static_cast<int>(want);
  // No channel asked for: control whichever one this machine is streaming on, or last streamed
  // on. That is the same address memory the audio side uses to hand a channel back, so a mixer
  // and its PCM end up on the same channel without either being told which. A mixer that names a
  // stream wants that one; until it has played, any of the machine's will do.
  for (int pass = stream.empty() ? 1 : 0; pass < 2; ++pass) {
    for (unsigned c = 0; c < count(); ++c) {
      std::lock_guard<std::mutex> lock(chans_[c]->m);
      if (chans_[c]->last_ip == ip && (pass == 1 || chans_[c]->last_stream == stream))
        return static_cast<int>(c);
    }
  }
  return 0;  // nothing known about this machine yet; the ack says which channel it got
}

NetAudioServer::MixRun NetAudioServer::mixer_run(const std::string& ip, uint16_t want,
                                                 const std::string& stream) const {
  const int ch = ctl_channel_for(ip, want, stream);
  MixRun r;
  {
    std::lock_guard<std::mutex> lock(chans_[ch]->m);
    r.base = chans_[ch]->stream_base;
    r.count = chans_[ch]->stream_count;
  }
  // A channel that is not inside the run it names has never been part of one — an untouched
  // channel still carries the {0, 1} its Channel was built with — so it is a run of its own.
  const unsigned c = static_cast<unsigned>(ch);
  if (r.count == 0 || r.base + r.count > count() || c < r.base || c >= r.base + r.count) {
    r.base = c;
    r.count = 1;
  }
  return r;
}

void NetAudioServer::serve_ctl(int fd, const std::string& ip, uint16_t want,
                               const std::string& stream) {
  MixRun run = mixer_run(ip, want, stream);

  // The run's first channel is the reference. Everything below reads and writes through `run`,
  // which moves under it.
  auto gain_db = [&] { return ctl_.inputs[st::channels().net_base() + run.base].gain_db.load(); };
  auto gain_cdb = [&] { return static_cast<int32_t>(std::lround(gain_db() * 100.0f)); };
  auto muted = [&] { return ctl_.inputs[st::channels().net_base() + run.base].mute.load(); };
  auto bypassed = [&] { return ctl_.inputs[st::channels().net_base() + run.base].bypass.load(); };
  auto flags = [&] { return bypassed() ? ST_MIX_ST_BYPASS : 0u; };
  auto set_all = [&](bool set_gain, float db, bool set_mute, bool m) {
    for (unsigned i = 0; i < run.count; ++i) {
      if (set_gain) ctl_.inputs[st::channels().net_base() + run.base + i].gain_db.store(db);
      if (set_mute) ctl_.inputs[st::channels().net_base() + run.base + i].mute.store(m);
    }
  };

  uint8_t ack[ST_CTL_ACK_BYTES] = {0};
  st_put_u32(ack + ST_CTLA_O_PROTO, kNetProtoVersion);
  st_put_u32(ack + ST_CTLA_O_STATUS, ST_HELLO_OK);
  st_put_u32(ack + ST_CTLA_O_CHANNEL, run.base);
  st_put_u32(ack + ST_CTLA_O_GAIN_MIN, static_cast<uint32_t>(static_cast<int32_t>(kNetGainMinDb * 100)));
  st_put_u32(ack + ST_CTLA_O_GAIN_MAX, static_cast<uint32_t>(static_cast<int32_t>(kNetGainMaxDb * 100)));
  st_put_u32(ack + ST_CTLA_O_GAIN, static_cast<uint32_t>(gain_cdb()));
  st_put_u32(ack + ST_CTLA_O_MUTE, muted() ? 1u : 0u);
  st_put_u32(ack + ST_CTLA_O_COUNT, run.count);
  st_put_u32(ack + ST_CTLA_O_FLAGS, flags());
  if (!send_msg(fd, ST_MSG_CTL_ACK, ack, sizeof(ack))) return;
  LOG_INFO("net: mixer from {} attached to {} channel(s) from {} — input {}", ip, run.count,
           run.base, st::channels().net_base() + run.base);

  int32_t sent_gain = gain_cdb();
  bool sent_mute = muted();
  uint32_t sent_flags = flags();

  while (running_.load()) {
    pollfd pfd{fd, POLLIN, 0};
    const int pr = poll(&pfd, 1, ST_MIX_POLL_MS);
    if (pr < 0 && errno != EINTR) break;

    if (pr > 0 && (pfd.revents & POLLIN)) {
      uint8_t hdr[ST_NET_HEADER_BYTES];
      if (!read_exact(fd, hdr, sizeof(hdr), running_)) break;
      const uint32_t len = st_header_len(hdr);
      if (len > ST_NET_MAX_PAYLOAD) break;
      std::vector<uint8_t> pl(len);
      if (len && !read_exact(fd, pl.data(), len, running_)) break;

      if (st_header_type(hdr) == ST_MSG_BYE) break;
      // An un-mixable stream ignores the write rather than storing a value that does not apply;
      // the next push snaps the mixer back.
      if (st_header_type(hdr) == ST_MSG_SET_MIX && len >= ST_SET_MIX_BYTES && !bypassed()) {
        const uint32_t mask = st_get_u32(pl.data() + ST_SETMIX_O_MASK);
        const auto cdb = static_cast<int32_t>(st_get_u32(pl.data() + ST_SETMIX_O_GAIN));
        set_all(mask & ST_MIX_F_GAIN, std::clamp(cdb / 100.0f, kNetGainMinDb, kNetGainMaxDb),
                mask & ST_MIX_F_MUTE, st_get_u32(pl.data() + ST_SETMIX_O_MUTE) != 0);
      }
    }

    // Follow the sender: a mixer opened before anything played attached to one channel, and once
    // that machine takes a stereo run the one volume has to cover both. The value it is showing
    // goes to the channels that just joined, or the pair comes apart at the moment it starts
    // playing — the mixer's -20 dB on NET 1 while NET 2 runs at full scale.
    const MixRun now = mixer_run(ip, want, stream);
    if (now.base != run.base || now.count != run.count) {
      const float db = gain_db();
      const bool m = muted();
      run = now;
      if (!bypassed()) set_all(true, db, true, m);
      LOG_INFO("net: mixer from {} now drives {} channel(s) from {} — input {}", ip, run.count,
               run.base, st::channels().net_base() + run.base);
    }

    // Push whatever the value is now, whoever changed it. This is what lets a slider moved in the
    // web console show up in an open alsamixer, and it costs one comparison per 100 ms.
    const int32_t g = gain_cdb();
    const bool m = muted();
    const uint32_t f = flags();
    if (g != sent_gain || m != sent_mute || f != sent_flags) {
      uint8_t mix[ST_MIX_BYTES] = {0};
      st_put_u32(mix + ST_MIX_O_GAIN, static_cast<uint32_t>(g));
      st_put_u32(mix + ST_MIX_O_MUTE, m ? 1u : 0u);
      st_put_u32(mix + ST_MIX_O_FLAGS, f);
      if (!send_msg(fd, ST_MSG_MIX, mix, sizeof(mix))) break;
      sent_gain = g;
      sent_mute = m;
      sent_flags = f;
    }
  }
  LOG_INFO("net: mixer from {} detached from channel {}", ip, run.base);
}

bool NetAudioServer::channel_in_use(unsigned c) const {
  if (c >= count()) return false;
  const Channel& ch = *chans_[c];
  return ch.claimed.load(std::memory_order_relaxed) ||
         ch.frames_received.load(std::memory_order_relaxed) != 0;
}

bool NetAudioServer::channel_connected(unsigned c) const {
  return c < count() && chans_[c]->claimed.load(std::memory_order_relaxed);
}

bool NetAudioServer::forget_channel(unsigned c) { return forget(c, UINT64_MAX, false); }

unsigned NetAudioServer::forget_released() {
  const uint64_t minutes = ctl_.net.forget_after_min.load();
  if (minutes == 0) return 0;
  const uint64_t after = minutes * 60 * 1000000000ull;
  const uint64_t now = clock_.now_ns();
  if (now < after) return 0;
  unsigned n = 0;
  for (unsigned c = 0; c < count(); ++c) {
    Channel& ch = *chans_[c];
    if (ch.claimed.load()) continue;
    std::string who;
    {
      std::lock_guard<std::mutex> lock(ch.m);
      if (ch.released_ns == 0 || ch.released_ns > now - after) continue;
      who = ch.last_device;
    }
    if (!forget(c, now - after, true)) continue;
    LOG_INFO("net: NET {} ({}) unused for {} min — forgotten", c + 1, who, minutes);
    ++n;
  }
  return n;
}

bool NetAudioServer::forget(unsigned c, uint64_t released_by_ns, bool only_released) {
  if (c >= count()) return false;
  Channel& ch = *chans_[c];
  // Held as a claim while it is cleared, so a sender arriving meanwhile is given another channel
  // rather than one being wiped under it.
  bool expected = false;
  if (!ch.claimed.compare_exchange_strong(expected, true)) return false;
  if (only_released) {
    // Checked again under the claim: a sender may have come and gone since the caller looked.
    std::lock_guard<std::mutex> lock(ch.m);
    if (ch.released_ns == 0 || ch.released_ns > released_by_ns) {
      ch.claimed.store(false);
      return false;
    }
  }
  ch.timeline.reset();
  ch.frames_received.store(0);
  ch.late_drops.store(0);
  ch.range_drops.store(0);
  ch.underruns.store(0);
  ch.underrun_events.store(0);
  ch.connects.store(0);
  ch.resyncs.store(0);
  ch.last_target.store(0);
  ch.lead_avg.store(0);
  ch.lead_valid.store(false);
  ch.peak_milli.store(0);
  {
    std::lock_guard<std::mutex> lock(ch.m);
    ch.peer.clear();
    ch.name.clear();
    ch.host.clear();
    ch.transport = "net";
    ch.last_ip.clear();
    ch.last_mac.clear();
    ch.last_device.clear();
    ch.last_stream.clear();
    ch.instance = 0;
    ch.stream_base = 0;
    ch.stream_count = 1;
    ch.stream_index = 1;
    ch.released_ns = 0;
  }
  ch.claimed.store(false);
  return true;
}

void NetAudioServer::mark_rates() const {
  // The clock is read under the lock: two markers (the accept loop, a status() reader) must mark
  // in time order, or the later-locking one's older mark would read as a counter reset.
  std::lock_guard<std::mutex> lock(rate_m_);
  const uint64_t now = clock_.now_ns();
  rates_.resize(count());
  for (unsigned c = 0; c < count(); ++c)
    rates_[c].mark(now, chans_[c]->frames_received.load(std::memory_order_relaxed));
}

std::vector<NetChannelStatus> NetAudioServer::status() const {
  std::vector<NetChannelStatus> out;
  out.reserve(count());
  mark_rates();
  const uint64_t now = clock_.now_ns();
  for (unsigned c = 0; c < count(); ++c) {
    const Channel& ch = *chans_[c];
    NetChannelStatus s;
    s.channel = c;
    s.connected = ch.claimed.load();
    s.frames_received = ch.frames_received.load();
    s.late_drops = ch.late_drops.load();
    s.range_drops = ch.range_drops.load();
    s.underruns = ch.underruns.load();
    s.underrun_events = ch.underrun_events.load();
    s.resyncs = ch.resyncs.load();
    s.connects = ch.connects.load();
    s.last_target = ch.last_target.load();
    s.write_end = ch.timeline.write_end();
    s.lead_frames = ch.lead_avg.load();
    s.lead_valid = ch.lead_valid.load();
    s.target_lead_frames = ctl_.net.delay_frames.load();
    s.peak = ch.peak_milli.load() / 1000.0f;
    s.rate = ch.src_rate.load();
    const uint64_t heard = ch.last_audio_ns.load();
    // A packet after `now` was read (heard > now) is as live as it gets, not 584 years old.
    const bool streaming =
        s.connected && heard != 0 && (heard >= now || now - heard < kNetStreamingNs);
    if (s.connected) {
      s.connected_since_unix_ms = ch.connected_unix_ms.load();
      if (heard != 0) s.last_audio_ms_ago = heard >= now ? 0 : (now - heard) / 1000000ull;
    }
    {
      std::lock_guard<std::mutex> lock(rate_m_);
      s.frames_per_s = rates_[c].per_second(now, s.frames_received);
    }
    {
      std::lock_guard<std::mutex> lock(ch.m);
      s.format = ch.format;
      s.encoding = ch.encoding;
      s.state = streaming ? "streaming"
                : s.connected ? "connected"
                : !ch.last_ip.empty() || s.frames_received ? "disconnected" : "";
      s.peer = ch.peer;
      s.name = ch.name;
      s.host = ch.host;
      // Only while something is actually on the channel. The fallback inside device_locked() is
      // the peer address, which after a disconnect would shadow last_device — the remembered
      // hostname, which is the more useful of the two.
      s.device = s.connected ? ch.device_locked() : std::string{};
      s.stream_index = ch.stream_index;
      s.stream_count = ch.stream_count;
      s.last_device = ch.last_device;
      s.stream = s.connected ? ch.last_stream : std::string{};
      s.last_stream = ch.last_stream;
      s.mac = ch.last_mac;
      s.transport = ch.transport;
    }
    out.push_back(std::move(s));
  }
  return out;
}

}  // namespace st
