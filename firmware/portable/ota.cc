#include "firmware/portable/ota.h"

#include <cstring>

#include "common/sha256/sha256.h"

namespace talos::fw {

bool Ota::save() {
  if (!store_.put(StoreKey::kOta, reinterpret_cast<const std::uint8_t*>(&rec_), sizeof rec_)) {
    return false;
  }
  saved_received_ = rec_.received;
  return true;
}

BootDecision Ota::boot() {
  OtaRecord stored;
  if (auto n = store_.get(StoreKey::kOta, reinterpret_cast<std::uint8_t*>(&stored), sizeof stored);
      n && *n == sizeof stored) {
    rec_ = stored;
  }
  saved_received_ = rec_.received;
  last_progress_ms_ = clock_.now_ms();
  proof_ = Proof{};
  anchored_ = false;
  if (in_recovery()) return boot_in_recovery();
  const std::uint8_t running = flash_.running_slot();
  const bool on_trial = flash_.running_on_trial();
  BootDecision d;
  switch (rec_.state) {
    case OtaState::kReadyToBoot:
    case OtaState::kPendingVerify:
      if (running == rec_.target_slot && on_trial) {
        // It must confirm before the next reset.
        if (rec_.state != OtaState::kPendingVerify) {
          rec_.state = OtaState::kPendingVerify;
          (void)save();
        }
        break;
      }
      if (running == rec_.target_slot) {
        // The bootloader already has it as approved (power went before
        // confirm() could save), or it was flashed over USB.
        rec_.state = OtaState::kIdle;
        rec_.active_slot = rec_.target_slot;
        rec_.active_version = rec_.target_version;
        rec_.previous_good = !rec_.from_recovery;
        rec_.from_recovery = 0;
        (void)save();
      } else if (running != rec_.active_slot) {
        adopt_running(running);
      } else if (rec_.state == OtaState::kPendingVerify || rec_.trial_starts >= kMaxTrialStarts) {
        trial_failed();
        d.rolled_back = true;
      } else {
        d.trial_retry = rec_.trial_starts > 0;
      }
      // Else the trial never started: still ready, so the runtime activates it again.
      break;
    case OtaState::kFallingBack:
      if (running == rec_.target_slot) {
        if (!on_trial) finish_fall_back();  // approved, but power went before the save
      } else if (running != rec_.active_slot) {
        adopt_running(running);
      }
      // Else it didn't start, or it crashed while settling: fall_back() decides.
      break;
    default:
      if (running != rec_.active_slot) adopt_running(running);
      break;
  }
  // The running image may have been replaced in its own slot (flashed over USB).
  if (rec_.state != OtaState::kPendingVerify && rec_.state != OtaState::kDownloading &&
      rec_.state != OtaState::kFallingBack) {
    const auto built = flash_.image_version(running);
    if (built && *built != 0 && *built != rec_.active_version) {
      rec_.active_version = *built;
      (void)save();
    }
  }
  d.slot = running;
  d.version = running == rec_.target_slot && running != rec_.active_slot ? rec_.target_version
                                                                         : rec_.active_version;
  running_version_ = d.version;
  return d;
}

bool Ota::safe_to_write() {
  if (!in_recovery()) return true;
  if (!anchored_) anchored_ = flash_.anchor_recovery();
  return anchored_;
}

// Neither app is running, so the record's active slot stays as it is: an
// update goes to the other one.
BootDecision Ota::boot_in_recovery() {
  BootDecision d;
  d.slot = IFlash::kRecoverySlot;
  d.version = running_version_ = 0;
  if (rec_.state == OtaState::kPendingVerify ||
      (rec_.state == OtaState::kReadyToBoot && rec_.trial_starts >= kMaxTrialStarts)) {
    trial_failed();
    d.rolled_back = true;
  } else if (rec_.state == OtaState::kFallingBack) {
    rec_.state = OtaState::kIdle;
    (void)save();
  } else if ((rec_.state == OtaState::kDownloading || rec_.state == OtaState::kReadyToBoot) &&
             !rec_.from_recovery) {
    rec_.from_recovery = 1;  // the app had started it
    (void)save();
  }
  return d;
}

// The running slot isn't the one on record (flashed over USB, or the
// bootloader couldn't start the other). Any update in progress may have been
// for this very slot, so it is dropped.
void Ota::adopt_running(std::uint8_t running) {
  rec_ = OtaRecord{};
  rec_.active_slot = running;
  rec_.target_slot = static_cast<std::uint8_t>(running ^ 1u);
  // Unknown: 0, so any offer counts as newer. Refusing them all could strand the node.
  rec_.active_version = flash_.image_version(running).value_or(0);
  (void)save();
}

void Ota::trial_failed() {
  // Erased first: if power goes before the save, the next boot does both again.
  // Best effort: the old image runs either way.
  feed();
  (void)flash_.erase_block(rec_.target_slot, 0);
  feed();
  rec_.state = OtaState::kRolledBack;
  (void)save();
}

bool Ota::fall_back() {
  if (flash_.running_on_trial()) return false;  // its next reset ends it anyway
  if (rec_.state == OtaState::kFallingBack) {
    if (flash_.running_slot() != rec_.active_slot) return false;
  } else {
    if (!rec_.previous_good || rec_.state == OtaState::kDownloading ||
        rec_.state == OtaState::kReadyToBoot) {
      return false;
    }
    rec_.state = OtaState::kFallingBack;
    rec_.target_slot = static_cast<std::uint8_t>(rec_.active_slot ^ 1u);
    rec_.target_version = flash_.image_version(rec_.target_slot).value_or(0);
    rec_.trial_starts = 0;
  }
  if (rec_.trial_starts < kMaxTrialStarts) {
    rec_.trial_starts = (rec_.trial_starts + 1) & 0xF;
    if (!save()) return false;
    feed();
    if (flash_.select_slot(rec_.target_slot)) return true;
  }
  // The previous image doesn't start, or crashes too. Don't go back and forth.
  rec_.state = OtaState::kIdle;
  rec_.previous_good = 0;
  (void)save();
  return false;
}

bool Ota::enter_recovery() {
  if (in_recovery() || flash_.running_on_trial() || rec_.previous_good ||
      rec_.state == OtaState::kFallingBack || rec_.state == OtaState::kReadyToBoot) {
    return false;  // something else comes first
  }
  feed();
  return flash_.select_slot(IFlash::kRecoverySlot);
}

void Ota::abandon_fall_back() {
  if (rec_.state != OtaState::kFallingBack || settling()) return;
  rec_.state = OtaState::kIdle;
  (void)save();  // if it's lost, the next start does this again
}

bool Ota::settle() {
  if (!settling()) return false;
  if (!flash_.mark_running_valid()) return false;
  finish_fall_back();
  return true;
}

void Ota::finish_fall_back() {
  rec_.state = OtaState::kRolledBack;  // what the hub needs to hear
  rec_.active_slot = rec_.target_slot;
  rec_.active_version = rec_.target_version;
  rec_.previous_good = 0;  // the other image is the one that kept crashing
  (void)save();
}

bool Ota::activate() {
  if (rec_.state != OtaState::kReadyToBoot) return false;
  if (!safe_to_write()) return false;  // tried again later
  const OtaRecord before = rec_;
  rec_.trial_starts = (rec_.trial_starts + 1) & 0xF;
  // Recorded first: a trial the record doesn't know about couldn't be confirmed.
  if (!save()) {
    rec_ = before;
    return false;  // still ready: tried again later
  }
  feed();
  if (flash_.select_slot(rec_.target_slot)) return true;
  rec_.state = OtaState::kFailed;
  (void)save();
  return false;
}

bool Ota::erase_for(std::uint8_t slot, std::uint32_t size) {
  const std::uint32_t block = flash_.block_size();
  if (block == 0) return false;
  const std::uint32_t blocks = (size + block - 1) / block;
  for (std::uint32_t i = 0; i < blocks; ++i) {
    feed();  // a 64 KiB NOR block erase can take seconds at worst
    if (!flash_.erase_block(slot, i)) return false;
  }
  feed();
  return true;
}

bool Ota::offer(const OtaOffer& offer, bool power_ok) {
  if (offer.version == kOtaProofVersion) return proof_offer(offer);
  if (!power_ok) return false;
  if (rec_.state == OtaState::kReadyToBoot || rec_.state == OtaState::kPendingVerify ||
      settling()) {
    return false;  // busy until the new or previous image has settled
  }
  if (rec_.state == OtaState::kDownloading) {
    const bool same = offer.version == rec_.target_version && offer.sha256 == rec_.sha256;
    if (same) {
      last_progress_ms_ = clock_.now_ms();
      return true;  // re-offering the same image resumes
    }
    // A newer image, or anything once this one has stalled, replaces the
    // download: a cancelled campaign must not block every later update.
    const bool stalled = clock_.now_ms() - last_progress_ms_ >= kStallMs;
    if (offer.version <= rec_.target_version && !stalled) return false;
  }
  if (offer.size == 0 || offer.size > flash_.slot_capacity()) return false;
  // A downgrade. In recovery any version may be the one that works. (With
  // anti-rollback, the bootloader still refuses one that is too old.)
  if (!in_recovery() && offer.version <= rec_.active_version) return false;
  if (!safe_to_write()) return false;
  // About to erase it, so it's no longer somewhere to go back to. Recorded first.
  if (rec_.previous_good) {
    rec_.previous_good = 0;
    if (!save()) {
      rec_.previous_good = 1;
      return false;
    }
  }
  // The slot that isn't running, whatever the record says. In recovery, not the
  // approved image: it may still start, and a power cut must not cost both.
  const std::uint8_t keep = in_recovery() ? rec_.active_slot & 1u : flash_.running_slot();
  rec_.target_slot = static_cast<std::uint8_t>(keep ^ 1u);
  rec_.from_recovery = in_recovery();
  if (!erase_for(rec_.target_slot, offer.size)) return false;
  rec_.state = OtaState::kDownloading;
  rec_.target_version = offer.version;
  rec_.size = offer.size;
  rec_.received = 0;
  rec_.trial_starts = 0;
  rec_.sha256 = offer.sha256;
  last_progress_ms_ = clock_.now_ms();
  return save();
}

bool Ota::digest_matches(std::uint8_t slot, std::uint32_t size,
                         const std::array<std::uint8_t, 32>& sha256) {
  Sha256 h;
  std::uint8_t buf[256];
  for (std::uint32_t off = 0; off < size;) {
    const std::uint32_t n = (size - off) < sizeof buf ? (size - off) : sizeof buf;
    if (!flash_.read(slot, off, buf, n)) return false;
    h.update(buf, n);
    off += n;
    if (off % kFeedEveryBytes < n) feed();  // 1 MB of software SHA-256 takes a while
  }
  return h.finish() == sha256;
}

bool Ota::verify_digest() {
  if (!digest_matches(rec_.target_slot, rec_.size, rec_.sha256)) return false;
  // Built as a different version than the hub offered: the record would be
  // wrong about what runs. Refused before it ever starts.
  const auto built = flash_.image_version(rec_.target_slot);
  return !built || *built == rec_.target_version;
}

bool Ota::proof_offer(const OtaOffer& offer) {
  if (rec_.state != OtaState::kPendingVerify) return false;
  if (proof_.passed) return true;
  if (proof_.size == offer.size && proof_.sha256 == offer.sha256) return true;  // carry on
  // At least two erase blocks: the proof must cross from one to the next.
  if (offer.size > IFlash::kProofMaxBytes || offer.size <= flash_.block_size()) return false;
  proof_ = Proof{};
  if (!erase_for(IFlash::kProofSlot, offer.size)) return false;
  proof_.size = offer.size;
  proof_.sha256 = offer.sha256;
  return true;
}

bool Ota::proof_chunk(const OtaChunk& c) {
  if (!proving() || c.offset != proof_.received || c.length == 0 || c.length > kOtaChunkMax ||
      c.length > proof_.size - proof_.received) {
    return false;
  }
  if (!flash_.write(IFlash::kProofSlot, c.offset, c.data.data(), c.length)) return false;
  proof_.received += c.length;
  if (proof_.received < proof_.size) return true;
  if (digest_matches(IFlash::kProofSlot, proof_.size, proof_.sha256)) {
    proof_.passed = true;
  } else {
    proof_ = Proof{};  // the hub offers it again, until the trial's deadline
  }
  return proof_.passed;
}

bool Ota::chunk(const OtaChunk& c) {
  if (rec_.state == OtaState::kPendingVerify) return proof_chunk(c);
  if (rec_.state != OtaState::kDownloading || c.offset != rec_.received || c.length == 0 ||
      c.length > kOtaChunkMax || rec_.received + c.length > rec_.size) {
    return false;
  }
  if (!safe_to_write()) return false;  // the app may have started this download
  if (!flash_.write(rec_.target_slot, c.offset, c.data.data(), c.length)) return false;
  rec_.received += c.length;
  last_progress_ms_ = clock_.now_ms();
  if (rec_.received == rec_.size) {
    rec_.state = verify_digest() ? OtaState::kReadyToBoot : OtaState::kFailed;
    return save();
  }
  if (rec_.received - saved_received_ >= kSaveEveryBytes) return save();
  return true;
}

bool Ota::confirm() {
  if (rec_.state != OtaState::kPendingVerify || !proof_.passed) return false;
  // Bootloader first: if it can't be told, stay pending (retried on the next
  // health check) rather than record an image the bootloader will roll back.
  if (!flash_.mark_running_valid()) return false;
  rec_.state = OtaState::kIdle;
  rec_.active_slot = rec_.target_slot;
  rec_.active_version = rec_.target_version;
  rec_.previous_good = !rec_.from_recovery;  // the image this one replaced
  rec_.from_recovery = 0;
  return save();
}

}  // namespace talos::fw
