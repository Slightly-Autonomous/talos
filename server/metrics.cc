#include "server/metrics.h"

namespace talos::server {

std::string Metrics::prometheus() const {
  std::string out;
  auto counter = [&](const char* name, const char* help, const char* labels, std::uint64_t v) {
    out += std::string("# HELP ") + name + " " + help + "\n# TYPE " + name + " counter\n";
    out += std::string(name) + labels + " " + std::to_string(v) + "\n";
  };
  counter("talos_http_requests_total", "HTTP API requests.", "", http_requests);
  out +=
      "# HELP talos_ingest_total Device observations by outcome.\n# TYPE talos_ingest_total "
      "counter\n";
  out += "talos_ingest_total{outcome=\"accepted\"} " + std::to_string(ingest_accepted) + "\n";
  out += "talos_ingest_total{outcome=\"duplicate\"} " + std::to_string(ingest_duplicate) + "\n";
  out += "talos_ingest_total{outcome=\"rejected\"} " + std::to_string(ingest_rejected) + "\n";
  out +=
      "# HELP talos_coap_frames_total CoAP device frames by outcome.\n# TYPE "
      "talos_coap_frames_total counter\n";
  out += "talos_coap_frames_total{outcome=\"ok\"} " + std::to_string(coap_frames_ok) + "\n";
  out +=
      "talos_coap_frames_total{outcome=\"bad_request\"} " + std::to_string(coap_bad_request) + "\n";
  out +=
      "talos_coap_frames_total{outcome=\"auth_failed\"} " + std::to_string(coap_auth_failed) + "\n";
  out += "talos_coap_frames_total{outcome=\"rate_limited\"} " + std::to_string(coap_rate_limited) +
         "\n";
  out += "talos_coap_frames_total{outcome=\"duplicate_message\"} " +
         std::to_string(coap_duplicate_messages) + "\n";
  out += "talos_coap_frames_total{outcome=\"replayed\"} " + std::to_string(coap_replayed) + "\n";
  counter("talos_commands_rate_limited_total",
          "Command requests refused by the per-principal budget.", "", commands_rate_limited);
  counter("talos_command_denials_unrecorded_total",
          "Denied command requests answered but not journaled (audit budget spent).", "",
          denials_unrecorded);
  counter("talos_rule_command_conflicts_total",
          "Rule actions whose command id was held by another principal (recorded under a "
          "fallback id).",
          "", rule_command_conflicts);
  counter("talos_ingest_superseded_total",
          "Accepted observations older than the held source position (history only).", "",
          ingest_superseded);
  counter("talos_ota_chunks_sent_total", "Firmware chunks sent to devices.", "", ota_chunks_sent);
  counter("talos_journal_append_failures_total",
          "Journal batches that could not be stored (nothing of them was kept).", "",
          journal_append_failures);
  counter("talos_coap_receive_errors_total", "Errors reading the device socket.", "",
          coap_receive_errors);
  counter("talos_coap_wrong_interface_total",
          "Device datagrams dropped: not received on the configured interface.", "",
          coap_wrong_interface);
  counter("talos_rule_errors_total",
          "Accepted observations with a rule whose command could not be recorded.", "",
          rule_errors);
  counter("talos_coap_storage_unavailable_total",
          "Device frames answered 5.03 without ACKs because storage failed.", "",
          coap_storage_unavailable);
  out += "# HELP talos_journal_seq Last journal sequence number.\n# TYPE talos_journal_seq gauge\n";
  out += "talos_journal_seq " + std::to_string(journal_seq) + "\n";
  return out;
}

}  // namespace talos::server
