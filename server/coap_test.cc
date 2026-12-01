// Phase 6: real portable firmware on the virtual board <-> real UDP <-> the
// hub's CoAP ingress <-> HubService/HubEngine.
#include "common/coap/coap.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "codec/yaml_loader.h"
#include "core/testing/flaky_journal.h"
#include "firmware/portable/coap_link.h"
#include "firmware/portable/ota_proof.h"
#include "firmware/portable/serial_link.h"
#include "firmware/portable/wire.h"
#include "firmware/sim/udp_datagram.h"
#include "firmware/sim/virtual_board.h"
#include "server/coap_server.h"
#include "server/config.h"
#include "server/hub_service.h"
#include "server/persistence/config_store.h"
#include "server/persistence/firmware_store.h"
#include "server/persistence/sqlite_journal.h"
#include "server/release_signing.h"

namespace talos::server {
namespace {

namespace sv = ::talos::server::v1;
namespace api = ::talos::api::v1;

class AtomicClock final : public IClock {
 public:
  explicit AtomicClock(std::int64_t t) : t_(t) {}
  Timestamp now() const override { return {t_.load()}; }
  void advance(std::int64_t ms) { t_ += ms; }

 private:
  std::atomic<std::int64_t> t_;
};

std::string temp_db() {
  static std::atomic<int> n{0};
  const char* dir = std::getenv("TEST_TMPDIR");
  auto p = std::filesystem::path(dir ? dir : "/tmp") / ("coap_" + std::to_string(n++) + ".db");
  std::filesystem::remove(p);
  return p.string();
}

const std::vector<std::uint8_t> kNodeKey = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

struct Fixture {
  explicit Fixture(sv::HubConfig extra = {}) {
    sv::HubConfig h;
    EXPECT_TRUE(codec::parse_yaml(R"(
role: HUB_ROLE_HUB
property_file: contracts/manifests/properties/sample_backyard.yaml
freshness_max_age_ms: 120000
principals:
  - {id: owner, kind: PRINCIPAL_KIND_HUMAN, max_risk: RISK_CLASS_SECURITY_CRITICAL}
  - {id: agent-1, kind: PRINCIPAL_KIND_AGENT, max_risk: RISK_CLASS_SECURITY_CRITICAL}
)",
                                  h));
    h.MergeFrom(extra);
    const std::string db = temp_db();
    auto cfg = build_config(h, ".");
    EXPECT_TRUE(cfg.ok()) << (cfg.ok() ? "" : cfg.error().message);
    auto journal = std::make_unique<talos::testing::FlakyJournal>(SqliteJournal::open(db).value());
    flaky = journal.get();
    hub = std::make_unique<HubService>(cfg.value(), std::move(journal), clock,
                                       SqliteConfigStore::open(db).value(),
                                       SqliteFirmwareStore::open(db).value());
    coap = std::make_unique<CoapServer>(*hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1000, 1000);
    port = coap->bind("127.0.0.1", 0).value();
    coap->start();
  }
  ~Fixture() { coap->stop(); }

  AtomicClock clock{1'800'000'000'000};
  talos::testing::FlakyJournal* flaky = nullptr;  // owned by the hub
  std::unique_ptr<HubService> hub;
  std::unique_ptr<CoapServer> coap;
  int port = 0;
};

struct CoapNode {
  explicit CoapNode(int port, const std::string& host = "127.0.0.1")
      : udp(host, static_cast<std::uint16_t>(port)),
        link(udp, "node-12", fw::wire::Key{kNodeKey.data(), kNodeKey.size()}),
        node(fw::sim::default_board(), 64 * 1024, &link) {
    node.poll_link = true;
    node.insert(0, fw::ModuleCode::kReedContact);
  }
  fw::sim::UdpDatagram udp;
  fw::CoapLink link;
  fw::sim::Node node;
};

// Interleave virtual device time, hub time and real UDP delivery.
void pump(Fixture& f, CoapNode& n, int ticks) {
  for (int i = 0; i < ticks; ++i) {
    n.node.run_for(10);
    f.clock.advance(10);
    std::this_thread::sleep_for(std::chrono::microseconds(300));
  }
}

// Real UDP between threads: pump until `done` holds, up to `max_ticks`, so a slow runner
// does not lose a reply that lands just after a fixed tick budget.
template <typename Pred>
bool pump_until(Fixture& f, CoapNode& n, int max_ticks, Pred done) {
  for (int i = 0; i < max_ticks; ++i) {
    if (done()) return true;
    pump(f, n, 1);
  }
  return done();
}

std::size_t journaled(HubService& hub, const std::string& type) {
  std::size_t n = 0;
  std::uint64_t after = 0;
  for (;;) {
    auto page = hub.journal_page(after, 500);
    for (const auto& e : page.entries()) {
      n += e.has_observation() && e.observation().envelope().event_type() == type;
    }
    if (!page.has_more()) return n;
    after = page.next_after();
  }
}

TEST(CoapIngress, DebouncedDoorReachesTheJournalOnceAndHealthIsProjected) {
  Fixture f;
  CoapNode n(f.port);
  n.node.boot();
  pump(f, n, 50);
  for (int i = 0; i < 6; ++i) {
    n.node.gpio.set(0, i % 2 == 0);
    pump(f, n, 1);
  }
  n.node.gpio.set(0, true);
  // Wait on the outcome, not a fixed tick budget: a slow runner can delay a UDP reply
  // past a retry. Then keep pumping so a duplicate would have time to show up.
  EXPECT_TRUE(pump_until(f, n, 2000, [&] { return journaled(*f.hub, "contact.opened") >= 1; }));
  pump(f, n, 100);
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 1u);  // bounce and retries dedupe to one
  EXPECT_EQ(journaled(*f.hub, "contact.state"), 1u);
  EXPECT_EQ(n.link.rejected_replies(), 0u);

  auto health = f.hub->device_health();
  for (const auto& h : health.devices()) {
    if (h.device_id() == "node-12") {
      EXPECT_EQ(h.status(), talos::v1::HEALTH_STATUS_HEALTHY);
    }
    if (h.device_id() == "patio_speaker") {
      EXPECT_EQ(h.status(), talos::v1::HEALTH_STATUS_OFFLINE);
    }
  }
  EXPECT_FALSE(f.hub->diagnostics(DeviceId("node-12")).diagnostics().empty());
  EXPECT_GT(f.hub->metrics().coap_frames_ok.load(), 0u);
}

