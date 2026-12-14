// The parts of a network session that are pure decisions rather than sockets: which channels a
// sender is given, how a wire sample becomes a float, and where a sender's audio is placed on the
// engine's axis. All were only ever exercised through a live connection before, which is a poor
// place to discover an off-by-one.
#include <sys/socket.h>
#include <unistd.h>

#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "channel_layout.h"
#include "check.h"
#include "control.h"
#include "manual_clock.h"
#include "net_audio.h"
#include "net_proto.h"
#include "rates.h"
#include "vorbis_decode.h"

#include <vorbis/vorbisenc.h>

namespace st {

// The friend of NetAudioServer: one sender's session, driven a message at a time on the test's own
// thread, with no connection behind it and no audio thread in front of it.
struct NetTestAccess {
  using Session = NetAudioServer::Session;

  static bool format(Session& s, const uint8_t* p, uint32_t len) { return s.format(p, len); }
  static bool audio(Session& s, const std::vector<uint8_t>& p) {
    return s.audio(p.data(), static_cast<uint32_t>(p.size()), 0);
  }
  static void distribute(Session& s, const float* src, size_t frames, uint64_t at, uint64_t reader,
                         uint64_t max_lead) {
    s.feed.distribute(src, frames, at, reader, max_lead);
  }
  // A real connection thread on `fd`, with the idle time cut to `idle_ms`.
  static void serve_idle(NetAudioServer& net, uint64_t idle_ms) {
    net.idle_drop_ns_.store(idle_ms * 1000000ull);
    net.running_.store(true);
  }
  static void serve(NetAudioServer& net, int fd, const sockaddr_in& addr) {
    net.serve(fd, addr, -1);
  }
};

}  // namespace st

using namespace st;

namespace {

// Where nothing depends on the engine's rate, the Pi's.
constexpr double kRate = 96000.0;

// ---- how a wire sample becomes a float ---------------------------------------------------

void test_every_wire_format_converts() {
  uint8_t b[4];

  st_put_u16(b, 0x4000);  // +0.5 in S16
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S16_LE), 0.5f, 1e-6);
  st_put_u16(b, 0xC000);  // -0.5
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S16_LE), -0.5f, 1e-6);
  st_put_u16(b, 0x8000);  // most negative
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S16_LE), -1.0f, 1e-6);

  st_put_u32(b, 0x40000000u);
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S32_LE), 0.5f, 1e-6);
  st_put_u32(b, 0xC0000000u);
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S32_LE), -0.5f, 1e-6);

  const float f = -0.25f;
  uint32_t bits;
  std::memcpy(&bits, &f, sizeof(bits));
  st_put_u32(b, bits);
  CHECK_EQ(st_sample_to_float(b, ST_FMT_FLOAT_LE), -0.25f);
}

// Packed 24-bit is the one with a sign that is easy to lose: three bytes, no native type, and a
// negative value that reads as a large positive one if it is not extended.
void test_packed_24_bit_keeps_its_sign() {
  uint8_t b[3];
  b[0] = 0x00; b[1] = 0x00; b[2] = 0x40;   // +0.5
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S24_3LE), 0.5f, 1e-6);
  b[0] = 0x00; b[1] = 0x00; b[2] = 0xC0;   // -0.5
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S24_3LE), -0.5f, 1e-6);
  b[0] = 0x00; b[1] = 0x00; b[2] = 0x80;   // most negative
  CHECK_NEAR(st_sample_to_float(b, ST_FMT_S24_3LE), -1.0f, 1e-6);
  b[0] = 0xFF; b[1] = 0xFF; b[2] = 0x7F;   // most positive
  CHECK(st_sample_to_float(b, ST_FMT_S24_3LE) > 0.999f);
  b[0] = 0xFF; b[1] = 0xFF; b[2] = 0xFF;   // -1 LSB: must be a small NEGATIVE number
  CHECK(st_sample_to_float(b, ST_FMT_S24_3LE) < 0.0f);
  CHECK(st_sample_to_float(b, ST_FMT_S24_3LE) > -1e-4f);
}

void test_sample_sizes_match_the_formats() {
  CHECK_EQ(st_fmt_bytes(ST_FMT_S16_LE), 2u);
  CHECK_EQ(st_fmt_bytes(ST_FMT_S24_3LE), 3u);
  CHECK_EQ(st_fmt_bytes(ST_FMT_S32_LE), 4u);
  CHECK_EQ(st_fmt_bytes(ST_FMT_FLOAT_LE), 4u);
  CHECK_EQ(st_fmt_bytes(999u), 0u);  // an unknown format must be refused, not guessed at
}

// ---- which channels a sender is given ----------------------------------------------------

void test_a_sender_gets_the_lowest_free_run() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.2", 1), 1);
}

void test_a_multichannel_sender_gets_adjacent_channels() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1), 0);
  // A pair cannot start at 1 if that would run past a taken channel; here 1..2 are free.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.2", 2), 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.3", 2), 3);
}

// A run that does not fit must leave nothing claimed behind it, or a later sender would find a
// channel owned by no one.
void test_a_run_that_does_not_fit_claims_nothing() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  // Take one in the middle so no run of the full width can fit.
  CHECK_EQ(net.claim_channels(2, "10.0.0.9", 1), 2);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", net.count()), -1);
  // Everything except the one deliberately taken must still be free.
  for (unsigned c = 0; c < net.count(); ++c) {
    if (c == 2) continue;
    CHECK_EQ(net.claim_channels(c, "10.0.0.5", 1), static_cast<int>(c));
  }
}

void test_an_explicit_channel_wins_and_can_be_refused() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(3, "10.0.0.1", 1), 3);
  CHECK_EQ(net.claim_channels(3, "10.0.0.2", 1), -1);  // taken: no silent fallback elsewhere
  CHECK_EQ(net.claim_channels(net.count(), "10.0.0.2", 1), 0);  // out of range = "any"
}

// The property routing depends on: a machine that comes back gets the channel it had, so an
// output routed to NET 4 still means that machine.
void test_a_returning_sender_gets_its_old_channel() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  const int first = net.claim_channels(3, "10.0.0.7", 2);
  CHECK_EQ(first, 3);
  net.release_channels(3, 2);

  // Something else takes the lowest free run in between.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.8", 1), 0);
  // The original machine still comes back to 3, not to the next free channel.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2), 3);
}

// The other half of that: a new sender must not take the place of one that is only switched off,
// overwriting the memory that would bring it back there.
void test_a_new_sender_leaves_an_absent_senders_channel_alone() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1), 0);
  net.release_channels(0, 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.8", 1), 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1), 0);
}

