#include "firmware/sim/boot_model.h"

namespace talos::fw::sim {

// bootloader_common_select_otadata(max = true): the usable record with the
// highest sequence number.
std::optional<std::size_t> BootModel::active(bool check_secure) const {
  std::optional<std::size_t> best;
  for (std::size_t i = 0; i < records.size(); ++i) {
    if (!usable(records[i])) continue;
    if (check_secure && !secure_ok(slot_of(records[i]))) continue;
    if (!best || records[i].seq > records[*best].seq) best = i;
  }
  return best;
}

bool BootModel::burn(std::uint8_t slot) {
  if (!anti_rollback || secure_version[slot] <= efuse) return true;
  if (!power()) return false;
  efuse = secure_version[slot];
  return true;
}

bool BootModel::rewrite(std::size_t index, Record r) {
  if (!power()) return false;
  records[index] = Record{};
  if (!power()) return false;
  records[index] = r;
  return true;
}

std::optional<std::uint8_t> BootModel::reset() {
  running_.reset();
  for (std::size_t i = 0; i < records.size(); ++i) {
    if (records[i].seq == UINT32_MAX || records[i].state != State::kPending) continue;
    Record aborted = records[i];
    aborted.state = State::kAborted;
    if (!rewrite(i, aborted)) return std::nullopt;
  }

  // -1: "try all partitions" (there is no factory app). Only truly blank
  // records make the bootloader write a new one for what it starts.
  int start = -1;
  const bool blank = records[0].seq == UINT32_MAX && records[1].seq == UINT32_MAX;
  // Without anti-rollback, two blank OR rejected records start at ota_0.
  if (!anti_rollback && !usable(records[0]) && !usable(records[1])) {
    start = 0;
  } else if (!blank) {
    if (const auto i = active(anti_rollback)) {
      start = static_cast<int>(slot_of(records[*i]));
      if (records[*i].state == State::kNew) {
        Record trial = records[*i];
        trial.state = State::kPending;
        if (!rewrite(*i, trial)) return std::nullopt;
      }
      if (records[*i].state == State::kValid && !burn(static_cast<std::uint8_t>(start))) {
        return std::nullopt;
      }
    }
  }

  // Backwards from the chosen slot, then forwards.
  const auto try_start = [&](int slot) {
    const auto s = static_cast<std::uint8_t>(slot);
    if (!secure_ok(s) || !loadable(s)) return false;
    if (blank) {  // set_actual_ota_seq
      if (!rewrite(0, Record{s + 1u, State::kValid}) || !burn(s)) return false;
    }
    running_ = s;
    return true;
  };
  for (int s = start; s >= 0; --s) {
    if (try_start(s)) return running_;
  }
  for (int s = start + 1; s < kSlots; ++s) {
    if (try_start(s)) return running_;
  }
  return std::nullopt;
}

// esp_ota_get_state_partition: the state of a record that names the running
// slot, the first one if both do. Unlike the bootloader it doesn't skip
// rejected records.
bool BootModel::on_trial() const {
  if (!running_) return false;
  for (const Record& r : records) {
    if (r.seq == UINT32_MAX || slot_of(r) != *running_) continue;
    return r.state == State::kPending;
  }
  return false;
}

bool BootModel::select(std::uint8_t slot) {
  if (slot >= kSlots || !loadable(slot) || !secure_ok(slot)) return false;
  const auto current = active(false);
  if (!current) return rewrite(0, Record{slot + 1u, State::kNew});
  const std::uint32_t wanted = (slot + 1u) % kSlots;
  std::uint32_t seq = wanted;
  while (seq < records[*current].seq) seq += kSlots;
  return rewrite(1 - *current, Record{seq, State::kNew});
}

bool BootModel::anchor_running() {
  if (!running_) return false;
  const auto current = active(false);
  if (current && slot_of(records[*current]) == *running_) return mark_valid();
  return select(*running_) && mark_valid();
}

bool BootModel::mark_valid() {
  const auto current = active(false);
  if (!current) return false;
  if (records[*current].state == State::kValid) return true;
  Record valid = records[*current];
  valid.state = State::kValid;
  return rewrite(*current, valid) && (!running_ || burn(*running_));
}

}  // namespace talos::fw::sim
