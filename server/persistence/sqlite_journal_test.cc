#include "server/persistence/sqlite_journal.h"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>

#include "core/journal/journal_conformance.h"

namespace talos::server {
namespace {

std::string temp_db() {
  static std::atomic<int> n{0};
  const char* dir = std::getenv("TEST_TMPDIR");
  auto path = std::filesystem::path(dir ? dir : "/tmp") /
              ("journal_" + std::to_string(::getpid()) + "_" + std::to_string(n++) + ".db");
  std::filesystem::remove(path);
  return path.string();
}

struct SqliteFactory {
  static std::unique_ptr<IJournal> make() { return SqliteJournal::open(temp_db()).value(); }
  static std::unique_ptr<IJournal> reopen(IJournal& old) {
    return SqliteJournal::open(static_cast<SqliteJournal&>(old).path()).value();
  }
};

void run_sql(const std::string& path, const std::string& sql) {
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK)
      << sqlite3_errmsg(db);
  sqlite3_close(db);
}

// What SQLite does by itself on a full disk: the statement fails and the whole
// transaction is already rolled back.
constexpr const char* kRollbackAtThree =
    "CREATE TRIGGER full BEFORE INSERT ON journal WHEN NEW.journal_seq = 3 "
    "BEGIN SELECT RAISE(ROLLBACK, 'disk full'); END;";

TEST(SqliteJournal, BatchRollsBackOnFull) {
  const std::string path = temp_db();
  const auto events = talos::testing::conformance_events();
  auto j = SqliteJournal::open(path).value();
  ASSERT_TRUE(j->append(Timestamp{1}, events[0]).ok());
  run_sql(path, kRollbackAtThree);

  ASSERT_TRUE(j->begin());
  ASSERT_TRUE(j->append(Timestamp{2}, events[1]).ok());
  EXPECT_FALSE(j->append(Timestamp{3}, events[2]).ok());
  // The transaction is gone: this must not be stored on its own.
  EXPECT_FALSE(j->append(Timestamp{4}, events[3]).ok());
  const Status s = j->commit();
  ASSERT_FALSE(s);
  EXPECT_EQ(s.error().code, "storage_error");
  EXPECT_EQ(j->last_seq(), 1u);
  EXPECT_EQ(read_all(*j).size(), 1u);

  run_sql(path, "DROP TRIGGER full;");
  ASSERT_TRUE(j->begin());
  EXPECT_EQ(j->append(Timestamp{5}, events[1]).value().journal_seq, 2u);
  ASSERT_TRUE(j->commit());
  j.reset();
  EXPECT_EQ(SqliteJournal::open(path).value()->last_seq(), 2u);
}

TEST(SqliteJournal, UncertainCommitFailsClosed) {
  const std::string path = temp_db();
  const auto events = talos::testing::conformance_events();
  auto j = SqliteJournal::open(path).value();
  ASSERT_TRUE(j->append(Timestamp{1}, events[0]).ok());
  run_sql(path, kRollbackAtThree);
  ASSERT_TRUE(j->begin());
  ASSERT_TRUE(j->append(Timestamp{2}, events[1]).ok());
  EXPECT_FALSE(j->append(Timestamp{3}, events[2]).ok());
  // The file no longer holds what this journal believes it holds.
  run_sql(path,
          "INSERT INTO journal SELECT 2, received_at_ms, clock_regressed, kind, entry "
          "FROM journal WHERE journal_seq = 1;");
  EXPECT_EQ(j->commit().error().code, kJournalUncertain);
}

TEST(SqliteJournal, AnUncommittedBatchIsGoneAfterReopen) {
  const std::string path = temp_db();
  const auto events = talos::testing::conformance_events();
  auto j = SqliteJournal::open(path).value();
  ASSERT_TRUE(j->append(Timestamp{1}, events[0]).ok());
  ASSERT_TRUE(j->begin());
  ASSERT_TRUE(j->append(Timestamp{2}, events[1]).ok());
  j.reset();  // the process died before the commit
  EXPECT_EQ(SqliteJournal::open(path).value()->last_seq(), 1u);
}

TEST(SqliteJournal, RefusesCorruptRows) {
  const std::string path = temp_db();
  {
    auto j = SqliteJournal::open(path).value();
    (void)j->append(Timestamp{1}, talos::testing::conformance_events()[0]);
  }
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "UPDATE journal SET entry = x'ffff00';", nullptr, nullptr, nullptr),
            SQLITE_OK);
  sqlite3_close(db);
  auto reopened = SqliteJournal::open(path);
  ASSERT_FALSE(reopened.ok());
  EXPECT_EQ(reopened.error().code, "corrupt_journal");
}

TEST(SqliteJournal, RefusesSequenceGaps) {
  const std::string path = temp_db();
  {
    auto j = SqliteJournal::open(path).value();
    for (int i = 0; i < 3; ++i)
      (void)j->append(Timestamp{i}, talos::testing::conformance_events()[0]);
  }
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
  ASSERT_EQ(
      sqlite3_exec(db, "DELETE FROM journal WHERE journal_seq = 2;", nullptr, nullptr, nullptr),
      SQLITE_OK);
  sqlite3_close(db);
  EXPECT_EQ(SqliteJournal::open(path).error().code, "corrupt_journal");
}

TEST(SqliteJournal, RefusesNewerSchema) {
  const std::string path = temp_db();
  {
    (void)SqliteJournal::open(path).value();
  }
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
  ASSERT_EQ(sqlite3_exec(db, "PRAGMA user_version=99;", nullptr, nullptr, nullptr), SQLITE_OK);
  sqlite3_close(db);
  EXPECT_EQ(SqliteJournal::open(path).error().code, "schema_too_new");
}

}  // namespace
}  // namespace talos::server

namespace talos::testing {
INSTANTIATE_TYPED_TEST_SUITE_P(Sqlite, JournalConformance, talos::server::SqliteFactory);
}  // namespace talos::testing
