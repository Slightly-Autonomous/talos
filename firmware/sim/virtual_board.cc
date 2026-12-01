#include "firmware/sim/virtual_board.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "firmware/esp_idf/main/board_tl_sn_001.h"
#include "firmware/esp_idf/main/board_tl_sn_002.h"
#include "firmware/portable/crash_guard.h"
#include "firmware/portable/ota_proof.h"

namespace talos::fw::sim {

// --- I2C --------------------------------------------------------------------------------

I2cDevice* I2cBus::target(std::uint8_t addr) {
  if (auto root = devices_.find({kRoot, addr}); root != devices_.end()) return root->second;
  int branch = -1;
  for (int b = 0; b < 8; ++b) {
    if (mask_ & (1u << b)) {
      if (branch != -1) return nullptr;  // two branches: address clash risk; refuse
      branch = b;
    }
  }
  if (branch < 0 || broken_[static_cast<std::size_t>(branch)]) return nullptr;
  if (branch_powered && !branch_powered(static_cast<std::uint8_t>(branch))) return nullptr;
  auto it = devices_.find({static_cast<std::uint8_t>(branch), addr});
  return it == devices_.end() ? nullptr : it->second;
}

bool I2cBus::held() const {
  for (std::size_t b = 0; b < stuck_.size(); ++b) {
    if (stuck_[b] && (mask_ & (1u << b))) return true;
  }
  return false;
}

bool I2cBus::write(std::uint8_t addr, const std::uint8_t* data, std::size_t n) {
  ++transactions_;
  if (held() || glitch()) return false;
  if (mux_ != 0 && addr == mux_) {
    if (n != 1 || mux_nack) return false;
    mask_ = data[0];
    return true;
  }
  I2cDevice* d = target(addr);
  return d && d->write(data, n);
}

bool I2cBus::write_read(std::uint8_t addr, const std::uint8_t* w, std::size_t wn, std::uint8_t* r,
                        std::size_t rn) {
  ++transactions_;
  if (held() || glitch()) return false;
  if (mux_ != 0 && addr == mux_) {  // TCA9546A: a read returns the control register
    if (mux_nack || wn != 0 || rn != 1) return false;
    r[0] = mask_;
    return true;
  }
  I2cDevice* d = target(addr);
  if (!d) return false;
  if (wn > 0 && !d->write(w, wn)) return false;
  return d->read(r, rn);
}

bool I2cBus::probe(std::uint8_t addr) {
  ++transactions_;
  if (held() || glitch()) return false;
  if (mux_ != 0 && addr == mux_) return !mux_nack;
  I2cDevice* d = target(addr);
  return d && d->acks();
}

bool RegisterDevice::write(const std::uint8_t* data, std::size_t n) {
  if (n == 0) return false;
  ptr_ = data[0];
  for (std::size_t i = 1; i < n; ++i) regs[ptr_++] = data[i];
  return true;
}

bool RegisterDevice::read(std::uint8_t* out, std::size_t n) {
  for (std::size_t i = 0; i < n; ++i) {
    out[i] = regs[ptr_];
    after_read(ptr_);
    ++ptr_;
  }
  return true;
}

IdEeprom::IdEeprom(ModuleCode code, std::uint8_t revision) {
  regs.fill(0xFF);
  const auto block = make_id_block(code, revision);
  std::copy(block.begin(), block.end(), regs.begin());
  const std::uint8_t eui[6] = {0x00, 0x04, 0xA3, 0x12, 0x34, static_cast<std::uint8_t>(code)};
  std::copy(std::begin(eui), std::end(eui), regs.begin() + 0xFA);
}

// --- TCA9535 ----------------------------------------------------------------------------

Tca9535Model::Tca9535Model() { power_on_reset(); }

void Tca9535Model::power_on_reset() {
  regs.fill(0);
  regs[0x02] = regs[0x03] = 0xFF;  // outputs
  regs[0x06] = regs[0x07] = 0xFF;  // all inputs
  snapshot_ = 0xFFFF;
}

void Tca9535Model::after_read(std::uint8_t reg) {
  if (reg > 1) return;
  for (std::uint8_t b = 0; b < 8; ++b) {
    const auto pin = static_cast<std::uint8_t>(reg * 8 + b);
    const auto bit = static_cast<std::uint16_t>(1u << pin);
    snapshot_ = level(pin) ? static_cast<std::uint16_t>(snapshot_ | bit)
                           : static_cast<std::uint16_t>(snapshot_ & ~bit);
  }
}

bool Tca9535Model::int_asserted() const {
  for (std::uint8_t pin = 0; pin < 16; ++pin) {
    if (!is_output(pin) && level(pin) != (((snapshot_ >> pin) & 1u) != 0)) return true;
  }
  return false;
}

bool Tca9535Model::write(const std::uint8_t* data, std::size_t n) {
  if (nack || !RegisterDevice::write(data, n)) return false;
  for (std::uint8_t pin = 0; pin < 16; ++pin) {
    if (is_output(pin) && level(pin)) {
      ever_driven_high = static_cast<std::uint16_t>(ever_driven_high | (1u << pin));
    }
  }
  if (on_write) on_write();
  return true;
}

bool Tca9535Model::is_output(std::uint8_t pin) const {
  return ((regs[0x06 + pin / 8] >> (pin % 8)) & 1u) == 0;
}

bool Tca9535Model::level(std::uint8_t pin) const {
  if (bridged_high & (1u << pin)) return true;
  if (is_output(pin)) return (regs[0x02 + pin / 8] >> (pin % 8)) & 1u;
  return external(pin);
}

bool Tca9535Model::read(std::uint8_t* out, std::size_t n) {
  if (nack) return false;
  for (std::uint8_t port = 0; port < 2; ++port) {
    std::uint8_t v = 0;
    for (std::uint8_t b = 0; b < 8; ++b) {
      if (level(static_cast<std::uint8_t>(port * 8 + b)))
        v = static_cast<std::uint8_t>(v | (1u << b));
    }
    regs[port] = static_cast<std::uint8_t>(v ^ regs[0x04 + port]);  // polarity inversion
  }
  return RegisterDevice::read(out, n);
}

// --- BQ25186 ----------------------------------------------------------------------------

Bq25186Model::Bq25186Model() { reset_registers(); }

void Bq25186Model::reset_registers() {
  regs.fill(0);
  const std::uint8_t reset[] = {0x46, 0x05, 0x24, 0x56, 0x84, 0x4D, 0x11, 0x42, 0x00, 0x40};
  std::copy(std::begin(reset), std::end(reset), regs.begin() + 0x03);
}

bool Bq25186Model::read(std::uint8_t* out, std::size_t n) {
  if (nack) return false;
  const bool charging_enabled = (regs[0x04] & 0x80) == 0;
  regs[0x00] = static_cast<std::uint8_t>(
      (ts_open ? 0x80 : 0) | ((vin_good && charging_enabled ? 1 : 3) << 5) | (vin_good ? 0x01 : 0));
  regs[0x01] = static_cast<std::uint8_t>((ts_zone & 0x3) << 3);
  const bool ok = RegisterDevice::read(out, n);
  return ok;
}

Lis2dw12::Lis2dw12(Gpio& gpio, std::uint8_t int_line, const Clock& clock)
    : gpio_(gpio), line_(int_line), clock_(clock) {
  reset_registers();
}

void Lis2dw12::reset_registers() {
  regs.fill(0);
  impact_x_mg_ = 0;
  regs[0x0F] = 0x44;  // WHO_AM_I
  regs[0x21] = 0x04;  // CTRL2 reset value: IF_ADD_INC
  pulsing_ = false;
}

void Lis2dw12::set_int(bool v) { gpio_.set(line_, v || int_stuck_high); }

bool Lis2dw12::write(const std::uint8_t* data, std::size_t n) {
  const std::uint8_t keep = read_only_reg >= 0 ? regs[static_cast<std::size_t>(read_only_reg)] : 0;
  const bool ok = RegisterDevice::write(data, n);
  if (read_only_reg >= 0) regs[static_cast<std::size_t>(read_only_reg)] = keep;
  if (regs[0x21] & 0x40) {  // CTRL2 SOFT_RESET: registers back to defaults, bit self-clears
    reset_registers();
    set_int(false);
  }
  return ok;
}

void Lis2dw12::load_outputs() {
  const bool high_pass = (regs[0x25] & 0x08) != 0;
  const std::uint8_t st = (regs[0x22] >> 6) & 0x3;
  const std::int32_t st_mg = st == 1 ? self_test_mg : st == 2 ? -self_test_mg : 0;
  // CTRL6 FS: 00 +/-2 g (0.244 mg/LSB), 01 +/-4 g (0.488), 10 +/-8 g, 11 +/-16 g.
  const std::int32_t ug_per_lsb = 244 << ((regs[0x25] >> 4) & 0x3);
  for (int axis = 0; axis < 3; ++axis) {
    std::int32_t mg = high_pass ? 0 : static_mg[static_cast<std::size_t>(axis)];
    // A jolt is brief: the post-event sample shows it, later samples do not.
    if (axis == 0 && clock_.now_ms() < impact_until_) mg += impact_x_mg_;
    mg += st_mg;
    const auto lsb = static_cast<std::int16_t>(std::clamp(mg * 1000 / ug_per_lsb, -8191, 8191) * 4);
    regs[0x28 + 2 * axis] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(lsb) & 0xFF);
    regs[0x29 + 2 * axis] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(lsb) >> 8);
  }
}

