// BatchJournal: makes one engine mutation atomic (ADR 0021).
//
// An observation and the rule commands it causes are several journal entries.
// Stored one by one, a failure in between left the observation behind: its
// retry was a duplicate, so its rules never ran and the alarm was lost. Inside
// a batch they are all stored, or none are.
//
// The inner batch opens at the first append, so a mutation that writes nothing
// costs nothing. `before_first_append` runs just before it opens: the owner
// snapshots what it must restore if the batch fails. After one failed append
// the batch refuses the rest: SQLite may already have rolled the transaction
// back, and a later append would then be stored on its own.
#pragma once

#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "core/journal/journal.h"

namespace talos {

class BatchJournal final : public IJournal {
 public:
  BatchJournal(IJournal& inner, std::function<void()> before_first_append)
      : inner_(inner), before_first_append_(std::move(before_first_append)) {}

  // Starts a batch. Nothing reaches the inner journal before the first append.
  Status begin() override;
  // Commits what was appended. If an append failed it rolls back instead and
  // returns that append's error. kJournalUncertain means the stored outcome is
  // unknown.
  Status commit() override;
  Status rollback() override;

  Result<JournalEntry> append(Timestamp received_at, DomainEvent event) override;
  std::vector<JournalEntry> read(std::uint64_t after_seq, std::size_t limit) const override {
    return inner_.read(after_seq, limit);
  }
  std::uint64_t last_seq() const override { return inner_.last_seq(); }

 private:
  IJournal& inner_;
  std::function<void()> before_first_append_;
  bool active_ = false;
  bool opened_ = false;  // the inner batch is open
  std::optional<Error> error_;
};

}  // namespace talos
