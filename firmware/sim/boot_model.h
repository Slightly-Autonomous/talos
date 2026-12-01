// A model of how the ESP32-H2 chooses what to run (ADR 0021 stage 1d), from the
// source of ESP-IDF v5.5.6 (the version the firmware is built with):
//   - bootloader_utility.c: which slot starts, rollback of a trial, and what it
//     tries when that one can't be loaded;
//   - esp_ota_ops.c: selecting a slot, and marking the running app valid.
//
// Why a model: the order in which the two records (otadata) change decides
// whether a power cut can strand a board, and no simulator of the H2 exists.
// Each record is ERASED and then WRITTEN, so a cut between the two leaves it
// blank. `power` is asked before each of those; once it says no, nothing more
// is stored until the power is back and the chip resets.
// PROVISIONAL: checked against the source only, until it runs on a real board.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>

namespace talos::fw::sim {

class BootModel {
 public:
  static constexpr std::uint8_t kSlots = 3;  // ota_0, ota_1, and recovery (ota_2)
  enum class State : std::uint8_t {
    kNew,        // selected: the next start is its trial
    kPending,    // on trial; any reset before it is marked valid aborts it
    kValid,      // approved
    kInvalid,    // rejected by the app itself
    kAborted,    // reset during its trial
    kUndefined,  // as after flashing
  };
  struct Record {
    std::uint32_t seq = UINT32_MAX;  // UINT32_MAX: blank
    State state = State::kUndefined;
    bool operator==(const Record&) const = default;
  };

  // --- the bootloader ---
  // A reset. Returns the slot that starts, or nothing if none can be loaded
  // (the real chip then resets for ever), or the power went meanwhile.
  std::optional<std::uint8_t> reset();

  // --- the running app (esp_ota_ops) ---
  std::optional<std::uint8_t> running() const { return running_; }
  void resume(std::optional<std::uint8_t> running) { running_ = running; }  // from a state file
  // esp_ota_get_state_partition(running) == ESP_OTA_IMG_PENDING_VERIFY. False
  // when no record names the running slot.
  bool on_trial() const;
  bool select(std::uint8_t slot);  // esp_ota_set_boot_partition
  bool anchor_running();           // esp::Flash::anchor_recovery
  bool mark_valid();               // esp_ota_mark_app_valid_cancel_rollback

  // --- the world ---
  std::array<Record, 2> records;
  // Whether a slot holds an image the bootloader can load (hash, signature).
  std::function<bool(std::uint8_t slot)> loadable = [](std::uint8_t slot) { return slot == 0; };
  std::function<bool()> power = [] { return true; };  // about to change flash or eFuse
  bool anti_rollback = false;
  std::array<std::uint32_t, kSlots> secure_version{1, 1, 1};
  std::uint32_t efuse = 0;  // only ever rises

 private:
  static bool usable(const Record& r) {
    return r.seq != UINT32_MAX && r.seq != 0 && r.state != State::kInvalid &&
           r.state != State::kAborted;
  }
  static std::uint8_t slot_of(const Record& r) {
    return static_cast<std::uint8_t>((r.seq - 1) % kSlots);
  }
  bool secure_ok(std::uint8_t slot) const {
    return !anti_rollback || secure_version[slot] >= efuse;
  }
  std::optional<std::size_t> active(bool check_secure) const;
  bool burn(std::uint8_t slot);
  bool rewrite(std::size_t index, Record r);

  std::optional<std::uint8_t> running_;
};

}  // namespace talos::fw::sim
