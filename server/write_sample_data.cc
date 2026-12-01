// Writes a hub database holding every kind of data this build can store. The
// previous release must be able to run on it, or rolling back would leave no
// hub (ADR 0021, deploy/tests/previous_release_test.sh).
//
//   write_sample_data <hub.yaml> <new database>
//
// The static_asserts stop the build when a new kind has no sample here. Ship
// the code that reads a new kind one release before the code that writes it.
#include <cstdio>
#include <filesystem>
#include <variant>
#include <vector>

#include "core/testing/fixtures.h"
#include "server/config.h"
#include "server/persistence/config_store.h"
#include "server/persistence/firmware_store.h"
#include "server/persistence/sqlite_journal.h"

namespace {

using namespace talos;

static_assert(std::variant_size_v<DomainEvent> == 7, "add a sample of the new journal entry");
static_assert(std::variant_size_v<ObservationPayload> == 12, "add a sample of the new payload");
static_assert(std::variant_size_v<CommandArgs> == 6, "add a sample of the new command");
static_assert(static_cast<int>(CommandStatus::kUnknownResult) == 10,
              "add the new status to kStatuses");

constexpr CommandStatus kStatuses[] = {
    CommandStatus::kDenied,     CommandStatus::kAccepted,
    CommandStatus::kExpired,    CommandStatus::kCanceled,
    CommandStatus::kDispatched, CommandStatus::kDeviceAcknowledged,
    CommandStatus::kRejected,   CommandStatus::kCompletedUnverified,
    CommandStatus::kVerified,   CommandStatus::kUnknownResult};

std::vector<DomainEvent> samples() {
  std::vector<DomainEvent> out;
  std::uint64_t seq = 0;
  const MediaRef media{"frigate", "1700000000.5-ab12", 1'700'000'000'500, 0, true, true};
  const std::vector<ObservationPayload> payloads = {
      std::monostate{},
      ContactState{true},
      MotionState{true},
      ImpactDetected{-840, 12},
      TemperatureHumidity{21500, 455},
      LockState{true},
      AudioPlayback{true},
      ObjectDetected{"person", 870, std::nullopt},
      ObjectDetected{"car", 640, media},
      Heartbeat{3700},
      TamperState{true},
      StreamStatus{true, 1920, 1080, 15000, 4000, 61250, 0},
      ClipRecorded{"cmd:r1:e1", media}};
  for (const auto& payload : payloads) {
    for (const SourceOrder order :
         {SourceOrder::kInOrder, SourceOrder::kGap, SourceOrder::kLate, SourceOrder::kNewBoot}) {
      auto envelope = talos::testing::motion("node-07", 1, ++seq);
      envelope.payload = payload;
      envelope.observed_at = Timestamp{1'700'000'000'000};
      envelope.module = ModuleId("pir_ekmb_v1");
      envelope.causation = EventId("node-07:1:1");
      out.push_back(ObservationRecorded{envelope, order});
    }
  }
  const std::vector<CommandArgs> all_args = {std::monostate{},       AudioSpeak{"hello", 40},
                                             SetLocked{true},        Notify{"owner", "hello"},
                                             SetMaintenance{60'000}, Bookmark{30, "talos"}};
  int n = 0;
  for (const auto& args : all_args) {
    for (const CommandStatus status : kStatuses) {
      CommandTransition t;
      t.command = CommandId("cmd-" + std::to_string(++n));
      t.to = CommandStatus::kRequested;
      t.at = Timestamp{1'800'000'000'000};
      t.reason = "requested";
      t.created = Command{};
      t.created->id = t.command;
      t.created->idempotency_key = t.command.str();
      t.created->principal = PrincipalId("owner");
      t.created->property = PropertyId("house-01");
      t.created->target = {DeviceId("patio_speaker"), std::nullopt, CapabilityId("audio.speak")};
      t.created->operation = "audio.speak";
      t.created->args = args;
      t.created->created_at = t.at;
      t.created->expires_at = t.at + Millis{5'000};
      t.created->verification =
          n % 2 ? VerificationMode::kObservedState : VerificationMode::kAckOnly;
      t.created->expect = ExpectedObservation{t.created->target, AudioPlayback{true}};
      t.created->causation = EventId("node-07:1:1");
      out.push_back(t);
      t.created.reset();
      t.to = status;
      t.late = status == CommandStatus::kVerified;
      t.evidence = EventId("node-07:1:2");
      out.push_back(t);
    }
  }
  for (const ArmMode mode : {ArmMode::kArmedHome, ArmMode::kArmedAway, ArmMode::kDisarmed}) {
    out.push_back(ArmModeChanged{mode, PrincipalId("owner")});
  }
  const DeviceId node("node-12");
  out.push_back(MaintenanceChanged{node, Timestamp{1'800'000'060'000}, PrincipalId("owner"),
                                   "started", CommandId("cmd-41")});
  out.push_back(AlarmSuppressed{node, RuleId("enclosure_tamper_alarm"), EventId("node-12:1:1"),
                                Timestamp{1'800'000'060'000}, PrincipalId("owner")});
  out.push_back(
      MaintenanceChanged{node, std::nullopt, kMaintenanceExpiry, "expired", std::nullopt});
  out.push_back(SourceReset{node, PrincipalId("owner")});
  return out;
}

int fail(const char* what, const Error& e) {
  std::fprintf(stderr, "%s [%s]: %s\n", what, e.code.c_str(), e.message.c_str());
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  using namespace talos::server;
  if (argc != 3 || std::filesystem::exists(argv[2])) {
    std::fprintf(stderr, "usage: write_sample_data <hub.yaml> <new database>\n");
    return 2;
  }
  auto cfg = load_config(argv[1]);
  if (!cfg) return fail("config", cfg.error());
  auto journal = SqliteJournal::open(argv[2]);
  if (!journal) return fail("journal", journal.error());
  std::vector<bool> kinds(std::variant_size_v<DomainEvent>);
  Timestamp t{1'800'000'000'000};
  const auto append = [&](const DomainEvent& event) {
    kinds[event.index()] = true;
    return journal.value()->append(t = t + Millis{1}, event);
  };
  for (const auto& event : samples()) {
    if (auto e = append(event); !e) return fail("append", e.error());
  }
  // The clock went back once.
  if (auto e = journal.value()->append(Timestamp{1}, samples().front()); !e) {
    return fail("append", e.error());
  }

  auto store = SqliteConfigStore::open(argv[2]);
  if (!store) return fail("config store", store.error());
  auto revision = store.value()->append(cfg.value().bootstrap_document, "owner", t);
  if (!revision) return fail("config revision", revision.error());
  if (auto e = append(ConfigRevisionApplied{revision.value().revision, revision.value().sha256,
                                            PrincipalId("owner")});
      !e) {
    return fail("append", e.error());
  }

  auto firmware = SqliteFirmwareStore::open(argv[2]);
  if (!firmware) return fail("firmware store", firmware.error());
  talos::v1::FirmwareRelease release;
  release.set_board_id("sensor_node_v2");
  release.set_board_revision("rev-a");
  release.set_version("2");
  release.set_image_size_bytes(5);
  if (Status s = firmware.value()->put(release, "image"); !s) {
    return fail("firmware release", s.error());
  }
  for (const char* state : {"scheduled", "done", "rolled_back"}) {
    StoredCampaign c{"node-12", 2, "sensor_node_v2", "rev-a", std::string(32, *state), state,
                     t.unix_ms, 0};
    if (Status s = firmware.value()->save_campaign(c); !s) return fail("campaign", s.error());
  }

  for (std::size_t i = 0; i < kinds.size(); ++i) {
    if (!kinds[i]) {
      std::fprintf(stderr, "no sample of journal entry kind %zu\n", i);
      return 1;
    }
  }
  std::printf("%llu journal entries\n",
              static_cast<unsigned long long>(journal.value()->last_seq()));
  return 0;
}
