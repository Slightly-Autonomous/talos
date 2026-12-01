// macOS declares IPV6_RECVPKTINFO (RFC 3542) only with this, before any include.
#define __APPLE_USE_RFC_3542
#include "server/coap_server.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <optional>

#include "codec/yaml_loader.h"
#include "common/coap/coap.h"
#include "firmware/portable/wire.h"
#include "server/release_signing.h"

namespace talos::server {

namespace {
constexpr std::size_t kCacheSize = 256;
constexpr std::size_t kMaxBuckets = 4096;
constexpr std::size_t kReplyCap = 1152;
// Leave room for the CoAP header, token and payload marker.
constexpr std::size_t kDownlinkBudget = fw::wire::kMaxFrame - 2 - fw::wire::kTagLen;
}  // namespace

Result<DeviceKeyMap> load_device_keys(const std::string& path, const Property& property) {
  talos::server::v1::DeviceKeys file;
  if (Status s = codec::load_yaml_file(path, file); !s) return s.error();
  DeviceKeyMap out;
  for (const auto& k : file.keys()) {
    if (!property.find_device(DeviceId(k.device_id()))) {
      return Error{"invalid_config", "device key for unknown device " + k.device_id()};
    }
    std::vector<std::uint8_t> key;
    if (!from_hex(k.key_hex(), key) || key.size() < 16) {
      return Error{"invalid_config",
                   "device " + k.device_id() + ": key must be >= 16 bytes of hex"};
    }
    out[k.device_id()] = std::move(key);
  }
  return out;
}

CoapServer::CoapServer(HubService& hub, DeviceKeyMap keys, std::uint32_t rate, std::uint32_t burst)
    : hub_(hub),
      keys_(std::move(keys)),
      rate_(rate > 0 ? rate : 20),
      burst_(burst > 0 ? burst : 40) {}

CoapServer::~CoapServer() { stop(); }

Result<int> CoapServer::bind(const std::string& host, int port, const std::string& interface) {
  ipv6_ = host.find(':') != std::string::npos;
  if (!interface.empty() && !ipv6_) {
    return Error{"bind_failed", "coap.interface needs an IPv6 listen_host (usually \"::\")"};
  }
  if (interface.size() >= IF_NAMESIZE) return Error{"bind_failed", "coap.interface is too long"};
  interface_ = interface;
  fd_ = ::socket(ipv6_ ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
  if (fd_ < 0) return Error{"bind_failed", "socket"};
  auto failed = [&](const std::string& what) -> Result<int> {
    ::close(fd_);
    fd_ = -1;
    return Error{"bind_failed", what};
  };
  sockaddr_storage addr{};
  socklen_t len = 0;
  if (ipv6_) {
    const int on = 1;
    // V6ONLY: IPv4 peers must not appear as mapped addresses. PKTINFO: which
    // interface and address each datagram came in on.
    if (::setsockopt(fd_, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on) != 0 ||
        ::setsockopt(fd_, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof on) != 0) {
      return failed("IPv6 socket options");
    }
    auto& a = reinterpret_cast<sockaddr_in6&>(addr);
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(static_cast<std::uint16_t>(port));
    len = sizeof a;
    if (::inet_pton(AF_INET6, host.c_str(), &a.sin6_addr) != 1) return failed(host);
  } else {
    auto& a = reinterpret_cast<sockaddr_in&>(addr);
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    len = sizeof a;
    if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) return failed(host);
  }
  if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
    return failed(host + ":" + std::to_string(port));
  }
  timeval tv{0, 200'000};  // wake regularly to notice stop()
  ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
  return static_cast<int>(ntohs(ipv6_ ? reinterpret_cast<sockaddr_in6&>(addr).sin6_port
                                      : reinterpret_cast<sockaddr_in&>(addr).sin_port));
}

std::optional<std::string> CoapServer::interface_problem() const {
  if (interface_.empty() || ::if_nametoindex(interface_.c_str()) != 0) return std::nullopt;
  return "radio_interface_missing";
}

namespace {
std::int64_t steady_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
}  // namespace

void CoapServer::start() {
  running_ = true;
  last_turn_ms_ = steady_ms();
  thread_ = std::thread([this] { loop(); });
}

void CoapServer::stop() {
  running_ = false;
  if (thread_.joinable()) thread_.join();
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

bool CoapServer::alive() const {
  const auto last = last_turn_ms_.load();
  return running_ && last != 0 && steady_ms() - last < kStalledMs;
}

std::optional<std::string> CoapServer::problem() const {
  if (alive() && receive_errors_ < kFailingAfter) return std::nullopt;
  return "coap_not_receiving";
}

void CoapServer::loop() {
  std::vector<std::uint8_t> buf(2048);
  while (running_) {
    last_turn_ms_ = steady_ms();
    sockaddr_storage from{};
    alignas(cmsghdr) unsigned char control[256];
    iovec iov{buf.data(), buf.size()};
    msghdr msg{};
    msg.msg_name = &from;
    msg.msg_namelen = sizeof from;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    const ssize_t n = ::recvmsg(fd_, &msg, 0);
    if (n < 0) {
      // The timeout that lets this loop notice stop() is not an error.
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        if (errno != EINTR) receive_errors_ = 0;
        continue;
      }
      ++hub_.metrics().coap_receive_errors;
      if (receive_errors_ < kFailingAfter) ++receive_errors_;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));  // don't spin
      continue;
    }
    receive_errors_ = 0;
    if (n == 0) continue;
    if (msg.msg_flags & MSG_TRUNC) continue;  // larger than any frame we accept
    std::optional<in6_pktinfo> local;
    std::string peer;
    if (ipv6_) {
      for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
          local.emplace();
          std::memcpy(&*local, CMSG_DATA(c), sizeof *local);
        }
      }
      if (!interface_.empty()) {
        char name[IF_NAMESIZE] = {};
        if (!local || !::if_indextoname(local->ipi6_ifindex, name) || interface_ != name) {
          ++hub_.metrics().coap_wrong_interface;
          continue;
        }
      }
      if (local && IN6_IS_ADDR_MULTICAST(&local->ipi6_addr)) continue;  // never answer those
      const auto& a = reinterpret_cast<const sockaddr_in6&>(from);
      char ip[INET6_ADDRSTRLEN] = {};
      ::inet_ntop(AF_INET6, &a.sin6_addr, ip, sizeof ip);
      peer = std::string("[") + ip;
      if (a.sin6_scope_id != 0) peer += "%" + std::to_string(a.sin6_scope_id);
      peer += "]:" + std::to_string(ntohs(a.sin6_port));
    } else {
      const auto& a = reinterpret_cast<const sockaddr_in&>(from);
      char ip[INET_ADDRSTRLEN] = {};
      ::inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
      peer = std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
    }
    auto reply = handle({buf.begin(), buf.begin() + n}, peer);
    if (reply.empty()) continue;
    // Answer from the address the node sent to. A host with several addresses
    // could pick another, and the node would drop a reply from a stranger.
    iovec out{reply.data(), reply.size()};
    msghdr answer{};
    answer.msg_name = &from;
    answer.msg_namelen = msg.msg_namelen;
    answer.msg_iov = &out;
    answer.msg_iovlen = 1;
    alignas(cmsghdr) unsigned char source[CMSG_SPACE(sizeof(in6_pktinfo))] = {};
    if (local) {
      answer.msg_control = source;
      answer.msg_controllen = sizeof source;
      cmsghdr* c = CMSG_FIRSTHDR(&answer);
      c->cmsg_level = IPPROTO_IPV6;
      c->cmsg_type = IPV6_PKTINFO;
      c->cmsg_len = CMSG_LEN(sizeof(in6_pktinfo));
      std::memcpy(CMSG_DATA(c), &*local, sizeof *local);
    }
    ::sendmsg(fd_, &answer, 0);
  }
}