bool Lis2dw12::read(std::uint8_t* out, std::size_t n) {
  if (ptr_ >= 0x28 && ptr_ <= 0x2D) load_outputs();
  return RegisterDevice::read(out, n);
}

void Lis2dw12::impact(std::int32_t mg) {
  const double threshold_mg = (regs[0x34] & 0x3F) * 31.25;
  const bool int1_wakeup = (regs[0x23] & 0x20) != 0;
  const bool interrupts_enabled = (regs[0x3F] & 0x20) != 0;
  if ((regs[0x34] & 0x3F) == 0 || std::abs(mg) < threshold_mg) return;
  impact_x_mg_ = mg;  // the post-event sample the driver reads
  impact_until_ = clock_.now_ms() + kImpactVisibleMs;
  regs[0x38] |= 0x08;  // WU_IA
  regs[0x3B] |= 0x02;  // ALL_INT_SRC WU_IA
  if (!int1_wakeup || !interrupts_enabled) return;
  set_int(true);
  // Without LIR the pin (and WU_IA) last one ODR period: 100 Hz -> 10 ms.
  const std::uint8_t odr = regs[0x20] >> 4;
  const TimeMs period = odr >= 6 ? 5 : odr == 5 ? 10 : odr == 4 ? 20 : 80;
  pulsing_ = (regs[0x22] & 0x10) == 0;
  pulse_until_ = clock_.now_ms() + period;
}

