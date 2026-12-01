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
  BootDecision d{rec_.active_slot, rec_.active_version, false};
  switch (rec_.state) {
    case OtaState::kReadyToBoot:
      // Trial boot of the new image; it must confirm before the next reboot.
      rec_.state = OtaState::kPendingVerify;
      save();
      d = {rec_.target_slot, rec_.target_version, false};
      break;
    case OtaState::kPendingVerify:
      // Rebooted without confirming: the trial failed. Stay on the old slot.
      rec_.state = OtaState::kRolledBack;
      save();
      d.rolled_back = true;
      break;
    case OtaState::kDownloading:
      break;  // resume the download on the old image
    default:
      break;
  }
  running_version_ = d.version;
  return d;
}

bool Ota::erase_target(std::uint32_t size) {
  const std::uint32_t block = flash_.block_size();
  if (block == 0) return false;
  const std::uint32_t blocks = (size + block - 1) / block;
  for (std::uint32_t i = 0; i < blocks; ++i) {
    feed();  // a 64 KiB NOR block erase can take seconds at worst
    if (!flash_.erase_block(rec_.target_slot, i)) return false;
  }
  feed();
  return true;
}

bool Ota::offer(const OtaOffer& offer, bool power_ok) {
  if (!power_ok) return false;
  if (rec_.state == OtaState::kReadyToBoot || rec_.state == OtaState::kPendingVerify) {
    return false;  // busy until the trial boot resolves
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
  if (offer.size == 0 || offer.size > flash_.slot_capacity() ||
      offer.version <= rec_.active_version) {
    return false;  // empty, too large, or a downgrade
  }
  rec_.target_slot = static_cast<std::uint8_t>(rec_.active_slot ^ 1u);
  if (!erase_target(offer.size)) return false;
  rec_.state = OtaState::kDownloading;
  rec_.target_version = offer.version;
  rec_.size = offer.size;
  rec_.received = 0;
  rec_.sha256 = offer.sha256;
  last_progress_ms_ = clock_.now_ms();
  return save();
}

bool Ota::verify_digest() {
  Sha256 h;
  std::uint8_t buf[256];
  for (std::uint32_t off = 0; off < rec_.size;) {
    const std::uint32_t n = (rec_.size - off) < sizeof buf ? (rec_.size - off) : sizeof buf;
    if (!flash_.read(rec_.target_slot, off, buf, n)) return false;
    h.update(buf, n);
    off += n;
    if (off % kFeedEveryBytes < n) feed();  // 1 MB of software SHA-256 takes a while
  }
  return h.finish() == rec_.sha256;
}

bool Ota::chunk(const OtaChunk& c) {
  if (rec_.state != OtaState::kDownloading || c.offset != rec_.received || c.length == 0 ||
      c.length > kOtaChunkMax || rec_.received + c.length > rec_.size) {
    return false;
  }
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
  if (rec_.state != OtaState::kPendingVerify) return false;
  // Bootloader first: if it can't be told, stay pending (retried on the next
  // health check) rather than record an image the bootloader will roll back.
  if (!flash_.mark_running_valid()) return false;
  rec_.state = OtaState::kIdle;
  rec_.active_slot = rec_.target_slot;
  rec_.active_version = rec_.target_version;
  return save();
}

}  // namespace talos::fw