// With every channel remembered, the one let go longest ago is reused; for a run, the newer of its
// channels' releases is what counts.
void test_once_everything_is_remembered_the_longest_free_goes_first() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  const unsigned n = net.count();
  for (unsigned c = 0; c < n; ++c)
    CHECK_EQ(net.claim_channels(c, "10.0.1." + std::to_string(c), 1), static_cast<int>(c));
  // Let go from the top down, so the last channel has been free longest.
  for (unsigned c = n; c-- > 0;) net.release_channels(c, 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.2.1", 1), static_cast<int>(n - 1));
  // Of the pairs left, n-3 + n-2 was let go longest ago.
  if (n >= 3) {
    CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.2.2", 2), static_cast<int>(n - 3));
  }
}

// What serve() does with a session's socket: read until it dies, then let the run go and close it.
std::thread stale_session(NetAudioServer& net, int fd, unsigned base, unsigned count) {
  return std::thread([&net, fd, base, count] {
    char b[64];
    while (::recv(fd, b, sizeof(b), 0) > 0) {
    }
    net.release_channels(base, count);
    ::close(fd);
  });
}

// A PCM whose link dropped comes back with the same instance id while the device is still reading
// its old connection: that connection is shut down and the run handed straight back, pinned or not.
void test_a_reconnecting_pcm_takes_its_run_back_from_the_stale_connection() {
  constexpr uint64_t kId = 0x1234567890abcdefull;
  for (const uint16_t want : {static_cast<uint16_t>(ST_HELLO_ANY_CHANNEL), uint16_t{2}}) {
    Control ctl;
    NetAudioServer net(ctl, kRate, kTestPeriod);
    CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1), 0);
    int old_fds[2], new_fds[2];
    CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, old_fds), 0);
    CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, new_fds), 0);

    const int base = net.claim_channels(want, "10.0.0.7", 2, "main", kId, old_fds[0]);
    CHECK_EQ(base, want == 2 ? 2 : 1);
    std::thread stale = stale_session(net, old_fds[0], static_cast<unsigned>(base), 2);

    // The sender's end is still open: only the device's shutdown can end that session.
    CHECK_EQ(net.claim_channels(want, "10.0.0.7", 2, "main", kId, new_fds[0]), base);
    stale.join();
    CHECK(net.channel_connected(static_cast<unsigned>(base)));
    CHECK_EQ(net.status()[static_cast<unsigned>(base)].stream, std::string("main"));

    net.release_channels(static_cast<unsigned>(base), 2);
    ::close(old_fds[1]);
    ::close(new_fds[0]);
    ::close(new_fds[1]);
  }
}

// Without a MAC, another open of the same PCM name from the same address is not known to be the
// same machine (it may be a second one behind a NAT): it never takes over, however alike it looks.
void test_without_a_mac_a_different_instance_never_takes_over() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  int fds[2];
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "main", 111, fds[0]), 0);
  std::thread live = stale_session(net, fds[0], 0, 1);

  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "main", 222), 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "main"), 2);  // no id at all
  CHECK(net.channel_connected(0));

  // Nothing has touched its socket: it still carries data.
  CHECK_EQ(::send(fds[1], "x", 1, MSG_NOSIGNAL), 1);
  ::close(fds[1]);
  live.join();
  CHECK(!net.channel_connected(0));
}

constexpr const char* kMac = "3C:7C:3F:12:9A:01";

// The same output of the same machine opened afresh — a new instance id, as a laptop back from
// suspend reopens its PCM — while the device still holds the connection from before: that
// connection is shut down and the run handed over, named or not, pinned or not.
void test_a_reopened_output_takes_its_run_over_by_mac_and_stream() {
  for (const std::string stream : {"main", ""}) {
    for (const uint16_t want : {static_cast<uint16_t>(ST_HELLO_ANY_CHANNEL), uint16_t{2}}) {
      Control ctl;
      NetAudioServer net(ctl, kRate, kTestPeriod);
      CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1), 0);
      int old_fds[2], new_fds[2];
      CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, old_fds), 0);
      CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, new_fds), 0);

      const int base = net.claim_channels(want, "10.0.0.7", 2, stream, 111, old_fds[0], kMac);
      CHECK_EQ(base, want == 2 ? 2 : 1);
      std::thread stale = stale_session(net, old_fds[0], static_cast<unsigned>(base), 2);

      // Back on a new lease, too: the MAC is what says it is the same machine.
      CHECK_EQ(net.claim_channels(want, "10.0.0.9", 2, stream, 222, new_fds[0], kMac), base);
      stale.join();
      CHECK(net.channel_connected(static_cast<unsigned>(base)));
      CHECK_EQ(net.status()[static_cast<unsigned>(base)].mac, std::string(kMac));

      net.release_channels(static_cast<unsigned>(base), 2);
      ::close(old_fds[1]);
      ::close(new_fds[0]);
      ::close(new_fds[1]);
    }
  }
}

// One PCM really open twice at once: the second takes the run, and the first — alive, so its plugin
// reconnects — is refused for as long as the second holds it, then gets its run back.
void test_a_displaced_stream_is_refused_while_its_run_is_held() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  int a_fds[2], b_fds[2];
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, a_fds), 0);
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, b_fds), 0);

  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "bench", 111, a_fds[0], kMac),
           0);
  std::thread a = stale_session(net, a_fds[0], 0, 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "bench", 222, b_fds[0], kMac),
           0);
  a.join();
  std::thread b = stale_session(net, b_fds[0], 0, 1);

  // The first player reconnects with its own id: no second channel, and b keeps its socket.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "bench", 111, -1, kMac),
           NetAudioServer::kClaimTaken);
  CHECK(net.channel_connected(0));
  CHECK(!net.channel_connected(1));
  CHECK_EQ(::send(b_fds[1], "x", 1, MSG_NOSIGNAL), 1);

  ::close(b_fds[1]);
  b.join();
  CHECK(!net.channel_connected(0));
  // The newer open has gone: the first is an ordinary sender again, back on its run.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "bench", 111, -1, kMac), 0);
  ::close(a_fds[1]);
}

// A PCM with no `name` is the machine's one unnamed output, known by the MAC alone: whatever opens
// it next takes the same inputs over, and a stereo run stays where it was.
void test_an_unnamed_output_is_taken_over_by_mac_alone() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  int old_fds[2], new_fds[2];
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, old_fds), 0);
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, new_fds), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1), 0);

  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2, "", 111, old_fds[0], kMac), 1);
  std::thread old_session = stale_session(net, old_fds[0], 1, 2);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2, "", 222, new_fds[0], kMac), 1);
  old_session.join();
  CHECK(!net.channel_connected(3));
  net.release_channels(1, 2);
  for (int fd : {old_fds[1], new_fds[0], new_fds[1]}) ::close(fd);
}

