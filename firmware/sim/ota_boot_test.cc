// Updates against a model of the real bootloader (ADR 0021 stage 1d).
#include <gtest/gtest.h>

#include <algorithm>
#include <string_view>
#include <vector>

#include "common/sha256/sha256.h"
#include "firmware/portable/ota.h"
#include "firmware/portable/ota_proof.h"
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

// The first byte says which version the image is.
std::vector<std::uint8_t> image(std::uint32_t version) {
  std::vector<std::uint8_t> v(1000);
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
  Node n(default_board());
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

void power_cuts_everywhere(bool hub_hears, std::uint32_t slice) {
  std::uint32_t total = 0;
  bool restart_was_cut = false;
  const auto run = [&](std::optional<std::uint32_t> cut, std::uint32_t restart_cut) {
    Node n(default_board());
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
#define TALOS_GOOD_UPDATE(n) \
  TEST(OtaBoot, APowerCutAtAnyStepOfAGoodUpdateIsRecovered##n) { power_cuts_everywhere(true, n); }
#define TALOS_FAILED_TRIAL(n) \
  TEST(OtaBoot, APowerCutAtAnyStepOfAFailedTrialIsRecovered##n) { power_cuts_everywhere(false, n); }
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
  Node n(default_board());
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
  Node n(default_board());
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
  Node n(default_board());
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
  Node n(default_board());
  n.boot();
  n.flash.versions[1] = 7;  // built as 7, offered as 2
  update(n, 2, true, 12);
  EXPECT_EQ(n.reboots(), 0u);
  EXPECT_NE(n.runtime().ota().state, OtaState::kPendingVerify);
  EXPECT_EQ(n.flash.running_slot(), 0);
}

TEST(OtaBoot, ATrialStaysAwakeAndGoesBackAtItsDeadline) {
  Node n(tl_sn_002_board());
  n.power.source_ = PowerSource::kBatteryOnly;
  n.boot();
  update(n, 2, /*hub_hears=*/false, 20);
  ASSERT_TRUE(n.runtime().on_trial());
  n.link.connected = false;
  const auto reboots = n.reboots();
  n.run_for(NodeRuntime::kTrialMs - 10'000);
  EXPECT_EQ(n.reboots(), reboots);
  EXPECT_TRUE(n.runtime().on_trial());
  EXPECT_NE(n.runtime().sleep_plan(false).kind, SleepPlan::Kind::kDeep);
  n.run_for(20'000);
  EXPECT_EQ(n.reboots(), reboots + 1);
  EXPECT_EQ(n.runtime().ota().state, OtaState::kRolledBack);
  EXPECT_EQ(n.runtime().running_version(), 1u);
  EXPECT_FALSE(n.flash.has_image(1));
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
    Node n(default_board());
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
  Node n(default_board());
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
  Node n(default_board());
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

}  // namespace
}  // namespace talos::fw::sim
