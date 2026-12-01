// A/B OTA state machine (spec §36, ADR 0013). Mirrors the ESP-IDF model:
// two app slots, pending-verify after switching, confirm or roll back.
// Every transition is persisted before it takes effect so a reset at any
// point resumes or rolls back safely.
//
//   idle --offer--> downloading --all bytes + digest ok--> ready_to_boot
//   ready_to_boot --reboot--> pending_verify (running new slot)
//   pending_verify --proof passed, health confirmed--> idle (new slot is active)
//   pending_verify --reboot before confirm--> rolled_back (old slot)
//   downloading --digest or version mismatch--> failed
//
// The proof (ADR 0021 stage 1d): an image that can't install another update
// must never become permanent, or nothing could be fixed over the air. On trial
// it downloads a small file from the hub through the same offer, erase, write
// and digest code as an update, into space of its own. The old image stays
// untouched, ready for the rollback.
//
// The record can be behind the bootloader: power can go between the two. So
// boot() starts from the slot that is REALLY running, and corrects the record
// (ADR 0021 stage 1d). A record that was wrong about it could otherwise make
// the next update erase the running image.
//
// A failed trial's slot is made unbootable. When no boot record is usable, the
// bootloader tries every slot in turn, a rejected one included.
//
// The image digest comes from the hub's offer; the hub has checked the release's
// signature. The node doesn't: with Secure Boot, the bootloader checks the image's own.
#pragma once

#include <array>
#include <cstdint>

#include "firmware/portable/hal.h"
#include "firmware/portable/types.h"

namespace talos::fw {

enum class OtaState : std::uint8_t {
  kIdle = 0,
  kDownloading = 1,
  kReadyToBoot = 2,
  kPendingVerify = 3,
  kFailed = 4,
  kRolledBack = 5,
  kProving = 6,  // only reported, never stored: on trial, downloading its proof
  // Stored, reported as kRolledBack: going back to the previous image because
  // the approved one keeps crashing (crash_guard.h).
  kFallingBack = 7,
  kRecovery = 8,  // only reported, never stored: in the recovery program, not sensing
};

struct OtaRecord {
  OtaState state = OtaState::kIdle;
  std::uint8_t active_slot = 0;  // slot the bootloader runs when not trialing
  std::uint8_t target_slot = 1;  // slot being written / trialed
  // How often the target image has been handed to the bootloader. (With the
  // next field, the byte that was `reserved` and always 0: same layout.)
  std::uint8_t trial_starts : 4 = 0;
  // The other slot holds an image that was approved, and nothing has touched
  // it since: where a crash loop goes back to.
  std::uint8_t previous_good : 1 = 0;
  // This update is being installed by the recovery program, so the image it
  // replaces isn't one to go back to.
  std::uint8_t from_recovery : 1 = 0;
  std::uint8_t spare : 2 = 0;
  std::uint32_t active_version = 1;
  std::uint32_t target_version = 0;
  std::uint32_t size = 0;
  std::uint32_t received = 0;
  std::array<std::uint8_t, 32> sha256{};
  bool operator==(const OtaRecord&) const = default;
};

struct BootDecision {
  std::uint8_t slot = 0;
  std::uint32_t version = 1;
  bool rolled_back = false;
  bool trial_retry = false;  // the trial image never recorded its start
};

class Ota {
 public:
  // Only what an update needs, so the recovery program can use it without the sensors.
  Ota(IClock& clock, IStore& store, IFlash& flash, IWatchdog* watchdog = nullptr)
      : clock_(clock), store_(store), flash_(flash), watchdog_(watchdog) {}

  // Power can go between recording a trial and telling the bootloader, so one
  // unexplained return to the old image is retried. After this many, the
  // trial failed: it never got as far as recording its own start.
  static constexpr std::uint8_t kMaxTrialStarts = 2;