// Two streams pinned to different channels are two outputs, named or not.
void test_streams_pinned_apart_leave_each_other_alone() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  int fds[2];
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  CHECK_EQ(net.claim_channels(2, "10.0.0.7", 1, "", 111, fds[0], kMac), 2);
  CHECK_EQ(net.claim_channels(4, "10.0.0.7", 1, "", 222, -1, kMac), 4);
  CHECK(net.channel_connected(2));
  CHECK_EQ(::send(fds[1], "x", 1, MSG_NOSIGNAL), 1);  // not shut down
  ::close(fds[0]);
  ::close(fds[1]);
}

// A link that carries no audio is dropped after the idle time, with a BYE, and its run freed.
void test_an_idle_link_is_dropped() {
  Control ctl;
  ctl.net.enabled.store(true);
  NetAudioServer net(ctl, kRate, kTestPeriod);
  NetTestAccess::serve_idle(net, 50);
  int fds[2];
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  std::thread th([&] { NetTestAccess::serve(net, fds[0], addr); });

  uint8_t msg[ST_NET_HEADER_BYTES + ST_HELLO_FIXED + 1] = {0};
  st_put_header(msg, ST_MSG_HELLO, ST_HELLO_FIXED + 1);
  uint8_t* h = msg + ST_NET_HEADER_BYTES;
  st_put_u32(h + ST_HELLO_O_MAGIC, ST_NET_MAGIC);
  st_put_u32(h + ST_HELLO_O_PROTO, ST_NET_PROTO_VERSION);
  st_put_u32(h + ST_HELLO_O_FORMAT, ST_FMT_S32_LE);
  st_put_u16(h + ST_HELLO_O_CHANNELS, 1);
  st_put_u16(h + ST_HELLO_O_WANT_CH, ST_HELLO_ANY_CHANNEL);
  st_put_u32(h + ST_HELLO_O_NAME_LEN, 1);
  h[ST_HELLO_FIXED] = 'x';
  CHECK_EQ(::send(fds[1], msg, sizeof(msg), MSG_NOSIGNAL), static_cast<ssize_t>(sizeof(msg)));

  uint8_t in[ST_NET_HEADER_BYTES + ST_HELLO_ACK_BYTES];
  CHECK_EQ(::recv(fds[1], in, sizeof(in), MSG_WAITALL), static_cast<ssize_t>(sizeof(in)));
  CHECK_EQ(st_get_u32(in + ST_NET_HEADER_BYTES + ST_ACK_O_STATUS), ST_HELLO_OK);
  CHECK(net.channel_connected(0));

  uint8_t bye[ST_NET_HEADER_BYTES];
  CHECK_EQ(::recv(fds[1], bye, sizeof(bye), MSG_WAITALL), static_cast<ssize_t>(sizeof(bye)));
  CHECK_EQ(st_header_type(bye), ST_MSG_BYE);
  CHECK_EQ(::recv(fds[1], bye, 1, 0), 0);  // and then it hangs up
  th.join();
  CHECK(!net.channel_connected(0));
  ::close(fds[1]);
}

// The machine's other outputs are other senders: a different stream name, or a different machine
// with the same name, takes nothing over.
void test_another_output_of_the_machine_is_left_alone() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  int fds[2];
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "main", 111, fds[0], kMac), 0);
  std::thread live = stale_session(net, fds[0], 0, 1);

  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "notif", 222, -1, kMac), 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "", 333, -1, kMac), 2);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.8", 1, "main", 444, -1,
                              "3C:7C:3F:12:9A:02"),
           3);
  CHECK(net.channel_connected(0));
  CHECK_EQ(::send(fds[1], "x", 1, MSG_NOSIGNAL), 1);

  ::close(fds[1]);
  live.join();
}

// A returning machine is matched on its MAC: a new lease still brings it back to its channel, and
// another machine that has inherited its old address does not get it.
void test_a_machine_is_known_by_its_mac_across_a_new_address() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "main", 1, -1, kMac), 0);
  net.release_channels(0, 1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1, "main", 2, -1,
                              "3C:7C:3F:12:9A:02"),
           1);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.20", 1, "main", 3, -1, kMac), 0);
}

// Two named streams from one machine ("main" and "notif") are two senders: each comes back to its
// own run, and a mixer that names one drives that one.
void test_named_streams_keep_their_own_channels() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2, "main"), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2, "notif"), 2);
  net.release_channels(0, 2);
  net.release_channels(2, 2);

  // Back in the other order: by address alone notif would be handed main's run.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2, "notif"), 2);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2, "main"), 0);
  // An unnamed stream from the same machine is a third sender.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 1), 4);

  CHECK_EQ(net.mixer_run("10.0.0.7", ST_CTL_ANY_CHANNEL, "notif").base, 2u);
  CHECK_EQ(net.mixer_run("10.0.0.7", ST_CTL_ANY_CHANNEL, "main").base, 0u);
  // A stream that has never played: any of the machine's, as an unnamed mixer would.
  CHECK_EQ(net.mixer_run("10.0.0.7", ST_CTL_ANY_CHANNEL, "alarm").base, 0u);

  const std::vector<NetChannelStatus> st = net.status();
  CHECK_EQ(st[2].stream, std::string("notif"));
  CHECK_EQ(st[2].last_stream, std::string("notif"));
  CHECK(st[4].stream.empty());
}

// The optional trailing stream name: present, absent (an older sender), and malformed.
void test_the_stream_name_trailer_parses() {
  uint8_t p[64] = {0};
  char out[ST_NET_MAX_STREAM_NAME + 1];
  // No bytes after the fixed part: what an older sender's message looks like.
  CHECK_EQ(st_get_trailing_str(p, 12, 12, out, sizeof(out)), 0u);
  CHECK_EQ(std::string(out), std::string());
  st_put_u32(p + 12, 4);
  memcpy(p + 16, "ma\nin", 5);
  st_put_u32(p + 12, 5);
  CHECK_EQ(st_get_trailing_str(p, 21, 12, out, sizeof(out)), 4u);  // control bytes dropped
  CHECK_EQ(std::string(out), std::string("main"));
  // A length running past the payload is no name at all, not a read off the end.
  CHECK_EQ(st_get_trailing_str(p, 18, 12, out, sizeof(out)), 0u);
  // Kept to what fits.
  CHECK_EQ(st_get_trailing_str(p, 21, 12, out, 3), 2u);
  CHECK_EQ(std::string(out), std::string("ma"));
}

