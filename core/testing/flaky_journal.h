// A journal whose storage fails on demand (testonly), around any other one.
#pragma once

#include <atomic>
#include <memory>
#include <utility>
#include <vector>

#include "core/journal/journal.h"

namespace talos::testing {

class FlakyJournal final : public IJournal {
 public:
  explicit FlakyJournal(std::unique_ptr<IJournal> inner = std::make_unique<InMemoryJournal>())
      : inner_(std::move(inner)) {}

  Status begin() override { return inner_->begin(); }
  Status commit() override {
    if (uncertain_commit) return Error{kJournalUncertain, "lost the disk"};
    if (fail_commit) {
      if (Status s = inner_->rollback(); !s) return s;
      return Error{"storage_error", "disk full at commit"};
    }
    return inner_->commit();
  }
  Status rollback() override { return inner_->rollback(); }
  Result<JournalEntry> append(Timestamp t, DomainEvent e) override {
    if (fail || (fail_at > 0 && --fail_at == 0)) return Error{"storage_error", "disk full"};
    return inner_->append(t, std::move(e));
  }
  std::vector<JournalEntry> read(std::uint64_t after, std::size_t limit) const override {
    return inner_->read(after, limit);
  }
  std::uint64_t last_seq() const override { return inner_->last_seq(); }

  // Atomic: server tests set them while hub threads append.
  std::atomic<bool> fail{false};
  std::atomic<int> fail_at{0};  // the nth append from now fails (once)
  std::atomic<bool> fail_commit{false};
  std::atomic<bool> uncertain_commit{false};

 private:
  std::unique_ptr<IJournal> inner_;
};

}  // namespace talos::testing