namespace {
// The bucket for frames that fail authentication. An IPv6 sender can use any
// address in its /64, so those share one. It never limits a genuine node:
// only frames without a valid tag spend it. (Replays stay per address: every
// node of a Thread mesh shares a /64, and one replayer must not cost the
// others their ACKs.)
std::string failure_key(const std::string& peer_host) {
  if (peer_host.empty() || peer_host.front() != '[') return peer_host;
  const auto end = peer_host.find_first_of("%]");
  in6_addr a{};
  if (end == std::string::npos ||
      ::inet_pton(AF_INET6, peer_host.substr(1, end - 1).c_str(), &a) != 1) {
    return peer_host;
  }
  std::memset(a.s6_addr + 8, 0, 8);
  char prefix[INET6_ADDRSTRLEN] = {};
  ::inet_ntop(AF_INET6, &a, prefix, sizeof prefix);
  return std::string(prefix) + "/64" + peer_host.substr(end);
}
}  // namespace

bool CoapServer::allow(std::map<std::string, Bucket>& buckets, const std::string& key) {
  const auto now = std::chrono::steady_clock::now();
  // Bound the unauthenticated map: spoofed peers must not grow it forever.
  if (buckets.size() >= kMaxBuckets && !buckets.contains(key)) buckets.clear();
  auto [it, inserted] = buckets.try_emplace(key, Bucket{burst_, now});
  Bucket& b = it->second;
  if (!inserted) {
    const double dt = std::chrono::duration<double>(now - b.last).count();
    b.tokens = std::min(burst_, b.tokens + dt * rate_);
    b.last = now;
  }
  if (b.tokens < 1.0) return false;
  b.tokens -= 1.0;
  return true;
}