// The optional instance id after the stream field: behind an empty field and a named one, and
// absent or cut short (none).
void test_the_instance_id_trailer_parses() {
  uint8_t p[64] = {0};
  CHECK_EQ(st_get_hello_instance(p, 12, 12), uint64_t{0});  // an older sender: nothing at all
  st_put_u32(p + 12, 0);
  st_put_u64(p + 16, 0xfeedull);
  CHECK_EQ(st_get_hello_instance(p, 24, 12), uint64_t{0xfeed});
  st_put_u32(p + 12, 4);
  memcpy(p + 16, "main", 4);
  st_put_u64(p + 20, 42);
  CHECK_EQ(st_get_hello_instance(p, 28, 12), uint64_t{42});
  CHECK_EQ(st_get_hello_instance(p, 20, 12), uint64_t{0});  // a stream name and no id
  CHECK_EQ(st_get_hello_instance(p, 25, 12), uint64_t{0});  // an id cut short
}

// The optional MAC after the instance id: present, absent, cut short, and all zeros (none).
void test_the_mac_trailer_parses() {
  uint8_t p[64] = {0};
  uint8_t mac[ST_HELLO_MAC_BYTES];
  st_put_u32(p + 12, 4);
  memcpy(p + 16, "main", 4);
  st_put_u64(p + 20, 42);
  CHECK_EQ(st_get_hello_mac(p, 28, 12, mac), 0);  // an id and no MAC
  const uint8_t m[ST_HELLO_MAC_BYTES] = {0x3c, 0x7c, 0x3f, 0x12, 0x9a, 0x01};
  memcpy(p + 28, m, sizeof(m));
  CHECK_EQ(st_get_hello_mac(p, 34, 12, mac), 1);
  CHECK(memcmp(mac, m, sizeof(m)) == 0);
  CHECK_EQ(st_get_hello_mac(p, 33, 12, mac), 0);  // cut short
  memset(p + 28, 0, sizeof(m));
  CHECK_EQ(st_get_hello_mac(p, 34, 12, mac), 0);  // loopback: none
}

// ---- a sender that lives in this process: the Bluetooth input --------------------------------

// The Bluetooth input claims and names a run the way a HELLO would, and the console can tell it
// from a network sender.
void test_an_in_process_sender_is_labelled_as_such() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(2, "bt:5C:E9:1E:22:40:01", 2), 2);
  net.label_channels(2, 2, "5C:E9:1E:22:40:01", "Pixel 7", "bluetooth");
  const auto st = net.status();
  CHECK_EQ(st[2].transport, std::string("bluetooth"));
  CHECK_EQ(st[3].transport, std::string("bluetooth"));
  CHECK_EQ(st[0].transport, std::string("net"));
  CHECK_EQ(st[2].device, std::string("Pixel 7"));
  CHECK_EQ(st[3].stream_index, 2u);
  net.release_channels(2, 2);
  CHECK_EQ(net.status()[2].last_device, std::string("Pixel 7"));
  // Something else takes the lowest free channel meanwhile; the phone still comes back to its
  // pair, keyed on its address like any sender, so routing set up against it keeps meaning it.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "bt:5C:E9:1E:22:40:01", 2), 2);
}

// The Feed is the whole of "where does a sender's audio land": anchored the alignment delay ahead
// of playout, in every channel of its run alike, and recognisably behind once playout has passed
// it. This is the property an xcorr between a Bluetooth channel and an ADC channel depends on.
void test_a_feed_lands_the_delay_ahead_of_playout() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  constexpr uint64_t kNow = 1000000;
  constexpr uint32_t kDelay = 96000;
  ctl.net.delay_frames.store(kDelay);
  ctl.anchor.publish(kNow, mono_ns());
  std::vector<float> live(1024 * channels().total()), ring(1024 * channels().total());
  net.read_block(kNow, 1024, kDelay, live.data(), ring.data());

  const int base = net.claim_channels(ST_HELLO_ANY_CHANNEL, "bt:F8:DF:15:0A:11:3C", 2);
  CHECK_EQ(base, 0);
  NetAudioServer::Feed feed(net);
  std::string err;
  CHECK(feed.configure(base, 2, static_cast<unsigned>(kRate), &err));
  CHECK(!feed.behind());

  std::vector<float> il(4096 * 2, 0.25f);
  for (int i = 0; i < 4; ++i) feed.push(il.data(), 4096, false);

  const auto st = net.status();
  CHECK(st[0].frames_received > 0);
  CHECK_EQ(st[0].frames_received, st[1].frames_received);
  CHECK_EQ(st[0].late_drops + st[0].range_drops, 0u);
  // The first frame went in at the reader plus the delay (the reader may have moved on by a few
  // microseconds' worth of frames since the anchor), and the end is that plus what came out.
  CHECK(st[0].write_end >= kNow + kDelay + st[0].frames_received);
  CHECK(st[0].write_end <= kNow + kDelay + st[0].frames_received + 2048);
  CHECK(!feed.behind());

  // Playout passes the stream, as when a phone has paused for longer than the delay: from here
  // everything would be late, which is what behind() exists to say.
  ctl.anchor.publish(kNow + 4 * kDelay, mono_ns());
  CHECK(feed.behind());
  feed.push(il.data(), 4096, true);  // re-anchored, ahead again
  CHECK(!feed.behind());
}

// The card captured the anchor's index a block and the driver's backlog before the anchor was
// stamped, so a packet goes that much past the anchor's estimate: where an analog input that heard
// the same instant lands.
void test_a_feed_lands_the_capture_lag_later() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  constexpr uint64_t kNow = 1000000;
  constexpr uint32_t kDelay = 96000;
  constexpr uint32_t kLag = 1100;
  ctl.net.delay_frames.store(kDelay);
  ctl.capture_lag.store(kLag);
  ctl.anchor.publish(kNow, mono_ns());
  std::vector<float> live(1024 * channels().total()), ring(1024 * channels().total());
  net.read_block(kNow, 1024, kDelay, live.data(), ring.data());

  const int base = net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1);
  NetAudioServer::Feed feed(net);
  std::string err;
  CHECK(feed.configure(base, 1, static_cast<unsigned>(kRate), &err));
  std::vector<float> il(4096, 0.25f);
  for (int i = 0; i < 4; ++i) feed.push(il.data(), 4096, false);

  const auto st = net.status();
  CHECK(st[0].frames_received > 0);
  CHECK(st[0].write_end >= kNow + kDelay + kLag + st[0].frames_received);
  CHECK(st[0].write_end <= kNow + kDelay + kLag + st[0].frames_received + 2048);
  // Measured against the same position, the lead still holds the delay alone.
  CHECK(!feed.behind());
}