void Lis2dw12::tick() {
  if (pulsing_ && clock_.now_ms() >= pulse_until_) {
    pulsing_ = false;
    regs[0x38] = static_cast<std::uint8_t>(regs[0x38] & ~0x08);
    regs[0x3B] = static_cast<std::uint8_t>(regs[0x3B] & ~0x02);
    set_int(false);
  }
}

void Lis2dw12::after_read(std::uint8_t reg) {
  if (reg == 0x38 || reg == 0x3B) {  // reading either source register clears the latch
    regs[0x38] = static_cast<std::uint8_t>(regs[0x38] & ~0x08);
    regs[0x3B] = static_cast<std::uint8_t>(regs[0x3B] & ~0x02);
    pulsing_ = false;
    set_int(false);
  }
}

// --- TMAG5273 ---------------------------------------------------------------------------

Tmag5273::Tmag5273(Gpio& gpio, std::uint8_t wake_line, const Clock& clock, std::int32_t range_mt,
                   std::int32_t lsb_per_mt)
    : gpio_(gpio), line_(wake_line), clock_(clock), range_mt_(range_mt), lsb_per_mt_(lsb_per_mt) {
  regs[0x0D] = range_mt > 40 ? 0x02 : 0x01;  // DEVICE_ID: x1 (+/-40/80 mT) or x2 (+/-133/266 mT)
  regs[0x0E] = 0x49;                         // MANUFACTURER_ID "TI"
  regs[0x0F] = 0x54;
}

void Tmag5273::set_field(std::int32_t x_ut, std::int32_t y_ut, std::int32_t z_ut) {
  field_ut_ = {x_ut, y_ut, z_ut};
  evaluate();  // a W&S wake converts the armed channels; nothing else updates
}

void Tmag5273::update_results() {
  const std::uint8_t channels = regs[0x02] >> 4;  // MAG_CH_EN: bit 0 X, 1 Y, 2 Z
  for (int axis = 0; axis < 3; ++axis) {
    if ((channels & (1u << axis)) == 0) continue;
    const auto lsb =
        static_cast<std::int16_t>(std::clamp(field_ut_[axis] * lsb_per_mt_ / 1000, -32768, 32767));
    regs[0x12 + 2 * axis] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(lsb) >> 8);
    regs[0x13 + 2 * axis] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(lsb) & 0xFF);
  }
}

void Tmag5273::evaluate() {
  // Threshold interrupt only in W&S mode with THRSLD_INT and INT through the INT pin.
  if (!in_wake_sleep() || (regs[0x08] & 0x40) == 0 || ((regs[0x08] >> 2) & 0x7) != 1) return;
  update_results();
  const bool below = (regs[0x03] & 0x20) != 0;
  bool fire = false;
  for (int axis = 0; axis < 3; ++axis) {
    const std::uint8_t code = regs[0x04 + axis] & 0x7F;  // THR_HYST = 1: 7 LSBs, +/- band
    if (code == 0) continue;
    const std::int32_t thr_ut = code * range_mt_ * 1000 / 128;
    const std::int32_t b = std::abs(field_ut_[axis]);
    fire |= below ? b < thr_ut : b > thr_ut;
  }
  if (!fire) return;
  regs[0x01] = static_cast<std::uint8_t>(regs[0x01] & ~0x03);  // exits W&S to standby
  gpio_.set(line_, true);                                      // INT latched (WAKE high)
}

bool Tmag5273::write(const std::uint8_t* data, std::size_t n) {
  gpio_.set(line_, false);  // any valid address clears the latched INT
  const std::uint8_t mode_before = regs[0x01] & 0x03;
  const bool ok = RegisterDevice::write(data, n);
  const std::uint8_t mode = regs[0x01] & 0x03;
  if (mode != mode_before) {
    regs[0x18] = static_cast<std::uint8_t>(regs[0x18] & ~0x01);  // RESULT_STATUS: no new data yet
    continuous_since_ = clock_.now_ms();
  }
  evaluate();  // newly armed W&S converts on its first wake
  return ok;
}

// Continuous mode: the first conversion of the enabled channels is ready
// about 0.2 ms after the mode change; the model rounds that up to 1 ms.
void Tmag5273::settle_conversion() {
  if (!never_converts && (regs[0x01] & 0x03) == 0x02 && clock_.now_ms() >= continuous_since_ + 1) {
    update_results();
    regs[0x18] |= 0x01;
  }
}

bool Tmag5273::read(std::uint8_t* out, std::size_t n) {
  gpio_.set(line_, false);
  settle_conversion();
  return RegisterDevice::read(out, n);
}

// --- SHT40 ------------------------------------------------------------------------------

