// CoAP/UDP device ingress (ADR 0014). Thread border routers forward node
// traffic here. Per request: CoAP parse -> per-device key -> HMAC-verified
// frame -> per-device token bucket (authenticated frames only) ->
// HubService::device_exchange -> authenticated piggybacked reply. Frames that
// fail authentication spend a separate per-peer bucket, so forged traffic
// for a device id can never throttle that device's genuine frames.
// Only FRESH verified frames (carrying an event the hub has not seen, and a
// tag not seen recently) spend the device's bucket; a replayed or
// retransmitted frame spends a per-peer replay bucket instead, so a LAN
// attacker replaying a sniffed frame mutes only itself (red team #3).
// A retransmitted CON gets the cached reply instead of being processed
// twice; only replies to authenticated requests are cached, keyed by peer
// and message id and matched on the identical request bytes, so a spoofed
// datagram can never poison what the real node receives (red team #10).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/base/result.h"
#include "server/hub_service.h"

namespace talos::server {

using DeviceKeyMap = std::map<std::string, std::vector<std::uint8_t>>;

// Loads a DeviceKeys YAML file; every device must exist in the property and
// keys must be at least 16 bytes.
Result<DeviceKeyMap> load_device_keys(const std::string& path, const Property& property);

class CoapServer {
 public:
  CoapServer(HubService& hub, DeviceKeyMap keys, std::uint32_t rate_per_second,
             std::uint32_t burst);
  ~CoapServer();
  CoapServer(const CoapServer&) = delete;
  CoapServer& operator=(const CoapServer&) = delete;

  // Binds UDP; port 0 picks a free port. Returns the bound port. `host` is an
  // IPv4 or IPv6 address (an IPv6 socket takes no IPv4 traffic). With
  // `interface`, which needs IPv6, datagrams that arrived on any other
  // interface are dropped (ADR 0021). It is checked by name per datagram, not
  // bound: binding would fail the whole hub when the Thread radio is
  // unplugged, and go deaf when its interface is recreated.
  Result<int> bind(const std::string& host, int port, const std::string& interface = {});
  void start();
  // True while the receive loop is turning over (it wakes every 200 ms even
  // with no traffic). False when it has hung, died or was never started.
  bool alive() const;
  // Health probe: "coap_not_receiving" when not alive, or when the socket
  // keeps failing. Silence from the radio is not a problem here.
  std::optional<std::string> problem() const;
  // Health probe: "radio_interface_missing" while `interface` doesn't exist.
  std::optional<std::string> interface_problem() const;
  void stop();

  // Exposed for tests: handles one datagram and returns the reply bytes.
  // `peer` is "1.2.3.4:5683" or "[fd00::1]:5683" ("[fe80::1%4]:5683" when
  // link-local: the same address on two links is two peers).
  std::vector<std::uint8_t> handle(const std::vector<std::uint8_t>& datagram,
                                   const std::string& peer);

 private:
  void loop();
  struct Bucket {
    double tokens = 0;
    std::chrono::steady_clock::time_point last;
  };
  bool allow(std::map<std::string, Bucket>& buckets, const std::string& key);
  struct CachedReply {
    std::string peer;
    std::uint16_t message_id;
    std::vector<std::uint8_t> request;  // exact bytes of the authenticated request
    std::vector<std::uint8_t> reply;
  };
  // Recently seen uplink tags per device (bounded), for replay detection.
  bool tag_seen(const std::string& device, std::uint64_t tag) const;
  void remember_tag(const std::string& device, std::uint64_t tag);
  struct RecentTags {
    std::deque<std::uint64_t> order;
    std::set<std::uint64_t> tags;
  };
  static constexpr std::size_t kRecentTags = 256;
  static constexpr std::int64_t kStalledMs = 5'000;
  static constexpr int kFailingAfter = 10;  // receive errors in a row

  HubService& hub_;
  DeviceKeyMap keys_;
  double rate_;
  double burst_;
  std::map<std::string, Bucket> buckets_;          // authenticated, per device
  std::map<std::string, Bucket> failure_buckets_;  // failed auth, per peer host
  std::map<std::string, Bucket> replay_buckets_;   // verified but stale, per peer host
  std::map<std::string, RecentTags> recent_tags_;  // per device
  std::deque<CachedReply> cache_;
  int fd_ = -1;
  bool ipv6_ = false;
  std::string interface_;  // empty: any
  std::atomic<bool> running_{false};
  std::atomic<std::int64_t> last_turn_ms_{0};  // steady clock; 0 = never started
  std::atomic<int> receive_errors_{0};         // in a row
  std::thread thread_;
};

}  // namespace talos::server
