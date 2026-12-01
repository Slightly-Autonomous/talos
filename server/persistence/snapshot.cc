#include "server/persistence/snapshot.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace talos::server {

Status snapshot_database(const std::string& from, const std::string& to) {
  // Created here so it's never readable by others, not even briefly. SQLite
  // accepts an existing file for VACUUM INTO only while it is empty.
  const int fd = ::open(to.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) return Error{"storage_error", "create " + to + ": " + std::strerror(errno)};
  ::close(fd);

  sqlite3* db = nullptr;
  sqlite3_stmt* s = nullptr;
  Status result = Status::Ok();
  const auto fail = [&](const char* what) {
    result = Error{"storage_error",
                   std::string(what) + ": " + (db ? sqlite3_errmsg(db) : "no database")};
  };
  if (sqlite3_open_v2(from.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    fail("open");
  } else {
    sqlite3_busy_timeout(db, 5000);
    if (sqlite3_prepare_v2(db, "VACUUM INTO ?;", -1, &s, nullptr) != SQLITE_OK ||
        sqlite3_bind_text(s, 1, to.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_step(s) != SQLITE_DONE) {
      fail("copy");
    }
  }
  sqlite3_finalize(s);
  sqlite3_close(db);
  if (result) {
    // VACUUM INTO doesn't sync the copy.
    const int out = ::open(to.c_str(), O_RDONLY | O_CLOEXEC);
    if (out < 0 || ::fsync(out) != 0) {
      result = Error{"storage_error", "sync " + to + ": " + std::strerror(errno)};
    }
    if (out >= 0) ::close(out);
  }
  if (!result) ::unlink(to.c_str());
  return result;
}

}  // namespace talos::server
