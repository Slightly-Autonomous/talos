#include "esp_platform.h"

#include <algorithm>
#include <cstring>

#include "board_select.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

namespace talos::fw::esp {

namespace {
constexpr const char* kTag = "talos";

const char* key_name(StoreKey k) {
  switch (k) {
    case StoreKey::kBootEpoch:
      return "boot";
    case StoreKey::kConfig:
      return "cfg";
    case StoreKey::kOta:
      return "ota";
    case StoreKey::kPendingCritical:
      return "pend";
    case StoreKey::kIdentity:
      return "ident";
    case StoreKey::kSlotPower:
      return "slotpwr";
    case StoreKey::kPendingRing0:
      return "p0";
    case StoreKey::kPendingRingLast:
      return "p7";
    case StoreKey::kPendingAcks:
      return "pack";
    case StoreKey::kBoardInfo:
      return "board";
    case StoreKey::kMountBaseline:
      return "mount";
    case StoreKey::kThreadConfig:
      return "thread";
  }
  // Ring slots between the two named ends: "p1".."p6".
  const auto i = static_cast<unsigned>(k) - static_cast<unsigned>(StoreKey::kPendingRing0);
  static const char* const kRing[] = {"p0", "p1", "p2", "p3", "p4", "p5", "p6", "p7"};
  if (i < sizeof kRing / sizeof kRing[0]) return kRing[i];
  return "x";
}

#if defined(SOC_RTC_MEM_SUPPORTED) && SOC_RTC_MEM_SUPPORTED
// LP RAM: survives deep sleep, not power loss. Not zeroed at boot; the runtime
// validates it (magic + CRC) and only trusts it after a deep-sleep wake.
constexpr std::size_t kRetainedBytes = ISleep::kMinRetainedBytes;
static_assert(kRetainedBytes >= ISleep::kMinRetainedBytes);
RTC_NOINIT_ATTR std::uint8_t g_retained[kRetainedBytes];
// CrashGuard's score. Garbage after a power loss, which it checks for.
// PROVISIONAL: the bench must show that it survives a panic and a watchdog reset.
RTC_NOINIT_ATTR std::uint8_t g_crash[ISleep::kCrashBytes];
#endif
}  // namespace

TimeMs Clock::now_ms() const { return static_cast<TimeMs>(esp_timer_get_time() / 1000); }

// Busy-wait: the FreeRTOS tick (10 ms) is too coarse for datasheet delays of 1-5 ms.
void Clock::delay_ms(std::uint32_t ms) { esp_rom_delay_us(ms * 1000); }

Gpio::Gpio(const BoardSupport& b) {
  for (const auto& s : b.slots) {
    if (s.wake_line == 0xFF) continue;
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << s.wake_line;
    io.mode = GPIO_MODE_INPUT;
    // The board has 1 MOhm pull-downs on every WAKE line. The internal ~45 kOhm
    // pull-down would load a PIR output (100 uA max before false alarms) to ~75 uA.
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io);
  }
  if (b.service_button_line != 0xFF) {
    // BOOT (GPIO9): the strap was sampled at reset, long before this runs, so
    // configuring it now cannot change the boot mode. Input with a pull-up
    // (the board has its own too), never an output.
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << b.service_button_line;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io);
  }
  // TL-SN-002 direct inputs (ADR 0019), all with board pull resistors, so no
  // internal pulls: tamper loop (1M pull-up), USER (100k pull-down), USB_PRESENT
  // (VBUS 100k/100k divider). Inputs only.
  for (const std::uint8_t line : {b.tamper_line, b.user_button_line, b.usb_present_line}) {
    if (line == 0xFF) continue;
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << line;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io);
  }
  if (b.expander_wake_line != 0xFF) {
    // EXP_WAKE is driven push-pull by the SN74AUP1G04: no pull either way.
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << b.expander_wake_line;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io);
  }
  // Level first, then direction: neither line glitches low at boot (a mux
  // reset, or a status LED flash).
  for (const std::uint8_t line : {b.mux_reset_line, b.status_led_line}) {
    if (line == 0xFF) continue;
    gpio_set_level(static_cast<gpio_num_t>(line), 1);
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << line;
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
  }
  mux_reset_ = b.mux_reset_line;
  status_led_ = b.status_led_line;
  // Shared SPI (sn-mcu-slots M3): SCK and MOSI driven low with no pull, MISO an
  // input with the internal pull-down so it never floats. GPIO0-5 are digital
  // pads that do not keep this in deep sleep (H2 datasheet §2.2): the board
  // needs its own pull-downs for that, and sleep entry must re-park these first.
  for (const std::uint8_t line : {b.spi_sck_line, b.spi_mosi_line}) {
    if (line == 0xFF) continue;
    gpio_set_level(static_cast<gpio_num_t>(line), 0);  // level first: no high glitch
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << line;
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io);
  }
  if (b.spi_miso_line != 0xFF) {
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << b.spi_miso_line;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_ENABLE;
    gpio_config(&io);
  }
}