void Sht40::load(std::uint16_t a, std::uint16_t b) {
  out_ = {static_cast<std::uint8_t>(a >> 8), static_cast<std::uint8_t>(a & 0xFF), 0,
          static_cast<std::uint8_t>(b >> 8), static_cast<std::uint8_t>(b & 0xFF), 0};
  out_[2] = Sht40Driver::crc8(out_.data(), 2);
  out_[5] = Sht40Driver::crc8(out_.data() + 3, 2);
}

void Sht40::load_measurement(double t_c) {
  const auto t_raw = static_cast<std::uint16_t>(std::lround((t_c + 45.0) * 65535.0 / 175.0));
  const auto rh_raw =
      static_cast<std::uint16_t>(std::lround((humidity_pct + 6.0) * 65535.0 / 125.0));
  load(t_raw, rh_raw);
  if (corrupt_t_crc) out_[2] = static_cast<std::uint8_t>(out_[2] ^ 0xFF);
  if (corrupt_crc) out_[5] = static_cast<std::uint8_t>(out_[5] ^ 0xFF);
}

bool Sht40::write(const std::uint8_t* data, std::size_t n) {
  const TimeMs now = clock_.now_ms();
  if (n != 1 || now < busy_until_) return false;  // NACK while a command runs
  ready_ = false;
  switch (data[0]) {
    case 0xFD:
      load_measurement(temperature_c);
      busy_until_ = now + measure_ms;
      ready_ = true;
      return true;
    case 0x1E:  // heater 20 mW for 1 s: the rise scales with power
    case 0x2F:  // heater 110 mW for 1 s, then a high-precision measurement of the hot die
      load_measurement(temperature_c + heater_rise_c * (data[0] == 0x1E ? 20.0 / 110.0 : 1.0));
      busy_until_ = now + 1'100;
      ready_ = true;
      return true;
    case 0x89:
      load(static_cast<std::uint16_t>(serial >> 16), static_cast<std::uint16_t>(serial & 0xFFFF));
      busy_until_ = now + 1;
      ready_ = true;
      return true;
    case 0x94:
      busy_until_ = now + 1;
      return true;
    default:
      return false;
  }
}

bool Sht40::read(std::uint8_t* out, std::size_t n) {
  if (!ready_ || n != 6 || clock_.now_ms() < busy_until_) return false;
  std::copy(out_.begin(), out_.end(), out);
  ready_ = false;
  return true;
}

// --- Store / Flash / Link -----------------------------------------------------------------

std::optional<std::size_t> Store::get(StoreKey key, std::uint8_t* buf, std::size_t cap) {
  auto it = kv_.find(key);
  if (it == kv_.end() || it->second.size() > cap) return std::nullopt;
  std::copy(it->second.begin(), it->second.end(), buf);
  return it->second.size();
}

void Store::erase_working_partition() {
  for (auto it = kv_.begin(); it != kv_.end();) {
    it = is_permanent(it->first) ? std::next(it) : kv_.erase(it);
  }
}

bool Store::put(StoreKey key, const std::uint8_t* data, std::size_t n) {
  ++puts;
  ++puts_by_key[key];
  if (fail_puts > 0) {
    --fail_puts;
    return false;  // power lost before the write committed: old value stays
  }
  if (!power()) return false;
  kv_[key] = std::vector<std::uint8_t>(data, data + n);
  return true;
}

bool Flash::has_image(std::uint8_t slot) const {
  if (slot == kRecoverySlot) return recovery_installed;
  if (slot <= 1 && image_check) return image_check(slots_[slot]);
  if (slot <= 1 && damaged[slot]) return false;
  if (slot <= 1 && image_size && written_[slot] < *image_size) return false;
  // A real image starts with a header; an erased one is all ones.
  return slot <= 1 && std::any_of(slots_[slot].begin(), slots_[slot].begin() + 16,
                                  [](std::uint8_t b) { return b != 0xFF; });
}

std::vector<std::uint8_t>* Flash::space(std::uint8_t slot) {
  if (slot == kProofSlot) return &proof_;
  return slot <= 1 ? &slots_[slot] : nullptr;
}

bool Flash::erase(std::uint8_t slot) {
  if (slot > 1 || slot == running_slot()) return false;
  std::fill(slots_[slot].begin(), slots_[slot].end(), 0xFF);
  if (clock) clock->advance(erase_ms_per_block * (slots_[slot].size() / kBlock));
  return true;
}

bool Flash::erase_block(std::uint8_t slot, std::uint32_t index) {
  auto* bytes = space(slot);
  if (!bytes || slot == running_slot() ||
      (static_cast<std::size_t>(index) + 1) * kBlock > bytes->size()) {
    return false;
  }
  if (!power()) return false;
  if (clock) clock->advance(erase_ms_per_block);
  if (slot == kProofSlot && proof_writes_do_nothing) return true;
  if (slot <= 1 && index == 0) {
    damaged[slot] = false;
    written_[slot] = 0;
  }
  const auto first = bytes->begin() + static_cast<std::ptrdiff_t>(index) * kBlock;
  std::fill(first, first + kBlock, 0xFF);
  return true;
}

