// The hub's clock (ADR 0021). The Pi 4 has no battery-backed clock: after a
// power cut the wall clock can be hours behind, then jump when NTP syncs.
//
// HubClock runs on the boot clock, which no step can move, plus an offset.
// Steps in the wall clock therefore can't expire a command early or run one
// late. The offset changes only in adopt(), which the hub calls when it can
// absorb the jump (HubService::step_clock).
//
// The offset is saved with the kernel's boot id, so a hub that restarts
// without a reboot continues on exactly the same time.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "core/time/time.h"

namespace talos::server {

struct ClockSources {
  std::function<std::int64_t()> wall_ms;  // Unix time
  std::function<std::int64_t()> boot_ms;  // since boot, including sleep; never stepped
  std::function<bool()> synced;           // the wall clock is synchronised
  std::function<std::string()> boot_id;   // new on every boot; empty if unknown
};
// Linux: the kernel's NTP state and boot id. Elsewhere (development machines)
// the wall clock counts as synchronised.
ClockSources system_clock_sources();

class HubClock final : public IClock {
 public:
  // Smaller differences are left alone.
  static constexpr std::int64_t kStepMs = 2'000;

  // `not_before`: the journal's last receipt time. An unsynchronised clock
  // behind it is certainly wrong, so time starts there instead.
  // `state_path`: where the offset is kept; empty keeps none.
  HubClock(ClockSources sources, std::string state_path, Timestamp not_before);

  Timestamp now() const override;
  // Continuing the previous process's time (same boot).
  bool resumed() const { return resumed_; }
  // The wall clock is synchronised and this clock agrees with it.
  bool trusted() const;
  // How far a synchronised wall clock is from this one, when that is kStepMs or
  // more. Negative: this clock is ahead and would go back.
  std::optional<Millis> pending_step() const;
  // Moves to the wall clock by exactly `step`, a value from pending_step().
  void adopt(Millis step);

 private:
  void save() const;

  ClockSources src_;
  std::string state_path_;
  std::atomic<std::int64_t> offset_ms_{0};
  bool resumed_ = false;
};

}  // namespace talos::server