// A message is placed by when it started to arrive: one whose last byte took 10 ms longer lands
// where it would have without them.
void test_a_feed_is_placed_by_when_its_message_started_to_arrive() {
  Control ctl;
  ManualClock clock;
  NetAudioServer net(ctl, kRate, kTestPeriod, clock);
  constexpr uint64_t kN = 1000000;
  constexpr uint32_t kDelay = 96000;
  ctl.net.delay_frames.store(kDelay);
  const uint64_t heard = clock.now_ns();
  ctl.anchor.publish(kN, heard);
  std::vector<float> live(1024 * channels().total()), ring(1024 * channels().total());
  net.read_block(kN, 1024, kDelay, live.data(), ring.data());

  const int base = net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 1);
  NetAudioServer::Feed feed(net);
  std::string err;
  CHECK(feed.configure(base, 1, static_cast<unsigned>(kRate), &err));
  std::vector<float> il(4096, 0.25f);
  clock.advance(10000000);  // the last byte, 960 frames later
  feed.push(il.data(), 4096, false, heard);

  const auto st = net.status();
  CHECK(st[0].frames_received > 0);
  CHECK(st[0].write_end >= kN + kDelay + st[0].frames_received);
  CHECK(st[0].write_end < kN + kDelay + st[0].frames_received + 960);
}

// underruns: a run that runs dry while it is streaming, judged once per run so both halves of a
// pair always agree, with underrun_events counting where each dry spell starts. A sender that
// simply stops (pause, a PCM held open and silent) adds nothing.
void test_underruns_count_only_while_streaming_and_once_per_run() {
  Control ctl;
  ManualClock clock;
  NetAudioServer net(ctl, kRate, kTestPeriod, clock);
  constexpr uint64_t kN = 1000000;
  constexpr uint32_t kDelay = 9600;  // 100 ms
  ctl.net.delay_frames.store(kDelay);
  std::vector<float> live(kTestPeriod * channels().total()), ring(kTestPeriod * channels().total());
  auto block = [&](uint64_t n) {
    ctl.anchor.publish(n, clock.now_ns());
    net.read_block(n, kTestPeriod, kDelay, live.data(), ring.data());
  };
  block(kN);

  const int base = net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 2);
  CHECK_EQ(base, 0);
  // Claimed, nothing sent yet: the lead filling is not an underrun.
  block(kN);
  CHECK_EQ(net.status()[0].underruns, 0u);

  NetAudioServer::Feed feed(net);
  std::string err;
  CHECK(feed.configure(base, 2, static_cast<unsigned>(kRate), &err));
  std::vector<float> il(4096 * 2, 0.25f);
  for (int i = 0; i < 4; ++i) feed.push(il.data(), 4096, false);
  const uint64_t end = net.status()[0].write_end;
  CHECK(end > kN + kDelay);

  // Inside what was sent: nothing.
  block(kN + kTestPeriod);
  CHECK_EQ(net.status()[0].underruns, 0u);

  // Playout past the end with the sender heard just now: three blocks dry, one event, on both.
  for (int i = 0; i < 3; ++i) block(end + i * kTestPeriod);
  auto st = net.status();
  CHECK_EQ(st[0].underruns, 3u);
  CHECK_EQ(st[1].underruns, 3u);
  CHECK_EQ(st[0].underrun_events, 1u);
  CHECK_EQ(st[1].underrun_events, 1u);

  // The sender has gone quiet for longer than kNetStreamingNs: running dry is idle, not counted.
  clock.advance(kNetStreamingNs + 1);
  for (int i = 3; i < 10; ++i) block(end + i * kTestPeriod);
  st = net.status();
  CHECK_EQ(st[0].underruns, 3u);
  CHECK_EQ(st[1].underruns, 3u);
  CHECK_EQ(st[0].state, std::string("connected"));

  // It comes back, anchored afresh ahead of playout: back in its data, then dry again is a second
  // event.
  const uint64_t n2 = end + 10 * kTestPeriod;
  block(n2);
  feed.push(il.data(), 4096, true);
  block(n2 + kTestPeriod);
  const uint64_t end2 = net.status()[0].write_end;
  CHECK(end2 > n2 + kDelay);
  block(end2);
  block(end2 + kTestPeriod);
  st = net.status();
  CHECK_EQ(st[0].underruns, 5u);
  CHECK_EQ(st[1].underruns, 5u);
  CHECK_EQ(st[0].underrun_events, 2u);
  CHECK_EQ(st[1].underrun_events, 2u);
}

// connects, connected_since_ms and last_audio_ms_ago: what a reader needs to tell a fresh link
// from a stalled one with a single read.
void test_a_channel_reports_its_connection_and_last_audio() {
  Control ctl;
  ManualClock clock;
  NetAudioServer net(ctl, kRate, kTestPeriod, clock);
  auto st = net.status();
  CHECK_EQ(st[0].connects, 0u);
  CHECK_EQ(st[0].connected_since_unix_ms, 0);
  CHECK(!st[0].last_audio_ms_ago);

  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 2), 0);
  st = net.status();
  CHECK_EQ(st[0].connects, 1u);
  CHECK_EQ(st[1].connects, 1u);
  CHECK(st[0].connected_since_unix_ms > 1600000000000LL);  // a wall clock, in ms
  CHECK(!st[0].last_audio_ms_ago);  // claimed, nothing heard yet

  ctl.anchor.publish(1000000, clock.now_ns());
  NetAudioServer::Feed feed(net);
  std::string err;
  CHECK(feed.configure(0, 2, static_cast<unsigned>(kRate), &err));
  std::vector<float> il(1024 * 2, 0.1f);
  feed.push(il.data(), 1024, false);
  clock.advance(250 * 1000000ull);
  st = net.status();
  CHECK(st[0].last_audio_ms_ago.has_value());
  CHECK_EQ(*st[0].last_audio_ms_ago, 250u);

  net.release_channels(0, 2);
  st = net.status();
  CHECK_EQ(st[0].connected_since_unix_ms, 0);
  CHECK(!st[0].last_audio_ms_ago);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.1", 2), 0);
  CHECK_EQ(net.status()[1].connects, 2u);
  // Forgetting a channel starts its count over.
  net.release_channels(0, 2);
  CHECK(net.forget_channel(0));
  CHECK_EQ(net.status()[0].connects, 0u);
}

// ---- which channels one mixer drives -----------------------------------------------------