TEST(CoapIngress, ConfigPushIsAppliedAndAcknowledged) {
  Fixture f;
  CoapNode n(f.port);
  n.node.boot();
  pump(f, n, 20);
  api::DeviceConfigRequest req;
  req.set_heartbeat_interval_ms(30'000);
  auto r = f.hub->set_device_config(PrincipalId("owner"), DeviceId("node-12"), req);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(f.hub->set_device_config(PrincipalId("agent-1"), DeviceId("node-12"), req).error().code,
            "denied");
  // The node only hears config when it talks: wait for its next heartbeat.
  const auto want = r.value().desired_revision();
  // set_device_config bumps the revision, so only the node's side is polled here.
  EXPECT_TRUE(pump_until(f, n, 12'500, [&] { return n.node.runtime().config().revision == want; }));
  pump(f, n, 50);  // let the applying exchange's ACK reach the hub
  EXPECT_EQ(n.node.runtime().config().revision, want);
  EXPECT_EQ(n.node.runtime().config().heartbeat_interval_ms, 30'000u);
  auto again = f.hub->set_device_config(PrincipalId("owner"), DeviceId("node-12"), req);
  EXPECT_EQ(again.value().applied_revision(), r.value().desired_revision());
}

TEST(CoapIngress, SignedOtaCampaignUpdatesTheNodeEndToEnd) {
  auto kp = generate_keypair();
  ASSERT_TRUE(kp.ok());
  sv::HubConfig extra;
  auto* key = extra.add_firmware_signing_keys();
  key->set_key_id("owner-2026");
  key->set_public_key_hex(kp.value().public_key_hex);
  Fixture f(extra);

  std::string image(6000, '\0');
  for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<char>(i * 7 + 3);
  talos::v1::FirmwareRelease m;
  m.set_board_id("sensor_node_v2");  // node-12 is a TL-SN-002 (ADR 0019)
  m.set_board_revision("rev-a");
  m.set_version("2");
  ASSERT_TRUE(sign_release(m, image, kp.value().seed_hex, "owner-2026"));

  // Rejections first: tampered image, unknown key, agent principal.
  std::string tampered = image;
  tampered[10] ^= 1;
  EXPECT_EQ(f.hub->import_firmware(PrincipalId("owner"), m, tampered).error().code,
            "invalid_release");
  talos::v1::FirmwareRelease other_key = m;
  other_key.set_signing_key_id("someone");
  EXPECT_EQ(f.hub->import_firmware(PrincipalId("owner"), other_key, image).error().code,
            "invalid_release");
  talos::v1::FirmwareRelease bad_sig = m;
  std::string sig = bad_sig.signature();
  sig[0] ^= 1;
  bad_sig.set_signature(sig);
  EXPECT_EQ(f.hub->import_firmware(PrincipalId("owner"), bad_sig, image).error().code,
            "invalid_release");
  EXPECT_EQ(f.hub->import_firmware(PrincipalId("agent-1"), m, image).error().code, "denied");
  ASSERT_TRUE(f.hub->import_firmware(PrincipalId("owner"), m, image));

  CoapNode n(f.port);
  n.node.boot();
  pump(f, n, 20);
  api::CampaignRequest c;
  c.set_device_id("node-12");
  c.set_version(2);
  EXPECT_EQ(f.hub->health().update_blockers_size(), 0);
  ASSERT_TRUE(f.hub->start_campaign(PrincipalId("owner"), c).ok());
  // Waiting to be offered doesn't hold up the hub's own updates; it's stored.
  EXPECT_EQ(f.hub->health().update_blockers_size(), 0);
  bool blocked = false;
  // Offer arrives on the next contact (heartbeat), then chunks stream over real UDP. Wait on
  // the outcome: under ASan the hub thread answers slower than virtual time runs, and the
  // node's retries stretch the download past any fixed tick budget (7'000 ticks failed in CI).
  EXPECT_TRUE(pump_until(f, n, 30'000, [&] {
    const auto h = f.hub->health();
    blocked |= h.update_blockers_size() == 1 && h.update_blockers(0) == "sensor_update_active";
    return n.node.reboots() == 1u && n.node.runtime().running_version() == 2u &&
           n.node.runtime().ota().active_version == 2u;  // confirmed after the post-boot check
  }));
  EXPECT_TRUE(blocked);
  EXPECT_EQ(n.node.reboots(), 1u);
  EXPECT_EQ(n.node.runtime().running_version(), 2u);
  EXPECT_EQ(n.node.runtime().ota().active_version, 2u);
  // The confirming ACK has to reach the hub over real UDP: wait on it, not a fixed budget.
  pump_until(f, n, 2000,
             [&] { return f.hub->campaign(DeviceId("node-12")).value().state() == "done"; });
  EXPECT_EQ(f.hub->campaign(DeviceId("node-12")).value().state(), "done");
  EXPECT_EQ(f.hub->health().update_blockers_size(), 0);
  EXPECT_GT(f.hub->metrics().ota_chunks_sent.load(), 0u);
}

TEST(CoapIngress, CampaignRefusedForAnotherBoardOrRevision) {
  auto kp = generate_keypair();
  ASSERT_TRUE(kp.ok());
  sv::HubConfig extra;
  auto* key = extra.add_firmware_signing_keys();
  key->set_key_id("owner-2026");
  key->set_public_key_hex(kp.value().public_key_hex);
  Fixture f(extra);
  const std::string image(512, 'x');
  auto import = [&](const std::string& version, const std::string& board, const std::string& rev) {
    talos::v1::FirmwareRelease m;
    m.set_board_id(board);
    m.set_board_revision(rev);
    m.set_version(version);
    EXPECT_TRUE(sign_release(m, image, kp.value().seed_hex, "owner-2026"));
    EXPECT_TRUE(f.hub->import_firmware(PrincipalId("owner"), m, image));
  };
  import("3", "vision_node_v1", "proto-a");
  import("4", "sensor_node_v2", "rev-b");
  import("5", "sensor_node_v2", "rev-a");
  auto start = [&](const std::string& device, std::uint32_t version) {
    api::CampaignRequest c;
    c.set_device_id(device);
    c.set_version(version);
    return f.hub->start_campaign(PrincipalId("owner"), c);
  };
  EXPECT_EQ(start("node-12", 3).error().code, "incompatible_release");  // other board
  EXPECT_EQ(start("node-12", 4).error().code, "incompatible_release");  // other revision
  EXPECT_EQ(start("lock-3", 5).error().code, "incompatible_release");   // board undeclared
  EXPECT_TRUE(start("node-12", 5).ok());
}

// --- Protocol edge cases (handle() directly) -----------------------------------------------

std::vector<std::uint8_t> request(const std::string& device, const std::vector<std::uint8_t>& key,
                                  std::uint16_t mid, std::uint32_t seq) {
  fw::DeviceEvent e;
  e.boot_epoch = 1;
  e.seq = seq;
  e.slot = 0;
  e.kind = fw::EventKind::kContact;
  e.priority = fw::Priority::kP0Critical;
  e.flag = true;
  std::uint8_t frame[64];
  const auto n =
      fw::wire::encode_uplink(&e, 1, fw::wire::Key{key.data(), key.size()}, frame, sizeof frame);
  coap::Message m;
  m.type = coap::Type::kCon;
  m.code = coap::kPost;
  m.message_id = mid;
  m.token_len = 1;
  m.token[0] = 7;
  m.add_segment("d");
  m.add_segment(device);
  m.add_segment("e");
  m.payload = frame;
  m.payload_len = n;
  std::vector<std::uint8_t> out(256);
  out.resize(coap::build(m, out.data(), out.size()));
  return out;
}

std::uint8_t reply_code(const std::vector<std::uint8_t>& r) {
  coap::Message m;
  return coap::parse(r.data(), r.size(), m) ? m.code : 0;
}

TEST(CoapIngress, ForgedUnknownBadPathDuplicateAndRateLimited) {
  Fixture f;
  CoapServer limited(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1, 2);
  const std::vector<std::uint8_t> wrong(16, 0xAA);
  EXPECT_EQ(reply_code(f.coap->handle(request("node-12", wrong, 1, 1), "p")), coap::kUnauthorized);
  EXPECT_EQ(reply_code(f.coap->handle(request("ghost", kNodeKey, 2, 1), "p")), coap::kUnauthorized);
  auto bad_path = request("node-12", kNodeKey, 3, 1);
  bad_path[bad_path.size() - 40] ^= 0;  // unchanged, then a separate wrong-path message:
  coap::Message m;
  m.type = coap::Type::kCon;
  m.code = coap::kPost;
  m.message_id = 4;
  m.add_segment("nope");
  std::vector<std::uint8_t> nope(64);
  nope.resize(coap::build(m, nope.data(), nope.size()));
  EXPECT_EQ(reply_code(f.coap->handle(nope, "p")), coap::kNotFound);
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 0u);  // nothing forged got in

  const auto good = request("node-12", kNodeKey, 9, 1);
  const auto r1 = f.coap->handle(good, "peer-a");
  EXPECT_EQ(reply_code(r1), coap::kChanged);
  const auto frames = f.hub->metrics().coap_frames_ok.load();
  const auto r2 = f.coap->handle(good, "peer-a");  // retransmitted CON
  EXPECT_EQ(r2, r1);
  EXPECT_EQ(f.hub->metrics().coap_frames_ok.load(), frames);
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 1u);

  EXPECT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 20, 2), "x")), coap::kChanged);
  EXPECT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 21, 3), "x")), coap::kChanged);
  EXPECT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 22, 4), "x")),
            coap::kTooManyRequests);
}

