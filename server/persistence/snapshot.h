// A consistent copy of the hub's database, taken while the hub runs (ADR 0021).
#pragma once

#include <string>

#include "core/base/result.h"

namespace talos::server {

// Copies the database at `from` into a new file at `to` (mode 0600). Never
// writes to `from`, and refuses an existing `to`. On failure nothing is left.
Status snapshot_database(const std::string& from, const std::string& to);

}  // namespace talos::server
