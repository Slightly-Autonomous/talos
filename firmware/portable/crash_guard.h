// Notices an approved image that keeps crashing, and goes back to the previous
// one, or else to the recovery program (ADR 0021 stage 1d). A trial needs none of this: any reset
// ends it.
//
// A score in memory that survives a crash, not the power:
//   - each crash (panic, watchdog, lockup) adds kCrashPoints;
//   - each clean deep-sleep wake takes 1 off, and each kGoodAwakeMs awake takes
//     kCrashPoints off;
//   - losing power, a brownout or a USB reset clears it. Tired cells reset a node
//     over and over too, and another image wouldn't help.
// The hub's ACKs don't count: an image that crashes just after each report
// would never be caught.
//
// Limit: this code must get to run. An approved image that always crashes before
// app_main() can't be caught here, but it had to run to pass its trial.
#pragma once

#include <cstdint>
#include <cstring>

#include "firmware/portable/hal.h"
#include "firmware/portable/ota.h"

namespace talos::fw {

class CrashGuard {
 public:
  static constexpr std::uint32_t kCrashPoints = 8;
  static constexpr std::uint32_t kLimit = 5 * kCrashPoints;  // PROVISIONAL
  static constexpr TimeMs kGoodAwakeMs = 10u * 60u * 1000u;

  // `memory`: ISleep::crash_memory(); null keeps no score and never acts.
  explicit CrashGuard(std::uint8_t* memory) : memory_(memory) {}

  // Once per start, before anything that could crash.
  void on_start(ResetCause cause) {
    switch (cause) {
      case ResetCause::kCrash:
        if (score() < 1000) save(score() + kCrashPoints);
        break;
      case ResetCause::kDeepSleepGpio:
      case ResetCause::kDeepSleepTimer:
        lower(1);
        break;
      case ResetCause::kSoftware:
        break;  // our own reboots say nothing either way
      default:
        clear();
        break;
    }
  }
  // Once per kGoodAwakeMs awake in this start.
  void good_while() { lower(kCrashPoints); }
  bool crash_loop() const { return score() >= kLimit; }
  void clear() { save(0); }
  std::uint32_t score() const {
    Cell c{};
    if (!memory_) return 0;
    std::memcpy(&c, memory_, sizeof c);
    return c.magic == kMagic && c.check == (c.score ^ kMask) ? c.score : 0;
  }

 private:
  struct Cell {
    std::uint32_t magic;
    std::uint32_t score;
    std::uint32_t check;
  };
  static_assert(sizeof(Cell) <= ISleep::kCrashBytes);
  static constexpr std::uint32_t kMagic = 0x54435247;  // "TCRG"
  static constexpr std::uint32_t kMask = 0xA5C35A3C;

  void lower(std::uint32_t by) {
    if (const std::uint32_t s = score()) save(s > by ? s - by : 0);
  }
  void save(std::uint32_t score) {
    if (!memory_) return;
    const Cell c{kMagic, score, score ^ kMask};
    std::memcpy(memory_, &c, sizeof c);
  }

  std::uint8_t* memory_;
};

// The first thing a start does, before the sensors and the radio. True: reboot
// now, into the previous image.
inline bool escape_crash_loop(ISleep& sleep, Ota& ota) {
  CrashGuard guard(sleep.crash_memory());
  guard.on_start(sleep.wake_info().cause);
  if (!guard.crash_loop()) return false;
  const BootDecision d = ota.boot();
  if (d.rolled_back || d.trial_retry) {
    guard.clear();  // the crash was the trial image's, not this one's
    return false;
  }
  // An update that's ready may be the fix.
  if (ota.reboot_wanted()) return ota.activate();
  // The score stays until another image is approved: if the previous one fails
  // too, or recovery resets, this one must not need five more crashes.
  return ota.fall_back() || ota.enter_recovery();
}

}  // namespace talos::fw