bool Gpio::read(std::uint8_t line) { return gpio_get_level(static_cast<gpio_num_t>(line)) != 0; }

bool Gpio::write(std::uint8_t line, bool level) {
  // Only the board's declared outputs may be driven.
  if (line == 0xFF || (line != mux_reset_ && line != status_led_)) return false;
  return gpio_set_level(static_cast<gpio_num_t>(line), level ? 1 : 0) == ESP_OK;
}

I2c::I2c(int sda, int scl) {
  i2c_master_bus_config_t cfg{};
  cfg.i2c_port = I2C_NUM_0;
  cfg.sda_io_num = static_cast<gpio_num_t>(sda);
  cfg.scl_io_num = static_cast<gpio_num_t>(scl);
  cfg.clk_source = I2C_CLK_SRC_DEFAULT;
  cfg.glitch_ignore_cnt = 7;
  cfg.flags.enable_internal_pullup = 1;
  i2c_new_master_bus(&cfg, &bus_);
}

i2c_master_dev_handle_t I2c::device(std::uint8_t addr) {
  if (addr >= devices_.size() || !bus_) return nullptr;
  if (!devices_[addr]) {
    i2c_device_config_t dev{};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = addr;
    dev.scl_speed_hz = 100000;
    if (i2c_master_bus_add_device(bus_, &dev, &devices_[addr]) != ESP_OK) return nullptr;
  }
  return devices_[addr];
}

bool I2c::write(std::uint8_t addr, const std::uint8_t* data, std::size_t n) {
  auto d = device(addr);
  return d && i2c_master_transmit(d, data, n, 50) == ESP_OK;
}

bool I2c::probe(std::uint8_t addr) { return bus_ && i2c_master_probe(bus_, addr, 50) == ESP_OK; }

bool I2c::write_read(std::uint8_t addr, const std::uint8_t* w, std::size_t wn, std::uint8_t* r,
                     std::size_t rn) {
  auto d = device(addr);
  if (!d) return false;
  if (wn == 0) return i2c_master_receive(d, r, rn, 50) == ESP_OK;
  return i2c_master_transmit_receive(d, w, wn, r, rn, 50) == ESP_OK;
}

BatteryAdc::BatteryAdc() {
  adc_oneshot_unit_init_cfg_t unit{};
  unit.unit_id = ADC_UNIT_1;
  if (adc_oneshot_new_unit(&unit, &unit_) != ESP_OK) {
    unit_ = nullptr;
    return;
  }
  adc_oneshot_chan_cfg_t chan{};
  chan.atten = ADC_ATTEN_DB_12;  // ~0-3.1 V at the pin: VBAT/2 tops out at 2.1 V
  chan.bitwidth = ADC_BITWIDTH_DEFAULT;
  const auto channel =
      static_cast<adc_channel_t>(selected_board::kBatterySenseAdc - 1);  // GPIO1 = CH0
  if (adc_oneshot_config_channel(unit_, channel, &chan) != ESP_OK) return;
  adc_cali_curve_fitting_config_t cal{};
  cal.unit_id = ADC_UNIT_1;
  cal.chan = channel;
  cal.atten = ADC_ATTEN_DB_12;
  cal.bitwidth = ADC_BITWIDTH_DEFAULT;
  if (adc_cali_create_scheme_curve_fitting(&cal, &cali_) != ESP_OK) cali_ = nullptr;
}

std::optional<std::uint32_t> BatteryAdc::battery_mv() {
  if (!unit_ || !cali_) return std::nullopt;  // unknown, never a made-up 3.9 V
  const auto channel = static_cast<adc_channel_t>(selected_board::kBatterySenseAdc - 1);
  std::int64_t sum = 0;
  constexpr int kSamples = 16;
  for (int i = 0; i < kSamples; ++i) {
    int raw = 0, mv = 0;
    if (adc_oneshot_read(unit_, channel, &raw) != ESP_OK ||
        adc_cali_raw_to_voltage(cali_, raw, &mv) != ESP_OK) {
      return std::nullopt;
    }
    sum += mv;
  }
  return static_cast<std::uint32_t>(sum * 2 / kSamples);  // equal divider
}

