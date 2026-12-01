// The test file an update on trial must download before it becomes permanent
// (ADR 0021 stage 1d). The hub makes it; the node only checks its digest, so the
// node never needs this header.
//
// Nothing is stored: the hub can make the same file again after a restart. It
// depends on the device and the version on trial, so a node whose writes do
// nothing can't pass with what an earlier trial left in flash.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "common/sha256/sha256.h"
#include "firmware/portable/types.h"

namespace talos::fw {

class ProofFile {
 public:
  static constexpr std::uint32_t kSize = 16 * 1024;  // several erase blocks

  ProofFile(std::string_view device_id, std::uint32_t version) {
    std::string seed = "talos-ota-proof-v1:" + std::to_string(version) + ":";
    seed.append(device_id);
    bytes_.reserve(kSize);
    for (std::uint32_t i = 0; bytes_.size() < kSize; ++i) {
      const auto block = talos::sha256(seed + ":" + std::to_string(i));
      bytes_.append(reinterpret_cast<const char*>(block.data()), block.size());
    }
  }

  OtaOffer offer() const {
    OtaOffer o;
    o.version = kOtaProofVersion;
    o.size = kSize;
    o.sha256 = talos::sha256(bytes_);
    return o;
  }

  // The chunk at `offset`; length 0 past the end.
  OtaChunk chunk(std::uint32_t offset) const {
    OtaChunk c;
    c.offset = offset;
    if (offset < kSize) {
      c.length = static_cast<std::uint16_t>(std::min<std::size_t>(kOtaChunkMax, kSize - offset));
      std::copy_n(bytes_.begin() + offset, c.length, c.data.begin());
    }
    return c;
  }

 private:
  std::string bytes_;
};

}  // namespace talos::fw
