#include "util/sysinfo.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <limits>
#include <sstream>

namespace st {

namespace {

float sample_temp() {
  std::ifstream f("/sys/class/thermal/thermal_zone0/temp");
  if (!f) return -1.0f;
  long milli = 0;
  f >> milli;
  return static_cast<float>(milli) / 1000.0f;
}

double sample_uptime() {
  std::ifstream f("/proc/uptime");
  if (!f) return 0.0;
  double up = 0.0;
  f >> up;
  return up;
}

MemInfo sample_mem() {
  MemInfo m;
  std::ifstream f("/proc/meminfo");
  if (!f) return m;
  std::string key;
  uint64_t value = 0;
  std::string unit;
  while (f >> key >> value >> unit) {
    if (key == "MemTotal:") m.total_kb = value;
    // MemAvailable, not MemFree: the kernel's own estimate of what a new allocation can get,
    // which counts the reclaimable page cache. MemFree on a box that has been running a while
    // looks alarmingly small and means nothing.
    else if (key == "MemAvailable:") m.available_kb = value;
    if (m.total_kb && m.available_kb) break;
  }
  if (m.total_kb >= m.available_kb) m.used_kb = m.total_kb - m.available_kb;
  return m;
}

// Asks the VideoCore firmware for its throttle bitmask over the mailbox (/dev/vcio, what vcgencmd
// uses). Request value 0 clears no sticky bit. The kernel's sysfs get_throttled is deprecated (it
// WARNs with a backtrace on first read) and only echoes the hwmon driver's last answer.
bool firmware_throttled(uint32_t& bits) {
  const int fd = open("/dev/vcio", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  constexpr uint32_t kGetThrottled = 0x00030046;
  alignas(16) uint32_t msg[7] = {sizeof(msg), 0, kGetThrottled, 4, 0, 0, 0};
  const bool ok = ioctl(fd, _IOWR(100, 0, char*), msg) >= 0 && msg[1] == 0x80000000u &&
                  (msg[4] & 0x80000000u);
  close(fd);
  if (ok) bits = msg[5];
  return ok;
}

// The hwmon driver polls the same register every 2 s and *clears* its sticky bits each time, so
// they only ever cover the last poll interval. Its in0_lcrit_alarm holds an under-voltage seen in
// one such interval for the next, which catches a blip between two of our 1 Hz reads.
bool hwmon_under_voltage(bool& alarm) {
  static const std::string path = [] {
    DIR* d = opendir("/sys/class/hwmon");
    std::string found;
    if (!d) return found;
    while (dirent* e = readdir(d)) {
      const std::string dir = std::string("/sys/class/hwmon/") + e->d_name;
      std::ifstream n(dir + "/name");
      std::string name;
      if (n >> name && name == "rpi_volt") {
        found = dir + "/in0_lcrit_alarm";
        break;
      }
    }
    closedir(d);
    return found;
  }();
  if (path.empty()) return false;
  std::ifstream f(path);
  int v = 0;
  if (!(f >> v)) return false;
  alarm = v != 0;
  return true;
}

ThrottleInfo sample_throttle() {
  ThrottleInfo t;
  uint32_t bits = 0;
  bool uv_alarm = false;
  const bool fw = firmware_throttled(bits);
  const bool hw = hwmon_under_voltage(uv_alarm);
  if (!fw && !hw) return t;
  t.available = true;
  t.under_voltage = bits & (1u << 0);
  t.freq_capped = bits & (1u << 1);
  t.throttled = bits & (1u << 2);

  // The firmware's own "since boot" bits do not survive the hwmon driver, so latch them here.
  static std::atomic<bool> uv_seen{false}, thr_seen{false};
  if ((bits & ((1u << 0) | (1u << 16))) || uv_alarm) uv_seen.store(true);
  if (bits & ((1u << 2) | (1u << 18))) thr_seen.store(true);
  t.under_voltage_seen = uv_seen.load();
  t.throttled_seen = thr_seen.load();
  return t;
}

}  // namespace

CpuSampler::Load CpuSampler::sample() {
  Load out;
  std::ifstream f("/proc/stat");
  if (!f) return out;

  // /proc/stat leads with the aggregate "cpu" line, then one "cpuN" line per core.
  std::vector<Times> now_cores;
  Times now_total{};
  bool have_total = false;

  std::string line;
  while (std::getline(f, line)) {
    if (line.compare(0, 3, "cpu") != 0) break;  // the cpu* lines come first; stop at the rest
    std::istringstream ls(line);
    std::string tag;
    uint64_t user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    ls >> tag >> user >> nice >> sys >> idle >> iowait >> irq >> softirq >> steal;

    Times t;
    t.idle = idle + iowait;
    t.total = user + nice + sys + t.idle + irq + softirq + steal;

    if (tag == "cpu") {
      now_total = t;
      have_total = true;
    } else {
      now_cores.push_back(t);
    }
  }
  if (!have_total) return out;

  auto pct = [](const Times& now, const Times& prev) -> float {
    const uint64_t dt = now.total - prev.total;
    const uint64_t di = now.idle - prev.idle;
    if (dt == 0) return 0.0f;  // two reads inside one jiffy: no window to measure over
    return 100.0f * static_cast<float>(dt - di) / static_cast<float>(dt);
  };

  const bool had_baseline = primed_ && prev_cores_.size() == now_cores.size();
  if (had_baseline) {
    out.total = pct(now_total, prev_total_);
    out.cores.reserve(now_cores.size());
    for (size_t i = 0; i < now_cores.size(); ++i) out.cores.push_back(pct(now_cores[i], prev_cores_[i]));
  } else {
    // First call (or the core count changed): no baseline to difference against. Report zeros
    // of the right shape rather than a plausible-looking number computed from the
    // uptime-since-boot totals.
    out.cores.assign(now_cores.size(), 0.0f);
  }

  prev_total_ = now_total;
  prev_cores_ = std::move(now_cores);
  primed_ = true;
  return out;
}

SysInfo sample_sysinfo() {
  SysInfo s;
  s.temp_c = sample_temp();
  s.uptime_s = sample_uptime();
  s.mem = sample_mem();
  s.throttle = sample_throttle();

  char host[256] = {0};
  if (gethostname(host, sizeof(host) - 1) == 0) s.hostname = host;

  ifaddrs* ifa = nullptr;
  if (getifaddrs(&ifa) == 0) {
    for (ifaddrs* i = ifa; i; i = i->ifa_next) {
      if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
      if (i->ifa_flags & IFF_LOOPBACK) continue;
      char ip[INET_ADDRSTRLEN] = {0};
      auto* addr = reinterpret_cast<sockaddr_in*>(i->ifa_addr);
      if (inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip))) {
        s.ips.push_back(std::string(i->ifa_name) + " " + ip);
      }
    }
    freeifaddrs(ifa);
  }
  return s;
}

uint64_t meminfo_bytes(const char* field) {
  std::ifstream f("/proc/meminfo");
  std::string key;
  uint64_t kb = 0;
  while (f >> key) {
    if (key == field) {
      f >> kb;
      return kb * 1024ull;
    }
    f.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
  }
  return 0;
}

}  // namespace st
