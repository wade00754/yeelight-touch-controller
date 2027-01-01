#pragma once

#include <stdint.h>

// Estimates battery state from the battery voltage alone. The board does not route the charger's
// STAT pin or USB VBUS to the ESP32, so external power is inferred from voltage changes and from
// how much the voltage sags when the screen turns on.
// The firmware cannot switch the charger off; it can only report and warn.
class BatteryMonitor {
 public:
  static constexpr uint16_t kAbsentMv = 2500;       // Below this, assume no battery is fitted.
  static constexpr uint16_t kCriticalMv = 3300;     // Shut down to avoid over-discharge.
  static constexpr uint16_t kRecoveredMv = 3500;    // Resume after a critical shutdown.
  static constexpr uint16_t kFullMv = 4150;
  static constexpr uint16_t kOnChargerMv = 4180;    // A loaded battery does not stay this high.
  static constexpr uint16_t kOverVoltageMv = 4300;  // Above a 4.2 V cell's limit plus ADC error.
  static constexpr uint16_t kRiseMv = 60;
  static constexpr uint16_t kDropMv = 50;
  // Screen load sag. Measured at wake on one board: 15 to 38 mV on battery, at most
  // 5 mV on USB power. Readings taken as the screen turns off overlapped, so they are not used.
  static constexpr int16_t kBatterySagMv = 12;
  static constexpr int16_t kExternalSagMv = 8;
  static constexpr uint16_t kChargeEndMv = 4080;  // A drop from above this may be a finished charge.
  static constexpr uint32_t kFullHoldMs = 30UL * 60UL * 1000UL;
  static constexpr uint8_t kAlarmSamples = 10;
  static constexpr uint16_t kChargeRiseMv = 100;  // Voltage added by the charge current.
  static constexpr uint32_t kPercentDropIntervalMs = 60UL * 1000UL;
  static constexpr uint32_t kPercentRiseIntervalMs = 15UL * 1000UL;

  // Call at a steady interval (about once per second) with the battery voltage.
  void update(uint16_t millivolts, uint32_t nowMs);

  // Call when the screen turns on: voltage with the load off minus voltage with it on.
  // Values between the two sag thresholds are inconclusive and change nothing.
  void reportLoadSag(int16_t sagMillivolts);

  bool present() const { return millivolts_ >= kAbsentMv; }
  bool externalPower() const { return present() && externalPower_; }
  bool full() const { return externalPower() && (full_ || chargeEnded_); }
  bool critical() const { return criticalSamples_ >= kAlarmSamples; }
  bool overVoltage() const { return overVoltageSamples_ >= kAlarmSamples; }
  uint16_t millivolts() const { return millivolts_; }

  // Steady value for display: only falls on battery and only rises on external power.
  uint8_t percent() const { return full() ? 100 : shownPercent_; }

 private:
  void setExternalPower(bool connected);
  void updatePercent(uint32_t nowMs, bool reset);
  uint8_t estimatePercent() const;

  uint16_t millivolts_ = 0;
  uint16_t extremeMv_ = 0;  // Highest voltage on external power, lowest voltage on battery.
  bool externalPower_ = false;
  bool full_ = false;
  bool holdingFull_ = false;
  bool chargeEnded_ = false;
  bool mayHaveEndedCharge_ = false;
  bool charging_ = false;       // Confirmed by a voltage rise, not only by load sag.
  uint32_t slowMvX16_ = 0;      // Heavily smoothed voltage in 1/16 mV.
  uint8_t shownPercent_ = 0;
  uint32_t percentChangedMs_ = 0;
  uint32_t fullSinceMs_ = 0;
  uint8_t criticalSamples_ = 0;
  uint8_t overVoltageSamples_ = 0;
};
