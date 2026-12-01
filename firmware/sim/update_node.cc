// One board's firmware as a program of its own, so that DIFFERENT BUILDS of it
// can take turns on one board's storage (firmware/tests/update_chain.py, ADR
// 0021 stage 1d). The state file is the board: NVS, app slots, proof space,
// boot records, eFuse and the memory that survives a crash. It is rewritten
// whole after each change, so killing the program is like cutting the power.
//
//   update_node init <state> <device id> <key hex> <image>   a new board, set up
//   update_node reset <state>       the bootloader (it is never updated): prints what starts
//   update_node run <state> <cause> <hub> <port> <speed> [no-proof-writes]
//       runs whatever the bootloader chose, until it resets. <cause>: power,
//       software or crash. <speed>: how much faster than real time.
//   update_node image <version> <name> <out>   an image that says which program it is
//
// An image here isn't code: it names the program the test starts for it, and
// ends in a hash of the rest, which the bootloader checks over the whole image.
//
// The state file's format is fixed: programs built from different commits share
// it. Add new kinds of record; never change these. Unknown ones are ignored.
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/sha256/sha256.h"
#include "firmware/portable/serial_link.h"
#include "firmware/portable/thread_config.h"
#include "firmware/sim/udp_datagram.h"
#include "firmware/sim/virtual_board.h"