bool Flash::write(std::uint8_t slot, std::uint32_t offset, const std::uint8_t* data,
                  std::size_t n) {
  auto* bytes = space(slot);
  if (!bytes || slot == running_slot() || offset + n > bytes->size()) return false;
  if (!power()) return false;
  if (slot == kProofSlot && proof_writes_do_nothing) return true;
  std::copy(data, data + n, bytes->begin() + offset);
  if (slot <= 1 && written_[slot] != UINT32_MAX) {
    written_[slot] = std::max(written_[slot], offset + static_cast<std::uint32_t>(n));
  }
  return true;
}

bool Flash::read(std::uint8_t slot, std::uint32_t offset, std::uint8_t* out, std::size_t n) {
  const auto* bytes = space(slot);
  if (!bytes || offset + n > bytes->size()) return false;
  std::copy(bytes->begin() + offset, bytes->begin() + offset + static_cast<std::ptrdiff_t>(n), out);
  return true;
}

bool Link::send(const DeviceEvent& e) {
  ++attempts;
  if (!connected) return false;
  if (drop_next > 0) {
    --drop_next;
    return true;  // the radio took it; it was lost in the air
  }
  uplink.push_back(e);
  return true;
}

std::optional<Downlink> Link::receive() {
  if (!connected || downlink.empty()) return std::nullopt;
  Downlink d = downlink.front();
  downlink.pop_front();
  return d;
}

// --- Rev A board --------------------------------------------------------------------------

RevABoard::RevABoard(const BoardSupport& board, const Clock* clock) : board_(board), clock_(clock) {
  exp_a.on_write = [this] { on_exp_a_write(); };
  exp_a.external = [this](std::uint8_t pin) {
    // P00-03 SW_EN and P04-07 AON_EN: 1M pull-downs (both rails default off);
    // P10-17 RESET_N/CS_N: 100k pull-up to the slot's AON.
    if (pin < 8) return false;
    return aon_on(static_cast<std::uint8_t>((pin - 8) % 4));
  };
  exp_b.external = [this](std::uint8_t pin) {
    if (pin < 4) return !seated[pin] && exp_b.level(11);  // pulled up to PRESENT_PROBE
    if (pin < 8) {
      const auto slot = static_cast<std::uint8_t>(pin - 4);
      return aon_on(slot) && !alert_low[slot];  // pulled up to the slot's AON
    }
    switch (pin) {
      case 8:
      case 9:
        return false;  // UART_SEL: 1M pull-downs
      case 10:
        return true;  // UART_MUX_EN_N: 100k pull-up (mux off)
      case 11:
        return false;  // PRESENT_PROBE undriven
      case 12:
        return true;  // CHG_INT_N idle
      case 13:
        return !charger.vin_good;  // CHG_PG_N
      case 14:
        return source == Source::kUsb;  // PMUX_ST: high while IN1 (USB) is selected
      case 15: {  // SW_FAULT_N: 100k pull-up, wired-OR open-drain FAULT_N of the SW switches
        for (std::uint8_t slot = 0; slot < kSlots; ++slot) {
          if (sw_overload[slot] && sw_on(slot)) return false;
        }
        return true;
      }
      default:
        return false;
    }
  };
  exp_c.external = [this](std::uint8_t pin) {
    // P00-P03 slot LED cathodes: pulled to V3V3_CORE through LED + 2.2k when undriven.
    if (pin < 4) return true;
    if (pin == 4) return lid_open;  // TAMPER_N: 1M pull-up, the closed loop grounds it
    return false;                   // not connected (floating; firmware drives them low)
  };
}

bool RevABoard::exp_wake() const {
  if (exp_wake_dead) return false;
  return exp_int_stuck || exp_a.int_asserted() || exp_b.int_asserted() || exp_c.int_asserted();
}

bool RevABoard::slot_led(std::uint8_t slot) const {
  const ExpanderPin& p = board_.slot_led_n[slot];
  return p.wired() && exp_c.is_output(p.pin) && !exp_c.level(p.pin);
}

bool RevABoard::expander_pin(const ExpanderPin& p, bool undriven) const {
  const Tca9535Model& chip = p.address == exp_a_address()           ? exp_a
                             : p.address == board_.tamper_n.address ? exp_c
                                                                    : exp_b;
  return chip.is_output(p.pin) ? chip.level(p.pin) : undriven;
}

void RevABoard::on_exp_a_write() {
  const TimeMs now = clock_ ? clock_->now_ms() : 0;
  for (std::uint8_t slot = 0; slot < kSlots; ++slot) {
    const auto& io = board_.slot_io[slot];
    if (!expander_pin(io.aon_enable, false)) {
      if (aon_enabled_at_[slot]) ++aon_cuts[slot];
      aon_enabled_at_[slot].reset();
    } else if (!aon_enabled_at_[slot]) {
      aon_enabled_at_[slot] = now;
    }
    const bool driven_high = (exp_a.is_output(io.reset_n.pin) && exp_a.level(io.reset_n.pin)) ||
                             (exp_a.is_output(io.cs_n.pin) && exp_a.level(io.cs_n.pin));
    if (driven_high && !aon_on(slot)) backfed[slot] = true;
  }
}

