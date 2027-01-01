#include "BatteryMonitor.h"

#include <stddef.h>

namespace {

struct CurvePoint {
  uint16_t millivolts;
  uint8_t percent;
};

// Approximate discharge curve of a 4.2 V lithium cell under light load.
constexpr CurvePoint kCurve[] = {
    {3300, 0},  {3500, 5},  {3600, 10}, {3700, 25}, {3750, 40}, {3800, 52},
    {3850, 62}, {3900, 70}, {4000, 82}, {4100, 93}, {4180, 100},
};
constexpr size_t kCurveSize = sizeof(kCurve) / sizeof(kCurve[0]);

void countSamples(uint8_t &count, bool condition) {
  if (!condition) {
    count = 0;
  } else if (count < BatteryMonitor::kAlarmSamples) {
    ++count;
  }
}

}  // namespace

void BatteryMonitor::setExternalPower(bool connected) {
  externalPower_ = connected;
  extremeMv_ = millivolts_;
  full_ = false;
  holdingFull_ = false;
  chargeEnded_ = false;
  mayHaveEndedCharge_ = false;
  charging_ = false;
}

void BatteryMonitor::reportLoadSag(int16_t sagMillivolts) {
  if (!present()) {
    return;
  }
  if (sagMillivolts >= kBatterySagMv) {
    if (externalPower_) {
      setExternalPower(false);
    }
    mayHaveEndedCharge_ = false;
  } else if (sagMillivolts <= kExternalSagMv && !externalPower_) {
    // Still on USB after a voltage drop means the charger finished rather than being unplugged.
    const bool ended = mayHaveEndedCharge_;
    setExternalPower(true);
    chargeEnded_ = ended;
  }
}

void BatteryMonitor::update(uint16_t millivolts, uint32_t nowMs) {
  if (millivolts < kAbsentMv) {
    millivolts_ = millivolts;
    setExternalPower(false);
    criticalSamples_ = 0;
    overVoltageSamples_ = 0;
    return;
  }

  const bool firstReading = !present();
  if (firstReading) {
    millivolts_ = millivolts;
    setExternalPower(false);
  } else {
    // Exponential smoothing hides short sags caused by Wi-Fi transmissions.
    millivolts_ = static_cast<uint16_t>((millivolts_ * 3UL + millivolts + 2) / 4);
  }

  if (externalPower_) {
    if (millivolts_ > extremeMv_) {
      extremeMv_ = millivolts_;
      if (chargeEnded_ && millivolts_ >= kFullMv) {
        chargeEnded_ = false;  // The charger resumed.
      }
    } else if (millivolts_ + kDropMv <= extremeMv_ && millivolts_ < kOnChargerMv) {
      const bool ended = extremeMv_ >= kChargeEndMv;
      setExternalPower(false);
      mayHaveEndedCharge_ = ended;
    }
  } else if (millivolts_ >= kOnChargerMv || millivolts_ >= extremeMv_ + kRiseMv) {
    setExternalPower(true);
    charging_ = true;
  } else if (millivolts_ < extremeMv_) {
    extremeMv_ = millivolts_;
  }

  if (externalPower_ && millivolts_ >= kFullMv) {
    if (!holdingFull_) {
      holdingFull_ = true;
      fullSinceMs_ = nowMs;
    } else if (nowMs - fullSinceMs_ >= kFullHoldMs) {
      full_ = true;
    }
  } else {
    holdingFull_ = false;
    full_ = false;
  }

  updatePercent(nowMs, firstReading);

  countSamples(criticalSamples_, !externalPower_ && millivolts_ <= kCriticalMv);
  countSamples(overVoltageSamples_, millivolts_ >= kOverVoltageMv);
}

void BatteryMonitor::updatePercent(uint32_t nowMs, bool reset) {
  if (reset) {
    slowMvX16_ = millivolts_ * 16UL;
    shownPercent_ = estimatePercent();
    percentChangedMs_ = nowMs;
    return;
  }

  const int32_t difference = static_cast<int32_t>(millivolts_ * 16UL) - static_cast<int32_t>(slowMvX16_);
  slowMvX16_ += difference / 32;

  if (full()) {
    shownPercent_ = 100;
    percentChangedMs_ = nowMs;
    return;
  }

  // The voltage moves with Wi-Fi and screen load, so follow it in one direction and at a limited rate.
  const uint8_t estimate = estimatePercent();
  const uint32_t elapsed = nowMs - percentChangedMs_;
  if (externalPower_ && estimate > shownPercent_ && elapsed >= kPercentRiseIntervalMs) {
    ++shownPercent_;
    percentChangedMs_ = nowMs;
  } else if (!externalPower_ && estimate < shownPercent_ && elapsed >= kPercentDropIntervalMs) {
    --shownPercent_;
    percentChangedMs_ = nowMs;
  }
}

uint8_t BatteryMonitor::estimatePercent() const {
  const uint16_t millivolts = slowMvX16_ / 16 - (charging_ ? kChargeRiseMv : 0);
  uint8_t result = 100;
  if (millivolts <= kCurve[0].millivolts) {
    result = 0;
  } else {
    for (size_t i = 1; i < kCurveSize; ++i) {
      if (millivolts < kCurve[i].millivolts) {
        const CurvePoint &low = kCurve[i - 1];
        const CurvePoint &high = kCurve[i];
        result = low.percent + static_cast<uint32_t>(millivolts - low.millivolts) *
                                   (high.percent - low.percent) / (high.millivolts - low.millivolts);
        break;
      }
    }
  }

  // Reserve 100% on external power for a completed charge.
  return externalPower_ && result > 99 ? 99 : result;
}