// The bug this pins down: a mixer opened before anything played found a run one channel wide, and
// went on driving only NET 1 after a stereo sender took NET 1+2.
void test_a_mixer_follows_its_sender_onto_the_whole_run() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);

  // Nothing known about this machine yet: one channel, and it is the first one.
  auto run = net.mixer_run("10.0.0.7", ST_CTL_ANY_CHANNEL);
  CHECK_EQ(run.base, 0u);
  CHECK_EQ(run.count, 1u);

  // Its stereo stream arrives and lands on 2+3, because something else already has 0+1.
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.9", 2), 0);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2), 2);

  run = net.mixer_run("10.0.0.7", ST_CTL_ANY_CHANNEL);
  CHECK_EQ(run.base, 2u);
  CHECK_EQ(run.count, 2u);

  // Still that machine's pair once the stream has gone: an open alsamixer must not jump to
  // somebody else's channel on a disconnect.
  net.release_channels(2, 2);
  run = net.mixer_run("10.0.0.7", ST_CTL_ANY_CHANNEL);
  CHECK_EQ(run.base, 2u);
  CHECK_EQ(run.count, 2u);
}

// An explicit channel is a deliberate pin and must not wander off after an address. It still
// widens to the run that channel belongs to: half of a stereo pair is not a source.
void test_a_pinned_mixer_stays_on_its_channel() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK_EQ(net.claim_channels(ST_HELLO_ANY_CHANNEL, "10.0.0.7", 2), 0);

  auto run = net.mixer_run("10.0.0.7", 4);
  CHECK_EQ(run.base, 4u);
  CHECK_EQ(run.count, 1u);

  // Pinned to the second half of a pair: the run it drives is the whole pair, from its base.
  run = net.mixer_run("10.0.0.7", 1);
  CHECK_EQ(run.base, 0u);
  CHECK_EQ(run.count, 2u);
}

void test_a_channel_is_only_in_use_once_it_has_been() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  CHECK(!net.channel_in_use(0));
  CHECK_EQ(net.claim_channels(0, "10.0.0.1", 1), 0);
  CHECK(net.channel_in_use(0));
  net.release_channels(0, 1);
  // Still "in use" would be wrong here: nothing was ever sent, so there is nothing to look at.
  CHECK(!net.channel_in_use(0));
  CHECK(!net.channel_in_use(net.count()));  // out of range is never in use
}

// ---- where a sender's audio lands --------------------------------------------------------

// A mono sender that has been through the handshake, as hello() leaves one without the socket and
// the resolver it needs: the lowest free channel is its own. It sends float PCM at `src_rate`. The
// STATUS messages the session sends go into a socket pair, read off the other end after every
// packet: a full socket would block the session's write, and the test with it.
struct Sender {
  Sender(NetAudioServer& net, unsigned src_rate) : s(net) {
    CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    s.fd = fds[0];
    s.ip = "10.0.0.1";
    s.peer = "10.0.0.1:40000";
    s.channels = 1;
    s.base = net.claim_channels(ST_HELLO_ANY_CHANNEL, s.ip, 1);
    CHECK_EQ(s.base, 0);

    uint8_t f[ST_FORMAT_BYTES] = {0};
    st_put_u32(f + ST_FMT_O_RATE, src_rate);
    st_put_u32(f + ST_FMT_O_FORMAT, ST_FMT_FLOAT_LE);
    st_put_u32(f + ST_FMT_O_CHANNELS, 1);
    st_put_u32(f + ST_FMT_O_ENCODING, ST_ENC_PCM);
    CHECK(NetTestAccess::format(s, f, sizeof(f)));
  }
  ~Sender() {
    ::close(fds[0]);
    ::close(fds[1]);
  }

  // One AUDIO message: `frames` frames of a quiet constant, the first of them the sender's `pos`th.
  bool send(uint64_t pos, uint32_t frames) {
    std::vector<uint8_t> p(ST_AUDIO_FIXED + 4ull * frames);
    st_put_u64(p.data() + ST_AUDIO_O_POS, pos);
    st_put_u32(p.data() + ST_AUDIO_O_FRAMES, frames);
    const float v = 0.25f;
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    for (uint32_t i = 0; i < frames; ++i) st_put_u32(p.data() + ST_AUDIO_FIXED + 4ull * i, bits);
    const bool ok = NetTestAccess::audio(s, p);
    uint8_t drain[512];
    while (::recv(fds[1], drain, sizeof(drain), MSG_DONTWAIT) > 0) {
    }
    return ok;
  }

  int fds[2] = {-1, -1};
  NetTestAccess::Session s;
};

// The audio thread's side of it, with no engine: a block of `period` frames due every period/rate
// of the clock from when it was made, each publishing its first sample as the anchor, stamped
// with the time it was due, and reading the network channels at that sample.
struct AudioThread {
  AudioThread(Control& c, NetAudioServer& n, ManualClock& k, double r, unsigned p)
      : ctl(c), net(n), clock(k), rate(r), period(p), start_ns(k.now_ns()),
        live(static_cast<size_t>(p) * st::channels().total()), ring(static_cast<size_t>(p) * st::channels().total()) {}

  // Every block that is due by now.
  void run_due() {
    for (;;) {
      const uint64_t due = start_ns + static_cast<uint64_t>(1e9 * static_cast<double>(n) / rate);
      if (due > clock.now_ns()) return;
      ctl.anchor.publish(n, due);
      net.read_block(n, period, ctl.net.delay_frames.load(), live.data(), ring.data());
      n += period;
    }
  }

  Control& ctl;
  NetAudioServer& net;
  ManualClock& clock;
  const double rate;
  const unsigned period;
  const uint64_t start_ns;
  uint64_t n = 0;
  std::vector<float> live, ring;
};

// A channel a sender has been and gone from stays on the console until it is taken away; one with
// a sender on it cannot be.
void test_a_free_channel_can_be_forgotten() {
  Control ctl;
  NetAudioServer net(ctl, kRate, kTestPeriod);
  {
    Sender tx(net, static_cast<unsigned>(kRate));
    const std::vector<float> chunk(kNetPacketFrames, 0.25f);
    const uint64_t reader = 40 * kTestPeriod;
    NetTestAccess::distribute(tx.s, chunk.data(), chunk.size(), reader + 4 * kTestPeriod, reader,
                              net_timeline_max_lead(kRate));
    CHECK(net.channel_connected(0));
    CHECK(!net.forget_channel(0));
    CHECK(net.channel_in_use(0));
    net.release_channels(0, 1);
  }
  CHECK(!net.channel_connected(0));
  CHECK(net.channel_in_use(0));  // gone, but it left audio behind
  CHECK(net.forget_channel(0));
  CHECK(!net.channel_in_use(0));
  CHECK(!net.channel_connected(0));
  CHECK_EQ(net.status()[0].frames_received, 0u);
  CHECK(net.status()[0].last_device.empty());
  CHECK(!net.forget_channel(net.count()));
  // Nor is a returning sender steered back to it: it takes the lowest free channel instead.
  CHECK_EQ(net.claim_channels(2, "10.0.0.9", 1), 2);
  net.release_channels(2, 1);
  CHECK(net.forget_channel(2));
  CHECK_EQ(net.claim_channels(net.count(), "10.0.0.9", 1), 0);
}

