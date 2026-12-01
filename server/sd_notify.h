#pragma once

#include <string>

namespace talos::server {

// Sends `state` (e.g. "READY=1", "WATCHDOG=1") to systemd through the socket
// named by $NOTIFY_SOCKET. Returns false, doing nothing, when not run by systemd.
//
// WatchdogSec= restarts the hub when "WATCHDOG=1" stops, so it is sent only
// after real progress (ADR 0021). RuntimeWatchdogSec= can't do this: it only
// notices that systemd itself has hung.
bool sd_notify(const std::string& state);

}  // namespace talos::server
