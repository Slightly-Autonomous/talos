// Updates against a model of the real bootloader (ADR 0021 stage 1d).
#include <gtest/gtest.h>

#include <algorithm>
#include <string_view>
#include <vector>

#include "common/sha256/sha256.h"
#include "firmware/portable/crash_guard.h"
#include "firmware/portable/ota.h"
#include "firmware/portable/ota_proof.h"
#include "firmware/portable/recovery.h"
#include "firmware/sim/boot_model.h"
#include "firmware/sim/virtual_board.h"

namespace talos::fw::sim {
namespace {

using State = BootModel::State;

// --- the bootloader model: what the ESP-IDF v5.5.6 source says -------------------------

struct Boots {
  Boots() {
    model.loadable = [this](std::uint8_t s) { return images[s]; };
  }
  std::array<bool, BootModel::kSlots> images{true, false, false};
  BootModel model;
};

TEST(BootModel, ATrialIsAbortedByAnyResetUnlessItIsMarkedValid) {
  for (const bool approve : {false, true}) {
    SCOPED_TRACE(approve);
    Boots b;
    EXPECT_EQ(b.model.reset(), 0);
    EXPECT_FALSE(b.model.on_trial());  // first start of a flashed board: approved
    EXPECT_FALSE(b.model.select(1));   // nothing there to start
    b.images[1] = true;
    ASSERT_TRUE(b.model.select(1));
    EXPECT_EQ(b.model.running(), 0);  // only a reset switches
    EXPECT_EQ(b.model.reset(), 1);
    EXPECT_TRUE(b.model.on_trial());
    if (approve) {
      EXPECT_TRUE(b.model.mark_valid());
      EXPECT_FALSE(b.model.on_trial());
    }
    EXPECT_EQ(b.model.reset(), approve ? 1 : 0);
    EXPECT_EQ(b.model.reset(), approve ? 1 : 0);
  }
}

TEST(BootModel, AnUnloadableSlotFallsBackToTheOthersAndRecoveryIsTriedLast) {
  Boots b;
  b.images = {true, true, true};
  b.model.reset();
  b.model.select(1);
  b.model.reset();
  b.model.mark_valid();
  b.images[1] = false;
  EXPECT_EQ(b.model.reset(), 0);
  b.images[0] = false;
  EXPECT_EQ(b.model.reset(), 2);
  b.images = {true, false, true};
  b.model.records = {BootModel::Record{1, State::kValid}, BootModel::Record{}};
  EXPECT_EQ(b.model.reset(), 0);
  b.images = {false, true, true};
  EXPECT_EQ(b.model.reset(), 1);
  b.images = {false, false, false};
  EXPECT_EQ(b.model.reset(), std::nullopt);
}

// With no usable record the bootloader starts a slot whatever its record says.
// This is why a failed trial's slot must be made unloadable.
TEST(BootModel, WithNoUsableRecordARejectedImageStartsAgain) {
  for (const bool anti_rollback : {false, true}) {
    SCOPED_TRACE(anti_rollback);
    Boots b;
    b.model.anti_rollback = anti_rollback;
    b.images = {true, true, true};
    b.model.records = {BootModel::Record{1, State::kAborted},
                       BootModel::Record{2, State::kInvalid}};
    EXPECT_EQ(b.model.reset(), 0);
    EXPECT_FALSE(b.model.on_trial());  // and nothing would roll it back
    b.images[0] = false;
    EXPECT_EQ(b.model.reset(), 1);
  }
}

TEST(BootModel, ApprovingAnImageBurnsItsSecureVersionAndLocksOutOlderOnes) {
  Boots b;
  b.model.anti_rollback = true;
  b.images = {true, true, true};
  b.model.secure_version = {1, 2, 1};
  EXPECT_EQ(b.model.reset(), 0);
  EXPECT_EQ(b.model.efuse, 1u);
  ASSERT_TRUE(b.model.select(1));
  EXPECT_EQ(b.model.reset(), 1);
  EXPECT_EQ(b.model.efuse, 1u);  // a trial burns nothing
  ASSERT_TRUE(b.model.mark_valid());
  EXPECT_EQ(b.model.efuse, 2u);
  // Now neither the old image nor an older recovery image can start.
  b.images[1] = false;
  EXPECT_EQ(b.model.reset(), std::nullopt);
  EXPECT_FALSE(b.model.select(2));
}

// Why the recovery image must never claim a higher secure version than the
// apps: if it is ever the first thing started, they are locked out for good.
TEST(BootModel, ARecoveryImageWithAHighSecureVersionCouldLockOutEveryApp) {
  Boots b;
  b.model.anti_rollback = true;
  b.images = {false, false, true};
  b.model.secure_version = {1, 1, 16};
  EXPECT_EQ(b.model.reset(), 2);
  EXPECT_EQ(b.model.efuse, 16u);
  b.images = {true, true, false};
  EXPECT_EQ(b.model.reset(), std::nullopt);
}

// --- the update, on the real firmware code --------------------------------------------

constexpr std::uint8_t kFactoryByte = 0xE9;  // the simulator's factory image (version 1)

constexpr std::uint32_t kImageSize = 1000;

// A node that only starts whole images, as the real bootloader does.
class UpdateNode : public Node {
 public:
  explicit UpdateNode(const BoardSupport& b) : Node(b) { flash.image_size = kImageSize; }
};

// The first byte says which version the image is.
std::vector<std::uint8_t> image(std::uint32_t version) {
  std::vector<std::uint8_t> v(kImageSize);
  for (std::size_t i = 0; i < v.size(); ++i) v[i] = static_cast<std::uint8_t>(i * 7 + version);
  v[0] = static_cast<std::uint8_t>(version);
  return v;
}

OtaOffer offer_for(const std::vector<std::uint8_t>& img, std::uint32_t version) {
  OtaOffer o;
  o.version = version;
  o.size = static_cast<std::uint32_t>(img.size());
  o.sha256 = talos::sha256(std::string_view(reinterpret_cast<const char*>(img.data()), img.size()));
  return o;
}

std::optional<std::uint32_t> version_in(Node& n, std::uint8_t slot) {
  std::uint8_t b = 0;
  if (!n.flash.has_image(slot) || !n.flash.read(slot, 0, &b, 1)) return std::nullopt;
  return b == kFactoryByte ? 1u : b;
}

// The hub's side of one update: offers, sends what the node asks for, and ACKs
// (unless `hub_hears` is false once the trial starts).
void update(Node& n, std::uint32_t version, bool hub_hears = true, int rounds = 120) {
  const auto img = image(version);
  for (int i = 0; i < rounds && !n.power_switch.off(); ++i) {
    const OtaRecord r = n.runtime().ota();
    if (r.state == OtaState::kIdle && r.active_version == version) return;
    if (r.state == OtaState::kDownloading && r.target_version == version) {
      OtaChunk c;
      c.offset = r.received;
      c.length =
          static_cast<std::uint16_t>(std::min<std::size_t>(kOtaChunkMax, img.size() - r.received));
      std::copy_n(img.begin() + r.received, c.length, c.data.begin());
      n.link.downlink.push_back(c);
    } else if (r.state != OtaState::kReadyToBoot && !n.runtime().on_trial()) {
      n.link.downlink.push_back(offer_for(img, version));
    }
    n.run_for(20);
    if (hub_hears || !n.runtime().on_trial()) (void)n.drain_and_ack();
    n.run_for(20);
  }
}

// What must hold after any power cut, once the node has restarted.
void expect_sound(Node& n) {
  const std::uint8_t running = n.flash.running_slot();
  ASSERT_LE(running, 1);
  const auto actual = version_in(n, running);
  ASSERT_TRUE(actual.has_value()) << "running an erased image";
  const OtaRecord& r = n.runtime().ota();
  EXPECT_EQ(n.runtime().running_version(), *actual);
  EXPECT_EQ(running, n.runtime().on_trial() ? r.target_slot : r.active_slot);
  EXPECT_EQ(n.runtime().on_trial(), n.flash.running_on_trial());
}

TEST(OtaBoot, AnUpdateSwitchesSlotsEachTime) {
  UpdateNode n(default_board());
  n.boot();
  for (std::uint32_t v = 2; v <= 5; ++v) {
    update(n, v);
    expect_sound(n);
    EXPECT_EQ(n.runtime().ota().active_version, v);
    EXPECT_EQ(n.flash.running_slot(), (v - 1) % 2);
    n.boot();
    expect_sound(n);
    EXPECT_EQ(n.runtime().running_version(), v);
  }
}

// Cuts the power before every stored change of an update (from v2 to v3, so
// both slots and both boot records have been used), then again before each
// change the restart makes, until a restart finishes uncut. It must always run
// a whole image, know which one, and take the next update.
//
// Every cut is tested. The work is only split: each slice is a test of its own,
// and Bazel runs them in parallel shards (BUILD.bazel). Not TEST_P: Debian's
// GCC 14 crashes on it (ADR 0021).
constexpr std::uint32_t kSlices = 8;

void power_cuts_everywhere(bool hub_hears, std::uint32_t slice, bool anti_rollback) {
  std::uint32_t total = 0;
  bool restart_was_cut = false;
  const auto run = [&](std::optional<std::uint32_t> cut, std::uint32_t restart_cut) {
    UpdateNode n(default_board());
    n.flash.boot.anti_rollback = anti_rollback;
    n.boot();
    update(n, 2);
    ASSERT_EQ(n.runtime().running_version(), 2u);
    const std::uint32_t before = n.power_switch.changes();
    if (cut) n.cut_power_after(*cut);
    update(n, 3, hub_hears);
    if (!hub_hears && !n.power_switch.off()) n.boot();  // the trial ends with a reset
    if (!cut) {
      total = n.power_switch.changes() - before;
      return;
    }
    n.power_switch.restore();
    n.cut_power_after(restart_cut);
    n.boot();
    n.run_for(20);
    restart_was_cut = n.power_switch.off();
    n.power_switch.restore();
    n.boot();
    n.run_for(20);
    expect_sound(n);
    const std::uint32_t now = n.runtime().running_version();
    EXPECT_TRUE(now == 2 || now == 3) << now;
    update(n, 4, true, 200);
    expect_sound(n);
    EXPECT_EQ(n.runtime().ota().active_version, 4u) << "the next update failed";
    EXPECT_EQ(n.flash.boot.efuse, anti_rollback ? 1u : 0u);
  };
  run(std::nullopt, 0);
  ASSERT_GT(total, 15u);
  for (std::uint32_t cut = slice; cut <= total; cut += kSlices) {
    restart_was_cut = true;
    for (std::uint32_t restart_cut = 0; restart_was_cut; ++restart_cut) {
      ASSERT_LT(restart_cut, 100u) << "the restart never stops storing things";
      SCOPED_TRACE(testing::Message()
                   << "cut after " << cut << " of " << total << ", then after " << restart_cut);
      run(cut, restart_cut);
      if (testing::Test::HasFailure()) return;
    }
  }
}

// All of one kind together: shards take tests in turn, so each gets one slow slice.
#define TALOS_GOOD_UPDATE(n)                                                     \
  TEST(OtaBoot, APowerCutAtAnyStepOfAGoodUpdateIsRecovered##n) {                 \
    power_cuts_everywhere(true, n, false);                                       \
  }                                                                              \
  TEST(OtaBoot, APowerCutAtAnyStepOfAGoodUpdateIsRecoveredWithAntiRollback##n) { \
    power_cuts_everywhere(true, n, true);                                        \
  }
#define TALOS_FAILED_TRIAL(n)                                                     \
  TEST(OtaBoot, APowerCutAtAnyStepOfAFailedTrialIsRecovered##n) {                 \
    power_cuts_everywhere(false, n, false);                                       \
  }                                                                               \
  TEST(OtaBoot, APowerCutAtAnyStepOfAFailedTrialIsRecoveredWithAntiRollback##n) { \
    power_cuts_everywhere(false, n, true);                                        \
  }
TALOS_GOOD_UPDATE(0)
TALOS_GOOD_UPDATE(1)
TALOS_GOOD_UPDATE(2)
TALOS_GOOD_UPDATE(3)
TALOS_GOOD_UPDATE(4)
TALOS_GOOD_UPDATE(5)
TALOS_GOOD_UPDATE(6)
TALOS_GOOD_UPDATE(7)
TALOS_FAILED_TRIAL(0)
TALOS_FAILED_TRIAL(1)
TALOS_FAILED_TRIAL(2)
TALOS_FAILED_TRIAL(3)
TALOS_FAILED_TRIAL(4)
TALOS_FAILED_TRIAL(5)
TALOS_FAILED_TRIAL(6)
TALOS_FAILED_TRIAL(7)
#undef TALOS_GOOD_UPDATE
#undef TALOS_FAILED_TRIAL
static_assert(kSlices == 8, "one test of each kind per slice, or cuts are skipped");

// The bootloader approved v3, then the power went before the node recorded it.
// Believing its record, it would report a rollback that never happened, and its
// next update would erase the image it was running.
TEST(OtaBoot, ApprovedButNotRecordedIsNotARollback) {
  UpdateNode n(default_board());
  n.boot();
  update(n, 2);
  update(n, 3, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  ASSERT_TRUE(n.flash.boot.mark_valid());
  n.boot();
  expect_sound(n);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kIdle);
  EXPECT_EQ(n.runtime().running_version(), 3u);
  update(n, 4);
  EXPECT_EQ(n.runtime().running_version(), 4u);
}

// An image that crashes before any of our code runs never records its trial, so
// to the old image it looks as if the trial hadn't started. It's tried again,
// but not for ever.
TEST(OtaBoot, AnImageThatDiesBeforeItsFirstLineIsGivenUpOn) {
  UpdateNode n(default_board());
  n.boot();
  update(n, 2);
  n.flash.dies_at_start = 0;  // v3 goes to slot 0
  const auto img = image(3);
  n.link.downlink.push_back(offer_for(img, 3));
  n.run_for(5);
  while (n.runtime().ota().state == OtaState::kDownloading) {
    OtaChunk c;
    c.offset = n.runtime().ota().received;
    c.length =
        static_cast<std::uint16_t>(std::min<std::size_t>(kOtaChunkMax, img.size() - c.offset));
    std::copy_n(img.begin() + c.offset, c.length, c.data.begin());
    n.link.downlink.push_back(c);
    n.run_for(5);
  }
  n.run_for(2 * NodeRuntime::kTrialRetryMs);
  EXPECT_EQ(n.flash.early_deaths, Ota::kMaxTrialStarts);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kRolledBack);
  EXPECT_EQ(n.runtime().running_version(), 2u);
  EXPECT_FALSE(n.flash.has_image(0));  // can't start by accident later
  expect_sound(n);
  n.flash.dies_at_start.reset();
  update(n, 4);
  EXPECT_EQ(n.runtime().running_version(), 4u);
}

TEST(OtaBoot, TheRunningSlotWinsOverTheRecord) {
  UpdateNode n(default_board());
  n.boot();
  update(n, 2);
  ASSERT_EQ(n.flash.running_slot(), 1);
  // v2 no longer loads (say, its flash failed): the bootloader starts v1,
  // while an update meant for v1's slot is half downloaded.
  n.link.downlink.push_back(offer_for(image(3), 3));
  n.run_for(5);
  ASSERT_EQ(n.runtime().ota().state, OtaState::kDownloading);
  ASSERT_EQ(n.runtime().ota().target_slot, 0);
  n.flash.versions[0] = 1;
  n.flash.boot.loadable = [](std::uint8_t slot) { return slot == 0; };
  n.boot();
  EXPECT_EQ(n.flash.running_slot(), 0);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kIdle);  // dropped: it targeted this slot
  EXPECT_EQ(n.runtime().ota().active_slot, 0);
  EXPECT_EQ(n.runtime().running_version(), 1u);
  n.link.downlink.push_back(offer_for(image(3), 3));
  n.run_for(5);
  EXPECT_EQ(n.runtime().ota().target_slot, 1);
}