TEST(CoapIngress, ForgedFloodCannotThrottleTheGenuineDevice) {
  Fixture f;
  CoapServer limited(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1, 2);
  const std::vector<std::uint8_t> wrong(16, 0xAA);
  // An attacker floods frames for node-12 with a bad tag from another peer.
  for (std::uint16_t i = 0; i < 50; ++i) {
    const auto code =
        reply_code(limited.handle(request("node-12", wrong, 100 + i, 1), "6.6.6.6:1"));
    EXPECT_TRUE(code == coap::kUnauthorized || code == coap::kTooManyRequests);
  }
  // The attacker's own bucket is empty: it now gets 4.29, not 4.01 forever.
  EXPECT_EQ(reply_code(limited.handle(request("node-12", wrong, 200, 1), "6.6.6.6:1")),
            coap::kTooManyRequests);
  // The genuine node still gets through.
  EXPECT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 300, 1), "10.0.0.12:5683")),
            coap::kChanged);
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 1u);
}

// Red team #3 (a1_replay_mute.py): replaying one sniffed frame from another
// port must not drain the genuine device's budget.
TEST(CoapIngress, ReplayedFrameFloodCannotThrottleTheGenuineDevice) {
  Fixture f;
  CoapServer limited(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1, 2);
  const auto sniffed = request("node-12", kNodeKey, 10, 1);
  ASSERT_EQ(reply_code(limited.handle(sniffed, "10.0.0.12:5683")), coap::kChanged);
  int limited_replies = 0;
  for (std::uint16_t i = 0; i < 200; ++i) {
    auto replay = sniffed;
    replay[2] = static_cast<std::uint8_t>((1000 + i) >> 8);  // fresh message id
    replay[3] = static_cast<std::uint8_t>(1000 + i);
    const auto code = reply_code(limited.handle(replay, "6.6.6.6:4000"));
    EXPECT_TRUE(code == coap::kChanged || code == coap::kTooManyRequests);
    limited_replies += code == coap::kTooManyRequests;
  }
  EXPECT_GT(limited_replies, 0);  // the replayer throttles itself
  EXPECT_GT(f.hub->metrics().coap_replayed.load(), 0u);
  // The device's next genuine frame (its bucket holds burst 2, one spent)
  // still gets through and is journaled.
  EXPECT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 11, 2), "10.0.0.12:5683")),
            coap::kChanged);
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 2u);
}

// A door opening that makes the patio speaker talk.
sv::HubConfig door_alarm() {
  sv::HubConfig h;
  EXPECT_TRUE(codec::parse_yaml(R"(
rules:
  - id: door_alarm
    revision: 1
    property_id: house-01
    principal_id: "rule:door_alarm"
    enabled: true
    trigger_event_type: contact.opened
    actions:
      - operation: audio.speak
        target: {device_id: patio_speaker, capability_id: audio.speak}
        args: {audio_speak: {text: "Door opened.", volume_percent: 80}}
        ttl_ms: 60000
        verification_window_ms: 3000
)",
                                h));
  return h;
}

// ADR 0021: an event the hub could not store was ACKed, so the node deleted it
// and no alarm fired. Wherever storage fails, the node gets no ACK, and even
// the identical datagram is then handled as new and alarms once.
TEST(CoapIngress, StorageFailureIsNotAckedOrCachedAndRetryAlarms) {
  int failures = 0;
  for (int at = 0;; ++at) {  // 0: the commit itself fails
    SCOPED_TRACE(at);
    Fixture f(door_alarm());
    CoapServer server(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1000, 1000);
    const std::string node = "10.0.0.12:5683";
    const auto datagram = request("node-12", kNodeKey, 10, 1);
    f.flaky->fail_commit = at == 0;
    f.flaky->fail_at = at;
    const auto first = server.handle(datagram, node);
    f.flaky->fail_commit = false;
    if (reply_code(first) == coap::kChanged) break;
    ++failures;
    EXPECT_EQ(reply_code(first), coap::kServiceUnavailable);
    EXPECT_EQ(journaled(*f.hub, "contact.opened"), 0u);
    EXPECT_EQ(f.hub->take_commands(DeviceId("patio_speaker")).commands_size(), 0);
    EXPECT_EQ(f.hub->metrics().coap_storage_unavailable.load(), 1u);
    EXPECT_EQ(f.hub->metrics().journal_append_failures.load(), 1u);

    const auto second = server.handle(datagram, node);
    EXPECT_EQ(reply_code(second), coap::kChanged);
    EXPECT_EQ(server.handle(datagram, node), second);  // now it is cached
    EXPECT_EQ(journaled(*f.hub, "contact.opened"), 1u);
    EXPECT_EQ(f.hub->take_commands(DeviceId("patio_speaker")).commands_size(), 1);
  }
  EXPECT_GE(failures, 4);
}

