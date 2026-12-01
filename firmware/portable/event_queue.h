// Bounded outbound queue with priorities, in-flight tracking and retry
// backoff (spec §35 "bounded queues"). Fixed capacity, no heap.
//
// Loss policy when full: the oldest event of the LOWEST priority present makes
// room, but never for an event of lower priority than itself: then the new
// event is dropped instead. Either way the drop is counted. A P0 is only
// dropped when the whole queue is P0 (counted in dropped_p0).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "firmware/portable/types.h"

namespace talos::fw {

// An alert: a transition into an active state. Its rules fire only if it is
// the newest report the hub has had from its source, so nothing that replaces
// it may arrive first. A state report (b = 1) is not one, even when active:
// a boot report of an open door does not fire the rules an opening does.
inline bool is_alert(const DeviceEvent& e) {
  switch (e.kind) {
    case EventKind::kMotion:
      return e.flag;
    case EventKind::kContact:
    case EventKind::kTamper:
      return e.flag && e.b != 1;
    default:
      return false;
  }
}

// Whether two events report the same hub capability. A tamper cause is one
// capability of the whole node, whatever the slot (firmware/bridge).
inline bool same_source(const DeviceEvent& x, const DeviceEvent& y) {
  if (x.kind != y.kind) return false;
  return x.kind == EventKind::kTamper ? x.a == y.a : x.slot == y.slot;
}

template <std::size_t N>
class EventQueue {
 public:
  struct Slot {
    DeviceEvent event;
    bool used = false;
    bool in_flight = false;
    TimeMs next_send_ms = 0;
    std::uint32_t backoff_ms = 0;
    std::uint64_t order = 0;  // FIFO tie-break
  };

  static constexpr std::uint32_t kInitialBackoffMs = 500;
  static constexpr std::uint32_t kMaxBackoffMs = 8000;

  // False if the event was dropped (the queue is full of higher priorities).
  bool push(const DeviceEvent& e) {
    Slot* free = nullptr;
    for (auto& s : slots_) {
      if (!s.used) {
        free = &s;
        break;
      }
    }
    if (!free) {
      free = victim();
      ++dropped_;
      if (e.priority > free->event.priority) return false;  // lower priority than all queued
      if (free->event.priority == Priority::kP0Critical) ++dropped_p0_;
    }
    *free = Slot{e, true, false, 0, kInitialBackoffMs, next_order_++};
    return true;
  }

  // A clear or a state report waits until every older alert from its source is
  // acknowledged (ADR 0021): if it overtook one in retry backoff, the hub
  // would hold the newer state, file the alert as history, and never alarm.
  // Alerts never wait, so a new one is not held up by an old clear.
  bool waits(const DeviceEvent& e) const {
    if (is_alert(e)) return false;
    for (const auto& s : slots_) {
      const DeviceEvent& o = s.event;
      if (s.used && is_alert(o) && same_source(o, e) &&
          (o.boot_epoch < e.boot_epoch || (o.boot_epoch == e.boot_epoch && o.seq < e.seq))) {
        return true;
      }
    }
    return false;
  }

  // Next event due for (re)transmission: highest priority, then oldest, of
  // those that don't have to wait.
  Slot* next_due(TimeMs now) {
    Slot* best = nullptr;
    for (auto& s : slots_) {
      if (!s.used || s.next_send_ms > now || waits(s.event)) continue;
      if (!best || s.event.priority < best->event.priority ||
          (s.event.priority == best->event.priority && s.order < best->order)) {
        best = &s;
      }
    }
    return best;
  }

  // Bounded exponential backoff after each send attempt.
  void mark_sent(Slot& s, TimeMs now) {
    s.in_flight = true;
    s.next_send_ms = now + s.backoff_ms;
    s.backoff_ms = s.backoff_ms * 2 > kMaxBackoffMs ? kMaxBackoffMs : s.backoff_ms * 2;
  }

  // The link is back: everything is due now, with its backoff reset.
  void retry_now(TimeMs now) {
    for (auto& s : slots_) {
      if (!s.used) continue;
      if (s.next_send_ms > now) s.next_send_ms = now;
      s.backoff_ms = kInitialBackoffMs;
    }
  }

  // An ACK names (boot_epoch, seq): events restored from a previous boot keep
  // their original identity, so the hub deduplicates them.
  bool ack(std::uint32_t boot_epoch, std::uint32_t seq) {
    for (auto& s : slots_) {
      if (s.used && s.event.boot_epoch == boot_epoch && s.event.seq == seq) {
        s.used = false;
        return true;
      }
    }
    return false;
  }

  // Removes every queued event matching pred (heartbeat coalescing, telemetry
  // TTL). Returns how many were removed; they count as expired, not dropped.
  template <typename F>
  std::size_t remove_if(F&& pred) {
    std::size_t n = 0;
    for (auto& s : slots_) {
      if (s.used && pred(s.event)) {
        s.used = false;
        ++n;
      }
    }
    expired_ += static_cast<std::uint32_t>(n);
    return n;
  }
  std::uint32_t expired() const { return expired_; }

  std::size_t size() const {
    std::size_t n = 0;
    for (const auto& s : slots_) n += s.used ? 1 : 0;
    return n;
  }

  // A waiting event is never due (the alert it waits for has its own time), or
  // the node would stay awake for something it may not send.
  std::optional<TimeMs> earliest_due() const {
    std::optional<TimeMs> t;
    for (const auto& s : slots_) {
      if (s.used && !waits(s.event) && (!t || s.next_send_ms < *t)) t = s.next_send_ms;
    }
    return t;
  }

  template <typename F>
  void for_each(F&& f) const {
    for (const auto& s : slots_) {
      if (s.used) f(s.event);
    }
  }

  std::uint32_t dropped() const { return dropped_; }
  std::uint32_t dropped_p0() const { return dropped_p0_; }

 private:
  // Oldest slot of the lowest priority present (only called when every slot is used).
  Slot* victim() {
    Slot* v = &slots_[0];
    for (auto& s : slots_) {
      if (s.event.priority > v->event.priority ||
          (s.event.priority == v->event.priority && s.order < v->order)) {
        v = &s;
      }
    }
    return v;
  }

  std::array<Slot, N> slots_{};
  std::uint64_t next_order_ = 0;
  std::uint32_t dropped_ = 0;
  std::uint32_t dropped_p0_ = 0;
  std::uint32_t expired_ = 0;
};

}  // namespace talos::fw