Store::Store() {
  // Permanent partition first, and never erased by firmware: on any init error
  // its keys just fail (the runtime then holds the uplink and says so).
#if CONFIG_NVS_ENCRYPTION
  // Production profile: NVS encrypted with keys derived from an HMAC eFuse key
  // (CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC). nvs_flash_init() handles the default
  // partition itself; talos_id needs the secure init with the same keys.
  nvs_sec_cfg_t sec_cfg = {};
  esp_err_t perr = ESP_FAIL;
  if (nvs_sec_scheme_t* scheme = nvs_flash_get_default_security_scheme()) {
    perr = nvs_flash_read_security_cfg_v2(scheme, &sec_cfg);
    if (perr != ESP_OK) perr = nvs_flash_generate_keys_v2(scheme, &sec_cfg);
  }
  if (perr == ESP_OK) perr = nvs_flash_secure_init_partition(kPermanentPartition, &sec_cfg);
#else
  esp_err_t perr = nvs_flash_init_partition(kPermanentPartition);
#endif
  if (perr == ESP_OK)
    perr = nvs_open_from_partition(kPermanentPartition, "talos", NVS_READWRITE, &perm_);
  perm_ok_ = perr == ESP_OK;
  if (!perm_ok_) {
    ESP_LOGE(kTag, "talos permanent nvs unavailable (%s): not erased", esp_err_to_name(perr));
  }
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    // The two cases ESP-IDF documents as needing an erase. Only working data is
    // lost (config, OTA record, unacked alarms); epoch and identity are elsewhere.
    ESP_LOGE(kTag, "talos nvs erase (%s)", esp_err_to_name(err));
    nvs_flash_erase();
    err = nvs_flash_init();
  }
  if (err != ESP_OK) {
    ESP_LOGE(kTag, "talos nvs init failed (%s)", esp_err_to_name(err));
    return;
  }
  err = nvs_open("talos", NVS_READWRITE, &handle_);
  if (err != ESP_OK) {
    ESP_LOGE(kTag, "talos nvs open failed (%s)", esp_err_to_name(err));
    handle_ = 0;
    return;
  }
  ok_ = true;
}

std::optional<std::size_t> Store::get(StoreKey key, std::uint8_t* buf, std::size_t cap) {
  size_t len = cap;
  if (is_permanent(key)) {
    if (perm_ok_ && nvs_get_blob(perm_, key_name(key), buf, &len) == ESP_OK) return len;
    // Nodes provisioned before the split kept these in the working partition:
    // read them once from there; the next put() moves them.
    len = cap;
  }
  if (!ok_) return std::nullopt;
  if (nvs_get_blob(handle_, key_name(key), buf, &len) != ESP_OK) return std::nullopt;
  return len;
}

bool Store::put(StoreKey key, const std::uint8_t* data, std::size_t n) {
  if (is_permanent(key)) {
    return perm_ok_ && nvs_set_blob(perm_, key_name(key), data, n) == ESP_OK &&
           nvs_commit(perm_) == ESP_OK;
  }
  if (!ok_) return false;
  return nvs_set_blob(handle_, key_name(key), data, n) == ESP_OK && nvs_commit(handle_) == ESP_OK;
}

Sleep::Sleep() {
  switch (esp_reset_reason()) {
    case ESP_RST_DEEPSLEEP:
      if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
        info_.cause = ResetCause::kDeepSleepTimer;
      } else {
        info_.cause = ResetCause::kDeepSleepGpio;
#if SOC_PM_SUPPORT_EXT1_WAKEUP
        info_.lines = static_cast<std::uint32_t>(esp_sleep_get_ext1_wakeup_status() & 0xFFFFFFFFu);
#endif
      }
      break;
    case ESP_RST_USB:  // USB Serial/JTAG asked for it (the outside USB-C port on TL-SN-002)
      info_.cause = ResetCause::kUsb;
      break;
    case ESP_RST_BROWNOUT:  // the cells sagged under a burst (HD-043)
      info_.cause = ResetCause::kBrownout;
      break;
    case ESP_RST_SW:
      info_.cause = ResetCause::kSoftware;
      break;
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_CPU_LOCKUP:
      info_.cause = ResetCause::kCrash;
      break;
    default:
      info_.cause = ResetCause::kPowerOn;
      break;
  }
}

