#pragma once

#include "esphome/components/number/number.h"
#include "esphome/components/sensirion_common/i2c_sensirion.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/component.h"

namespace esphome::mini_scd41 {

// Only one owner of address 0x62. No polling, pressure command or second
// calibration can consume the reply to an in-flight command.
class MiniSCD41 final : public PollingComponent, public sensirion_common::SensirionI2CDevice {
 public:
  void configure(sensor::Sensor *co2, sensor::Sensor *temperature, sensor::Sensor *humidity,
                 switch_::Switch *asc, number::Number *target, number::Number *reference,
                 text_sensor::TextSensor *asc_status, text_sensor::TextSensor *frc_status, float offset);
  void setup() override;
  void update() override;
  void request_calibration();
  void set_ambient_pressure_compensation(float hpa);

 protected:
  enum class Job { BOOT, ASC, FRC };
  void changed_();
  void service_();
  void stop_(Job job);
  void idle_(Job job);
  void configure_idle_(bool boot);
  void start_();
  void recover_();
  void missed_();
  bool needs_asc_() const;
  void apply_asc_();
  void apply_frc_();
  void apply_pressure_();
  void sample_(uint16_t ppm);
  bool stable_() const;
  void report_asc_(const char *state);
  void report_frc_();
  void finish_frc_(const char *result);

  sensor::Sensor *co2_, *temperature_, *humidity_;
  switch_::Switch *asc_;
  number::Number *target_, *reference_;
  text_sensor::TextSensor *asc_status_, *frc_status_;
  uint16_t offset_{0}, pressure_{0}, sent_pressure_{0};
  // Effective ASC request: 0 = off, 400..600 = on, -1 = invalid input.
  int desired_{-1}, attempted_{-1};
  int reference_ppm_{0};
  const char *result_{"Not checked"};
  const char *frc_state_{nullptr}, *last_result_{nullptr};
  bool manual_pending_{false};
  bool outside_range_{false};
  bool measuring_{false}, configured_{false}, cooling_{false};
  bool recheck_{false}, starting_{false}, skip_pressure_frame_{false};
  bool mode_confirmed_{false}, retry_mode_{false};
  uint32_t failed_mode_at_{0};
  uint8_t misses_{0}, backoff_{0};
  uint32_t started_at_{0}, recheck_at_{0};
  uint32_t changed_at_{0}, last_frc_{0}, first_{0}, last_{0};
  uint16_t lowest_{0}, highest_{0};
  uint8_t samples_{0};
};

}  // namespace esphome::mini_scd41