// The hub restarted during a trial and forgot its campaign. It must still serve
// the proof, the same file as before, or the node would undo a good update.
TEST(CoapIngress, TheProofNeedsNoCampaign) {
  const DeviceId node("node-12");
  const auto status = [](std::uint32_t seq, std::int32_t state, std::uint32_t b) {
    fw::DeviceEvent e;
    e.boot_epoch = 1;
    e.seq = seq;
    e.kind = fw::EventKind::kOtaStatus;
    e.a = state;
    e.b = b;
    return e;
  };
  const auto only = [](const std::vector<fw::Downlink>& items) {
    std::vector<fw::Downlink> out;
    for (const auto& d : items) {
      if (!std::holds_alternative<fw::Ack>(d)) out.push_back(d);
    }
    return out;
  };
  const fw::ProofFile want("node-12", 7);
  for (int hub_start = 0; hub_start < 2; ++hub_start) {
    SCOPED_TRACE(hub_start);
    Fixture f;
    ASSERT_FALSE(f.hub->campaign(node).ok());
    auto r = f.hub->device_exchange(node, {status(1, 3, 7)}, 600, true);
    ASSERT_TRUE(r.ok());
    auto items = only(r.value());
    ASSERT_EQ(items.size(), 1u);
    const auto* offer = std::get_if<fw::OtaOffer>(&items[0]);
    ASSERT_NE(offer, nullptr);
    EXPECT_EQ(offer->version, fw::kOtaProofVersion);
    EXPECT_EQ(offer->sha256, want.offer().sha256);

    std::uint32_t next = 0;
    for (std::uint32_t seq = 2; next < fw::ProofFile::kSize; ++seq) {
      ASSERT_LT(seq, 100u);
      r = f.hub->device_exchange(node, {status(seq, 6, next)}, 600, true);
      ASSERT_TRUE(r.ok());
      items = only(r.value());
      ASSERT_FALSE(items.empty());
      for (const auto& d : items) {
        const auto* c = std::get_if<fw::OtaChunk>(&d);
        ASSERT_NE(c, nullptr);
        EXPECT_EQ(c->offset, next);
        EXPECT_EQ(c->data, want.chunk(next).data);
        next += c->length;
      }
    }
    EXPECT_EQ(next, fw::ProofFile::kSize);
    // Approved (idle) or replayed: nothing is sent.
    EXPECT_TRUE(
        only(f.hub->device_exchange(node, {status(200, 3, 7)}, 600, false).value()).empty());
    EXPECT_TRUE(only(f.hub->device_exchange(node, {status(201, 0, 7)}, 600, true).value()).empty());
  }
}

