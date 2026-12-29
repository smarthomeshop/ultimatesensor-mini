#include "mini_scd41.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include <algorithm>
#include <cmath>
#include <string>

namespace esphome::mini_scd41 {

// Sensirion SCD4x datasheet, sections 3.6–3.9. Explicit 16-bit commands:
// SensirionI2CDevice infers the wire width from the argument type.
static constexpr uint16_t STOP = 0x3f86, START = 0x21ac, READY = 0xe4b8, READ = 0xec05;
static constexpr uint16_t OFFSET = 0x241d, GET_OFFSET = 0x2318, ALTITUDE = 0x2427, PRESSURE = 0xe000;
static constexpr uint16_t SET_ASC = 0x2416, GET_ASC = 0x2313, SET_TARGET = 0x243a, GET_TARGET = 0x233f;
static constexpr uint16_t FRC = 0x362f;
static constexpr uint32_t SETTLE_MS = 5000, MODE_RETRY_MS = 60000, COOLDOWN_MS = 600000;

// Low-power mode produces a frame about every 30 s. Give an early
// poll one more chance within the normal sample freshness margin.
static constexpr uint32_t FIRST_FRAME_MS = 30000, RECHECK_MS = 3000;

static int ppm(float value, int maximum) {
  return std::isfinite(value) && value >= 400 && value <= maximum && std::floor(value) == value
             ? static_cast<int>(value) : -1;
}

void MiniSCD41::configure(sensor::Sensor *co2, sensor::Sensor *temperature, sensor::Sensor *humidity,
                          switch_::Switch *asc, number::Number *target, number::Number *reference,
                          text_sensor::TextSensor *asc_status, text_sensor::TextSensor *frc_status, float offset) {
  co2_ = co2;
  temperature_ = temperature;
  humidity_ = humidity;
  asc_ = asc;
  target_ = target;
  reference_ = reference;
  asc_status_ = asc_status;
  frc_status_ = frc_status;
  offset_ = static_cast<uint16_t>(offset * (65536.0f / 175.0f));
}

void MiniSCD41::setup() {
  // Template entities have restored before the first transaction. Callbacks
  // only invalidate the sample window and queue a change, never reboot.
  asc_->add_on_state_callback([this](bool) { changed_(); });
  target_->add_on_state_callback([this](float) { changed_(); });
  reference_->add_on_state_callback([this](float) { changed_(); });
  set_timeout(1100, [this]() {
    changed_();
    report_frc_();
    stop_(Job::BOOT);
  });
  set_interval(500, [this]() { service_(); });
}

void MiniSCD41::changed_() {
  const int desired = asc_->state ? ppm(target_->state, 600) : 0;
  const int reference = ppm(reference_->state, 2000);
  if (reference != reference_ppm_) {
    reference_ppm_ = reference;
    samples_ = 0;
    report_frc_();
  }
  if (desired == desired_)
    return;
  samples_ = 0;
  desired_ = desired;
  changed_at_ = millis();
  report_frc_();
  if (desired < 0)
    asc_status_->publish_state("Invalid target");
  else if (desired != attempted_ || !measuring_)
    asc_status_->publish_state("Pending");
  else
    asc_status_->publish_state(misses_ ? "Measurement missing, ASC not checked" : result_);
}

bool MiniSCD41::needs_asc_() const {
  if (desired_ < 0 || millis() - changed_at_ < SETTLE_MS)
    return false;
  return desired_ != attempted_ || (retry_mode_ && millis() - failed_mode_at_ >= MODE_RETRY_MS);
}

void MiniSCD41::service_() {
  if (cooling_ && millis() - last_frc_ >= COOLDOWN_MS)
    cooling_ = false;
  if (!measuring_)
    return;
  if (recheck_ && millis() - recheck_at_ >= RECHECK_MS) {
    update();
    if (!measuring_)
      return;
  }
  changed_();
  if ((samples_ || outside_range_) && millis() - last_ > get_update_interval() + 10000) {
    samples_ = 0;
    outside_range_ = false;
  }
  report_frc_();
  if (needs_asc_()) {
    stop_(Job::ASC);
    return;
  }
  if (pressure_ && pressure_ != sent_pressure_)
    apply_pressure_();
}

void MiniSCD41::stop_(Job job) {
  measuring_ = false;
  recheck_ = false;
  if (!write_command(STOP)) {
    if (job == Job::FRC)
      finish_frc_("Stop failed, not calibrated");
    recover_();
    return;
  }
  set_timeout(510, [this, job]() { idle_(job); });
}

void MiniSCD41::recover_() {
  measuring_ = false;
  recheck_ = false;
  configured_ = false;
  mode_confirmed_ = retry_mode_ = false;
  attempted_ = -1;
  result_ = "Sensor communication failure";
  samples_ = 0;
  report_frc_();
  status_set_warning();
  asc_status_->publish_state(result_);
  // All entry points leave RUN before queuing the single recovery timeout.
  // BOOT restores offset, pressure and current controls, never a pending FRC.
  // A START ACK alone does not demonstrate that frames are flowing again.
  const uint32_t wait = 30000U << backoff_;
  if (backoff_ < 3)
    ++backoff_;
  set_timeout(wait, [this]() { stop_(Job::BOOT); });
}

void MiniSCD41::idle_(Job job) {
  changed_();  // A control may have changed during the mandatory stop delay.
  if (job == Job::FRC) {
    apply_frc_();
    return;
  }
  configure_idle_(job == Job::BOOT);
}

void MiniSCD41::configure_idle_(bool boot) {
  // STOP can also succeed after an unnoticed sensor-only reset.
  // Restore volatile compensation on every configuration stop, keeping
  // the existing retry budget for an ASC change.
  if (!write_command(OFFSET, offset_)) {
    recover_();
    return;
  }
  delay(2);
  if (boot) {
    attempted_ = -1;
    mode_confirmed_ = retry_mode_ = false;
    result_ = "Not checked";
  }
  sent_pressure_ = 0;
  if (pressure_)
    apply_pressure_();
  else if (!write_command(ALTITUDE, uint16_t{0})) {
    recover_();
    return;
  }
  delay(2);
  configured_ = true;
  // A control can revert during STOP. A prior confirmation no longer
  // proves the current mode or target after an unnoticed sensor reset.
  if (desired_ >= 0 && (boot || needs_asc_() || (mode_confirmed_ && desired_ == attempted_))) {
    apply_asc_();
  } else if (desired_ < 0 || desired_ != attempted_) {
    // An unsettled new request still gets the normal debounce. Never
    // reuse an old confirmation if it changes back after this START.
    attempted_ = -1;
    retry_mode_ = mode_confirmed_ = false;
    report_asc_(desired_ < 0 ? "Invalid target" : "Pending");
  } else {
    asc_status_->publish_state(result_);  // Preserve a bounded mode failure.
  }
  start_();
}

void MiniSCD41::report_asc_(const char *state) {
  result_ = state;
  asc_status_->publish_state(result_);
}

void MiniSCD41::apply_asc_() {
  // Only a failed mode transaction gets one delayed retry. The optional
  // target command on older firmware must never cause a restart loop.
  const bool retry = retry_mode_ && attempted_ == desired_;
  attempted_ = desired_;
  mode_confirmed_ = retry_mode_ = false;
  const uint16_t enable = desired_ > 0;
  const bool sent = write_command(SET_ASC, enable);
  delay(2);
  uint16_t value;
  if (!sent || !get_register(GET_ASC, value, 2) || value != enable) {
    failed_mode_at_ = millis();
    retry_mode_ = !retry;
    return report_asc_(retry_mode_ ? "ASC unconfirmed - one retry pending" : "ASC unconfirmed - check sensor");
  }
  mode_confirmed_ = true;
  if (!enable)
    return report_asc_("Off confirmed");
  // Probe before writing. Older firmware may lack the target command.
  if (!get_register(GET_TARGET, value, 2) || value == 0xffff)
    return report_asc_("On, target unreadable");
  if (value != desired_) {
    // A missing write ACK does not tell us whether the chip applied it.
    // Always check the previously readable register after processing.
    (void) write_command(SET_TARGET, static_cast<uint16_t>(desired_));
    delay(2);
    if (!get_register(GET_TARGET, value, 2) || value == 0xffff)
      return report_asc_("On, target unconfirmed");
    if (value != desired_)
      return report_asc_("On, target mismatch");
  }
  report_asc_("On, target confirmed");
}

void MiniSCD41::start_() {
  outside_range_ = false;
  samples_ = 0;
  if (!write_command(START)) {
    recover_();
    return;
  }
  started_at_ = millis();
  starting_ = true;
  misses_ = 0;
  measuring_ = true;
}

void MiniSCD41::set_ambient_pressure_compensation(float hpa) {
  if (std::isfinite(hpa) && hpa >= 700 && hpa <= 1200) {
    // Keep the last applied integer within +/-1 hPa. Compare against
    // the actual setting, not a series of small successive differences.
    const uint16_t center = sent_pressure_ ? sent_pressure_ : pressure_;
    const auto p = center && std::fabs(hpa - center) <= 1.0f
                       ? center : static_cast<uint16_t>(std::round(hpa));
    if (p != pressure_) {
      pressure_ = p;
      samples_ = 0;
      report_frc_();
    }
  }
}

void MiniSCD41::apply_pressure_() {
  if (write_command(PRESSURE, pressure_)) {
    sent_pressure_ = pressure_;
    skip_pressure_frame_ = true;  // A pre-command sample can still be buffered.
  } else {
    // A lost ACK can mean that the sensor actually took the new value.
    sent_pressure_ = 0;
    status_set_warning();
  }
}

void MiniSCD41::missed_() {
  outside_range_ = false;
  samples_ = 0;
  report_frc_();
  status_set_warning();
  if (++misses_ >= 3)
    recover_();
  else if (misses_ == 1 && desired_ == attempted_ && desired_ >= 0)
    asc_status_->publish_state("Measurement missing, ASC not checked");
}

void MiniSCD41::update() {
  if (!measuring_)
    return;
  const bool retry = recheck_;
  if (retry && millis() - recheck_at_ < RECHECK_MS)
    return;
  recheck_ = false;
  if (starting_ && millis() - started_at_ >= FIRST_FRAME_MS)
    starting_ = false;
  uint16_t ready, raw[3];
  if (!get_register(READY, ready, 2) || ready == 0xffff)
    return missed_();
  if (!(ready & 0x07ff)) {
    if (!retry) {
      // Use the existing service loop, not an additional timer. STOP
      // cancels this check. Do not allow FRC while the frame is pending.
      recheck_ = true;
      recheck_at_ = millis();
      report_frc_();
    } else if (!starting_) {
      missed_();
    }
    return;
  }
  if (!get_register(READ, raw, 3, 2))
    return missed_();
  if (raw[0] == 0 || raw[0] == 0xffff) {
    // No usable CO2 data. The two other CRC-checked words are independent.
    missed_();
  } else {
    starting_ = false;
    // An isolated missed frame did not change the last readback. A
    // recovery invalidates attempted_ and performs a fresh readback.
    if (misses_ && desired_ == attempted_ && desired_ >= 0)
      asc_status_->publish_state(result_);
    misses_ = 0;
    backoff_ = 0;
    if (pressure_ == sent_pressure_)
      status_clear_warning();
    if (skip_pressure_frame_)
      skip_pressure_frame_ = false;
    else
      sample_(raw[0]);
    report_frc_();
    co2_->publish_state(raw[0]);
  }
  temperature_->publish_state(-45.0f + 175.0f * raw[1] / 65536.0f);
  humidity_->publish_state(100.0f * raw[2] / 65536.0f);
}

void MiniSCD41::sample_(uint16_t value) {
  const uint32_t now = millis();
  outside_range_ = value < 400 || value > 5000;
  if (outside_range_ || sent_pressure_ != pressure_) {
    last_ = now;
    samples_ = 0;
    return;
  }
  if (!samples_ || now - last_ > get_update_interval() + 10000 ||
      std::max(value, highest_) - std::min(value, lowest_) > 30) {
    samples_ = 0;
    first_ = now;
    lowest_ = highest_ = value;
  }
  lowest_ = std::min(value, lowest_);
  highest_ = std::max(value, highest_);
  last_ = now;
  if (samples_ < 255)
    samples_++;
}

bool MiniSCD41::stable_() const {
  return configured_ && mode_confirmed_ && !recheck_ && samples_ >= 4 && last_ - first_ > 180000 &&
         millis() - last_ <= get_update_interval() + 10000 && !cooling_ &&
         desired_ >= 0 && desired_ == attempted_ && reference_ppm_ >= 400 && pressure_ == sent_pressure_;
}

// Keep the last outcome separate from eligibility. A repeated button press
// must not overwrite an actual result. Publish only on a state change.
void MiniSCD41::report_frc_() {
  const char *state;
  if (manual_pending_)
    state = "Calibration pending";
  else if (cooling_)
    state = "Blocked: cooldown";
  else if (reference_ppm_ < 400)
    state = "Blocked: invalid reference";
  else if (measuring_ && !mode_confirmed_ && desired_ >= 0 && desired_ == attempted_)
    state = "Blocked: ASC mode unconfirmed";
  else if (measuring_ && outside_range_)
    state = "Blocked: CO2 outside 400-5000 ppm";
  else if (measuring_ && stable_())
    state = "Stable - verify known reference before pressing";
  else
    state = "Waiting for stable readings";
  if (state == frc_state_)
    return;
  frc_state_ = state;
  if (last_result_ == nullptr)
    frc_status_->publish_state(state);
  else
    frc_status_->publish_state(std::string(state) + " | Last: " + last_result_);
}

void MiniSCD41::finish_frc_(const char *result) {
  manual_pending_ = false;
  last_result_ = result;
  frc_state_ = nullptr;
  report_frc_();
}

void MiniSCD41::request_calibration() {
  changed_();
  if (!measuring_)
    return;
  if (!stable_()) {
    report_frc_();
    return;
  }
  // A button press never schedules calibration for a future frame.
  // Check communication now. Consume a waiting frame, if any, before STOP.
  // READY=0 is normal just after polling a low-power sensor.
  uint16_t ready, raw[3];
  if (!get_register(READY, ready, 2) || ready == 0xffff ||
      ((ready & 0x07ff) && !get_register(READ, raw, 3, 2))) {
    missed_();
    finish_frc_("Cancelled: sensor not responding");
    return;
  }
  if (ready & 0x07ff)
    sample_(raw[0]);
  if (!stable_()) {
    finish_frc_("Cancelled: check readings");
    return;
  }
  manual_pending_ = true;
  report_frc_();
  stop_(Job::FRC);
}

void MiniSCD41::apply_frc_() {
  // Every effective change during STOP invalidated the window in changed_().
  if (!stable_()) {
    finish_frc_("Cancelled: readings or settings changed");
    configure_idle_(false);
    return;
  }
  // The Mini writes a non-default volatile offset at every boot. Check
  // that marker and the confirmed mode in idle, including when a reset
  // happened during the stop delay. A mismatch requires fresh setup.
  uint16_t value;
  if (!get_register(GET_OFFSET, value, 2) || value != offset_ ||
      !get_register(GET_ASC, value, 2) || value != (desired_ > 0 ? 1 : 0)) {
    finish_frc_("Cancelled: sensor state unconfirmed");
    recover_();
    return;
  }
  if (!stable_()) {
    finish_frc_("Cancelled: readings expired");
    configure_idle_(false);
    return;
  }
  cooling_ = true;
  last_frc_ = millis();
  const bool sent = write_command(FRC, static_cast<uint16_t>(reference_ppm_));
  set_timeout(410, [this, sent]() {
    uint16_t reply;
    if (!sent || !read_data(reply)) {
      // A lost ACK or reply can mean a reset during FRC. Invalidate the
      // previous readback and recover via BOOT, never replay the command.
      finish_frc_("Result unconfirmed");
      recover_();
      return;
    }
    if (reply == 0xffff)
      finish_frc_("Calibration failed");
    else
      finish_frc_("Calibration confirmed");
    start_();
  });
}

}  // namespace esphome::mini_scd41
