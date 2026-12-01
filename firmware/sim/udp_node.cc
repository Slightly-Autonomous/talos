// The real firmware on a virtual board, in real time, over a real UDP socket. tools/thread_sim
// runs it behind a simulated Thread radio (ADR 0021 stage 2).
//
//   udp_node <hub address> <port> <device id> <key hex>     # test keys only: arguments are visible
//
// Slot 0 holds a reed contact. stdin: "open", "close" or "status"; end of input ends the program.
// Each line is answered with one JSON line.
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "firmware/portable/coap_link.h"
#include "firmware/portable/wire.h"
#include "firmware/sim/udp_datagram.h"
#include "firmware/sim/virtual_board.h"

int main(int argc, char** argv) {
  using namespace talos::fw;
  const std::string hex = argc == 5 ? argv[4] : "";
  if (hex.empty() || hex.size() % 2 != 0 ||
      hex.find_first_not_of("0123456789abcdef") != std::string::npos) {
    std::fprintf(stderr, "usage: udp_node <hub address> <port> <device id> <key hex>\n");
    return 2;
  }
  std::vector<std::uint8_t> key;
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    key.push_back(static_cast<std::uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
  }
  sim::UdpDatagram udp(argv[1], static_cast<std::uint16_t>(std::atoi(argv[2])));
  if (!udp.ok()) {
    std::fprintf(stderr, "can't open a socket to %s\n", argv[1]);
    return 1;
  }
  CoapLink link(udp, argv[3], wire::Key{key.data(), key.size()});
  sim::Node node(sim::default_board(), 64 * 1024, &link);
  node.poll_link = true;
  node.insert(0, ModuleCode::kReedContact);
  node.boot();

  using SteadyClock = std::chrono::steady_clock;
  auto last = SteadyClock::now();
  std::string input;
  for (;;) {
    pollfd in{STDIN_FILENO, POLLIN, 0};
    if (::poll(&in, 1, 10) > 0) {
      char buf[256];
      const ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
      if (n <= 0) return 0;
      input.append(buf, static_cast<std::size_t>(n));
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - last);
    last += elapsed;
    node.run_for(static_cast<TimeMs>(elapsed.count()));
    for (std::size_t eol; (eol = input.find('\n')) != std::string::npos; input.erase(0, eol + 1)) {
      const std::string line = input.substr(0, eol);
      const bool known = line == "open" || line == "close" || line == "status";
      if (line == "open" || line == "close") node.gpio.set(0, line == "open");
      std::printf("{\"ok\":%s,\"queued\":%zu,\"rejected_replies\":%u,\"reboots\":%u}\n",
                  known ? "true" : "false", static_cast<std::size_t>(node.runtime().queued()),
                  static_cast<unsigned>(link.rejected_replies()),
                  static_cast<unsigned>(node.reboots()));
      std::fflush(stdout);
    }
  }
}
