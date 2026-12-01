#include "server/hub_clock.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace talos::server {
namespace {

constexpr std::int64_t kHour = 3'600'000;

// A machine whose clocks the test moves.
struct Machine {
  std::int64_t wall = 1'800'000'000'000;
  std::int64_t boot = 10'000;
  bool synced = false;
  std::string boot_id = "boot-a";

  ClockSources sources() {
    return {[this] { return wall; }, [this] { return boot; }, [this] { return synced; },
            [this] { return boot_id; }};
  }
  void run(std::int64_t ms) {
    wall += ms;
    boot += ms;
  }
};

class HubClockTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* dir = std::getenv("TEST_TMPDIR");
    path = std::string(dir ? dir : "/tmp") + "/hub_clock_" + std::to_string(::getpid());
    std::filesystem::remove(path);
  }
  Machine m;
  std::string path;
};

TEST_F(HubClockTest, WallClockStepsDoNotMoveItUntilAdopted) {
  HubClock clock(m.sources(), path, Timestamp{0});
  const Timestamp start = clock.now();
  EXPECT_FALSE(clock.trusted());
  m.run(500);
  EXPECT_EQ(clock.now(), start + Millis{500});
  for (std::int64_t step : {5 * kHour, -9 * kHour}) {
    SCOPED_TRACE(step);
    m.synced = false;
    const Timestamp before = clock.now();
    m.wall += step;
    EXPECT_EQ(clock.now(), before);
    EXPECT_FALSE(clock.pending_step());  // not synchronised: not worth following
    m.synced = true;
    EXPECT_FALSE(clock.trusted());  // synchronised, but this clock isn't on it yet
    ASSERT_TRUE(clock.pending_step());
    EXPECT_EQ(*clock.pending_step(), Millis{step});
    EXPECT_EQ(clock.now(), before);
    clock.adopt(*clock.pending_step());
    EXPECT_EQ(clock.now().unix_ms, m.wall);
    EXPECT_TRUE(clock.trusted());
  }
}

TEST_F(HubClockTest, SmallDriftIsNotAStep) {
  m.synced = true;
  HubClock clock(m.sources(), path, Timestamp{0});
  m.wall += HubClock::kStepMs - 1;
  EXPECT_FALSE(clock.pending_step());
  EXPECT_TRUE(clock.trusted());
  m.wall += 1;
  EXPECT_TRUE(clock.pending_step());
}

TEST_F(HubClockTest, ARestartWithoutARebootContinuesTheSameTime) {
  Timestamp last;
  {
    HubClock clock(m.sources(), path, Timestamp{0});
    EXPECT_FALSE(clock.resumed());
    m.run(1'000);
    last = clock.now();
  }
  m.wall += 7 * kHour;  // the wall clock jumped while the hub was down
  m.boot += 250;
  HubClock clock(m.sources(), path, Timestamp{0});
  EXPECT_TRUE(clock.resumed());
  EXPECT_EQ(clock.now(), last + Millis{250});
}

TEST_F(HubClockTest, ARebootStartsOverAndNeverBehindTheJournal) {
  {
    HubClock clock(m.sources(), path, Timestamp{0});
  }
  m.boot_id = "boot-b";
  m.boot = 5'000;
  const Timestamp journal{m.wall + 3 * kHour};
  {
    HubClock clock(m.sources(), path, journal);
    EXPECT_FALSE(clock.resumed());
    EXPECT_EQ(clock.now(), journal);  // the wall clock was behind what is stored
  }
  // A synchronised clock wins over a journal stamped with a wrong future time.
  m.boot_id = "boot-c";
  m.synced = true;
  HubClock clock(m.sources(), path, journal);
  EXPECT_EQ(clock.now().unix_ms, m.wall);
  EXPECT_TRUE(clock.trusted());
}

TEST_F(HubClockTest, DamagedOrUnwritableStateIsANewBoot) {
  std::ofstream(path) << "boot-a not-a-number";
  EXPECT_FALSE(HubClock(m.sources(), path, Timestamp{0}).resumed());
  EXPECT_TRUE(HubClock(m.sources(), path, Timestamp{0}).resumed());  // rewritten
  const std::string missing = path + "_missing/clock";
  {
    HubClock clock(m.sources(), missing, Timestamp{0});
  }
  EXPECT_FALSE(HubClock(m.sources(), missing, Timestamp{0}).resumed());
}

TEST(HubClockSystem, TheRealSourcesWork) {
  const ClockSources s = system_clock_sources();
  EXPECT_GT(s.wall_ms(), 1'700'000'000'000);
  const auto a = s.boot_ms();
  EXPECT_GT(a, 0);
  EXPECT_GE(s.boot_ms(), a);
  (void)s.synced();
#ifdef __linux__
  EXPECT_FALSE(s.boot_id().empty());
#endif
}

}  // namespace
}  // namespace talos::server
