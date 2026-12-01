// The recovery program's logic (ADR 0021 stage 1d). It runs from a slot that
// updates never write, when no app can be trusted: neither can be loaded, or the
// approved one keeps crashing with no previous one to go back to. It joins
// Thread, tells the hub the node is NOT sensing, and installs an update.
//
// It must not empty the battery while it waits, perhaps for weeks. The radio is
// on only in short sessions, and the gaps grow:
//   - no hub: on for kSearchMs, then off for kFirstWaitMs, doubling to kMaxWaitMs;
//   - hub heard, nothing to do: off again after kLingerMs, for kSoonWaitMs in the
//     first hour and kMaxWaitMs after that, so a fix can take an hour to start;
//   - downloading: on while it moves, off kStallMs after it stops. It resumes.
// After a crash of its own it starts with the radio off. Times are PROVISIONAL:
// the bench measures what they cost.
#pragma once

#include <cstdint>

#include "firmware/portable/crash_guard.h"
#include "firmware/portable/hal.h"
#include "firmware/portable/ota.h"

namespace talos::fw {

class IRadio {
 public:
  virtual ~IRadio() = default;
  virtual void set_radio(bool on) = 0;
  virtual bool attached() const = 0;
};

class Recovery {
 public:
  static constexpr TimeMs kSearchMs = 2u * 60u * 1000u;
  static constexpr TimeMs kLingerMs = 10'000;
  static constexpr TimeMs kStallMs = 2u * 60u * 1000u;
  static constexpr TimeMs kSoonMs = 60u * 60u * 1000u;  // "the first hour"
  static constexpr TimeMs kSoonWaitMs = 5u * 60u * 1000u;
  static constexpr TimeMs kFirstWaitMs = 5u * 60u * 1000u;
  static constexpr TimeMs kMaxWaitMs = 60u * 60u * 1000u;
  static constexpr TimeMs kCrashWaitMs = 15u * 60u * 1000u;
  static constexpr TimeMs kReportMs = 5'000;  // doubling to kMaxReportMs without an answer
  static constexpr TimeMs kMaxReportMs = 40'000;
  static constexpr TimeMs kRetryMs = 60'000;  // storage, or handing over an image

  // EventKind::kOtaStatus with a = OtaState::kRecovery: b is why the last
  // update didn't work, so the hub doesn't offer it again for ever.
  enum class LastUpdate : std::uint32_t { kNone = 0, kTrialFailed = 1, kBadImage = 2 };

  Recovery(IClock& clock, IStore& store, IFlash& flash, ILink& link, IRadio& radio, ISleep& sleep,
           IWatchdog* watchdog = nullptr)
      : clock_(clock),
        store_(store),
        link_(link),
        radio_(radio),
        sleep_(sleep),
        watchdog_(watchdog),
        ota_(clock, store, flash, watchdog) {}

  void boot();
  void step();
  // When step() has something to do. Poll the link as well while radio_on().
  TimeMs next_wake_ms() const;
  bool radio_on() const { return radio_on_; }
  bool reboot_requested() const { return reboot_; }
  const OtaRecord& ota() const { return ota_.record(); }

 private:
  static constexpr TimeMs kNever = ~TimeMs{0};
  bool take_boot_epoch();
  void begin_session(TimeMs now);
  void end_session(TimeMs now);
  void report(TimeMs now);
  bool downloading() const { return ota_.record().state == OtaState::kDownloading; }

  IClock& clock_;
  IStore& store_;
  ILink& link_;
  IRadio& radio_;
  ISleep& sleep_;
  IWatchdog* watchdog_;
  Ota ota_;
  std::uint32_t epoch_ = 0;  // 0: not stored yet, so nothing is sent
  std::uint32_t seq_ = 0;
  TimeMs boot_ms_ = 0;
  TimeMs retry_at_ = 0;
  bool radio_on_ = false;
  bool reboot_ = false;
  TimeMs session_ms_ = 0;     // when this session began, or the next one will
  TimeMs heard_ms_ = kNever;  // last authenticated answer in this session
  TimeMs moved_ms_ = 0;       // last download progress in this session
  TimeMs report_at_ = 0;
  TimeMs report_wait_ = kReportMs;
  TimeMs unheard_wait_ = kFirstWaitMs;
};

}  // namespace talos::fw