// A channel whose sender went net.forget_after_min ago is forgotten as though by hand; one whose
// sender came back, one never used, and every one while the setting is 0, are left alone.
void test_a_long_free_channel_is_forgotten() {
  Control ctl;
  ManualClock clock;
  NetAudioServer net(ctl, kRate, kTestPeriod, clock);
  const uint64_t min_ns = 60ull * 1000000000ull;
  ctl.net.forget_after_min.store(30);

  CHECK_EQ(net.claim_channels(net.count(), "10.0.0.1", 1), 0);
  CHECK_EQ(net.claim_channels(net.count(), "10.0.0.2", 1), 1);
  net.release_channels(0, 1);
  clock.advance(10 * min_ns);
  net.release_channels(1, 1);
  CHECK(net.status()[0].last_device == "10.0.0.1");

  clock.advance(20 * min_ns - 1);
  CHECK_EQ(net.forget_released(), 0u);
  clock.advance(1);
  CHECK_EQ(net.forget_released(), 1u);  // NET 1 only: NET 2 has 10 minutes to go
  CHECK(net.status()[0].last_device.empty());
  CHECK(net.status()[0].state.empty());
  CHECK(net.status()[1].last_device == "10.0.0.2");

  // Back before its time: nothing to forget while it is on, and the clock starts again after.
  CHECK_EQ(net.claim_channels(net.count(), "10.0.0.2", 1), 1);
  clock.advance(15 * min_ns);
  CHECK_EQ(net.forget_released(), 0u);
  net.release_channels(1, 1);
  clock.advance(29 * min_ns);
  CHECK_EQ(net.forget_released(), 0u);

  // 0 keeps it for good.
  ctl.net.forget_after_min.store(0);
  clock.advance(24 * 60 * min_ns);
  CHECK_EQ(net.forget_released(), 0u);
  CHECK(net.status()[1].last_device == "10.0.0.2");
  ctl.net.forget_after_min.store(30);
  CHECK_EQ(net.forget_released(), 1u);
  CHECK_EQ(net.forget_released(), 0u);
}

// A packet has to land two blocks ahead of where the audio thread is reading, or it is dropped as
// late: the reader could otherwise reach its frames while they are still being written. The blocks
// are the period the server was built with, so the guard follows it; main() builds it with the
// board's 1024, which makes the guard the 2048 frames it has always been on the Pi.
void test_a_packet_must_clear_the_guard() {
  for (const unsigned period : {256u, kTestPeriod, 2048u}) {
    Control ctl;
    NetAudioServer net(ctl, kRate, period);
    Sender tx(net, static_cast<unsigned>(kRate));
    const std::vector<float> chunk(kNetPacketFrames, 0.25f);
    const uint64_t reader = 40 * kTestPeriod;
    const uint64_t guard = 2ull * period;
    const uint64_t max_lead = net_timeline_max_lead(kRate);

    NetTestAccess::distribute(tx.s, chunk.data(), chunk.size(), reader + guard - 1, reader,
                              max_lead);
    NetChannelStatus st = net.status()[0];
    CHECK_EQ(st.late_drops, 1u);
    CHECK_EQ(st.frames_received, 0u);

    NetTestAccess::distribute(tx.s, chunk.data(), chunk.size(), reader + guard, reader, max_lead);
    st = net.status()[0];
    CHECK_EQ(st.late_drops, 1u);
    CHECK_EQ(st.frames_received, static_cast<uint64_t>(kNetPacketFrames));
    CHECK_EQ(st.write_end, reader + guard + kNetPacketFrames);
  }
}

// A sender that stalls and then carries on where it left off, its stream still contiguous: every
// frame after the stall lands that much nearer playout than the delay asks for. A stall the trim
// can walk back is left to it; one of more than kNetResyncS is re-anchored, once, and counted in
// the channel's resyncs, at either rate. 0.2 s and 0.3 s sit either side of the quarter second:
// at 48 kHz 0.3 s is 14400 frames, under the 24000 of the constant the threshold was at 96 kHz,
// and at 96 kHz 0.2 s is 19200, over the 12000 of a threshold stuck at 48 kHz.
void test_a_sender_too_far_off_its_delay_is_re_anchored(unsigned rate) {
  for (const double stall_s : {0.2, 0.3}) {
    Control ctl;
    ManualClock clock;
    NetAudioServer net(ctl, rate, kTestPeriod, clock);
    ctl.net.delay_frames.store(static_cast<uint32_t>(0.5 * rate));  // net.delay_ms 500
    AudioThread audio(ctl, net, clock, rate, kTestPeriod);
    Sender tx(net, rate);

    // Packets sent the moment they are due at the sender's own pace, `behind_ns` late.
    const uint64_t t0 = clock.now_ns();
    uint64_t pos = 0;
    uint64_t behind_ns = 0;
    bool sent = true;
    auto send_until = [&](double until_s) {
      for (;;) {
        const uint64_t at = t0 + behind_ns + static_cast<uint64_t>(1e9 * pos / rate);
        if (at > t0 + static_cast<uint64_t>(until_s * 1e9)) return;
        if (at > clock.now_ns()) clock.advance(at - clock.now_ns());
        audio.run_due();
        sent &= tx.send(pos, kNetPacketFrames);
        pos += kNetPacketFrames;
      }
    };

    send_until(3.0);  // long enough for the lead to have settled on the delay
    CHECK_EQ(net.status()[0].resyncs, 0u);
    behind_ns = static_cast<uint64_t>(stall_s * 1e9);
    send_until(16.0);

    const NetChannelStatus st = net.status()[0];
    CHECK(sent);
    CHECK_EQ(st.resyncs, stall_s > kNetResyncS ? 1u : 0u);
    // Every packet still landed clear of the reader and inside the timeline.
    CHECK_EQ(st.late_drops, 0u);
    CHECK_EQ(st.range_drops, 0u);
    // Re-anchored back onto the delay, or left a stall's worth short of it and closing.
    const double off_s = (static_cast<double>(st.lead_frames) - 0.5 * rate) / rate;
    if (stall_s > kNetResyncS) {
      CHECK(std::fabs(off_s) < 0.01);
    } else {
      CHECK(off_s < -0.15 && off_s > -stall_s);
    }
  }
}