namespace {

using namespace talos::fw;
using Bytes = std::vector<std::uint8_t>;

constexpr std::string_view kImageMagic = "TLSIMAGE";
constexpr std::size_t kImageSize = 6'000;
constexpr std::size_t kNameLen = 16;
constexpr std::uint32_t kFlash = 64 * 1024;
constexpr int kResetExit = 10;  // the board reset

void put32(Bytes& out, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
std::uint32_t get32(const std::uint8_t* p) {
  std::uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
  return v;
}

Bytes make_image(std::uint32_t version, const std::string& name) {
  Bytes out(kImageMagic.begin(), kImageMagic.end());
  put32(out, version);
  for (std::size_t i = 0; i < kNameLen; ++i) {
    out.push_back(i < name.size() ? static_cast<std::uint8_t>(name[i]) : std::uint8_t{0});
  }
  while (out.size() < kImageSize - 32) {
    out.push_back(static_cast<std::uint8_t>(out.size() * 31 + version));
  }
  const auto hash =
      talos::sha256(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()));
  out.insert(out.end(), hash.begin(), hash.end());
  return out;
}

bool image_ok(const Bytes& slot) {
  if (slot.size() < kImageSize ||
      !std::equal(kImageMagic.begin(), kImageMagic.end(), slot.begin())) {
    return false;
  }
  const auto hash =
      talos::sha256(std::string_view(reinterpret_cast<const char*>(slot.data()), kImageSize - 32));
  return std::equal(hash.begin(), hash.end(), slot.begin() + (kImageSize - 32));
}

std::uint32_t image_version(const Bytes& slot) { return get32(slot.data() + kImageMagic.size()); }
std::string image_name(const Bytes& slot) {
  const char* p = reinterpret_cast<const char*>(slot.data()) + kImageMagic.size() + 4;
  return std::string(p, strnlen(p, kNameLen));
}

// --- the state file: records of <kind> <key> <length, 4 bytes> <data> ---
enum Kind : std::uint8_t {
  kStore = 1,
  kSlot = 2,
  kRecords = 3,
  kRunning = 4,
  kEfuse = 5,
  kCrash = 6
};
constexpr std::string_view kStateMagic = "TALOS-SIM-STATE-1\n";

Bytes save_state(sim::Node& n) {
  Bytes out(kStateMagic.begin(), kStateMagic.end());
  const auto add = [&out](Kind kind, std::uint8_t key, const std::uint8_t* data, std::size_t len) {
    out.push_back(kind);
    out.push_back(key);
    put32(out, static_cast<std::uint32_t>(len));
    out.insert(out.end(), data, data + len);
  };
  for (const auto& [key, value] : n.store.contents()) {
    add(kStore, static_cast<std::uint8_t>(key), value.data(), value.size());
  }
  for (std::uint8_t i = 0; i < 3; ++i) add(kSlot, i, n.flash.raw(i).data(), n.flash.raw(i).size());
  for (std::uint8_t i = 0; i < 2; ++i) {
    Bytes r;
    put32(r, n.flash.boot.records[i].seq);
    r.push_back(static_cast<std::uint8_t>(n.flash.boot.records[i].state));
    add(kRecords, i, r.data(), r.size());
  }
  const std::uint8_t running = n.flash.boot.running().value_or(0xFF);
  add(kRunning, 0, &running, 1);
  Bytes efuse;
  put32(efuse, n.flash.boot.efuse);
  add(kEfuse, 0, efuse.data(), efuse.size());
  add(kCrash, 0, n.sleep.crash_ram.data(), n.sleep.crash_ram.size());
  return out;
}

bool load_state(sim::Node& n, const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  const Bytes b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (b.size() < kStateMagic.size() ||
      !std::equal(kStateMagic.begin(), kStateMagic.end(), b.begin())) {
    return false;
  }
  for (std::size_t at = kStateMagic.size(); at < b.size();) {
    if (b.size() - at < 6) return false;
    const std::uint8_t kind = b[at];
    const std::uint8_t key = b[at + 1];
    const std::size_t len = get32(&b[at + 2]);
    at += 6;
    if (b.size() - at < len) return false;
    const std::uint8_t* data = b.data() + at;
    if (kind == kStore) {
      n.store.load(static_cast<StoreKey>(key), Bytes(data, data + len));
    } else if (kind == kSlot && key < 3 && len == n.flash.raw(key).size()) {
      std::copy_n(data, len, n.flash.raw(key).begin());
    } else if (kind == kRecords && key < 2 && len == 5) {
      n.flash.boot.records[key] = {get32(data), static_cast<sim::BootModel::State>(data[4])};
    } else if (kind == kRunning && len == 1) {
      n.flash.boot.resume(data[0] == 0xFF ? std::nullopt : std::optional<std::uint8_t>(data[0]));
    } else if (kind == kEfuse && len == 4) {
      n.flash.boot.efuse = get32(data);
    } else if (kind == kCrash && len == n.sleep.crash_ram.size()) {
      std::copy_n(data, len, n.sleep.crash_ram.begin());
    }
    at += len;
  }
  n.flash.image_check = image_ok;
  n.flash.recovery_installed = true;
  n.flash.read_version = image_version;  // read each time: a download replaces the image
  return true;
}

bool write_file(const std::string& path, const Bytes& data) {
  const std::string tmp = path + ".tmp";
  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  out.close();
  return out.good() && std::rename(tmp.c_str(), path.c_str()) == 0;
}

// Built from the stored identity at each start, as on a real board.
class StoredLink final : public ILink {
 public:
  bool send(const DeviceEvent& e) override { return link && link->send(e); }
  std::optional<Downlink> receive() override { return link ? link->receive() : std::nullopt; }
  std::optional<ProvisionedLink> link;
};

int init(const std::string& state, const std::string& device, const std::string& hex,
         const std::string& image) {
  DeviceIdentity id;
  if (device.empty() || device.size() > DeviceIdentity::kMaxId || hex.empty() || hex.size() % 2 ||
      hex.size() / 2 > DeviceIdentity::kMaxKey) {
    return 2;
  }
  std::memcpy(id.device_id, device.data(), device.size());
  for (std::size_t i = 0; i < hex.size() / 2; ++i) {
    id.key[i] = static_cast<std::uint8_t>(std::strtoul(hex.substr(2 * i, 2).c_str(), nullptr, 16));
  }
  id.key_len = static_cast<std::uint8_t>(hex.size() / 2);
  ThreadConfig thread;
  thread.dataset_len = 32;
  for (std::size_t i = 0; i < 32; ++i) thread.dataset[i] = static_cast<std::uint8_t>(i + 1);
  std::memcpy(thread.hub_address.data(), "fd00::1", 8);

  sim::Node n(sim::default_board(), kFlash);
  std::ifstream in(image, std::ios::binary);
  const Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (bytes.size() != kImageSize || !save_identity(n.store, id) ||
      !save_thread_config(n.store, thread)) {
    return 2;
  }
  std::fill(n.flash.raw(0).begin(), n.flash.raw(0).end(), std::uint8_t{0xFF});
  std::copy(bytes.begin(), bytes.end(), n.flash.raw(0).begin());
  n.flash.boot.records = {};  // as flashed: no slot chosen yet
  n.flash.boot.resume(std::nullopt);
  return write_file(state, save_state(n)) ? 0 : 1;
}

int reset(const std::string& state) {
  sim::Node n(sim::default_board(), kFlash);
  if (!load_state(n, state)) return 2;
  const auto slot = n.flash.boot.reset();
  if (!write_file(state, save_state(n))) return 1;
  if (!slot) {
    std::printf("{\"slot\":null}\n");
  } else if (*slot == IFlash::kRecoverySlot) {
    std::printf("{\"slot\":2,\"program\":\"recovery\",\"version\":0}\n");
  } else {
    const Bytes& raw = n.flash.raw(*slot);
    std::printf("{\"slot\":%u,\"program\":\"%s\",\"version\":%u}\n", static_cast<unsigned>(*slot),
                image_name(raw).c_str(), static_cast<unsigned>(image_version(raw)));
  }
  return 0;
}

int run(const std::string& state, const std::string& cause, const std::string& hub,
        std::uint16_t port, unsigned speed, bool no_proof_writes) {
  sim::UdpDatagram udp(hub, port);
  StoredLink link;
  sim::Node n(sim::default_board(), kFlash, &link);
  if (!udp.ok() || speed == 0 || !load_state(n, state) || !n.flash.boot.running()) return 2;
  link.link.emplace(udp, n.store);
  n.poll_link = true;
  n.stop_at_reset = true;
  n.flash.proof_writes_do_nothing = no_proof_writes;
  n.insert(0, ModuleCode::kReedContact);
  if (cause == "power") n.sleep.crash_ram.fill(0xA5);  // it doesn't survive
  n.sleep.info.cause = cause == "crash"      ? ResetCause::kCrash
                       : cause == "software" ? ResetCause::kSoftware
                                             : ResetCause::kPowerOn;
  n.start();
  std::printf("{\"started\":true,\"identity\":%s,\"thread\":%s,\"recovery\":%s}\n",
              link.link->provisioned() ? "true" : "false",
              load_thread_config(n.store) ? "true" : "false", n.in_recovery() ? "true" : "false");
  std::fflush(stdout);

  using SteadyClock = std::chrono::steady_clock;
  auto last = SteadyClock::now();
  const auto began = last;
  std::uint32_t saved = ~0u;
  bool opened = false;
  for (;;) {
    if (n.power_switch.changes() != saved || n.reset_wanted()) {
      saved = n.power_switch.changes();
      if (!write_file(state, save_state(n))) return 1;
    }
    if (n.reset_wanted()) return kResetExit;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - last);
    last += elapsed;
    // Short enough (2 ms x speed) that replies arrive between steps.
    n.run_for(static_cast<TimeMs>(elapsed.count()) * speed);
    if (!opened && SteadyClock::now() - began > std::chrono::milliseconds(300)) {
      n.gpio.set(0, true);  // every start sees the door open: the hub must hear it
      opened = true;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> a(argv + 1, argv + argc);
  if (a.size() == 5 && a[0] == "init") return init(a[1], a[2], a[3], a[4]);
  if (a.size() == 2 && a[0] == "reset") return reset(a[1]);
  if (a.size() == 4 && a[0] == "image" && a[2].size() <= kNameLen) {
    return write_file(a[3], make_image(static_cast<std::uint32_t>(std::atoi(a[1].c_str())), a[2]))
               ? 0
               : 1;
  }
  if ((a.size() == 6 || (a.size() == 7 && a[6] == "no-proof-writes")) && a[0] == "run") {
    return run(a[1], a[2], a[3], static_cast<std::uint16_t>(std::atoi(a[4].c_str())),
               static_cast<unsigned>(std::atoi(a[5].c_str())), a.size() == 7);
  }
  std::fprintf(stderr, "see the top of firmware/sim/update_node.cc\n");
  return 2;
}