TEST(OtaBoot, AnImageBuiltAsAnotherVersionNeverStarts) {
  UpdateNode n(default_board());
  n.boot();
  n.flash.versions[1] = 7;  // built as 7, offered as 2
  update(n, 2, true, 12);
  EXPECT_EQ(n.reboots(), 0u);
  EXPECT_NE(n.runtime().ota().state, OtaState::kPendingVerify);
  EXPECT_EQ(n.flash.running_slot(), 0);
}

TEST(OtaBoot, ATrialStaysAwakeAndGoesBackAtItsDeadline) {
  UpdateNode n(tl_sn_002_board());
  n.power.source_ = PowerSource::kBatteryOnly;
  n.boot();
  update(n, 2, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  n.link.connected = false;
  const auto reboots = n.reboots();
  n.run_for(NodeRuntime::kTrialMs - 10'000);
  EXPECT_EQ(n.reboots(), reboots);
  EXPECT_TRUE(n.runtime().on_trial());
  n.run_for(20'000);
  EXPECT_EQ(n.reboots(), reboots + 1);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kRolledBack);
  EXPECT_EQ(n.runtime().running_version(), 1u);
  EXPECT_FALSE(n.flash.has_image(1));
}

// Waking from deep sleep is a reset, so it would end a trial, or a return to
// the previous image. Nothing else may be what keeps the node awake here, so
// each check follows one that this same idle node does deep sleep.
TEST(OtaBoot, AnUnapprovedImageNeverDeepSleeps) {
  const auto run_acked = [](Node& n, TimeMs ms) {
    for (TimeMs t = 0; t < ms; t += 1'000) {
      n.run_for(1'000);
      (void)n.drain_and_ack();
    }
    n.run_for(10);
  };
  const auto deep_sleeps = [&](Node& n, TimeMs ms) {
    for (TimeMs t = 0; t < ms; t += 500) {
      n.run_for(500);
      (void)n.drain_and_ack();
      n.run_for(5);
      if (n.runtime().sleep_plan(false).kind == SleepPlan::Kind::kDeep) return true;
    }
    return false;
  };
  const TimeMs warm = PirDriver::kPir223d.warm_min_ms + PirDriver::kPir223d.quiet_ms + 1'000;
  UpdateNode n(tl_sn_002_board());
  n.sn002().usb = false;
  n.adc.mv = 3'000;
  n.hall(0).set_field(30'000, 0, 0);  // door closed
  n.boot();
  run_acked(n, warm);
  ASSERT_TRUE(deep_sleeps(n, 10'000));

  n.serve_proof = false;
  update(n, 2, true, 40);
  ASSERT_TRUE(n.runtime().on_trial());
  run_acked(n, warm);
  EXPECT_FALSE(deep_sleeps(n, 60'000));
  ASSERT_TRUE(n.runtime().on_trial());
  n.serve_proof = true;
  run_acked(n, 120'000);
  ASSERT_EQ(n.runtime().ota().active_version, 2u);
  ASSERT_TRUE(deep_sleeps(n, 60'000));

  // Going back, on a board with no motion sensor: warming one up would keep it
  // awake for all of the settling time anyway.
  BoardSupport board = default_board();
  board.power_profile = PowerProfile::kDeepSleep;
  UpdateNode m(board);
  m.power.source_ = PowerSource::kBatteryOnly;
  m.boot();
  update(m, 2);
  ASSERT_EQ(m.runtime().ota().active_version, 2u);
  m.boot();
  ASSERT_TRUE(deep_sleeps(m, NodeRuntime::kSettleMs - 5'000));
  Ota ota(m.clock, m.store, m.flash);
  ota.boot();
  ASSERT_TRUE(ota.fall_back());
  m.boot();
  ASSERT_TRUE(m.runtime().unapproved());
  EXPECT_FALSE(deep_sleeps(m, NodeRuntime::kSettleMs - 5'000));
  ASSERT_TRUE(m.runtime().unapproved());
  run_acked(m, 10'000);
  ASSERT_FALSE(m.runtime().unapproved());
  EXPECT_TRUE(deep_sleeps(m, 60'000));
}

// The whole point of stage 1d: a version that works in every other way, but
// couldn't install the next one, must never become permanent.
TEST(OtaBoot, AVersionThatCannotInstallAnotherNeverBecomesPermanent) {
  struct Case {
    const char* what;
    void (*break_it)(Node&);
  };
  for (const Case& c : {Case{"its flash writes do nothing",
                             [](Node& n) { n.flash.proof_writes_do_nothing = true; }},
                        Case{"it never gets the file", [](Node& n) { n.serve_proof = false; }}}) {
    SCOPED_TRACE(c.what);
    UpdateNode n(default_board());
    n.boot();
    update(n, 2);  // leaves an earlier proof's file in flash
    ASSERT_EQ(n.runtime().running_version(), 2u);
    c.break_it(n);
    update(n, 3);
    ASSERT_TRUE(n.runtime().on_trial());  // however often the hub answers
    EXPECT_TRUE(n.runtime().board_ok());
    const auto marks = n.flash.valid_marks;
    for (TimeMs t = 0; t <= NodeRuntime::kTrialMs && n.runtime().on_trial(); t += 1000) {
      n.run_for(1000);
      (void)n.drain_and_ack();
    }
    EXPECT_EQ(n.flash.valid_marks, marks);
    EXPECT_EQ(n.runtime().ota().state, OtaState::kRolledBack);
    EXPECT_EQ(n.runtime().running_version(), 2u);
    n.flash.proof_writes_do_nothing = false;
    n.serve_proof = true;
    update(n, 4);  // the fix
    EXPECT_EQ(n.runtime().ota().active_version, 4u);
  }
}

TEST(OtaBoot, TheProofSurvivesLostReplies) {
  UpdateNode n(default_board());
  n.boot();
  update(n, 2, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  n.serve_proof = false;  // the answer to its first report is lost
  (void)n.drain_and_ack();
  n.run_for(50);
  (void)n.drain_and_ack();
  n.serve_proof = true;
  for (int i = 0; i < 400 && n.runtime().on_trial(); ++i) {
    n.run_for(500);
    n.serve_proof = i % 3 != 0;  // and so is every third one
    (void)n.drain_and_ack();
  }
  EXPECT_EQ(n.runtime().ota().state, OtaState::kIdle);
  EXPECT_EQ(n.runtime().running_version(), 2u);
}

TEST(OtaBoot, TheProofOnlyRunsOnTrialAndNeverTouchesAnAppSlot) {
  UpdateNode n(default_board());
  n.boot();
  const ProofFile proof("sim", 2);
  Ota idle(n.clock, n.store, n.flash);
  idle.boot();
  EXPECT_FALSE(idle.offer(proof.offer(), true));  // not on trial
  EXPECT_EQ(idle.record().state, OtaState::kIdle);

  update(n, 2, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  Ota ota(n.clock, n.store, n.flash);
  ota.boot();
  EXPECT_FALSE(ota.confirm());
  OtaOffer bad = proof.offer();
  bad.size = IFlash::kProofMaxBytes + 1;
  EXPECT_FALSE(ota.offer(bad, true));
  bad.size = n.flash.block_size();  // would not cross an erase block
  EXPECT_FALSE(ota.offer(bad, true));
  EXPECT_FALSE(ota.chunk(proof.chunk(0)));                    // nothing accepted yet
  ASSERT_TRUE(ota.offer(proof.offer(), /*power_ok=*/false));  // a low battery doesn't block it
  EXPECT_FALSE(ota.chunk(proof.chunk(kOtaChunkMax)));         // out of order
  for (std::uint32_t off = 0; off < ProofFile::kSize; off += kOtaChunkMax) {
    EXPECT_FALSE(ota.proven());
    EXPECT_FALSE(ota.confirm());
    ASSERT_TRUE(ota.chunk(proof.chunk(off)));
    ASSERT_TRUE(ota.offer(proof.offer(), true));  // offered again: carries on
  }
  EXPECT_TRUE(ota.proven());
  EXPECT_EQ(version_in(n, 0), 1u);  // the old image is still whole
  EXPECT_EQ(version_in(n, 1), 2u);
  EXPECT_TRUE(ota.confirm());
  // The file is different for each device and version.
  EXPECT_NE(proof.offer().sha256, ProofFile("sim", 3).offer().sha256);
  EXPECT_NE(proof.offer().sha256, ProofFile("other", 2).offer().sha256);
}

// --- crash loops ------------------------------------------------------------------------

constexpr int kCrashesToLoop = CrashGuard::kLimit / CrashGuard::kCrashPoints;

// v2 (slot 1) replaced v1 (slot 0), with nothing downloaded since.
void run_v2(Node& n) {
  n.flash.versions = {1, 2};
  n.boot();
  update(n, 2);
  ASSERT_EQ(n.runtime().running_version(), 2u);
  ASSERT_EQ(n.flash.running_slot(), 1);
}

TEST(CrashLoop, GoesBackToThePreviousVersionAndKeepsIt) {
  UpdateNode n(default_board());
  run_v2(n);
  for (int i = 1; i < kCrashesToLoop; ++i) {
    n.crash();
    n.run_for(5'000);
    (void)n.drain_and_ack();  // it reports fine, then crashes: ACKs don't help it
    ASSERT_EQ(n.flash.running_slot(), 1) << i;
  }
  n.crash();
  EXPECT_EQ(n.flash.running_slot(), 0);
  EXPECT_EQ(n.runtime().running_version(), 1u);
  EXPECT_TRUE(n.runtime().unapproved());
  n.link.connected = false;  // going back must not need the hub
  n.run_for(NodeRuntime::kSettleMs + 1'000);
  EXPECT_FALSE(n.runtime().unapproved());
  EXPECT_FALSE(n.flash.running_on_trial());
  for (int i = 0; i < 2; ++i) {
    n.boot();
    EXPECT_EQ(n.flash.running_slot(), 0);
    expect_sound(n);
  }
  n.link.connected = true;
  n.run_for(60'000);
  const auto events = n.drain_and_ack();
  EXPECT_TRUE(std::any_of(events.begin(), events.end(), [](const DeviceEvent& e) {
    return e.kind == EventKind::kOtaStatus &&
           e.a == static_cast<std::int32_t>(OtaState::kRolledBack) && e.b == 1u;
  }));
  n.flash.versions[1] = 3;  // the fix installs normally
  update(n, 3);
  EXPECT_EQ(n.runtime().ota().active_version, 3u);
  expect_sound(n);
}

TEST(CrashLoop, OnlyCrashesInARowCount) {
  struct Case {
    const char* what;
    void (*between)(Node&);
  };
  const Case cases[] = {
      {"brownouts (tired cells)",
       [](Node& n) {
         n.sleep.info.cause = ResetCause::kBrownout;
         n.boot();
       }},
      {"USB resets",
       [](Node& n) {
         n.sleep.info.cause = ResetCause::kUsb;
         n.boot();
       }},
      {"eight clean sleeps",
       [](Node& n) {
         for (std::uint32_t i = 0; i < CrashGuard::kCrashPoints; ++i) n.wake_from_deep_sleep(0);
       }},
      {"ten good minutes", [](Node& n) { n.run_for(CrashGuard::kGoodAwakeMs + 1'000); }},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.what);
    UpdateNode n(default_board());
    run_v2(n);
    for (int i = 0; i < 3 * kCrashesToLoop; ++i) {
      n.crash();
      ASSERT_EQ(n.flash.running_slot(), 1) << i;
      c.between(n);
      ASSERT_EQ(n.flash.running_slot(), 1) << i;
    }
    EXPECT_FALSE(n.runtime().unapproved());
  }
  // Brownouts and power losses alone never go back, however many.
  for (const ResetCause cause : {ResetCause::kBrownout, ResetCause::kPowerOn}) {
    UpdateNode n(default_board());
    run_v2(n);
    for (int i = 0; i < 50; ++i) {
      n.sleep.info.cause = cause;
      n.boot();
      // Every time: going back and then giving up would end on this slot too.
      ASSERT_EQ(n.flash.running_slot(), 1) << i;
    }
  }
}

TEST(CrashLoop, NeverGoesBackToAnImageItCannotTrust) {
  struct Case {
    const char* what;
    void (*prepare)(Node&);
  };
  const Case cases[] = {
      {"a download has begun over it",
       [](Node& n) {
         n.flash.versions[0] = 3;
         n.link.downlink.push_back(offer_for(image(3), 3));
         n.run_for(5);
         ASSERT_EQ(n.runtime().ota().state, OtaState::kDownloading);
       }},
      {"it failed its trial",
       [](Node& n) {
         n.flash.versions[0] = 3;
         update(n, 3, /*hub_hears=*/false, 20);
         ASSERT_TRUE(n.runtime().on_trial());
         n.boot();
         ASSERT_EQ(n.runtime().ota().state, OtaState::kRolledBack);
       }},
      {"its image can't be loaded",
       [](Node& n) { n.flash.boot.loadable = [](std::uint8_t slot) { return slot == 1; }; }},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.what);
    UpdateNode n(default_board());
    run_v2(n);
    c.prepare(n);
    for (int i = 0; i < 3 * kCrashesToLoop; ++i) {
      n.crash();
      ASSERT_EQ(n.flash.running_slot(), 1) << i;  // it keeps running
    }
    EXPECT_EQ(n.runtime().running_version(), 2u);
    EXPECT_FALSE(n.runtime().unapproved());
    EXPECT_NE(n.runtime().ota().state, OtaState::kFallingBack);
  }
  UpdateNode first(default_board());  // never updated
  first.boot();
  for (int i = 0; i < 3 * kCrashesToLoop; ++i) first.crash();
  EXPECT_EQ(first.flash.running_slot(), 0);
}

// If the previous version crashes too (a hardware fault, say), the node must
// not go back and forth for ever.
TEST(CrashLoop, GivesUpIfThePreviousVersionCrashesToo) {
  UpdateNode n(default_board());
  run_v2(n);
  int switches = 0;
  std::uint8_t slot = 1;
  for (int i = 0; i < 10 * kCrashesToLoop; ++i) {
    n.crash();
    n.run_for(5'000);
    if (n.flash.running_slot() != slot) ++switches;
    slot = n.flash.running_slot();
  }
  // There and back once: its second try starts within the same restart.
  EXPECT_EQ(switches, 2);
  EXPECT_EQ(n.flash.running_slot(), 1);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kIdle);
  n.flash.versions[0] = 3;
  update(n, 3);  // still takes the fix
  EXPECT_EQ(n.runtime().ota().active_version, 3u);
}

// Each failed trial ends with a crash, but not a crash of the image that's left.
TEST(CrashLoop, ATrialsCrashesAreNotBlamedOnTheOldVersion) {
  UpdateNode n(default_board());
  run_v2(n);
  for (int i = 1; i < kCrashesToLoop; ++i) n.crash();  // one short of a loop
  n.flash.versions[0] = 3;
  update(n, 3, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  n.crash();
  EXPECT_EQ(n.flash.running_slot(), 1);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kRolledBack);
  EXPECT_EQ(CrashGuard(n.sleep.crash_memory()).score(), 0u);
}

TEST(CrashLoop, APowerCutAtAnyStepOfGoingBackIsRecovered) {
  std::uint32_t total = 0;
  for (std::optional<std::uint32_t> cut; !cut || *cut <= total; cut = cut ? *cut + 1 : 0) {
    SCOPED_TRACE(testing::Message() << "cut after " << cut.value_or(9999) << " of " << total);
    UpdateNode n(default_board());
    run_v2(n);
    for (int i = 1; i < kCrashesToLoop; ++i) n.crash();
    const auto before = n.power_switch.changes();
    if (cut) n.cut_power_after(*cut);
    n.crash();
    n.run_for(NodeRuntime::kSettleMs + 1'000);
    if (!cut) total = n.power_switch.changes() - before;
    n.power_switch.restore();
    n.boot();  // the power is back: the score is gone
    n.run_for(NodeRuntime::kSettleMs + 1'000);
    n.boot();
    n.run_for(20);
    expect_sound(n);
    const std::uint32_t now = n.runtime().running_version();
    EXPECT_TRUE(now == 1 || now == 2) << now;
    EXPECT_FALSE(n.runtime().unapproved());
    n.flash.versions[n.flash.running_slot() ^ 1] = 5;
    update(n, 5, true, 200);
    EXPECT_EQ(n.runtime().ota().active_version, 5u) << "the next update failed";
    if (testing::Test::HasFailure()) return;
  }
  EXPECT_GT(total, 5u);
}

// Power went after the node recorded that it would go back, but before it did.
// Unresolved, that record would refuse every later update, for good.
TEST(CrashLoop, AFallBackThatNeverHappenedDoesNotBlockUpdates) {
  for (const bool runtime_clears_it : {true, false}) {
    SCOPED_TRACE(runtime_clears_it);
    UpdateNode n(default_board());
    run_v2(n);
    Ota ota(n.clock, n.store, n.flash);
    ota.boot();
    n.cut_power_after(1);  // the record is saved, the switch isn't
    EXPECT_FALSE(ota.fall_back());
    n.power_switch.restore();
    if (runtime_clears_it) {
      n.boot();
      EXPECT_EQ(n.runtime().ota().state, OtaState::kIdle);
      EXPECT_EQ(n.flash.running_slot(), 1);
    } else {  // the updater alone takes the next offer, whatever the record says
      n.flash.boot.reset();
      Ota again(n.clock, n.store, n.flash);
      again.boot();
      ASSERT_EQ(again.record().state, OtaState::kFallingBack);
      EXPECT_TRUE(again.offer(offer_for(image(3), 3), true));
    }
  }
}

TEST(CrashLoop, TheScoreIgnoresGarbageAndMissingMemory) {
  std::array<std::uint8_t, ISleep::kCrashBytes> memory;
  memory.fill(0xA5);  // as after a power loss
  CrashGuard guard(memory.data());
  EXPECT_FALSE(guard.crash_loop());
  for (int i = 0; i < kCrashesToLoop; ++i) guard.on_start(ResetCause::kCrash);
  EXPECT_TRUE(guard.crash_loop());
  EXPECT_TRUE(CrashGuard(memory.data()).crash_loop());  // the next start sees it
  memory[5] ^= 1;
  EXPECT_FALSE(CrashGuard(memory.data()).crash_loop());
  CrashGuard none(nullptr);
  for (int i = 0; i < 50; ++i) none.on_start(ResetCause::kCrash);
  EXPECT_FALSE(none.crash_loop());
}

// --- the recovery program ---------------------------------------------------------------

// The hub's side while the node is in recovery. Returns what it reported. Like
// the hub, it stops offering an image once the node says it didn't work.
std::vector<DeviceEvent> serve_recovery(Node& n, std::uint32_t version, TimeMs ms,
                                        bool offer = true) {
  const auto img = image(version);
  std::vector<DeviceEvent> seen;
  bool sent = false;
  for (TimeMs t = 0; t < ms && n.in_recovery() && !n.power_switch.off(); t += 500) {
    for (const auto& e : n.drain_and_ack()) {
      seen.push_back(e);
      if (e.kind != EventKind::kOtaStatus) continue;
      if (e.a == static_cast<std::int32_t>(OtaState::kRecovery) && sent && e.b != 0) return seen;
      if (e.a == static_cast<std::int32_t>(OtaState::kRecovery) && offer) {
        n.link.downlink.push_back(offer_for(img, version));
      } else if (e.a == static_cast<std::int32_t>(OtaState::kDownloading)) {
        sent = true;
        for (std::uint32_t off = e.b; off < img.size() && off < e.b + 2 * kOtaChunkMax;
             off += kOtaChunkMax) {
          OtaChunk c;
          c.offset = off;
          c.length =
              static_cast<std::uint16_t>(std::min<std::size_t>(kOtaChunkMax, img.size() - off));
          std::copy_n(img.begin() + off, c.length, c.data.begin());
          n.link.downlink.push_back(c);
        }
      }
    }
    n.run_for(500);
  }
  return seen;
}

// The hub's side whatever runs: until `version` is approved, or time is up.
void install(Node& n, std::uint32_t version, TimeMs ms = 3 * Recovery::kMaxWaitMs) {
  const TimeMs end = n.clock.now_ms() + ms;
  while (n.clock.now_ms() < end && !n.power_switch.off()) {
    if (n.in_recovery()) {
      (void)serve_recovery(n, version, end - n.clock.now_ms());
    } else {
      update(n, version);
      if (n.in_recovery()) continue;
      if (n.runtime().ota().active_version == version && !n.runtime().on_trial()) return;
    }
  }
}

// `update()` and friends must not be asked about the runtime in recovery, so
// the ways in are explicit.
enum class WayIn { kNothingLoads, kCrashLoop };

void enter_recovery(Node& n, WayIn way) {
  n.flash.recovery_installed = true;
  n.boot();
  if (way == WayIn::kNothingLoads) {
    update(n, 2);
    ASSERT_EQ(n.flash.running_slot(), 1);
    // Both images are damaged; a new download makes a slot loadable again.
    n.flash.damaged = {true, true};
    n.boot();
  } else {
    for (int i = 0; i < kCrashesToLoop; ++i) n.crash();  // never updated: nothing to go back to
  }
  ASSERT_TRUE(n.in_recovery());
}

TEST(RecoveryProgram, ACrashLoopWithNothingToGoBackToStartsIt) {
  UpdateNode n(default_board());
  enter_recovery(n, WayIn::kCrashLoop);
  const auto seen = serve_recovery(n, 0, 60'000, /*offer=*/false);
  ASSERT_FALSE(seen.empty());
  EXPECT_EQ(seen.front().a, static_cast<std::int32_t>(OtaState::kRecovery));
  // With a previous version, that comes first; recovery is next.
  UpdateNode m(default_board());
  m.flash.recovery_installed = true;
  run_v2(m);
  for (int i = 0; i < kCrashesToLoop; ++i) m.crash();
  ASSERT_FALSE(m.in_recovery());
  EXPECT_EQ(m.flash.running_slot(), 0);
  for (int i = 0; i < 4 * kCrashesToLoop && !m.in_recovery(); ++i) m.crash();
  EXPECT_TRUE(m.in_recovery());
}

TEST(RecoveryProgram, AnUpdateThatIsReadyIsTriedFirst) {
  UpdateNode n(default_board());
  n.flash.recovery_installed = true;
  n.boot();
  for (int i = 1; i < kCrashesToLoop; ++i) n.crash();
  Ota ota(n.clock, n.store, n.flash);
  ota.boot();
  const auto img = image(2);
  ASSERT_TRUE(ota.offer(offer_for(img, 2), true));
  for (std::uint32_t off = 0; off < img.size(); off += kOtaChunkMax) {
    OtaChunk c;
    c.offset = off;
    c.length = static_cast<std::uint16_t>(std::min<std::size_t>(kOtaChunkMax, img.size() - off));
    std::copy_n(img.begin() + off, c.length, c.data.begin());
    ASSERT_TRUE(ota.chunk(c));
  }
  ASSERT_TRUE(ota.reboot_wanted());
  n.crash();
  ASSERT_FALSE(n.in_recovery());
  EXPECT_TRUE(n.runtime().on_trial());
  install(n, 2);
  EXPECT_EQ(n.runtime().ota().active_version, 2u);
  EXPECT_EQ(CrashGuard(n.sleep.crash_memory()).score(), 0u);  // a clean start for v2
}

TEST(RecoveryProgram, InstallsAFixWhateverItsVersion) {
  for (const WayIn way : {WayIn::kNothingLoads, WayIn::kCrashLoop}) {
    for (const std::uint32_t version : {9u, 1u}) {  // newer, and an older one known to work
      SCOPED_TRACE(testing::Message() << static_cast<int>(way) << " v" << version);
      UpdateNode n(default_board());
      enter_recovery(n, way);
      install(n, version);
      ASSERT_FALSE(n.in_recovery());
      EXPECT_EQ(n.runtime().ota().active_version, version);
      expect_sound(n);
      EXPECT_FALSE(n.runtime().ota().previous_good);  // the one it replaced is no refuge
      n.boot();
      ASSERT_FALSE(n.in_recovery());
      expect_sound(n);
      update(n, 10);
      EXPECT_EQ(n.runtime().ota().active_version, 10u);
      EXPECT_TRUE(n.runtime().ota().previous_good);
    }
  }
}

// The fix fails too: it dies before its first line, or never passes its
// proof. The node must come back to recovery, not be left restarting it.
TEST(RecoveryProgram, AFailedFixComesBackToRecovery) {
  for (const WayIn way : {WayIn::kNothingLoads, WayIn::kCrashLoop}) {
    for (const bool dies : {true, false}) {
      for (const bool anti_rollback : {false, true}) {
        SCOPED_TRACE(testing::Message() << static_cast<int>(way) << " dies=" << dies
                                        << " anti_rollback=" << anti_rollback);
        UpdateNode n(default_board());
        n.flash.boot.anti_rollback = anti_rollback;
        enter_recovery(n, way);
        const std::uint8_t target = n.recovery().ota().active_slot ^ 1;
        if (dies) n.flash.dies_at_start = target;
        n.serve_proof = false;
        bool failed = false;
        for (int round = 0; round < 8 && !failed; ++round) {
          (void)serve_recovery(n, 5, Recovery::kMaxWaitMs);
          if (!n.in_recovery()) n.run_for(NodeRuntime::kTrialMs + 1'000);
          ASSERT_FALSE(n.flash.stuck_restarting) << "restarting the failed image for ever";
          failed = n.in_recovery() && n.recovery().ota().state == OtaState::kRolledBack;
        }
        ASSERT_TRUE(failed);
        EXPECT_FALSE(n.flash.has_image(target));
        EXPECT_EQ(n.flash.boot.efuse, anti_rollback ? 1u : 0u);
        for (int i = 0; i < 3; ++i) {
          n.boot();
          ASSERT_TRUE(n.in_recovery());
        }
        // It says so, so the hub doesn't offer the same image for ever.
        n.link.uplink.clear();
        const auto seen = serve_recovery(n, 0, Recovery::kMaxWaitMs, /*offer=*/false);
        ASSERT_FALSE(seen.empty());
        EXPECT_EQ(seen.back().b, static_cast<std::uint32_t>(Recovery::LastUpdate::kTrialFailed));
        n.flash.dies_at_start.reset();
        n.serve_proof = true;
        install(n, 6);
        ASSERT_FALSE(n.in_recovery());
        EXPECT_EQ(n.runtime().ota().active_version, 6u);
      }
    }
  }
}

void recovery_power_cuts(WayIn way, bool fix_works, std::uint32_t slice, bool anti_rollback) {
  std::uint32_t total = 0;
  bool restart_was_cut = false;
  const auto run = [&](std::optional<std::uint32_t> cut, std::uint32_t restart_cut) {
    UpdateNode n(default_board());
    n.flash.boot.anti_rollback = anti_rollback;
    enter_recovery(n, way);
    if (!fix_works) n.flash.dies_at_start = n.recovery().ota().active_slot ^ 1;
    const auto before = n.power_switch.changes();
    if (cut) n.cut_power_after(*cut);
    if (fix_works) {
      install(n, 5);
    } else {
      (void)serve_recovery(n, 5, Recovery::kMaxWaitMs, true);
    }
    if (!cut) {
      total = n.power_switch.changes() - before;
      return;
    }
    n.power_switch.restore();
    n.cut_power_after(restart_cut);
    n.boot();
    n.run_for(20);
    restart_was_cut = n.power_switch.off();
    n.power_switch.restore();
    n.boot();
    ASSERT_TRUE(n.flash.boot.running().has_value()) << "nothing starts";
    ASSERT_FALSE(n.flash.stuck_restarting) << "restarting the failed image for ever";
    n.run_for(20);
    n.flash.dies_at_start.reset();
    install(n, 6);
    ASSERT_FALSE(n.in_recovery()) << "the next fix failed";
    EXPECT_EQ(n.runtime().ota().active_version, 6u) << "the next fix failed";
    expect_sound(n);
    EXPECT_EQ(n.flash.boot.efuse, anti_rollback ? 1u : 0u);
  };
  run(std::nullopt, 0);
  ASSERT_GT(total, 10u);
  for (std::uint32_t cut = slice; cut <= total; cut += kSlices) {
    restart_was_cut = true;
    for (std::uint32_t restart_cut = 0; restart_was_cut; ++restart_cut) {
      SCOPED_TRACE(testing::Message()
                   << "cut after " << cut << " of " << total << ", then after " << restart_cut);
      ASSERT_LT(restart_cut, 100u);
      run(cut, restart_cut);
      if (testing::Test::HasFailure()) return;
    }
  }
}

// Every cut, in slices, as above.
#define TALOS_INSTALL_NOTHING(n)                                                         \
  TEST(RecoveryProgram, PowerCutsWhileInstallingAfterNothingLoaded##n) {                 \
    recovery_power_cuts(WayIn::kNothingLoads, true, n, false);                           \
  }                                                                                      \
  TEST(RecoveryProgram, PowerCutsWhileInstallingAfterNothingLoadedWithAntiRollback##n) { \
    recovery_power_cuts(WayIn::kNothingLoads, true, n, true);                            \
  }
#define TALOS_INSTALL_CRASHES(n)                                                      \
  TEST(RecoveryProgram, PowerCutsWhileInstallingAfterACrashLoop##n) {                 \
    recovery_power_cuts(WayIn::kCrashLoop, true, n, false);                           \
  }                                                                                   \
  TEST(RecoveryProgram, PowerCutsWhileInstallingAfterACrashLoopWithAntiRollback##n) { \
    recovery_power_cuts(WayIn::kCrashLoop, true, n, true);                            \
  }
#define TALOS_FAIL_NOTHING(n)                                                           \
  TEST(RecoveryProgram, PowerCutsWhileAFixFailsAfterNothingLoaded##n) {                 \
    recovery_power_cuts(WayIn::kNothingLoads, false, n, false);                         \
  }                                                                                     \
  TEST(RecoveryProgram, PowerCutsWhileAFixFailsAfterNothingLoadedWithAntiRollback##n) { \
    recovery_power_cuts(WayIn::kNothingLoads, false, n, true);                          \
  }
#define TALOS_FAIL_CRASHES(n)                                                        \
  TEST(RecoveryProgram, PowerCutsWhileAFixFailsAfterACrashLoop##n) {                 \
    recovery_power_cuts(WayIn::kCrashLoop, false, n, false);                         \
  }                                                                                  \
  TEST(RecoveryProgram, PowerCutsWhileAFixFailsAfterACrashLoopWithAntiRollback##n) { \
    recovery_power_cuts(WayIn::kCrashLoop, false, n, true);                          \
  }
TALOS_INSTALL_NOTHING(0)
TALOS_INSTALL_NOTHING(1)
TALOS_INSTALL_NOTHING(2)
TALOS_INSTALL_NOTHING(3)
TALOS_INSTALL_NOTHING(4)
TALOS_INSTALL_NOTHING(5)
TALOS_INSTALL_NOTHING(6)
TALOS_INSTALL_NOTHING(7)
TALOS_INSTALL_CRASHES(0)
TALOS_INSTALL_CRASHES(1)
TALOS_INSTALL_CRASHES(2)
TALOS_INSTALL_CRASHES(3)
TALOS_INSTALL_CRASHES(4)
TALOS_INSTALL_CRASHES(5)
TALOS_INSTALL_CRASHES(6)
TALOS_INSTALL_CRASHES(7)
TALOS_FAIL_NOTHING(0)
TALOS_FAIL_NOTHING(1)
TALOS_FAIL_NOTHING(2)
TALOS_FAIL_NOTHING(3)
TALOS_FAIL_NOTHING(4)
TALOS_FAIL_NOTHING(5)
TALOS_FAIL_NOTHING(6)
TALOS_FAIL_NOTHING(7)
TALOS_FAIL_CRASHES(0)
TALOS_FAIL_CRASHES(1)
TALOS_FAIL_CRASHES(2)
TALOS_FAIL_CRASHES(3)
TALOS_FAIL_CRASHES(4)
TALOS_FAIL_CRASHES(5)
TALOS_FAIL_CRASHES(6)
TALOS_FAIL_CRASHES(7)
#undef TALOS_INSTALL_NOTHING
#undef TALOS_INSTALL_CRASHES
#undef TALOS_FAIL_NOTHING
#undef TALOS_FAIL_CRASHES

// The app had downloaded most of an update when neither image could start any
// more. Recovery finishes the download, and the power goes before it hands
// the image over. The bootloader must start recovery, not that image.
TEST(RecoveryProgram, AnImageItFinishedNeverStartsWithoutATrial) {
  UpdateNode n(default_board());
  n.flash.recovery_installed = true;
  n.boot();
  update(n, 2);
  const auto img = image(3);
  const auto send = [&](Ota& ota, std::uint32_t to) {
    while (ota.record().received < to) {
      OtaChunk c;
      c.offset = ota.record().received;
      c.length =
          static_cast<std::uint16_t>(std::min<std::size_t>(kOtaChunkMax, img.size() - c.offset));
      std::copy_n(img.begin() + c.offset, c.length, c.data.begin());
      ASSERT_TRUE(ota.chunk(c));
    }
  };
  Ota app(n.clock, n.store, n.flash);
  app.boot();
  ASSERT_TRUE(app.offer(offer_for(img, 3), true));
  n.flash.damaged[1] = true;
  n.boot();
  ASSERT_TRUE(n.in_recovery());
  Ota recovery(n.clock, n.store, n.flash);
  recovery.boot();
  ASSERT_EQ(recovery.record().state, OtaState::kDownloading);
  send(recovery, kImageSize);
  ASSERT_TRUE(n.flash.has_image(0));  // whole, but not handed over
  ASSERT_TRUE(recovery.reboot_wanted());
  n.flash.dies_at_start = 0;
  n.boot();
  EXPECT_FALSE(n.flash.stuck_restarting);
  ASSERT_TRUE(n.in_recovery());
  EXPECT_EQ(n.flash.early_deaths, 0u);
}

TEST(RecoveryProgram, NothingCanEraseOrOverwriteIt) {
  UpdateNode n(default_board());
  n.flash.recovery_installed = true;
  n.boot();
  const std::uint8_t byte = 0;
  EXPECT_FALSE(n.flash.erase(IFlash::kRecoverySlot));
  EXPECT_FALSE(n.flash.erase_block(IFlash::kRecoverySlot, 0));
  EXPECT_FALSE(n.flash.write(IFlash::kRecoverySlot, 0, &byte, 1));
  EXPECT_FALSE(n.flash.anchor_recovery());  // only the recovery program itself can
  for (std::uint32_t v = 2; v < 8; ++v) {
    update(n, v);
    ASSERT_LE(n.flash.running_slot(), 1);  // updates never use it
  }
}

// The radio is what empties the cells, so its time on is bounded.
TEST(RecoveryProgram, TheRadioIsMostlyOff) {
  constexpr TimeMs kHour = 60u * 60u * 1000u;
  constexpr TimeMs kWeek = 7u * 24u * kHour;
  {
    UpdateNode n(default_board());
    enter_recovery(n, WayIn::kCrashLoop);
    n.link.connected = false;  // no hub at all
    n.run_for(kWeek);
    EXPECT_LT(n.recovery_radio.on_ms, kWeek * 4 / 100);
    EXPECT_GT(n.recovery_radio.on_ms, kWeek * 2 / 100);  // but it does keep looking
    n.link.connected = true;                             // the hub is back
    n.link.uplink.clear();
    EXPECT_FALSE(serve_recovery(n, 0, Recovery::kMaxWaitMs + 60'000, false).empty());
  }
  {
    UpdateNode n(default_board());
    enter_recovery(n, WayIn::kCrashLoop);
    (void)serve_recovery(n, 0, 24 * kHour, /*offer=*/false);  // a hub with nothing to offer
    EXPECT_LT(n.recovery_radio.on_ms, 24 * kHour / 100);
    ASSERT_TRUE(n.in_recovery());
  }
  {
    UpdateNode n(default_board());  // a hub that offers an update and never sends it
    enter_recovery(n, WayIn::kCrashLoop);
    for (TimeMs t = 0; t < 24 * kHour; t += 1'000) {
      if (!n.drain_and_ack().empty()) n.link.downlink.push_back(offer_for(image(5), 5));
      n.run_for(1'000);
    }
    EXPECT_EQ(n.recovery().ota().state, OtaState::kDownloading);
    EXPECT_LT(n.recovery_radio.on_ms, 24 * kHour * 6 / 100);
  }
}

TEST(RecoveryProgram, ItsOwnCrashesDontKeepTheRadioOn) {
  UpdateNode n(default_board());
  enter_recovery(n, WayIn::kNothingLoads);
  for (int i = 0; i < 20; ++i) {
    n.crash();
    ASSERT_TRUE(n.in_recovery());
    n.run_for(Recovery::kCrashWaitMs - 1'000);
    ASSERT_EQ(n.recovery_radio.on_ms, 0u);
  }
  n.run_for(2'000);
  EXPECT_TRUE(n.recovery_radio.on);  // but it does try again
}

TEST(RecoveryProgram, AStalledDownloadResumesInALaterSession) {
  UpdateNode n(default_board());
  enter_recovery(n, WayIn::kCrashLoop);
  const auto img = image(5);
  n.run_for(100);
  (void)n.drain_and_ack();
  n.link.downlink.push_back(offer_for(img, 5));
  n.run_for(100);
  ASSERT_EQ(n.recovery().ota().state, OtaState::kDownloading);
  OtaChunk c;
  c.length = kOtaChunkMax;
  std::copy_n(img.begin(), kOtaChunkMax, c.data.begin());
  n.link.downlink.push_back(c);
  n.run_for(100);
  EXPECT_EQ(n.recovery().ota().received, kOtaChunkMax);
  n.link.connected = false;
  n.run_for(Recovery::kStallMs + 1'000);
  EXPECT_FALSE(n.recovery_radio.on);
  n.link.connected = true;
  n.link.uplink.clear();
  install(n, 5);
  ASSERT_FALSE(n.in_recovery());
  EXPECT_EQ(n.runtime().ota().active_version, 5u);
}

TEST(RecoveryProgram, TheOwnerCanHaveTheAppTriedAgain) {
  UpdateNode n(default_board());
  enter_recovery(n, WayIn::kCrashLoop);
  n.run_for(100);
  n.link.downlink.push_back(RebootRequest{});
  n.run_for(100);
  ASSERT_FALSE(n.in_recovery());
  for (int i = 1; i < kCrashesToLoop; ++i) {
    n.crash();
    ASSERT_FALSE(n.in_recovery()) << i;  // all five again
  }
  n.crash();
  EXPECT_TRUE(n.in_recovery());
}

// The hub drops a repeated (epoch, seq), so an epoch is stored before its first
// report, and the app's next one is higher.
TEST(RecoveryProgram, ItsReportsAreNeverMistakenForOldOnes) {
  UpdateNode n(default_board());
  enter_recovery(n, WayIn::kNothingLoads);
  std::uint32_t last = 0;
  for (int i = 0; i < 3; ++i) {
    n.link.uplink.clear();
    const auto seen = serve_recovery(n, 0, 30'000, false);
    ASSERT_FALSE(seen.empty());
    EXPECT_GT(seen.front().boot_epoch, last);
    EXPECT_EQ(seen.front().seq, 1u);
    last = seen.front().boot_epoch;
    n.boot();
  }
  n.link.uplink.clear();
  n.store.fail_puts = 1;  // can't be stored: silent until it can
  n.boot();
  n.run_for(Recovery::kRetryMs - 1'000);
  EXPECT_TRUE(n.link.uplink.empty());
  n.run_for(10'000);
  EXPECT_FALSE(n.link.uplink.empty());
  install(n, 5);
  ASSERT_FALSE(n.in_recovery());
  EXPECT_GT(n.runtime().boot_epoch(), last);
}

// --- raising the secure version ---------------------------------------------------------

// v2 (secure version 1) runs from slot 1, and v3, with secure version 2, is next.
void about_to_raise(Node& n, std::uint32_t recovery_version) {
  n.flash.recovery_installed = true;
  n.flash.boot.anti_rollback = true;
  n.flash.boot.secure_version = {1, 1, recovery_version};
  n.boot();
  update(n, 2);
  ASSERT_EQ(n.flash.running_slot(), 1);
  ASSERT_EQ(n.flash.boot.efuse, 1u);
  n.flash.boot.secure_version[0] = 2;
}

// Nothing is burned until the new version has proved itself.
TEST(AntiRollback, AFailedTrialBurnsNothing) {
  UpdateNode n(default_board());
  about_to_raise(n, 1);
  update(n, 3, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  n.crash();
  EXPECT_EQ(n.flash.boot.efuse, 1u);
  EXPECT_EQ(n.runtime().running_version(), 2u);
  n.flash.boot.secure_version[0] = 1;
  update(n, 4);
  EXPECT_EQ(n.runtime().ota().active_version, 4u);
}

// The wrong order: the recovery image was not replaced first. It and the
// previous version are locked out for good. The node must still run, and take
// updates, but it has no last resort left. This is why the order matters.
TEST(AntiRollback, RaisedBeforeRecoveryIsReplacedItHasNoRefugeLeft) {
  UpdateNode n(default_board());
  about_to_raise(n, 1);
  update(n, 3);
  ASSERT_EQ(n.runtime().ota().active_version, 3u);
  EXPECT_EQ(n.flash.boot.efuse, 2u);
  for (int i = 0; i < 4 * kCrashesToLoop; ++i) {
    n.crash();
    ASSERT_TRUE(n.flash.boot.running().has_value()) << i;
    ASSERT_FALSE(n.in_recovery()) << i;
    ASSERT_EQ(n.flash.running_slot(), 0) << i;  // never the locked-out v2
  }
  n.flash.boot.secure_version[1] = 2;
  update(n, 4);
  EXPECT_EQ(n.runtime().ota().active_version, 4u);
}

// The right order: recovery has the new secure version first. That's safe only
// because nothing ever marked it valid before the apps moved too.
TEST(AntiRollback, RaisedAfterRecoveryIsReplacedRecoveryStillWorks) {
  UpdateNode n(default_board());
  about_to_raise(n, 2);
  update(n, 3);
  ASSERT_EQ(n.flash.boot.efuse, 2u);
  for (int i = 0; i < 4 * kCrashesToLoop && !n.in_recovery(); ++i) n.crash();
  ASSERT_TRUE(n.in_recovery());
  n.flash.boot.secure_version[1] = 2;
  install(n, 5);
  ASSERT_FALSE(n.in_recovery());
  EXPECT_EQ(n.runtime().ota().active_version, 5u);
}

// ...but between those two steps it is dangerous. If recovery starts then, and
// protects itself, it burns its own version: the apps, still on the old one,
// can never start again. Only a new image with the new version can.
TEST(AntiRollback, RecoveryUsedBetweenTheTwoStepsNeedsAnImageWithTheNewVersion) {
  UpdateNode n(default_board());
  about_to_raise(n, 2);
  n.flash.boot.secure_version[0] = 1;  // both apps still have the old version
  n.flash.damaged = {true, true};
  n.boot();
  ASSERT_TRUE(n.in_recovery());
  EXPECT_EQ(n.flash.boot.efuse, 1u);                   // just running it burns nothing
  (void)serve_recovery(n, 3, 2 * Recovery::kRetryMs);  // an image with the old version
  ASSERT_TRUE(n.in_recovery());
  EXPECT_EQ(n.flash.boot.efuse, 2u);
  EXPECT_EQ(n.recovery().ota().state, OtaState::kFailed);  // refused, and reported
  const std::uint8_t target = n.recovery().ota().target_slot;
  n.flash.boot.secure_version[target] = 2;
  install(n, 4);
  ASSERT_FALSE(n.in_recovery());
  EXPECT_EQ(n.runtime().ota().active_version, 4u);
}

// An update built with an older secure version can't replace anything.
TEST(AntiRollback, AnUpdateWithAnOlderSecureVersionIsRefused) {
  UpdateNode n(default_board());
  about_to_raise(n, 2);
  update(n, 3);
  ASSERT_EQ(n.flash.boot.efuse, 2u);
  n.flash.boot.secure_version[1] = 1;
  const auto reboots = n.reboots();
  bool refused = false;
  for (int i = 0; i < 30; ++i) {  // the hub here offers it again each time
    update(n, 4, true, 1);
    refused |= n.runtime().ota().state == OtaState::kFailed;
    ASSERT_EQ(n.flash.running_slot(), 0);
  }
  EXPECT_TRUE(refused);
  EXPECT_EQ(n.reboots(), reboots);  // it never started
  EXPECT_EQ(n.runtime().running_version(), 3u);
  n.boot();
  EXPECT_EQ(n.runtime().running_version(), 3u);
  n.flash.boot.secure_version[1] = 2;
  update(n, 5);
  EXPECT_EQ(n.runtime().ota().active_version, 5u);
}

}  // namespace
}  // namespace talos::fw::sim