// A node reports its last failure until its next update starts. One bad update
// must not stop the fix from ever being offered.
TEST(CoapIngress, AnOldFailureNeverBlocksTheNextUpdate) {
  for (const auto failure : {fw::OtaState::kFailed, fw::OtaState::kRolledBack}) {
    SCOPED_TRACE(static_cast<int>(failure));
    auto kp = generate_keypair();
    ASSERT_TRUE(kp.ok());
    sv::HubConfig extra;
    auto* key = extra.add_firmware_signing_keys();
    key->set_key_id("owner-2026");
    key->set_public_key_hex(kp.value().public_key_hex);
    Fixture f(extra);
    const DeviceId node("node-12");
    std::uint32_t seq = 0;
    const auto exchange = [&](fw::EventKind kind, std::int32_t a, std::uint32_t b) {
      fw::DeviceEvent e;
      e.boot_epoch = 1;
      e.seq = ++seq;
      e.kind = kind;
      e.a = a;
      e.b = b;
      f.clock.advance(6'000);
      const auto reply = f.hub->device_exchange(node, {e}, 600, true);
      EXPECT_TRUE(reply.ok());
      std::uint32_t offered = 0;
      for (const auto& d : reply.value()) {
        if (const auto* o = std::get_if<fw::OtaOffer>(&d)) offered = o->version;
      }
      return offered;
    };
    const auto report = [&](fw::OtaState s, std::uint32_t b) {
      return exchange(fw::EventKind::kOtaStatus, static_cast<std::int32_t>(s), b);
    };
    const auto start = [&](const char* version) {
      talos::v1::FirmwareRelease m;
      m.set_board_id("sensor_node_v2");
      m.set_board_revision("rev-a");
      m.set_version(version);
      const std::string image(1000, version[0]);
      ASSERT_TRUE(sign_release(m, image, kp.value().seed_hex, "owner-2026"));
      ASSERT_TRUE(f.hub->import_firmware(PrincipalId("owner"), m, image));
      api::CampaignRequest c;
      c.set_device_id("node-12");
      c.set_version(static_cast<std::uint32_t>(std::atoi(version)));
      ASSERT_TRUE(f.hub->start_campaign(PrincipalId("owner"), c).ok());
    };
    const auto state = [&] { return f.hub->campaign(node).value().state(); };

    start("2");
    EXPECT_EQ(report(fw::OtaState::kIdle, 1), 2u);
    (void)report(fw::OtaState::kDownloading, 0);
    EXPECT_EQ(report(failure, 1), 0u);
    const std::string failed = state();
    EXPECT_TRUE(failed == "failed" || failed == "rolled_back") << failed;
    EXPECT_EQ(report(failure, 1), 0u);  // not offered again by itself

    start("3");
    EXPECT_EQ(report(failure, 1), 3u);  // the node restarted, and still says so
    // Something else arrives before the node takes the offer, or the offer is lost.
    EXPECT_EQ(exchange(fw::EventKind::kHeartbeat, 3'000, 0), 3u);
    EXPECT_EQ(state(), "offered");
    (void)report(fw::OtaState::kDownloading, 0);
    EXPECT_EQ(state(), "downloading");
    (void)report(fw::OtaState::kPendingVerify, 3);
    (void)report(fw::OtaState::kIdle, 3);
    EXPECT_EQ(state(), "done");
  }
}

// --- rollout rules (ADR 0021 stage 1d) ---

// Three sensors of the same kind on one hub, which can restart on its data.
class Rollout : public ::testing::Test {
 protected:
  void SetUp() override {
    std::ifstream in("contracts/manifests/properties/sample_backyard.yaml");
    std::string yaml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string marker = "\ndevices:\n";
    const auto at = yaml.find(marker);
    ASSERT_NE(at, std::string::npos);
    for (const char* id : {"s-1", "s-2", "s-3"}) {
      yaml.insert(at + marker.size(),
                  std::string("  - id: ") + id +
                      "\n    property_id: house-01\n    board_id: sensor_node_v2\n"
                      "    board_revision: rev-a\n    capabilities: [contact.open_state]\n"
                      "    zone_id: hallway\n    position: {x: 2.2, y: 0.4}\n");
    }
    property_ = db_ + ".property.yaml";
    std::ofstream(property_) << yaml;
    ASSERT_TRUE(keys_.ok());
    restart();
    for (const char* version : {"2", "3", "4"}) {
      talos::v1::FirmwareRelease m;
      m.set_board_id("sensor_node_v2");
      m.set_board_revision("rev-a");
      m.set_version(version);
      const std::string image(1000, version[0]);
      ASSERT_TRUE(sign_release(m, image, keys_.value().seed_hex, "owner-2026"));
      ASSERT_TRUE(hub->import_firmware(PrincipalId("owner"), m, image));
    }
  }
  void restart() {
    hub.reset();
    sv::HubConfig h;
    ASSERT_TRUE(codec::parse_yaml(R"(
role: HUB_ROLE_HUB
freshness_max_age_ms: 120000
principals:
  - {id: owner, kind: PRINCIPAL_KIND_HUMAN, max_risk: RISK_CLASS_SECURITY_CRITICAL}
)",
                                  h));
    h.set_property_file(property_);
    auto* key = h.add_firmware_signing_keys();
    key->set_key_id("owner-2026");
    key->set_public_key_hex(keys_.value().public_key_hex);
    auto cfg = build_config(h, "");
    ASSERT_TRUE(cfg.ok()) << cfg.error().message;
    hub = std::make_unique<HubService>(
        cfg.value(), SqliteJournal::open(db_).value(), clock, SqliteConfigStore::open(db_).value(),
        SqliteFirmwareStore::open(db_).value(), [this] { return trusted; });
  }
  // "" if it started, otherwise the refusal's code.
  std::string start(const std::string& device, std::uint32_t version, bool override_rules = false) {
    api::CampaignRequest c;
    c.set_device_id(device);
    c.set_version(version);
    c.set_override_rollout(override_rules);
    auto r = hub->start_campaign(PrincipalId("owner"), c);
    return r.ok() ? "" : r.error().code;
  }
  void report(const std::string& device, fw::OtaState state, std::uint32_t b) {
    clock.advance(6'000);
    fw::DeviceEvent e;
    e.boot_epoch = 1;
    e.seq = ++seq_[device];
    e.kind = fw::EventKind::kOtaStatus;
    e.a = static_cast<std::int32_t>(state);
    e.b = b;
    ASSERT_TRUE(hub->device_exchange(DeviceId(device), {e}, 600, true).ok());
  }
  void begin(const std::string& device) {
    report(device, fw::OtaState::kIdle, 1);
    report(device, fw::OtaState::kDownloading, 0);
  }
  void finish(const std::string& device, std::uint32_t version) {
    report(device, fw::OtaState::kPendingVerify, version);
    report(device, fw::OtaState::kIdle, version);
  }
  void pass_time(std::int64_t ms) {
    clock.advance(ms);
    hub->tick();
  }
  std::string state(const std::string& device) {
    auto c = hub->campaign(DeviceId(device));
    return c.ok() ? c.value().state() : "none";
  }
  static constexpr std::int64_t kDay = 24 * 3'600'000;

  std::string db_ = temp_db();
  std::string property_;
  Result<KeyPair> keys_ = generate_keypair();
  AtomicClock clock{1'800'000'000'000};
  bool trusted = true;
  std::unique_ptr<HubService> hub;
  std::map<std::string, std::uint32_t> seq_;
};

TEST_F(Rollout, OneDeviceFirstThenASoakThenOneAtATime) {
  ASSERT_EQ(start("s-1", 2), "");
  EXPECT_EQ(start("s-2", 2), "rollout_busy");
  begin("s-1");
  EXPECT_EQ(start("s-2", 2), "rollout_busy");
  finish("s-1", 2);
  ASSERT_EQ(state("s-1"), "done");
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");
  pass_time(kDay - 60'000);
  report("s-1", fw::OtaState::kIdle, 2);  // healthy
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");
  pass_time(90'000);
  report("s-1", fw::OtaState::kIdle, 2);
  ASSERT_EQ(start("s-2", 2), "");
  EXPECT_EQ(start("s-3", 2), "rollout_busy");
  begin("s-2");
  finish("s-2", 2);
  report("s-1", fw::OtaState::kIdle, 2);
  EXPECT_EQ(start("s-3", 2), "");  // s-1's soak is enough
  // The next version starts again with one device.
  begin("s-3");
  finish("s-3", 2);
  ASSERT_EQ(start("s-3", 3), "");
  begin("s-3");
  finish("s-3", 3);
  EXPECT_EQ(start("s-1", 3), "rollout_soaking");
}

TEST_F(Rollout, TheSoakNeedsTheFirstDeviceHealthyAndStillOnThatVersion) {
  ASSERT_EQ(start("s-1", 2), "");
  begin("s-1");
  finish("s-1", 2);
  pass_time(kDay + 60'000);
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");  // silent for a day
  report("s-1", fw::OtaState::kIdle, 1);          // someone put the old version back
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");
  report("s-1", fw::OtaState::kIdle, 2);
  EXPECT_EQ(start("s-2", 2), "");
}

TEST_F(Rollout, AnyFailureStopsThatImageEverywhereButNotTheFix) {
  ASSERT_EQ(start("s-1", 2), "");
  begin("s-1");
  report("s-1", fw::OtaState::kRolledBack, 1);
  ASSERT_EQ(state("s-1"), "rolled_back");
  EXPECT_EQ(start("s-2", 2), "rollout_halted");
  EXPECT_EQ(start("s-1", 2), "rollout_halted");
  EXPECT_EQ(start("s-1", 3), "");  // the fix isn't held up
}

// The crash fallback works after approval, days later perhaps.
TEST_F(Rollout, AnApprovedImageThatKeepsCrashingStopsToo) {
  for (const bool recovery : {false, true}) {
    SCOPED_TRACE(recovery);
    const std::uint32_t version = recovery ? 3 : 2;
    ASSERT_EQ(start("s-1", version), "");
    begin("s-1");
    finish("s-1", version);
    pass_time(kDay + 60'000);
    report("s-1", recovery ? fw::OtaState::kRecovery : fw::OtaState::kRolledBack, recovery ? 0 : 1);
    EXPECT_EQ(state("s-1"), "rolled_back");
    EXPECT_EQ(start("s-2", version), "rollout_halted");
    restart();
    EXPECT_EQ(start("s-2", version), "rollout_halted");
  }
}

TEST_F(Rollout, AHubRestartForgetsNothing) {
  ASSERT_EQ(start("s-1", 2), "");
  restart();
  EXPECT_EQ(state("s-1"), "scheduled");
  EXPECT_EQ(start("s-2", 2), "rollout_busy");
  begin("s-1");
  ASSERT_EQ(state("s-1"), "downloading");
  restart();
  EXPECT_EQ(state("s-1"), "downloading");
  finish("s-1", 2);
  ASSERT_EQ(state("s-1"), "done");
  pass_time(kDay + 60'000);
  restart();
  EXPECT_EQ(state("s-1"), "done");
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");  // not heard from since the restart
  report("s-1", fw::OtaState::kIdle, 2);
  ASSERT_EQ(start("s-2", 2), "");
  begin("s-2");
  report("s-2", fw::OtaState::kFailed, 1);
  restart();
  EXPECT_EQ(state("s-2"), "failed");
  EXPECT_EQ(start("s-3", 2), "rollout_halted");
}

// Without a battery-backed clock the Pi starts with the wrong time. Correcting it must
// not look like a day of running.
TEST_F(Rollout, AClockCorrectionIsNotASoak) {
  trusted = false;
  ASSERT_EQ(start("s-1", 2), "");
  begin("s-1");
  finish("s-1", 2);
  ASSERT_EQ(state("s-1"), "done");
  pass_time(3 * kDay);  // the correction
  report("s-1", fw::OtaState::kIdle, 2);
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");
  restart();
  trusted = true;
  pass_time(1'000);  // the soak starts here
  report("s-1", fw::OtaState::kIdle, 2);
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");
  pass_time(kDay);
  report("s-1", fw::OtaState::kIdle, 2);
  trusted = false;
  EXPECT_EQ(start("s-2", 2), "rollout_soaking");
  trusted = true;
  EXPECT_EQ(start("s-2", 2), "");
}

// The rules must never be what stops an urgent fix.
TEST_F(Rollout, TheOwnerCanOverrideEveryRuleAndRecoveryNeedsNoSoak) {
  ASSERT_EQ(start("s-1", 2), "");
  EXPECT_EQ(start("s-2", 2, true), "");  // busy
  begin("s-1");
  finish("s-1", 2);
  begin("s-2");
  finish("s-2", 2);
  ASSERT_EQ(start("s-3", 2), "rollout_soaking");
  EXPECT_EQ(start("s-3", 2, true), "");
  begin("s-3");
  report("s-3", fw::OtaState::kRolledBack, 1);
  ASSERT_EQ(start("s-3", 2), "rollout_halted");
  EXPECT_EQ(start("s-3", 2, true), "");
  begin("s-3");
  finish("s-3", 2);
  // Only the owner, override or not.
  api::CampaignRequest c;
  c.set_device_id("s-1");
  c.set_version(3);
  c.set_override_rollout(true);
  EXPECT_FALSE(hub->start_campaign(PrincipalId("rule:x"), c).ok());

  ASSERT_EQ(start("s-1", 3), "");
  begin("s-1");
  finish("s-1", 3);
  ASSERT_EQ(start("s-2", 3), "rollout_soaking");
  report("s-2", fw::OtaState::kRecovery, 0);
  EXPECT_EQ(start("s-2", 3), "");  // it's not sensing: a day's wait helps nobody
}

TEST_F(Rollout, AnUpdateInProgressHoldsUpTheHubsOwnOnlyWhileTheDeviceIsThere) {
  const auto blocked = [&] { return hub->health().update_blockers_size() > 0; };
  ASSERT_EQ(start("s-1", 2), "");
  EXPECT_FALSE(blocked());
  begin("s-1");
  EXPECT_TRUE(blocked());
  pass_time(16 * 60'000);
  EXPECT_FALSE(blocked());  // gone silent
  report("s-1", fw::OtaState::kPendingVerify, 2);
  EXPECT_TRUE(blocked());
  report("s-1", fw::OtaState::kIdle, 2);
  EXPECT_FALSE(blocked());
}

// A node in recovery watches nothing. It must never look healthy, or like an
// ordinary update, and a fix that failed there isn't offered for ever.
TEST(CoapIngress, RecoveryIsAFaultAndAFailedFixIsNotOfferedAgain) {
  auto kp = generate_keypair();
  ASSERT_TRUE(kp.ok());
  sv::HubConfig extra;
  auto* key = extra.add_firmware_signing_keys();
  key->set_key_id("owner-2026");
  key->set_public_key_hex(kp.value().public_key_hex);
  Fixture f(extra);
  const DeviceId node("node-12");
  for (const char* version : {"2", "3"}) {
    talos::v1::FirmwareRelease m;
    m.set_board_id("sensor_node_v2");
    m.set_board_revision("rev-a");
    m.set_version(version);
    const std::string image(1000, version[0]);
    ASSERT_TRUE(sign_release(m, image, kp.value().seed_hex, "owner-2026"));
    ASSERT_TRUE(f.hub->import_firmware(PrincipalId("owner"), m, image));
  }
  std::uint32_t seq = 0;
  // What the hub answers to one status report, without its ACKs.
  const auto report = [&](fw::OtaState state, std::uint32_t b) {
    fw::DeviceEvent e;
    e.boot_epoch = 1;
    e.seq = ++seq;
    e.kind = fw::EventKind::kOtaStatus;
    e.a = static_cast<std::int32_t>(state);
    e.b = b;
    f.clock.advance(6'000);  // past the hub's limit on repeated offers
    std::vector<fw::Downlink> out;
    const auto reply = f.hub->device_exchange(node, {e}, 600, true);
    EXPECT_TRUE(reply.ok());
    for (const auto& d : reply.value()) {
      if (!std::holds_alternative<fw::Ack>(d)) out.push_back(d);
    }
    return out;
  };
  const auto health = [&] {
    const auto all = f.hub->device_health();
    for (const auto& h : all.devices()) {
      if (h.device_id() == "node-12") return h;
    }
    return talos::v1::Health();
  };
  const auto says_not_sensing = [&] {
    const auto h = health();
    return std::any_of(h.evidence().begin(), h.evidence().end(), [](const std::string& e) {
      return e.find("NOT SENSING") != std::string::npos;
    });
  };
  const auto start = [&](std::uint32_t version) {
    api::CampaignRequest c;
    c.set_device_id("node-12");
    c.set_version(version);
    return f.hub->start_campaign(PrincipalId("owner"), c).ok();
  };
  const auto offered = [](const std::vector<fw::Downlink>& items) -> std::uint32_t {
    for (const auto& d : items) {
      if (const auto* o = std::get_if<fw::OtaOffer>(&d)) return o->version;
    }
    return 0;
  };
  using S = fw::OtaState;

  EXPECT_TRUE(report(S::kRecovery, 0).empty());
  EXPECT_EQ(health().status(), talos::v1::HEALTH_STATUS_FAULTED);
  EXPECT_TRUE(says_not_sensing());

  ASSERT_TRUE(start(2));
  EXPECT_EQ(offered(report(S::kRecovery, 0)), 2u);
  EXPECT_FALSE(report(S::kDownloading, 0).empty());
  EXPECT_EQ(health().status(), talos::v1::HEALTH_STATUS_FAULTED);  // not "update in progress"
  EXPECT_TRUE(says_not_sensing());
  EXPECT_TRUE(report(S::kRecovery, 1).empty());  // its trial failed
  EXPECT_EQ(f.hub->campaign(node).value().state(), "rolled_back");
  for (int i = 0; i < 5; ++i) EXPECT_TRUE(report(S::kRecovery, 1).empty());

  // Another version is offered, although the last failure is still reported.
  ASSERT_TRUE(start(3));
  EXPECT_EQ(offered(report(S::kRecovery, 1)), 3u);
  EXPECT_EQ(offered(report(S::kRecovery, 1)), 3u);  // the first offer was lost
  EXPECT_FALSE(report(S::kDownloading, 0).empty());

  // Recovery goes quiet for an hour at a time: offline, but still named.
  f.clock.advance(24 * 3'600'000);
  EXPECT_EQ(health().status(), talos::v1::HEALTH_STATUS_OFFLINE);
  EXPECT_TRUE(says_not_sensing());

  // An open lid must not hide it.
  fw::DeviceEvent lid;
  lid.boot_epoch = 1;
  lid.seq = ++seq;
  lid.kind = fw::EventKind::kTamper;
  lid.flag = true;
  ASSERT_TRUE(f.hub->device_exchange(node, {lid}, 600, true).ok());
  EXPECT_EQ(health().status(), talos::v1::HEALTH_STATUS_FAULTED);
  EXPECT_TRUE(says_not_sensing());

  // Version 3 runs: its first report says so, and it's no longer in recovery.
  (void)report(S::kPendingVerify, 3);
  EXPECT_FALSE(says_not_sensing());
  (void)report(S::kIdle, 3);
  EXPECT_EQ(f.hub->campaign(node).value().state(), "done");
  EXPECT_FALSE(says_not_sensing());
}

TEST(CoapIngress, OnlyARunningReceiveLoopIsHealthy) {
  Fixture f;
  EXPECT_TRUE(f.coap->alive());  // silence from the radio is fine
  EXPECT_EQ(f.coap->problem(), std::nullopt);
  f.coap->stop();
  EXPECT_FALSE(f.coap->alive());
  EXPECT_EQ(f.coap->problem(), std::optional<std::string>("coap_not_receiving"));
  CoapServer never_started(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1, 1);
  EXPECT_FALSE(never_started.alive());
}

#ifdef __APPLE__
constexpr const char* kLoopback = "lo0";
#else
constexpr const char* kLoopback = "lo";
#endif

// Thread is IPv6 only: the real firmware reaches the hub over it. The node's
// socket is connected, so it only hears replies from the address it sent to.
TEST(CoapIngressV6, TheRealFirmwareReachesTheHubOnTheExpectedInterface) {
  for (const std::string host : {"::1", "::"}) {
    SCOPED_TRACE(host);
    Fixture f;
    CoapServer v6(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1000, 1000);
    auto port = v6.bind(host, 0, kLoopback);
    ASSERT_TRUE(port.ok()) << port.error().message;
    v6.start();
    EXPECT_EQ(v6.interface_problem(), std::nullopt);
    CoapNode n(port.value(), "::1");
    ASSERT_TRUE(n.udp.ok());
    n.node.boot();
    ASSERT_TRUE(pump_until(f, n, 2000, [&] { return journaled(*f.hub, "contact.state") >= 1; }));
    n.node.gpio.set(0, true);
    EXPECT_TRUE(pump_until(f, n, 2000, [&] { return journaled(*f.hub, "contact.opened") >= 1; }));
    EXPECT_TRUE(pump_until(f, n, 2000, [&] { return n.node.runtime().queued() == 0; }));
    EXPECT_EQ(n.link.rejected_replies(), 0u);
    EXPECT_EQ(f.hub->metrics().coap_wrong_interface.load(), 0u);
    v6.stop();
  }
}

// The Thread interface is missing (radio unplugged): the hub still starts and
// listens, says so, and takes nothing that arrives another way.
TEST(CoapIngressV6, OtherInterfacesAreDroppedAndAMissingOneIsReported) {
  Fixture f;
  CoapServer v6(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1000, 1000);
  auto port = v6.bind("::", 0, "wpan_absent0");
  ASSERT_TRUE(port.ok()) << port.error().message;
  v6.start();
  EXPECT_EQ(v6.problem(), std::nullopt);  // listening: no reason to restart the hub
  EXPECT_EQ(v6.interface_problem(), std::optional<std::string>("radio_interface_missing"));
  CoapNode n(port.value(), "::1");
  n.node.boot();
  EXPECT_TRUE(
      pump_until(f, n, 2000, [&] { return f.hub->metrics().coap_wrong_interface.load() >= 2; }));
  EXPECT_EQ(f.hub->metrics().coap_frames_ok.load(), 0u);
  EXPECT_EQ(journaled(*f.hub, "contact.state"), 0u);
  v6.stop();
}

TEST(CoapIngressV6, ABadBindIsRefused) {
  Fixture f;
  CoapServer s(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1, 1);
  EXPECT_FALSE(s.bind("0.0.0.0", 0, "wpan0").ok());  // IPv4 can't tell interfaces apart here
  EXPECT_FALSE(s.bind("not:an:address", 0).ok());
  EXPECT_FALSE(s.bind("::1", 0, std::string(64, 'x')).ok());
}

// One sender can use any address in its /64. Failed frames share a budget
// across it; replays don't, because all nodes of a mesh share one /64.
TEST(CoapIngressV6, FailuresShareTheirPrefixBudgetAndReplaysDoNot) {
  Fixture f;
  CoapServer limited(*f.hub, DeviceKeyMap{{"node-12", kNodeKey}}, 1, 2);
  const std::vector<std::uint8_t> wrong(16, 0xAA);
  auto peer = [](int i) { return "[fd00:1::" + std::to_string(i + 1) + "]:5683"; };
  int refused = 0;
  for (int i = 0; i < 20; ++i) {
    refused +=
        reply_code(limited.handle(request("node-12", wrong, static_cast<std::uint16_t>(100 + i), 1),
                                  peer(i))) == coap::kTooManyRequests;
  }
  EXPECT_GE(refused, 17);
  // Another prefix, and the same link-local address on another link, have their own.
  EXPECT_EQ(reply_code(limited.handle(request("node-12", wrong, 200, 1), "[fd00:2::1]:5683")),
            coap::kUnauthorized);
  EXPECT_EQ(reply_code(limited.handle(request("node-12", wrong, 201, 1), "[fe80::1%4]:5683")),
            coap::kUnauthorized);
  EXPECT_EQ(reply_code(limited.handle(request("node-12", wrong, 202, 1), "[fe80::1%5]:5683")),
            coap::kUnauthorized);
  // The genuine node, in the flooder's own /64, gets through. Its frame
  // replayed by a neighbour exhausts the neighbour's budget, not its own.
  ASSERT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 300, 1), peer(50))),
            coap::kChanged);
  int throttled = 0;
  for (int i = 0; i < 20; ++i) {
    throttled += reply_code(limited.handle(
                     request("node-12", kNodeKey, static_cast<std::uint16_t>(400 + i), 1),
                     peer(60))) == coap::kTooManyRequests;
  }
  EXPECT_GE(throttled, 17);
  EXPECT_EQ(reply_code(limited.handle(request("node-12", kNodeKey, 500, 1), peer(50))),
            coap::kChanged);  // its own retransmission still gets its ACK
}

// One event of a frame can't be stored: none is ACKed, and the retry stores
// only what was missing.
TEST(CoapIngress, MixedFrameFailureRetriesSafely) {
  Fixture f;
  fw::DeviceEvent beat;
  beat.boot_epoch = 1;
  beat.seq = 1;
  beat.kind = fw::EventKind::kHeartbeat;
  beat.a = 3'900;
  fw::DeviceEvent beat2 = beat;
  beat2.seq = 2;
  f.flaky->fail_at = 2;  // the second event's only append
  const auto failed = f.hub->device_exchange(DeviceId("node-12"), {beat, beat2}, 512);
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "storage_error");
  EXPECT_EQ(journaled(*f.hub, "device.heartbeat"), 1u);
  const auto retried = f.hub->device_exchange(DeviceId("node-12"), {beat, beat2}, 512);
  ASSERT_TRUE(retried.ok());
  int acks = 0;
  for (const auto& d : retried.value()) acks += std::holds_alternative<fw::Ack>(d);
  EXPECT_EQ(acks, 2);
  EXPECT_EQ(journaled(*f.hub, "device.heartbeat"), 2u);
}

// The real firmware keeps a door opening while the hub's disk is full, and the
// hub alarms once when it can store again.
TEST(CoapIngress, DiskFullRetainsTheOpeningUntilRecovery) {
  Fixture f(door_alarm());
  CoapNode n(f.port);
  n.node.boot();
  ASSERT_TRUE(pump_until(f, n, 2000, [&] { return journaled(*f.hub, "contact.state") >= 1; }));
  f.flaky->fail = true;
  n.node.gpio.set(0, true);
  ASSERT_TRUE(pump_until(f, n, 2000, [&] {
    return f.hub->metrics().coap_storage_unavailable.load() >= 2;  // sent, refused, sent again
  }));
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 0u);
  f.flaky->fail = false;
  EXPECT_TRUE(pump_until(f, n, 4000, [&] { return journaled(*f.hub, "contact.opened") >= 1; }));
  pump(f, n, 100);
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 1u);
  EXPECT_EQ(f.hub->take_commands(DeviceId("patio_speaker")).commands_size(), 1);
}

// Red team #10 (a9_cache.py): junk from a spoofed source using the node's
// upcoming message ids must not poison the reply the node gets.
TEST(CoapIngress, SpoofedDatagramsCannotPoisonTheRetransmissionCache) {
  Fixture f;
  const std::string node = "10.0.0.12:5683";
  for (std::uint16_t mid = 50; mid < 55; ++mid) {
    coap::Message junk;
    junk.type = coap::Type::kCon;
    junk.code = coap::kPost;
    junk.message_id = mid;
    junk.token_len = 1;
    junk.token[0] = 0xee;
    std::vector<std::uint8_t> bytes(64);
    bytes.resize(coap::build(junk, bytes.data(), bytes.size()));
    EXPECT_EQ(reply_code(f.coap->handle(bytes, node)), coap::kNotFound);
  }
  const auto genuine = f.coap->handle(request("node-12", kNodeKey, 52, 1), node);
  coap::Message m;
  ASSERT_TRUE(coap::parse(genuine.data(), genuine.size(), m));
  EXPECT_EQ(m.code, coap::kChanged);
  EXPECT_EQ(m.token[0], 7);  // the node's own token, not the attacker's
  EXPECT_EQ(journaled(*f.hub, "contact.opened"), 1u);
}

// Red team #5 (a13_fw.py): importing another board's release with the same
// version must not change what a scheduled campaign offers, and releases are
// never replaced.
TEST(CoapIngress, ImportingAnotherBoardsReleaseCannotChangeAScheduledCampaign) {
  auto kp = generate_keypair();
  ASSERT_TRUE(kp.ok());
  sv::HubConfig extra;
  auto* key = extra.add_firmware_signing_keys();
  key->set_key_id("owner-2026");
  key->set_public_key_hex(kp.value().public_key_hex);
  Fixture f(extra);
  auto make = [&](const std::string& board, const std::string& version, char fill) {
    talos::v1::FirmwareRelease m;
    m.set_board_id(board);
    m.set_board_revision("rev-a");
    m.set_version(version);
    const std::string image(fill == 'A' ? 1000 : 2000, fill);
    EXPECT_TRUE(sign_release(m, image, kp.value().seed_hex, "owner-2026"));
    return std::pair{m, image};
  };
  auto [a, image_a] = make("sensor_node_v2", "7", 'A');
  ASSERT_TRUE(f.hub->import_firmware(PrincipalId("owner"), a, image_a));
  api::CampaignRequest c;
  c.set_device_id("node-12");
  c.set_version(7);
  ASSERT_TRUE(f.hub->start_campaign(PrincipalId("owner"), c).ok());
  auto [b, image_b] = make("other_board_v9", "7", 'B');
  ASSERT_TRUE(f.hub->import_firmware(PrincipalId("owner"), b, image_b));  // its own key
  // Same board, same version again: never replaced.
  auto [a2, image_a2] = make("sensor_node_v2", "7", 'C');
  EXPECT_EQ(f.hub->import_firmware(PrincipalId("owner"), a2, image_a2).error().code, "conflict");
  // A wrapping version string is refused, not read as 7.
  auto [wrap, image_w] = make("sensor_node_v2", "4294967303", 'B');
  EXPECT_EQ(f.hub->import_firmware(PrincipalId("owner"), wrap, image_w).error().code,
            "invalid_release");

  fw::DeviceEvent idle;
  idle.boot_epoch = 1;
  idle.seq = 1;
  idle.kind = fw::EventKind::kOtaStatus;
  idle.a = 0;  // idle, running version 1
  idle.b = 1;
  const auto items = f.hub->device_exchange(DeviceId("node-12"), {idle}, 1024).value();
  bool offered = false;
  for (const auto& d : items) {
    if (const auto* o = std::get_if<fw::OtaOffer>(&d)) {
      offered = true;
      EXPECT_EQ(o->size, image_a.size());  // release A, not B or C
    }
  }
  EXPECT_TRUE(offered);
}

TEST(FirmwareStore, VersionsParseStrictlyWithoutWrapping) {
  EXPECT_EQ(parse_release_version("7").value(), 7u);
  EXPECT_EQ(parse_release_version("4294967295").value(), 0xFFFF'FFFFu);
  EXPECT_FALSE(parse_release_version("4294967296"));
  EXPECT_FALSE(parse_release_version("4294967303"));
  EXPECT_FALSE(parse_release_version("0"));
  EXPECT_FALSE(parse_release_version(""));
  EXPECT_FALSE(parse_release_version("+7"));
  EXPECT_FALSE(parse_release_version("12345678901"));
}

// The bench path before Thread: the node's CoAP datagrams travel as "@F <base64>" console
// lines; a host relay (tools/hil serial_bridge.py on a real board) moves them to the hub's
// UDP port and writes the replies back as lines.
struct SerialRelayNode {
  struct ToHost final : fw::ILineSink {
    std::vector<std::string> lines;
    void write(const char* s, std::size_t n) override { lines.emplace_back(s, n); }
  };
  struct ToNode final : fw::ILineSink {
    fw::SerialDatagram* node_side = nullptr;
    void write(const char* s, std::size_t n) override { node_side->push_line(s, n); }
  };

  explicit SerialRelayNode(int port)
      : udp("127.0.0.1", static_cast<std::uint16_t>(port)),
        node_net(to_host),
        host_net(to_node),
        link(node_net, provisioned_store()),
        node(fw::sim::default_board(), 64 * 1024, &link) {
    to_node.node_side = &node_net;
    node.poll_link = true;
    node.insert(0, fw::ModuleCode::kReedContact);
  }

  fw::sim::Store& provisioned_store() {
    fw::DeviceIdentity id;
    std::strcpy(id.device_id, "node-12");
    id.key_len = static_cast<std::uint8_t>(kNodeKey.size());
    std::copy(kNodeKey.begin(), kNodeKey.end(), id.key);
    fw::save_identity(identity_store, id);
    return identity_store;
  }

  // What the host bridge does each tick: frames to UDP, UDP replies to frames.
  void relay() {
    std::uint8_t buf[fw::SerialDatagram::kMaxDatagram];
    for (const auto& line : to_host.lines) {
      if (host_net.push_line(line.data(), line.size())) {
        while (const auto n = host_net.receive(buf, sizeof buf)) udp.send(buf, n);
      }
    }
    to_host.lines.clear();
    while (const auto n = udp.receive(buf, sizeof buf)) host_net.send(buf, n);
  }

  fw::sim::Store identity_store;
  ToHost to_host;
  ToNode to_node;
  fw::sim::UdpDatagram udp;
  fw::SerialDatagram node_net;
  fw::SerialDatagram host_net;
  fw::ProvisionedLink link;
  fw::sim::Node node;
};

TEST(CoapIngress, SerialConsoleFramesReachTheHubAndAcksComeBack) {
  Fixture f;
  SerialRelayNode n(f.port);
  ASSERT_TRUE(n.link.provisioned());
  n.node.boot();
  auto tick = [&](int ticks) {
    for (int i = 0; i < ticks; ++i) {
      n.node.run_for(10);
      n.relay();
      f.clock.advance(10);
      std::this_thread::sleep_for(std::chrono::microseconds(300));
    }
  };
  tick(50);
  n.node.gpio.set(0, true);  // door opens
  bool seen = false;
  for (int i = 0; i < 400 && !seen; ++i) {
    tick(1);
    seen = journaled(*f.hub, "contact.opened") == 1;
  }
  EXPECT_TRUE(seen);
  for (int i = 0; i < 400 && n.node.runtime().queued() > 0; ++i) tick(1);
  EXPECT_EQ(n.node.runtime().queued(), 0u);  // every event ACKed through the console path
}

}  // namespace
}  // namespace talos::server