  // Loads the record and makes it agree with the slot that is running.
  BootDecision boot();
  // Returns false (and changes nothing) if not acceptable right now. On trial
  // only the proof is, whatever the battery: without it the trial is lost.
  bool offer(const OtaOffer& offer, bool power_ok);
  // This approved image keeps crashing: hands the previous one to the
  // bootloader. True: reboot now. False if there is none, or it failed too.
  bool fall_back();
  // Keeps crashing, and there's nothing to go back to: hands the recovery
  // program to the bootloader. True: reboot now. False if there is none.
  bool enter_recovery();
  // A normal start (no crash loop) with a fall-back that never happened: power
  // went before the switch, and took the crash score with it. Forgets it.
  void abandon_fall_back();
  // Running the previous image after fall_back(), until it has settled.
  bool settling() const {
    return rec_.state == OtaState::kFallingBack && flash_.running_slot() == rec_.target_slot;
  }
  // It has. It passed its own trial and proof before, so it needs no other.
  bool settle();
  // Accepts only the next expected offset; resumable after reset.
  bool chunk(const OtaChunk& chunk);
  // Hands the verified image to the bootloader. Call right before rebooting;
  // false: don't reboot, the state says why (kFailed).
  bool activate();
  // The new image proved healthy: make it active. Refused before its proof.
  bool confirm();
  // Download progress is persisted at most every kSaveEveryBytes (NVS wear: a
  // record per 128 B chunk is ~12k writes per 1.5 MB image). A reset resumes
  // from the last saved offset; rewriting the same bytes to NOR flash is harmless.
  static constexpr std::uint32_t kSaveEveryBytes = 4096;
  // A download that made no progress for this long (uptime) is abandoned: the
  // next offer replaces it, even for the same version (red team RT-09).
  static constexpr TimeMs kStallMs = 6u * 60u * 60u * 1000u;
  // The watchdog is fed every this many bytes while hashing the image.
  static constexpr std::uint32_t kFeedEveryBytes = 4096;

  const OtaRecord& record() const { return rec_; }
  bool proving() const { return proof_.size != 0 && !proof_.passed; }
  bool proven() const { return proof_.passed; }
  std::uint32_t proof_received() const { return proof_.received; }
  bool reboot_wanted() const { return rec_.state == OtaState::kReadyToBoot; }
  std::uint32_t running_version() const { return running_version_; }

 private:
  bool save();
  bool verify_digest();
  bool digest_matches(std::uint8_t slot, std::uint32_t size,
                      const std::array<std::uint8_t, 32>& sha256);
  bool proof_offer(const OtaOffer& offer);
  bool proof_chunk(const OtaChunk& chunk);
  void adopt_running(std::uint8_t running);
  BootDecision boot_in_recovery();
  // In recovery, true once it's what the bootloader goes back to. Needed before
  // any erase or write: as soon as an image is whole, the bootloader would
  // start it ahead of recovery after a power cut, without a trial.
  bool safe_to_write();
  bool in_recovery() const { return flash_.running_slot() == IFlash::kRecoverySlot; }
  void trial_failed();
  void finish_fall_back();
  // Erases the blocks `size` bytes need, feeding the watchdog per block.
  bool erase_for(std::uint8_t slot, std::uint32_t size);
  void feed() {
    if (watchdog_) watchdog_->feed();
  }

  IClock& clock_;
  IStore& store_;
  IFlash& flash_;
  IWatchdog* watchdog_ = nullptr;
  OtaRecord rec_;
  std::uint32_t running_version_ = 1;
  std::uint32_t saved_received_ = 0;  // rec_.received as last persisted
  // In RAM only: a reset ends the trial, and the proof with it.
  struct Proof {
    std::uint32_t size = 0;  // 0: none offered yet
    std::uint32_t received = 0;
    std::array<std::uint8_t, 32> sha256{};
    bool passed = false;
  };
  Proof proof_;
  bool anchored_ = false;
  TimeMs last_progress_ms_ = 0;  // uptime of the last offer or chunk
};

}  // namespace talos::fw
