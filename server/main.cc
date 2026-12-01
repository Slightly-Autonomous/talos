// talos_hub: the local property hub process.
//   talos_hub --config hub.yaml
//   talos_hub hash-token <token>     # prints the SHA-256 to put in a config
//   talos_hub check-data <hub.yaml> <scratch dir>   # can this build run on the stored data?
//   talos_hub snapshot <hub.yaml> <new file>        # consistent copy of the live database
#include <google/protobuf/util/json_util.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>

#include "server/auth.h"
#include "server/build_info.h"
#include "server/coap_server.h"
#include "server/config.h"
#include "server/data_check.h"
#include "server/http_server.h"
#include "server/hub_clock.h"
#include "server/hub_service.h"
#include "server/persistence/config_store.h"
#include "server/persistence/firmware_store.h"
#include "server/persistence/snapshot.h"
#include "server/persistence/sqlite_journal.h"
#include "server/release_signing.h"
#include "server/sd_notify.h"

namespace {
// Signal handlers may only touch lock-free atomics; the ticker thread sees
// the flag and performs the (mutex-taking) shutdown.
std::atomic<bool> g_stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free);
void on_signal(int) { g_stop_requested.store(true); }

}  // namespace

int main(int argc, char** argv) {
  using namespace talos::server;
  if (argc == 3 && std::strcmp(argv[1], "hash-token") == 0) {
    std::printf("%s\n", sha256_hex(argv[2]).c_str());
    return 0;
  }
  if (argc == 2 && std::strcmp(argv[1], "keygen") == 0) {
    auto kp = generate_keypair();
    if (!kp) {
      std::fprintf(stderr, "%s\n", kp.error().message.c_str());
      return 2;
    }
    std::printf("seed_hex (SECRET, keep offline): %s\npublic_key_hex: %s\n",
                kp.value().seed_hex.c_str(), kp.value().public_key_hex.c_str());
    return 0;
  }
  if (argc == 9 && std::strcmp(argv[1], "sign-release") == 0) {
    // talos_hub sign-release <seed_hex_file> <key_id> <board_id> <board_rev> <version> <image>
    // <out.json>
    auto slurp = [](const char* path) {
      std::ifstream in(path, std::ios::binary);
      std::stringstream ss;
      ss << in.rdbuf();
      return ss.str();
    };
    std::string seed = slurp(argv[2]);
    while (!seed.empty() && (seed.back() == '\n' || seed.back() == ' ')) seed.pop_back();
    talos::api::v1::FirmwareImportRequest req;
    auto* m = req.mutable_manifest();
    m->set_board_id(argv[4]);
    m->set_board_revision(argv[5]);
    m->set_version(argv[6]);
    req.set_image(slurp(argv[7]));
    if (talos::Status st = sign_release(*m, req.image(), seed, argv[3]); !st) {
      std::fprintf(stderr, "%s\n", st.error().message.c_str());
      return 2;
    }
    std::string json;
    (void)google::protobuf::util::MessageToJsonString(req, &json);
    std::ofstream(argv[8]) << json;
    std::printf("wrote %s (POST it to /v1/firmware/releases)\n", argv[8]);
    return 0;
  }
  if (argc == 4 &&
      (std::strcmp(argv[1], "check-data") == 0 || std::strcmp(argv[1], "snapshot") == 0)) {
    auto cfg = load_config(argv[2]);
    if (!cfg) {
      std::fprintf(stderr, "config error [%s]: %s\n", cfg.error().code.c_str(),
                   cfg.error().message.c_str());
      return 2;
    }
    if (const char* env = std::getenv("TALOS_SQLITE_PATH")) cfg.value().sqlite_path = env;
    const bool check = std::strcmp(argv[1], "check-data") == 0;
    talos::Status st = talos::Status::Ok();
    if (check) {
      auto r = check_data(std::move(cfg).value(), argv[3]);
      if (r) {
        std::printf("ok build=%s journal_seq=%llu config_revision=%u\n", build_id(),
                    static_cast<unsigned long long>(r.value().journal_seq),
                    r.value().config_revision);
      } else {
        st = r.error();
      }
    } else {
      st = snapshot_database(cfg.value().sqlite_path, argv[3]);
    }
    if (!st) {
      std::fprintf(stderr, "%s failed [%s]: %s\n", argv[1], st.error().code.c_str(),
                   st.error().message.c_str());
      return 1;
    }
    return 0;
  }
  if (argc != 3 || std::strcmp(argv[1], "--config") != 0) {
    std::fprintf(stderr,
                 "usage: talos_hub --config <hub.yaml>\n"
                 "       talos_hub hash-token <token>\n"
                 "       talos_hub check-data <hub.yaml> <scratch dir>\n"
                 "       talos_hub snapshot <hub.yaml> <new file>\n"
                 "       talos_hub keygen\n"
                 "       talos_hub sign-release <seed_file> <key_id> <board> <rev> <version> "
                 "<image> <out.json>\n");
    return 2;
  }
  auto cfg = load_config(argv[2]);
  if (!cfg) {
    std::fprintf(stderr, "config error [%s]: %s\n", cfg.error().code.c_str(),
                 cfg.error().message.c_str());
    return 2;
  }
  // Environment overrides for containers/PaaS (Railway sets PORT).
  if (const char* env = std::getenv("TALOS_SQLITE_PATH")) cfg.value().sqlite_path = env;
  if (const char* env = std::getenv("TALOS_FRIGATE_URL")) {
    cfg.value().hub.mutable_media()->set_frigate_url(env);
  }
  auto journal = SqliteJournal::open(cfg.value().sqlite_path);
  if (!journal) {
    std::fprintf(stderr, "storage error [%s]: %s\n", journal.error().code.c_str(),
                 journal.error().message.c_str());
    return 2;
  }
  const auto hub_cfg = cfg.value().hub;
  int port = static_cast<int>(hub_cfg.port() > 0 ? hub_cfg.port() : 8080);
  if (const char* env = std::getenv("PORT")) port = std::atoi(env);
  std::string host = hub_cfg.listen_host().empty() ? "127.0.0.1" : hub_cfg.listen_host();
  if (const char* env = std::getenv("TALOS_LISTEN_HOST")) host = env;

  const char* allow_dev = std::getenv("TALOS_ALLOW_DEV_ON_NETWORK");
  if (talos::Status st =
          check_dev_mode_hosts(hub_cfg, host, allow_dev && std::string(allow_dev) == "1");
      !st) {
    std::fprintf(stderr,
                 "%s\nUse a config with real token hashes, or set TALOS_ALLOW_DEV_ON_NETWORK=1 for "
                 "a\nlocal container whose port is bound to localhost.\n",
                 st.error().message.c_str());
    return 2;
  }

  const std::string sqlite_path = cfg.value().sqlite_path;
  talos::Timestamp journal_head{0};
  if (const auto last = journal.value()->last_seq(); last > 0) {
    const auto entry = journal.value()->read(last - 1, 1);
    if (!entry.empty()) journal_head = entry.front().received_at;
  }
  talos::server::HubClock clock(talos::server::system_clock_sources(), sqlite_path + ".clock",
                                journal_head);
  auto store = SqliteConfigStore::open(sqlite_path);
  if (!store) {
    std::fprintf(stderr, "config store error [%s]: %s\n", store.error().code.c_str(),
                 store.error().message.c_str());
    return 2;
  }
  auto firmware = SqliteFirmwareStore::open(sqlite_path);
  if (!firmware) {
    std::fprintf(stderr, "firmware store error: %s\n", firmware.error().message.c_str());
    return 2;
  }
  const std::string base_dir = cfg.value().base_dir;
  const talos::Property property = cfg.value().engine.property;
  HubService hub(std::move(cfg).value(), std::move(journal).value(), clock,
                 std::move(store).value(), std::move(firmware).value(),
                 [&clock] { return clock.trusted(); });
  if (!clock.resumed() && !clock.trusted()) {
    std::fprintf(stderr,
                 "the clock is not synchronised after a reboot: waiting commands expire and "
                 "maintenance ends\n");
    // Serving without it could send a command hours late. A full disk lands
    // here too; the supervisor tries again.
    if (talos::Status st = hub.recover_from_untrusted_boot(); !st) {
      std::fprintf(stderr, "could not record it [%s]: %s\n", st.error().code.c_str(),
                   st.error().message.c_str());
      return 3;
    }
  }

  std::unique_ptr<CoapServer> coap;
  if (hub_cfg.coap().enabled()) {
    std::string keys_path = hub_cfg.coap().device_keys_file();
    if (!keys_path.empty() && keys_path[0] != '/') keys_path = base_dir + "/" + keys_path;
    auto keys = load_device_keys(keys_path, property);
    if (!keys) {
      std::fprintf(stderr, "device keys error: %s\n", keys.error().message.c_str());
      return 2;
    }
    std::vector<std::vector<std::uint8_t>> key_bytes;
    for (const auto& [id, k] : keys.value()) key_bytes.push_back(k);
    if (talos::Status st = check_dev_mode_hosts(
            hub_cfg, host, allow_dev && std::string(allow_dev) == "1", key_bytes);
        !st) {
      std::fprintf(stderr, "%s\n", st.error().message.c_str());
      return 2;
    }
    coap = std::make_unique<CoapServer>(hub, std::move(keys).value(),
                                        hub_cfg.coap().rate_per_second(), hub_cfg.coap().burst());
    const std::string coap_host =
        hub_cfg.coap().listen_host().empty() ? host : hub_cfg.coap().listen_host();
    auto coap_port = coap->bind(
        coap_host, static_cast<int>(hub_cfg.coap().port() ? hub_cfg.coap().port() : 5683),
        hub_cfg.coap().interface());
    if (!coap_port) {
      std::fprintf(stderr, "could not bind CoAP: %s\n", coap_port.error().message.c_str());
      return 2;
    }
    coap->start();
    hub.add_health_probe([c = coap.get()] { return c->problem(); });
    hub.add_health_probe([c = coap.get()] { return c->interface_problem(); });
    std::printf("CoAP device ingress on udp %s:%d\n", coap_host.c_str(), coap_port.value());
  }
  std::string jwt_secret;
  if (hub_cfg.auth() == talos::server::v1::AUTH_MODE_SUPABASE) {
    const char* v = std::getenv(hub_cfg.supabase_auth().jwt_secret_env().c_str());
    if (!v || !*v) {
      std::fprintf(stderr, "auth SUPABASE: env var %s is not set\n",
                   hub_cfg.supabase_auth().jwt_secret_env().c_str());
      return 2;
    }
    jwt_secret = v;
  }
  Authenticator auth(hub_cfg, jwt_secret, &clock);
  HttpServer http(hub, auth, {hub_cfg.cors_origins().begin(), hub_cfg.cors_origins().end()});
  auto bound = http.bind(host, port);
  if (!bound) {
    std::fprintf(stderr, "could not bind %s:%d\n", host.c_str(), port);
    return 2;
  }
  hub.add_health_probe(
      talos::server::HubService::disk_probe([path = sqlite_path]() -> std::optional<std::uint64_t> {
        std::error_code ec;
        const auto dir = std::filesystem::absolute(path, ec).parent_path();
        const auto space = std::filesystem::space(dir, ec);
        if (ec) return std::nullopt;
        return space.available;
      }));
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  std::atomic<bool> running{true};
  std::atomic<bool> halted{false};
  const auto tick_ms = hub_cfg.tick_interval_ms() > 0 ? hub_cfg.tick_interval_ms() : 250;
  std::thread ticker([&] {
    while (running) {
      if (g_stop_requested.load()) {
        http.stop();  // listen() returns; main then joins this thread
        break;
      }
      hub.tick();
      if (const auto step = clock.pending_step()) {
        hub.step_clock(*step, [&] { clock.adopt(*step); });
      }
      if (hub.halted()) {
        std::fprintf(
            stderr, "the journal's state is uncertain: stopping, to rebuild from what is stored\n");
        halted = true;
        http.stop();
        break;
      }
      // Progress, not just life: the tick got through the engine's lock and the
      // device socket's loop is turning over. Not tied to the disk or the radio:
      // restarting would fix neither.
      if (!coap || coap->alive()) talos::server::sd_notify("WATCHDOG=1");
      std::this_thread::sleep_for(std::chrono::milliseconds(tick_ms));
    }
  });

  std::printf("talos_hub listening on %s:%d (journal %s)\n", host.c_str(), bound.value(),
              sqlite_path.c_str());
  std::fflush(stdout);
  talos::server::sd_notify("READY=1");
  http.listen();
  running = false;
  if (coap) coap->stop();
  ticker.join();
  return halted ? 3 : 0;
}
