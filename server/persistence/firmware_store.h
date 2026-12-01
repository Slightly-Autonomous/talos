// Verified firmware releases (manifest + image) in the hub's SQLite file.
//
// Releases are keyed by (board_id, board_revision, version): two boards can
// ship the same build number, and an existing release is never replaced
// (red team #5). An empty board_revision means "any revision of the board".
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/base/result.h"
#include "talos/v1/firmware.pb.h"

struct sqlite3;

namespace talos::server {

struct StoredRelease {
  talos::v1::FirmwareRelease manifest;
  std::string image;
};

// One device's update to one image. Kept for good: the rollout rules need to
// know what each image did on each device, also after the hub restarts.
struct StoredCampaign {
  std::string device_id;
  std::uint32_t version = 0;
  std::string board_id;
  std::string board_revision;  // the release's ("" = any revision)
  std::string image_sha256;    // raw bytes
  std::string state;
  // When the device's soak of this image began; 0 = not yet (not done, or done
  // while the hub's time couldn't be trusted).
  std::int64_t soak_start_ms = 0;
  // Rises with each campaign started; 0 = assign one. A device's highest is current.
  std::int64_t order = 0;
};

// Strict build number: 1-10 ASCII digits, no sign, > 0 and <= UINT32_MAX.
// Never wraps.
Result<std::uint32_t> parse_release_version(const std::string& version);

class SqliteFirmwareStore {
 public:
  static Result<std::unique_ptr<SqliteFirmwareStore>> open(const std::string& path);
  ~SqliteFirmwareStore();
  SqliteFirmwareStore(const SqliteFirmwareStore&) = delete;
  SqliteFirmwareStore& operator=(const SqliteFirmwareStore&) = delete;

  // Fails with `conflict` if a release with the same key already exists.
  Status put(const talos::v1::FirmwareRelease& manifest, const std::string& image);
  // Exact key lookup.
  std::optional<StoredRelease> get(const std::string& board_id, const std::string& board_revision,
                                   std::uint32_t version) const;
  // The release a device on (board, revision) would take at `version`: an
  // exact revision match first, then a revision-agnostic release.
  std::optional<StoredRelease> find_for(const std::string& board_id,
                                        const std::string& board_revision,
                                        std::uint32_t version) const;
  std::vector<talos::v1::FirmwareRelease> list() const;

  // Adds or updates the row for (device, image), and sets `c.order` if it's 0.
  Status save_campaign(StoredCampaign& c);
  // Oldest first. An error, never an empty list, if they can't be read.
  Result<std::vector<StoredCampaign>> campaigns() const;

 private:
  explicit SqliteFirmwareStore(sqlite3* db) : db_(db) {}
  sqlite3* db_;
};

}  // namespace talos::server
