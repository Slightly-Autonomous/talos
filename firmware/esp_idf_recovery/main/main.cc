// TL-SN-002 recovery program (ADR 0021 stage 1d). SIZE MEASUREMENT ONLY for now:
// it links what recovery needs, so CI can show whether it fits. Nothing
// installs it, and it has no power limits or tests yet. Don't flash it.
#include <cstdint>

#include "esp_log.h"
#include "esp_platform.h"
#include "firmware/portable/ota.h"
#include "firmware/portable/serial_link.h"
#include "firmware/portable/thread_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "thread_link.h"

extern "C" void app_main(void) {
  using namespace talos::fw;
  static esp::Clock clock;
  static esp::Store store;
  static esp::Flash flash;
  static esp::Watchdog watchdog(5'000);
  static esp::ThreadDatagram net;
  static ProvisionedLink link(net, store);
  static Ota ota(clock, store, flash, &watchdog);
  const auto config = load_thread_config(store);
  if (!config || !link.provisioned() || !net.start(*config, PowerProfile::kSleepyChild)) {
    ESP_LOGE("talos", "recovery: no usable network configuration");
    for (;;) vTaskDelay(portMAX_DELAY);
  }
  ota.boot();
  DeviceEvent report;
  report.kind = EventKind::kOtaStatus;
  TimeMs next_report = 0;
  for (;;) {
    watchdog.feed();
    if (net.attached() && clock.now_ms() >= next_report) {
      ++report.seq;
      report.a = static_cast<std::int32_t>(ota.record().state);
      report.b = ota.record().received;
      (void)link.send(report);
      next_report = clock.now_ms() + 10'000;
    }
    while (auto d = link.receive()) {
      if (const auto* offer = std::get_if<OtaOffer>(&*d)) (void)ota.offer(*offer, true);
      if (const auto* chunk = std::get_if<OtaChunk>(&*d)) (void)ota.chunk(*chunk);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}
