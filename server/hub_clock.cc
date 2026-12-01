#include "server/hub_clock.h"

#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/timex.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <utility>

namespace talos::server {

ClockSources system_clock_sources() {
  ClockSources s;
  s.wall_ms = [] {
    using namespace std::chrono;
    return static_cast<std::int64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
  };
  s.boot_ms = [] {
    timespec t{};
#ifdef __linux__
    ::clock_gettime(CLOCK_BOOTTIME, &t);
#else
    ::clock_gettime(CLOCK_MONOTONIC, &t);
#endif
    return static_cast<std::int64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1'000'000;
  };
#ifdef __linux__
  s.synced = [] {
    timex t{};  // modes = 0: only reads
    const int state = ::adjtimex(&t);
    return state >= 0 && state != TIME_ERROR;
  };
  s.boot_id = [] {
    std::ifstream in("/proc/sys/kernel/random/boot_id");
    std::string id;
    in >> id;
    return id;
  };
#else
  s.synced = [] { return true; };
  s.boot_id = [] { return std::string(); };
#endif
  return s;
}

HubClock::HubClock(ClockSources sources, std::string state_path, Timestamp not_before)
    : src_(std::move(sources)), state_path_(std::move(state_path)) {
  const std::string boot = src_.boot_id();
  if (!state_path_.empty() && !boot.empty()) {
    std::ifstream in(state_path_);
    std::string saved_boot;
    std::int64_t offset = 0;
    if (in >> saved_boot >> offset && saved_boot == boot) {
      offset_ms_ = offset;
      resumed_ = true;
      return;
    }
  }
  const std::int64_t wall = src_.wall_ms();
  // A synchronised clock is right even when the journal is ahead of it.
  const std::int64_t start = src_.synced() ? wall : std::max(wall, not_before.unix_ms);
  offset_ms_ = start - src_.boot_ms();
  save();
}

Timestamp HubClock::now() const { return {src_.boot_ms() + offset_ms_.load()}; }

bool HubClock::trusted() const { return src_.synced() && !pending_step(); }

std::optional<Millis> HubClock::pending_step() const {
  if (!src_.synced()) return std::nullopt;
  const std::int64_t step = src_.wall_ms() - now().unix_ms;
  if (step > -kStepMs && step < kStepMs) return std::nullopt;
  return Millis{step};
}

void HubClock::adopt(Millis step) {
  offset_ms_ += step.count;
  save();
}

// Replaced atomically. If it can't be written, the next start on this boot is
// treated as a new boot, which is the cautious case.
void HubClock::save() const {
  const std::string boot = src_.boot_id();
  if (state_path_.empty() || boot.empty()) return;
  const std::string tmp = state_path_ + ".tmp";
  const std::string text = boot + " " + std::to_string(offset_ms_.load()) + "\n";
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  bool ok = fd >= 0 && ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) &&
            ::fsync(fd) == 0;
  if (fd >= 0) ::close(fd);
  ok = ok && std::rename(tmp.c_str(), state_path_.c_str()) == 0;
  // Never leave an older offset for this boot behind.
  if (!ok) {
    (void)std::remove(tmp.c_str());
    (void)std::remove(state_path_.c_str());
  }
}

}  // namespace talos::server