bool RevABoard::aon_on(std::uint8_t slot) const {
  if (!expander_pin(board_.slot_io[slot].aon_enable, false)) return false;
  if (!clock_) return true;
  // Enabled by a write this model has not seen (none today): treat as up.
  if (!aon_enabled_at_[slot]) return true;
  return clock_->now_ms() >= *aon_enabled_at_[slot] + aon_rise_ms;
}
bool RevABoard::sw_on(std::uint8_t slot) const {
  return aon_on(slot) && expander_pin(board_.slot_io[slot].sw_enable, false);
}
bool RevABoard::reset_n(std::uint8_t slot) const {
  return expander_pin(board_.slot_io[slot].reset_n, aon_on(slot));
}
bool RevABoard::cs_n(std::uint8_t slot) const {
  return expander_pin(board_.slot_io[slot].cs_n, aon_on(slot));
}

// --- Node -------------------------------------------------------------------------------

BoardSupport tl_sn_001_board() { return board::tl_sn_001(); }
BoardSupport tl_sn_002_board() { return board::sn002::tl_sn_002(); }

// --- TL-SN-002 board ----------------------------------------------------------------------

Sn002Board::Sn002Board(const BoardSupport& board) : board_(board) {
  exp.external = [this](std::uint8_t pin) {
    // Lamp cathodes (P00-P07) are pulled to 3V3 through lamp + 2.2k when undriven;
    // PIR_PWR has the RC filter's pull-down; P11 is TAMPER_DOOR (4.7M pull-up,
    // SW5 to GND while the door is shut); P12-P17 are unconnected.
    if (board_.battery_door.wired() && pin == board_.battery_door.pin) return battery_door_open;
    return pin < 8;
  };
  exp.on_write = [this] {
    const bool on = pir_powered();
    if (pir_was_on_ && !on) ++pir_power_cycles;
    pir_was_on_ = on;
  };
}

bool Sn002Board::pir_powered() const {
  const ExpanderPin& p = board_.slot_io[2].aon_enable;
  return p.wired() && exp.is_output(p.pin) && exp.level(p.pin);
}

bool Sn002Board::pin_lit(const ExpanderPin& p) const {
  return p.wired() && exp.is_output(p.pin) && !exp.level(p.pin);
}

bool Sn002Board::lamp(Lamp l) const { return pin_lit(board_.lamp_n[static_cast<std::size_t>(l)]); }

bool Sn002Board::sensor_led(std::uint8_t slot) const { return pin_lit(board_.slot_led_n[slot]); }

BoardSupport default_board() {
  BoardSupport b;
  for (std::uint8_t i = 0; i < kSlots; ++i) {
    b.slots[i] = SlotWiring{true, i, i, i == 2};
  }
  return b;
}

Node::Node(BoardSupport b, std::uint32_t flash_capacity, ILink* link_override)
    : i2c(b.mux_address),
      flash(flash_capacity),
      board(b),
      platform_{
          clock, gpio, i2c, select_power(), store, flash, link_override ? *link_override : link,
          board} {
  flash.clock = &clock;
  flash.power = store.power = flash.boot.power = [this] { return power_switch.change(); };
}

IPower& Node::select_power() {
  for (const std::uint8_t line : {board.mux_reset_line, board.status_led_line}) {
    if (line < 32) gpio.outputs |= 1u << line;
  }
  if (board.service_button_line < 32) gpio.set(board.service_button_line, true);  // pull-up
  if (board.mux_reset_line != 0xFF) {
    gpio.on_write = [this](std::uint8_t line, bool level) {
      if (line == board.mux_reset_line && !level) {
        i2c.reset_mux();
        ++i2c.mux_resets;
      }
    };
  }
  if (board.slots[0].fixed_module != 0) {
    // TL-SN-002: the expander on the root bus, the direct lines read live.
    sn002_.emplace(board);
    i2c.attach(I2cBus::kRoot, board.lamp_n[0].address, &sn002_->exp);
    gpio.live = [this](std::uint8_t line) -> std::optional<bool> {
      if (line == board.tamper_line) return sn002_->tamper_line();
      if (line == board.user_button_line) return sn002_->user_pressed;
      if (line == board.usb_present_line) return sn002_->usb;
      if (line == board.slots[2].wake_line) {
        return sn002_->pir_powered() && (sn002_->pir_out || sn002_->pir_stuck_high);
      }
      return std::nullopt;
    };
    attach_built_ins();
    board_io_.emplace(i2c, clock, adc, board, &gpio);
    return *board_io_;
  }
  if (!board.slot_io[0].aon_enable.wired()) return power;
  rev_a_.emplace(board, &clock);
  i2c.attach(I2cBus::kRoot, board.slot_io[0].aon_enable.address, &rev_a_->exp_a);
  i2c.attach(I2cBus::kRoot, board.slot_io[0].present_n.address, &rev_a_->exp_b);
  if (board.tamper_n.wired()) i2c.attach(I2cBus::kRoot, board.tamper_n.address, &rev_a_->exp_c);
  if (board.expander_wake_line < 32) {
    gpio.live = [this](std::uint8_t line) -> std::optional<bool> {
      if (line == board.expander_wake_line) return rev_a_->exp_wake();
      return std::nullopt;
    };
  }
  if (board.charger_address) i2c.attach(I2cBus::kRoot, board.charger_address, &rev_a_->charger);
  i2c.branch_powered = [this](std::uint8_t branch) {
    for (std::uint8_t s = 0; s < kSlots; ++s) {
      if (board.slots[s].i2c_branch == branch) return rev_a_->aon_on(s);
    }
    return true;
  };
  board_io_.emplace(i2c, clock, adc, board);
  return *board_io_;
}