// On the Pi's clock both are the numbers they were when they were constants.
void test_the_pi_keeps_its_thresholds() {
  Control ctl;
  NetAudioServer net(ctl, 96000.0, 1024);
  CHECK_EQ(net.guard_frames(), 2048ull);
  CHECK_EQ(net.resync_frames(), 24000.0);
}

// ---- the decoder ---------------------------------------------------------------------------

// Encoded here with libvorbis and decoded by the class the daemon uses, so the pair is checked
// together rather than each against an assumption about the other.
void test_vorbis_round_trip() {
  const int channels = 2;
  const long rate = 44100;
  const size_t frames = rate;  // one second

  vorbis_info vi;
  vorbis_info_init(&vi);
  CHECK_EQ(vorbis_encode_init_vbr(&vi, channels, rate, 0.4f), 0);
  vorbis_comment vc;
  vorbis_comment_init(&vc);
  vorbis_dsp_state vd;
  CHECK_EQ(vorbis_analysis_init(&vd, &vi), 0);
  vorbis_block vb;
  vorbis_block_init(&vd, &vb);

  ogg_packet oh, oc, ob;
  CHECK_EQ(vorbis_analysis_headerout(&vd, &vc, &oh, &oc, &ob), 0);
  std::vector<std::vector<uint8_t>> headers;
  for (const ogg_packet* h : {&oh, &oc, &ob})
    headers.emplace_back(h->packet, h->packet + h->bytes);

  VorbisDecoder dec;
  std::string err;
  CHECK(dec.init(headers, &err));
  if (!err.empty()) std::printf("  init: %s\n", err.c_str());
  CHECK_EQ(dec.channels(), channels);
  CHECK_EQ(dec.rate(), rate);

  std::vector<float> out;
  size_t fed = 0;
  while (fed < frames) {
    const int n = 1024;
    float** buf = vorbis_analysis_buffer(&vd, n);
    for (int i = 0; i < n; ++i) {
      const double t = static_cast<double>(fed + i) / rate;
      buf[0][i] = static_cast<float>(0.5 * std::sin(2 * 3.14159265358979 * 1000.0 * t));
      buf[1][i] = buf[0][i];
    }
    vorbis_analysis_wrote(&vd, n);
    fed += n;
    while (vorbis_analysis_blockout(&vd, &vb) == 1) {
      vorbis_analysis(&vb, nullptr);
      vorbis_bitrate_addblock(&vb);
      ogg_packet op;
      while (vorbis_bitrate_flushpacket(&vd, &op) == 1) dec.decode(op.packet, op.bytes, &out, &err);
    }
  }

  const size_t got = out.size() / channels;
  CHECK(got > frames * 9 / 10);   // most of what went in comes back; the tail is still in the encoder

  // The tone survived, and both channels came out identical, as they went in.
  double peak = 0.0, worst_pair = 0.0;
  for (size_t i = frames / 4; i < got - 16; ++i) {
    peak = std::max(peak, std::fabs(static_cast<double>(out[i * channels])));
    worst_pair = std::max(worst_pair,
                          std::fabs(static_cast<double>(out[i * channels] - out[i * channels + 1])));
  }
  CHECK(peak > 0.4);
  CHECK_EQ(worst_pair, 0.0);

  vorbis_block_clear(&vb);
  vorbis_dsp_clear(&vd);
  vorbis_comment_clear(&vc);
  vorbis_info_clear(&vi);
}

void test_a_decoder_refuses_nonsense_setup() {
  VorbisDecoder dec;
  std::string err;
  CHECK(!dec.init({}, &err));            // no packets at all
  CHECK(!err.empty());
  std::vector<std::vector<uint8_t>> junk(3, std::vector<uint8_t>(16, 0xAB));
  CHECK(!dec.init(junk, &err));          // three packets of rubbish
  CHECK(!dec.ready());
  // And decoding without a successful init must be a no-op, not a crash.
  std::vector<float> out;
  CHECK_EQ(dec.decode(junk[0].data(), junk[0].size(), &out, &err), 0u);
  CHECK(out.empty());
}

}  // namespace

int main() {
  test_every_wire_format_converts();
  test_packed_24_bit_keeps_its_sign();
  test_sample_sizes_match_the_formats();
  test_a_sender_gets_the_lowest_free_run();
  test_a_multichannel_sender_gets_adjacent_channels();
  test_a_run_that_does_not_fit_claims_nothing();
  test_an_explicit_channel_wins_and_can_be_refused();
  test_a_returning_sender_gets_its_old_channel();
  test_a_new_sender_leaves_an_absent_senders_channel_alone();
  test_once_everything_is_remembered_the_longest_free_goes_first();
  test_a_reconnecting_pcm_takes_its_run_back_from_the_stale_connection();
  test_without_a_mac_a_different_instance_never_takes_over();
  test_a_reopened_output_takes_its_run_over_by_mac_and_stream();
  test_a_displaced_stream_is_refused_while_its_run_is_held();
  test_an_unnamed_output_is_taken_over_by_mac_alone();
  test_streams_pinned_apart_leave_each_other_alone();
  test_an_idle_link_is_dropped();
  test_another_output_of_the_machine_is_left_alone();
  test_a_machine_is_known_by_its_mac_across_a_new_address();
  test_named_streams_keep_their_own_channels();
  test_the_stream_name_trailer_parses();
  test_the_instance_id_trailer_parses();
  test_the_mac_trailer_parses();
  test_an_in_process_sender_is_labelled_as_such();
  test_a_feed_lands_the_delay_ahead_of_playout();
  test_underruns_count_only_while_streaming_and_once_per_run();
  test_a_channel_reports_its_connection_and_last_audio();
  test_a_channel_is_only_in_use_once_it_has_been();
  test_a_feed_lands_the_capture_lag_later();
  test_a_feed_is_placed_by_when_its_message_started_to_arrive();
  test_a_free_channel_can_be_forgotten();
  test_a_long_free_channel_is_forgotten();
  test_a_mixer_follows_its_sender_onto_the_whole_run();
  test_a_pinned_mixer_stays_on_its_channel();
  test_a_packet_must_clear_the_guard();
  for (const unsigned rate : kTestRates) {
    std::printf("  at %u Hz\n", rate);
    test_a_sender_too_far_off_its_delay_is_re_anchored(rate);
  }
  test_the_pi_keeps_its_thresholds();
  test_vorbis_round_trip();
  test_a_decoder_refuses_nonsense_setup();
  return report("net_session");
}