bool Sleep::set_wake_enabled(std::uint8_t line, bool enabled) {
#if SOC_PM_SUPPORT_EXT1_WAKEUP
  if (line >= 64) return false;
  const std::uint64_t bit = 1ULL << line;
  mask_ = enabled ? (mask_ | bit) : (mask_ & ~bit);
  if (mask_ == 0) {
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);  // fails if never enabled
    return true;
  }
  // Slot WAKE lines and EXP_WAKE (EXP_INT_N inverted on the board) are all
  // active high: one ANY_HIGH mask, whichever lines the runtime armed (HD-034).
  return esp_sleep_enable_ext1_wakeup(mask_, ESP_EXT1_WAKEUP_ANY_HIGH) == ESP_OK;
#else
  (void)line;
  (void)enabled;
  return false;
#endif
}

void Sleep::enter_deep(std::uint64_t sleep_ms) {
  // The ext1 mask is already armed (set_wake_enabled); add the timer and go.
  // Deep sleep is a reset on the ESP32-H2: app_main starts again on wake.
  if (sleep_ms > 0) (void)esp_sleep_enable_timer_wakeup(sleep_ms * 1000ULL);
  esp_deep_sleep_start();
}

void Sleep::arm_light_sleep_wake() {
  // Automatic light sleep (esp_pm) wakes on the same lines the deep-sleep mask
  // holds: every armed wake line is active high (HD-034); a line stuck high is
  // already masked by the runtime, so it can't keep the CPU awake.
  for (std::uint8_t line = 0; line < 32; ++line) {
    const bool armed = (mask_ >> line) & 1u;
    if (armed == ((gpio_wake_ >> line) & 1u)) continue;
    if (armed) {
      (void)gpio_wakeup_enable(static_cast<gpio_num_t>(line), GPIO_INTR_HIGH_LEVEL);
    } else {
      (void)gpio_wakeup_disable(static_cast<gpio_num_t>(line));
    }
    gpio_wake_ = armed ? (gpio_wake_ | (1u << line)) : (gpio_wake_ & ~(1u << line));
  }
  if (gpio_wake_) (void)esp_sleep_enable_gpio_wakeup();
}

std::uint8_t* Sleep::retained() {
#if defined(SOC_RTC_MEM_SUPPORTED) && SOC_RTC_MEM_SUPPORTED
  return g_retained;
#else
  return nullptr;
#endif
}

std::uint8_t* Sleep::crash_memory() {
#if defined(SOC_RTC_MEM_SUPPORTED) && SOC_RTC_MEM_SUPPORTED
  return g_crash;
#else
  return nullptr;
#endif
}

std::size_t Sleep::retained_size() const {
#if defined(SOC_RTC_MEM_SUPPORTED) && SOC_RTC_MEM_SUPPORTED
  return kRetainedBytes;
#else
  return 0;
#endif
}

Watchdog::Watchdog(std::uint32_t timeout_ms) {
  esp_task_wdt_config_t cfg{};
  cfg.timeout_ms = timeout_ms;
  cfg.idle_core_mask = 1u;   // single-core H2: keep watching IDLE on core 0 as well
  cfg.trigger_panic = true;  // panic -> reset (CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT)
  // The startup code normally has the TWDT running already (CONFIG_ESP_TASK_WDT_INIT).
  esp_err_t err = esp_task_wdt_reconfigure(&cfg);
  if (err == ESP_ERR_INVALID_STATE) err = esp_task_wdt_init(&cfg);
  if (err == ESP_OK) err = esp_task_wdt_add(nullptr);  // this task (app_main)
  ok_ = err == ESP_OK;
  if (!ok_) ESP_LOGE(kTag, "talos watchdog unavailable (%s)", esp_err_to_name(err));
}

void Watchdog::feed() {
  if (ok_) esp_task_wdt_reset();
}

namespace {

const esp_partition_t* ota_partition(std::uint8_t slot) {
  return esp_partition_find_first(
      ESP_PARTITION_TYPE_APP,
      static_cast<esp_partition_subtype_t>(ESP_PARTITION_SUBTYPE_APP_OTA_MIN + slot), nullptr);
}

// The two slots updates use. Everything that reads, erases or writes goes
// through here, so the recovery program's slot can't be touched.
const esp_partition_t* app_slot(std::uint8_t slot) {
  return slot <= 1 ? ota_partition(slot) : nullptr;
}

// Also the space for an update's proof (partitions.csv: ota_proof).
const esp_partition_t* space(std::uint8_t slot) {
  if (slot != IFlash::kProofSlot) return app_slot(slot);
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                  static_cast<esp_partition_subtype_t>(0x40), "ota_proof");
}

// What may be changed: never the running slot.
const esp_partition_t* writable(std::uint8_t slot) {
  const esp_partition_t* p = space(slot);
  const esp_partition_t* running = esp_ota_get_running_partition();
  return p && running && p->address != running->address ? p : nullptr;
}