// TL-SN-002 built-ins: soldered on, always on the root bus (no mux, no ID EEPROM).
void Node::attach_built_ins() {
  for (std::uint8_t slot = 0; slot < kSlots; ++slot) {
    const auto code = static_cast<ModuleCode>(board.slots[slot].fixed_module);
    const std::uint8_t wake = board.slots[slot].wake_line;
    if (code == ModuleCode::kTmag5273A2) {
      halls_[slot] = std::make_unique<Tmag5273>(
          gpio, wake, clock, Tmag5273ContactDriver::kA2RangeMt, Tmag5273ContactDriver::kA2LsbPerMt);
      i2c.attach(I2cBus::kRoot, Tmag5273ContactDriver::kX2Addr, halls_[slot].get());
    } else if (code == ModuleCode::kLis2dw12) {
      imus_[slot] = std::make_unique<Lis2dw12>(gpio, wake, clock);
      i2c.attach(I2cBus::kRoot, Lis2dw12Driver::kAddr, imus_[slot].get());
    } else if (code == ModuleCode::kSht40) {
      shts_[slot] = std::make_unique<Sht40>(clock);
      i2c.attach(I2cBus::kRoot, Sht40Driver::kAddr, shts_[slot].get());
    }
  }
}

void Node::set_line(std::uint8_t line, bool level) {
  if (sn002_ && line == board.slots[2].wake_line) {
    sn002_->pir_out = level;
    return;
  }
  gpio.set(line, level);
}

void Node::insert(std::uint8_t slot, ModuleCode code) {
  const std::uint8_t branch = board.slots[slot].i2c_branch;
  eeproms_[slot] = std::make_unique<IdEeprom>(code, 1);
  i2c.attach(branch, board.id_eeprom_address, eeproms_[slot].get());
  if (rev_a_) rev_a_->seated[slot] = true;
  if (code == ModuleCode::kTlTest001) {
    // TL-TEST-001: P00 drives WAKE, P01 ALERT_N (through 1k); P10/P11 read
    // CS_N/RESET_N. Other inputs idle high.
    test_cards_[slot] = std::make_unique<Tca9535Model>();
    Tca9535Model* card = test_cards_[slot].get();
    card->external = [this, slot](std::uint8_t pin) {
      if (rev_a_ && pin == 8) return rev_a_->cs_n(slot);
      if (rev_a_ && pin == 9) return rev_a_->reset_n(slot);
      return true;
    };
    const std::uint8_t wake = board.slots[slot].wake_line;
    card->on_write = [this, card, slot, wake] {
      if (wake != 0xFF && !card_wake_open[slot]) {
        gpio.set(wake, card->is_output(0) && card->level(0));
      }
      if (rev_a_ && !card_alert_open[slot]) {
        rev_a_->alert_low[slot] = card->is_output(1) && !card->level(1);
      }
    };
    i2c.attach(branch, TestCardDriver::kExpanderAddr, card);
  } else if (code == ModuleCode::kLis2dw12 || code == ModuleCode::kTlMod003Imu) {
    imus_[slot] = std::make_unique<Lis2dw12>(gpio, board.slots[slot].wake_line, clock);
    i2c.attach(branch, Lis2dw12Driver::kAddr, imus_[slot].get());
  } else if (code == ModuleCode::kTmag5273Contact) {
    halls_[slot] = std::make_unique<Tmag5273>(gpio, board.slots[slot].wake_line, clock);
    i2c.attach(branch, Tmag5273ContactDriver::kAddr, halls_[slot].get());
  } else if (code == ModuleCode::kSht40 || code == ModuleCode::kTlMod004Env) {
    shts_[slot] = std::make_unique<Sht40>(clock);
    i2c.attach(branch, Sht40Driver::kAddr, shts_[slot].get());
  }
}

void Node::remove(std::uint8_t slot) {
  const std::uint8_t branch = board.slots[slot].i2c_branch;
  for (std::uint8_t addr = 0; addr < 0x80; ++addr) i2c.detach(branch, addr);
  if (rev_a_) rev_a_->seated[slot] = false;
}

void Node::boot() {
  runtime_.reset();
  recovery_.reset();
  // Every reset, a deep-sleep wake included, goes through the bootloader.
  (void)flash.boot.reset();
  // Bounded: an approved image that dies here would loop for ever.
  for (int i = 0; i < 10 && flash.dies_at_start && flash.boot.running() == flash.dies_at_start;
       ++i) {
    ++flash.early_deaths;
    (void)flash.boot.reset();
    flash.stuck_restarting = i == 9 && flash.boot.running() == flash.dies_at_start;
  }
  start();
}

