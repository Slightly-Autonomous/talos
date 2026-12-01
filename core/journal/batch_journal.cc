#include "core/journal/batch_journal.h"

namespace talos {

Status BatchJournal::begin() {
  if (active_) return Error{"batch_open", "a batch is already open"};
  active_ = true;
  opened_ = false;
  error_.reset();
  return Status::Ok();
}

Result<JournalEntry> BatchJournal::append(Timestamp received_at, DomainEvent event) {
  if (!active_) return Error{"no_batch", "append outside a batch"};
  if (error_) return *error_;
  if (!opened_) {
    before_first_append_();
    if (Status s = inner_.begin(); !s) {
      error_ = s.error();
      return *error_;
    }
    opened_ = true;
  }
  auto entry = inner_.append(received_at, std::move(event));
  if (!entry) error_ = entry.error();
  return entry;
}

Status BatchJournal::commit() {
  if (!active_) return Error{"no_batch", "commit outside a batch"};
  if (error_) {
    const Error cause = *error_;
    Status undone = rollback();
    return undone ? Status(cause) : undone;
  }
  active_ = false;
  if (!opened_) return Status::Ok();
  opened_ = false;
  return inner_.commit();
}

Status BatchJournal::rollback() {
  if (!active_) return Error{"no_batch", "rollback outside a batch"};
  const bool opened = std::exchange(opened_, false);
  active_ = false;
  error_.reset();
  return opened ? inner_.rollback() : Status::Ok();
}

}  // namespace talos