bool fits(const esp_partition_t* p, std::uint32_t offset, std::size_t n) {
  return p && offset <= p->size && n <= p->size - offset;
}

}  // namespace

// 0 makes the updater refuse every offer.
std::uint32_t Flash::slot_capacity() const {
#ifndef CONFIG_TALOS_OTA_ENABLED
  return 0;
#else
  const esp_partition_t* a = app_slot(0);
  const esp_partition_t* b = app_slot(1);
  return a && b ? std::min(a->size, b->size) : 0;
#endif
}

bool Flash::erase_block(std::uint8_t slot, std::uint32_t index) {
  const esp_partition_t* p = writable(slot);
  return p && index < p->size / kSector &&
         esp_partition_erase_range(p, index * kSector, kSector) == ESP_OK;
}

bool Flash::erase(std::uint8_t slot) {
  const esp_partition_t* p = writable(slot);
  return p && esp_partition_erase_range(p, 0, p->size) == ESP_OK;
}

bool Flash::write(std::uint8_t slot, std::uint32_t offset, const std::uint8_t* data,
                  std::size_t n) {
  const esp_partition_t* p = writable(slot);
  if (!fits(p, offset, n)) return false;
  // Flash encryption works on 16-byte blocks. Chunks are whole blocks, except
  // possibly an image's last one: its end is padded with erased bytes.
  constexpr std::size_t kBlock = 16;
  const std::size_t whole = p->encrypted ? n - n % kBlock : n;
  if (p->encrypted && offset % kBlock != 0) return false;
  if (whole && esp_partition_write(p, offset, data, whole) != ESP_OK) return false;
  if (whole == n) return true;
  std::uint8_t tail[kBlock];
  std::memset(tail, 0xFF, sizeof tail);
  std::memcpy(tail, data + whole, n - whole);
  return fits(p, offset + whole, sizeof tail) &&
         esp_partition_write(p, offset + whole, tail, sizeof tail) == ESP_OK;
}

bool Flash::read(std::uint8_t slot, std::uint32_t offset, std::uint8_t* out, std::size_t n) {
  const esp_partition_t* p = space(slot);
  return fits(p, offset, n) && esp_partition_read(p, offset, out, n) == ESP_OK;
}

// From the address this code runs at, not from otadata.
std::uint8_t Flash::running_slot() const {
  const esp_partition_t* running = esp_ota_get_running_partition();
  return running ? static_cast<std::uint8_t>(running->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN)
                 : 0xFF;
}

bool Flash::running_on_trial() const {
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  const esp_partition_t* running = esp_ota_get_running_partition();
  return running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

// Only the recovery program, which must not depend on otadata's old contents.
bool Flash::anchor_recovery() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  if (!running || running_slot() != kRecoverySlot) return false;
  const auto is_next = [running] {
    const esp_partition_t* next = esp_ota_get_boot_partition();
    return next && next->address == running->address;
  };
  if (!is_next() && esp_ota_set_boot_partition(running) != ESP_OK) return false;
  // Writes nothing if it's already valid. With anti-rollback it burns this
  // image's secure version, which must never be higher than the apps'
  // (CI checks: firmware/tools/app_version.py).
  return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK && is_next();
}

// Checks the whole image first (hash, signature, secure version).
bool Flash::select_slot(std::uint8_t slot) {
  const esp_partition_t* p = slot == kRecoverySlot ? ota_partition(slot)
                             : slot <= 1           ? writable(slot)
                                                   : nullptr;
  return p && slot != running_slot() && esp_ota_set_boot_partition(p) == ESP_OK;
}

bool Flash::mark_running_valid() {
  // With anti-rollback this also burns the image's secure version, for good.
  return !running_on_trial() || esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
}

// PROJECT_VER, a whole number (CMakeLists.txt). An image built any other way
// reads as 0, which no release uses, so the updater refuses it.
std::optional<std::uint32_t> Flash::image_version(std::uint8_t slot) const {
  const esp_partition_t* p = app_slot(slot);
  esp_app_desc_t desc;
  if (!p || esp_ota_get_partition_description(p, &desc) != ESP_OK) return std::nullopt;
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < sizeof desc.version && desc.version[i] != 0; ++i) {
    const char c = desc.version[i];
    if (c < '0' || c > '9') return 0;
    v = v * 10 + static_cast<std::uint64_t>(c - '0');
    if (v > UINT32_MAX) return 0;
  }
  return static_cast<std::uint32_t>(v);
}

}  // namespace talos::fw::esp