void Node::start() {
  runtime_.reset();
  recovery_.reset();
  reset_wanted_ = false;
  if (flash.running_slot() == IFlash::kRecoverySlot) {
    recovery_.emplace(clock, store, flash, platform_.link, recovery_radio, sleep, &watchdog);
    watchdog.last_feed_ms = clock.now_ms();
    recovery_->boot();
    sleep.info = WakeInfo{};
    return;
  }
  // As main.cc does first.
  Ota ota(clock, store, flash, &watchdog);
  if (escape_crash_loop(sleep, ota)) {
    ++reboots_;
    if (stop_at_reset) {
      reset_wanted_ = true;
      return;
    }
    sleep.info = WakeInfo{ResetCause::kSoftware, 0};
    boot();
    return;
  }
  if (rev_a_) board_io_.emplace(i2c, clock, adc, board);  // same storage: platform_ stays bound
  if (sn002_) board_io_.emplace(i2c, clock, adc, board, &gpio);
  runtime_.emplace(platform_, &watchdog, &sleep);
  watchdog.last_feed_ms = clock.now_ms();  // the ESP port arms it right before boot()
  runtime_->boot();
  sleep.info = WakeInfo{};  // the next reset is a plain one unless a test says otherwise

  for (std::uint8_t l = 0; l < 32; ++l) last_lines_[l] = gpio.read(l);
}

void Node::crash() {
  sleep.info = WakeInfo{ResetCause::kCrash, 0};
  boot();
}

void Node::wake_from_deep_sleep(std::uint32_t lines) {
  sleep.info.cause = lines ? ResetCause::kDeepSleepGpio : ResetCause::kDeepSleepTimer;
  sleep.info.lines = lines;
  boot();
}

void Node::run_for(TimeMs ms) {
  const TimeMs end = clock.now_ms() + ms;
  while (clock.now_ms() < end && !reset_wanted_) {
    if (recovery_) {
      // Nothing happens with the radio off, so skip to the next thing to do
      // (tests run weeks of it).
      const TimeMs wake = std::min(recovery_->next_wake_ms(), end);
      const TimeMs ms_on = 1;
      if (!recovery_radio.on && wake > clock.now_ms() + ms_on) {
        clock.advance(wake - clock.now_ms());
      } else {
        clock.advance(ms_on);
        if (recovery_radio.on) ++recovery_radio.on_ms;
      }
      if (clock.now_ms() >= recovery_->next_wake_ms() || recovery_radio.on) recovery_->step();
      if (recovery_->reboot_requested()) {
        ++reboots_;
        if (stop_at_reset) {
          reset_wanted_ = true;
          return;
        }
        sleep.info = WakeInfo{ResetCause::kSoftware, 0};
        boot();
      }
      continue;
    }
    clock.advance(1);
    for (auto& [slot, imu] : imus_) imu->tick();

    bool edge = false;
    for (std::uint8_t l = 0; l < 32; ++l) {
      const bool v = gpio.read(l);
      if (v != last_lines_[l]) edge = true;
      last_lines_[l] = v;
    }
    bool run = false;
    if (esp_polling) {
      run = clock.now_ms() >= next_poll_;
    } else {
      if (edge) runtime_->on_interrupt();
      run =
          edge || clock.now_ms() >= runtime_->next_wake_ms() || !link.downlink.empty() || poll_link;
    }
    if (run) {
      runtime_->step();
      if (esp_polling) {
        const TimeMs now = clock.now_ms();
        const TimeMs wake = runtime_->next_wake_ms();
        next_poll_ = now + std::clamp<TimeMs>(wake > now ? wake - now : 1, 1, 20);
      }
    }
    if (runtime_->reboot_requested()) {
      ++reboots_;
      if (stop_at_reset) {
        reset_wanted_ = true;
        return;
      }
      sleep.info = WakeInfo{ResetCause::kSoftware, 0};
      boot();
    } else if (esp_polling && clock.now_ms() - watchdog.last_feed_ms > watchdog.timeout_ms) {
      ++watchdog.bites;  // task watchdog panic: the chip resets
      ++reboots_;
      crash();
    }
  }
}

std::vector<DeviceEvent> Node::drain_and_ack() {
  // Like the hub: retransmissions of the same (boot_epoch, seq) count once.
  std::vector<DeviceEvent> out;
  for (const auto& e : link.uplink) {
    const bool seen = std::any_of(out.begin(), out.end(), [&](const DeviceEvent& o) {
      return o.boot_epoch == e.boot_epoch && o.seq == e.seq;
    });
    if (!seen) out.push_back(e);
    link.downlink.push_back(Ack{e.boot_epoch, e.seq});
  }
  link.uplink.clear();
  for (const auto& e : out) {
    if (!serve_proof || e.kind != EventKind::kOtaStatus) continue;
    if (e.a == static_cast<std::int32_t>(OtaState::kPendingVerify)) {
      proof_version = e.b;
      link.downlink.push_back(ProofFile("sim", proof_version).offer());
    } else if (e.a == static_cast<std::int32_t>(OtaState::kProving)) {
      const ProofFile proof("sim", proof_version);
      std::uint32_t offset = e.b;
      for (int i = 0; i < 6 && offset < ProofFile::kSize; ++i) {
        const OtaChunk c = proof.chunk(offset);
        offset += c.length;
        link.downlink.push_back(c);
      }
    }
  }
  return out;
}

}  // namespace talos::fw::sim
