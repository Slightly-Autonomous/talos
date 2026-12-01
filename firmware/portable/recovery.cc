#include "firmware/portable/recovery.h"

#include <algorithm>
#include <limits>

namespace talos::fw {

// The apps' own rule (NodeRuntime::boot): a new epoch, stored before anything
// is sent. The hub would drop a reused (epoch, seq) as a duplicate.
bool Recovery::take_boot_epoch() {
  constexpr std::uint32_t kExhausted = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t last = 0;
  const auto n =
      store_.get(StoreKey::kBootEpoch, reinterpret_cast<std::uint8_t*>(&last), sizeof last);
  if (n && *n != sizeof last) return false;
  if (last >= kExhausted - 1) return false;
  const std::uint32_t next = last + 1;
  if (!store_.put(StoreKey::kBootEpoch, reinterpret_cast<const std::uint8_t*>(&next),
                  sizeof next)) {
    return false;
  }
  epoch_ = next;
  return true;
}

void Recovery::boot() {
  boot_ms_ = clock_.now_ms();
  (void)ota_.boot();
  retry_at_ = boot_ms_ + (take_boot_epoch() ? 0 : kRetryMs);
  radio_.set_radio(false);
  session_ms_ = boot_ms_ + (sleep_.wake_info().cause == ResetCause::kCrash ? kCrashWaitMs : 0);
}

void Recovery::begin_session(TimeMs now) {
  radio_on_ = true;
  radio_.set_radio(true);
  session_ms_ = moved_ms_ = report_at_ = now;
  heard_ms_ = kNever;
  report_wait_ = kReportMs;
}

void Recovery::end_session(TimeMs now) {
  radio_on_ = false;
  radio_.set_radio(false);
  TimeMs wait = kMaxWaitMs;
  if (heard_ms_ == kNever) {
    wait = unheard_wait_;
    unheard_wait_ = std::min(unheard_wait_ * 2, kMaxWaitMs);
  } else {
    unheard_wait_ = kFirstWaitMs;
    if (now - boot_ms_ < kSoonMs) wait = kSoonWaitMs;
  }
  session_ms_ = now + wait;
}

void Recovery::report(TimeMs now) {
  const OtaRecord& r = ota_.record();
  DeviceEvent e;
  e.boot_epoch = epoch_;
  e.seq = ++seq_;
  e.kind = EventKind::kOtaStatus;
  e.priority = Priority::kP1State;
  e.at_ms = now;
  if (downloading()) {
    e.a = static_cast<std::int32_t>(OtaState::kDownloading);
    e.b = r.received;
  } else {
    e.a = static_cast<std::int32_t>(OtaState::kRecovery);
    e.b = static_cast<std::uint32_t>(r.state == OtaState::kRolledBack ? LastUpdate::kTrialFailed
                                     : r.state == OtaState::kFailed   ? LastUpdate::kBadImage
                                                                      : LastUpdate::kNone);
  }
  (void)link_.send(e);
  report_at_ = now + report_wait_;
  report_wait_ = std::min(report_wait_ * 2, kMaxReportMs);
}

void Recovery::step() {
  if (watchdog_) watchdog_->feed();
  if (reboot_) return;
  const TimeMs now = clock_.now_ms();

  // Always drained, but nothing is acted on with the radio off.
  bool moved = false;
  while (auto d = link_.receive()) {
    if (!radio_on_) continue;
    heard_ms_ = now;
    if (const auto* offer = std::get_if<OtaOffer>(&*d)) {
      const OtaRecord before = ota_.record();
      // No battery check: there is no sensing to protect, and a brownout only
      // interrupts the download.
      if (ota_.offer(*offer, true) && !(ota_.record() == before)) moved = true;
    } else if (const auto* chunk = std::get_if<OtaChunk>(&*d)) {
      if (ota_.chunk(*chunk)) moved = true;
    } else if (std::holds_alternative<RebootRequest>(*d)) {
      // The owner wants the app tried again. It gets its five crashes back.
      CrashGuard(sleep_.crash_memory()).clear();
      reboot_ = true;
      return;
    }
  }
  if (moved) {
    moved_ms_ = report_at_ = now;
    report_wait_ = kReportMs;
  }

  if (epoch_ == 0 && now >= retry_at_) {
    retry_at_ = now + (take_boot_epoch() ? 0 : kRetryMs);
  }
  if (ota_.reboot_wanted()) {
    if (radio_on_) end_session(now);
    if (now >= retry_at_) {
      retry_at_ = now + kRetryMs;
      reboot_ = ota_.activate();
    }
    return;
  }

  if (!radio_on_) {
    if (now >= session_ms_) begin_session(now);
    return;
  }
  const bool done = downloading()         ? now - moved_ms_ >= kStallMs
                    : heard_ms_ != kNever ? now - heard_ms_ >= kLingerMs
                                          : now - session_ms_ >= kSearchMs;
  if (done) {
    end_session(now);
    return;
  }
  // Once the hub has answered, only a download needs more reports.
  const bool wants_answer = downloading() || heard_ms_ == kNever;
  if (wants_answer && epoch_ != 0 && radio_.attached() && now >= report_at_) report(now);
}

TimeMs Recovery::next_wake_ms() const {
  if (reboot_) return clock_.now_ms();
  if (ota_.reboot_wanted()) return retry_at_;
  TimeMs next = radio_on_ ? clock_.now_ms() + 1'000 : session_ms_;
  if (epoch_ == 0) next = std::min(next, retry_at_);
  return next;
}

}  // namespace talos::fw
