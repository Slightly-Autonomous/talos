#include "server/data_check.h"

#include <stdlib.h>

#include <filesystem>
#include <memory>
#include <system_error>
#include <utility>

#include "server/hub_service.h"
#include "server/persistence/config_store.h"
#include "server/persistence/firmware_store.h"
#include "server/persistence/snapshot.h"
#include "server/persistence/sqlite_journal.h"

namespace talos::server {
namespace {

// The journal's own time: the result must not depend on when it's checked.
class FixedClock final : public IClock {
 public:
  explicit FixedClock(Timestamp t) : t_(t) {}
  Timestamp now() const override { return t_; }

 private:
  Timestamp t_;
};

struct ScratchDir {
  std::string path;
  ~ScratchDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

}  // namespace

Result<DataCheck> check_data(LoadedConfig config, const std::string& scratch_dir) {
  std::string pattern = scratch_dir + "/talos-check.XXXXXX";
  if (!::mkdtemp(pattern.data())) {
    return Error{"storage_error", "can't create a folder in " + scratch_dir};
  }
  const ScratchDir scratch{pattern};
  const std::string copy = scratch.path + "/journal.db";
  if (Status s = snapshot_database(config.sqlite_path, copy); !s) return s.error();

  auto journal = SqliteJournal::open(copy);
  if (!journal) return journal.error();
  Timestamp head{0};
  const std::uint64_t seq = journal.value()->last_seq();
  if (seq > 0) {
    const auto last = journal.value()->read(seq - 1, 1);
    if (last.empty()) return Error{"corrupt_journal", "the last entry can't be read"};
    head = last.front().received_at;
  }
  auto store = SqliteConfigStore::open(copy);
  if (!store) return store.error();
  auto firmware = SqliteFirmwareStore::open(copy);
  if (!firmware) return firmware.error();

  const FixedClock clock(head);
  const HubService hub(std::move(config), std::move(journal).value(), clock,
                       std::move(store).value(), std::move(firmware).value());
  const auto health = hub.health();
  // clock_untrusted and the like are about the running hub, not its data.
  for (const auto& problem : health.problems()) {
    if (problem == "config_not_applied" || problem == "storage_failing" ||
        problem == "journal_uncertain") {
      return Error{problem, "this build can't use the stored data"};
    }
  }
  return DataCheck{seq, health.config_revision()};
}

}  // namespace talos::server