std::vector<std::uint8_t> CoapServer::handle(const std::vector<std::uint8_t>& datagram,
                                             const std::string& peer) {
  coap::Message req;
  if (!coap::parse(datagram.data(), datagram.size(), req) ||
      (req.type != coap::Type::kCon && req.type != coap::Type::kNon)) {
    ++hub_.metrics().coap_bad_request;
    return {};  // not CoAP we answer: drop silently
  }
  for (const auto& c : cache_) {
    // Identical bytes from the same peer and message id as a request that
    // already authenticated: a retransmission, so the same answer.
    if (c.peer == peer && c.message_id == req.message_id && c.request == datagram) {
      ++hub_.metrics().coap_duplicate_messages;
      return c.reply;
    }
  }
  coap::Message rsp;
  rsp.type = req.type == coap::Type::kCon ? coap::Type::kAck : coap::Type::kNon;
  rsp.message_id = req.message_id;
  rsp.token_len = req.token_len;
  rsp.token = req.token;
  std::array<std::uint8_t, fw::wire::kMaxFrame> payload{};

  // Only replies to authenticated requests are cached (`authenticated`).
  auto reply = [&](std::uint8_t code, std::size_t payload_len, bool authenticated = false) {
    rsp.code = code;
    rsp.payload = payload_len ? payload.data() : nullptr;
    rsp.payload_len = payload_len;
    std::vector<std::uint8_t> out(kReplyCap);
    out.resize(coap::build(rsp, out.data(), out.size()));
    if (authenticated && req.type == coap::Type::kCon) {
      cache_.push_back({peer, req.message_id, datagram, out});
      while (cache_.size() > kCacheSize) cache_.pop_front();
    }
    return out;
  };

  if (req.code != coap::kPost || req.path_count != 3 || req.segment(0) != "d" ||
      req.segment(2) != "e") {
    ++hub_.metrics().coap_bad_request;
    return reply(coap::kNotFound, 0);
  }
  const std::string device(req.segment(1));
  // Authenticate first (M2): the device id in the Uri-Path is unauthenticated,
  // so charging its bucket before the HMAC check would let anyone mute a node.
  // Frames that fail authentication spend a separate per-peer bucket instead.
  const std::string peer_host = peer.substr(0, peer.rfind(':'));
  auto unauthorized = [&] {
    if (!allow(failure_buckets_, failure_key(peer_host))) {
      ++hub_.metrics().coap_rate_limited;
      return reply(coap::kTooManyRequests, 0);
    }
    ++hub_.metrics().coap_auth_failed;
    return reply(coap::kUnauthorized, 0);
  };
  auto key_it = keys_.find(device);
  if (key_it == keys_.end()) return unauthorized();
  const fw::wire::Key key{key_it->second.data(), key_it->second.size()};
  std::vector<fw::DeviceEvent> events;
  fw::wire::Tag request_tag{};
  const auto err = fw::wire::decode_uplink(req.payload, req.payload_len, key, &request_tag,
                                           [&](const fw::DeviceEvent& e) { events.push_back(e); });
  if (err == fw::wire::DecodeError::kBadTag) return unauthorized();
  if (err != fw::wire::DecodeError::kNone) {
    ++hub_.metrics().coap_bad_request;
    return reply(coap::kBadRequest, 0);
  }
  // An HMAC proves origin, not freshness. Only a frame with a new tag and at
  // least one unseen event spends the device's budget; a replay (or the
  // node's own retransmission) spends the sender's replay bucket.
  std::uint64_t tag = 0;
  for (std::size_t i = 0; i < sizeof tag && i < request_tag.size(); ++i) {
    tag = (tag << 8) | request_tag[i];
  }
  const bool fresh = !tag_seen(device, tag) && hub_.uplink_is_fresh(DeviceId(device), events);
  if (!allow(fresh ? buckets_ : replay_buckets_, fresh ? device : peer_host)) {
    ++hub_.metrics().coap_rate_limited;
    return reply(coap::kTooManyRequests, 0);
  }
  const auto exchanged = hub_.device_exchange(DeviceId(device), events, kDownlinkBudget, fresh);
  if (!exchanged) {
    // Nothing is ACKed, cached or remembered: the node keeps its events, and
    // its retry (even of the identical datagram) is handled as a new frame.
    ++hub_.metrics().coap_storage_unavailable;
    return reply(coap::kServiceUnavailable, 0);
  }
  const auto& items = exchanged.value();
  remember_tag(device, tag);  // only once handled, so a refused frame can be retried
  if (!fresh) ++hub_.metrics().coap_replayed;
  ++hub_.metrics().coap_frames_ok;
  fw::wire::DownlinkWriter w(payload.data(), payload.size());
  for (const auto& d : items) {
    if (!w.add(d)) break;
  }
  const std::size_t n = w.finish(key, request_tag);
  return reply(coap::kChanged, n, /*authenticated=*/true);
}

bool CoapServer::tag_seen(const std::string& device, std::uint64_t tag) const {
  auto it = recent_tags_.find(device);
  return it != recent_tags_.end() && it->second.tags.contains(tag);
}

void CoapServer::remember_tag(const std::string& device, std::uint64_t tag) {
  // keys_ bounds the device set, so this map stays bounded too.
  RecentTags& r = recent_tags_[device];
  if (!r.tags.insert(tag).second) return;
  r.order.push_back(tag);
  while (r.order.size() > kRecentTags) {
    r.tags.erase(r.order.front());
    r.order.pop_front();
  }
}

}  // namespace talos::server
