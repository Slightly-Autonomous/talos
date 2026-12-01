// Whether this build can run on a property's stored data (ADR 0021). The
// updater asks the new build before switching to it, and release tests ask
// the previous build about the new one's data: rolling back must work.
#pragma once

#include <cstdint>
#include <string>

#include "core/base/result.h"
#include "server/config.h"

namespace talos::server {

struct DataCheck {
  std::uint64_t journal_seq = 0;
  std::uint32_t config_revision = 0;
};

// Copies the database into a private folder inside `scratch_dir`, starts the
// hub's core on the copy exactly as talos_hub would, then deletes it. The
// live database is never written. A missing database is an error.
Result<DataCheck> check_data(LoadedConfig config, const std::string& scratch_dir);

}  // namespace talos::server
