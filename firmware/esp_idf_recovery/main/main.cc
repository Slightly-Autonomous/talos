// TL-SN-002's recovery program (ADR 0021 stage 1d), in ota_2. The logic is
// firmware/portable/recovery.h, tested with power cuts in firmware/sim; this only
// connects it to the chip. It starts no sensors, rails or lamps: one of those
// may be what made the app crash.
//
// PROVISIONAL: compiled in CI, never run on a board. Like the app, it refuses
// every update unless it's built with CONFIG_TALOS_OTA_ENABLED. For the bench: what it
// draws with the radio off, also with the rails as the app left them.
#include <algorithm>

#include "esp_log.h"
#include "esp_platform.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "firmware/portable/recovery.h"
#include "firmware/portable/serial_link.h"
#include "firmware/portable/thread_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "thread_link.h"

namespace {

using namespace talos::fw;

constexpr const char* kTag = "talos";
constexpr std::uint32_t kWatchdogTimeoutMs = 5'000;

// Starts Thread the first time it's needed, then turns it on and off.
class ThreadRadio final : public IRadio {
 public:
  ThreadRadio(esp::ThreadDatagram& net, IStore& store) : net_(net), store_(store) {}
  void set_radio(bool on) override {
    if (on && !net_.started()) {
      const auto config = load_thread_config(store_);
      if (!config || !net_.start(*config, PowerProfile::kSleepyChild)) {
        ESP_LOGE(kTag, "recovery: Thread is not configured, or didn't start");
      }
    } else {
      net_.set_enabled(on);
    }
  }
  bool attached() const override { return net_.attached(); }

 private:
  esp::ThreadDatagram& net_;
  IStore& store_;
};

}  // namespace

extern "C" void app_main(void) {
  static esp::Clock clock;
  static esp::Sleep sleeper;
  static esp::Store store;
  static esp::Flash flash;
  static esp::Watchdog watchdog(kWatchdogTimeoutMs);
  static esp::ThreadDatagram net;
  static ThreadRadio radio(net, store);
  static ProvisionedLink link(net, store);
  static Recovery recovery(clock, store, flash, link, radio, sleeper, &watchdog);

  // Light sleep whenever there's nothing to do. It stops the USB console.
  esp_pm_config_t pm = {};
  pm.max_freq_mhz = 96;
  pm.min_freq_mhz = 32;
  pm.light_sleep_enable = true;
  if (esp_pm_configure(&pm) != ESP_OK) ESP_LOGE(kTag, "recovery: light sleep is off");

  recovery.boot();
  ESP_LOGE(kTag, "talos RECOVERY slot=%u reset=%d: not sensing",
           static_cast<unsigned>(flash.running_slot()), static_cast<int>(esp_reset_reason()));
  for (;;) {
    recovery.step();
    if (recovery.reboot_requested()) esp_restart();
    // With the radio on, replies are waiting; otherwise sleep, inside the watchdog's limit.
    TimeMs wait = 20;
    if (!recovery.radio_on()) {
      const TimeMs now = clock.now_ms();
      const TimeMs wake = recovery.next_wake_ms();
      wait = std::clamp<TimeMs>(wake > now ? wake - now : 1, 1, 2'000);
    }
    vTaskDelay(std::max<TickType_t>(pdMS_TO_TICKS(wait), 1));
  }
}
