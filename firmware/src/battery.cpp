#include "battery.h"

#include <Preferences.h>
#include <algorithm>
#include <cmath>

// Single-cell LiPo OCV -> SoC curve (mV -> percent), tuned for 3.7 V nominal packs
// (4.20 V charge termination, 3.30 V cutoff) under light quiescent load.
struct OcvPoint {
  int mv;
  int pct;
};
static constexpr OcvPoint OCV_TABLE[] = {
    {3300, 0},   {3450, 5},   {3580, 10},  {3670, 20},  {3720, 30},  {3760, 40},
    {3800, 50},  {3850, 60},  {3910, 70},  {3990, 80},  {4080, 90},  {4170, 100},
};
static constexpr int OCV_COUNT = sizeof(OCV_TABLE) / sizeof(OCV_TABLE[0]);

static const char *NVS_NS = "tamabat";
static const char *NVS_KEY_PCT = "pct";

int BatteryMonitor::mvToPercent(int mv) {
  if (mv <= OCV_TABLE[0].mv) return 0;
  if (mv >= OCV_TABLE[OCV_COUNT - 1].mv) return 100;
  for (int i = 1; i < OCV_COUNT; i++) {
    if (mv <= OCV_TABLE[i].mv) {
      int dv = OCV_TABLE[i].mv - OCV_TABLE[i - 1].mv;
      int dp = OCV_TABLE[i].pct - OCV_TABLE[i - 1].pct;
      return OCV_TABLE[i - 1].pct + (mv - OCV_TABLE[i - 1].mv) * dp / dv;
    }
  }
  return 100;
}

int BatteryMonitor::pushMedian(int mv) {
  mvBuf_[mvIdx_] = mv;
  mvIdx_ = (mvIdx_ + 1) % MEDIAN_N;
  if (mvCount_ < MEDIAN_N) mvCount_++;
  int tmp[MEDIAN_N];
  for (int i = 0; i < mvCount_; i++) tmp[i] = mvBuf_[i];
  std::sort(tmp, tmp + mvCount_);
  return tmp[mvCount_ / 2];
}

void BatteryMonitor::begin(XPowersPMU *pmu, bool pmuOk) {
  pmu_ = pmu;
  pmuOk_ = pmuOk;
  if (pmuOk_ && pmu_) {
    pmu_->enableBattDetection();
    pmu_->enableBattVoltageMeasure();
    pmu_->enableVbusVoltageMeasure();
    pmu_->enableSystemVoltageMeasure();
  }
  Preferences p;
  if (p.begin(NVS_NS, true)) {
    int saved = p.getInt(NVS_KEY_PCT, -1);
    if (saved >= 0 && saved <= 100) persistedPct_ = saved;
    p.end();
  }
}

void BatteryMonitor::persistIfNeeded(bool force) {
  if (!st_.present || displayedPct_ < 0) return;
  uint32_t now = millis();
  if (!force) {
    if (persistedPct_ >= 0 && abs(displayedPct_ - persistedPct_) < 3) return;
    if (lastPersistMs_ && now - lastPersistMs_ < 60000) return;
  }
  if (persistedPct_ == displayedPct_) return;
  Preferences p;
  if (p.begin(NVS_NS, false)) {
    p.putInt(NVS_KEY_PCT, displayedPct_);
    p.end();
    persistedPct_ = displayedPct_;
    lastPersistMs_ = now ? now : 1;
  }
}

bool BatteryMonitor::update(uint32_t nowMs, uint8_t displayLoadLevel, bool radioActive) {
  if (!pmuOk_ || !pmu_) return false;

  BatteryStatus prev = st_;
  st_.present = pmu_->isBatteryConnect();
  st_.vbusIn = pmu_->isVbusIn();
  st_.charging = pmu_->isCharging();
  st_.chargeDone = (pmu_->getChargerStatus() == XPOWERS_AXP2101_CHG_DONE_STATE);
  st_.axpPercent = st_.present ? pmu_->getBatteryPercent() : 0;

  if (!st_.present) {
    st_.percent = 0;
    st_.rawMv = 0;
    st_.medianMv = 0;
    st_.compensatedMv = 0;
    displayedPct_ = -1;
    emaPct_ = -1.0f;
    mvCount_ = 0;
    initialized_ = false;
    return prev.present != st_.present || prev.vbusIn != st_.vbusIn || prev.charging != st_.charging;
  }

  if (initialized_ && (st_.charging != prevCharging_ || st_.vbusIn != prevVbus_)) {
    // Allow voltage to settle briefly across plug/unplug transitions without jumping.
    stateChangeMs_ = nowMs ? nowMs : 1;
    mvCount_ = 0;
  }
  prevCharging_ = st_.charging;
  prevVbus_ = st_.vbusIn;

  int rawMv = (int)pmu_->getBattVoltage();
  if (rawMv < 2500 || rawMv > 4500) {
    // Guard against occasional bad I2C reads.
    return false;
  }
  st_.rawMv = rawMv;
  int medMv = pushMedian(rawMv);
  st_.medianMv = medMv;

  // Load & charging IR drop compensation (small LiPo ~200-350 mOhm internal resistance).
  int compMv = medMv;
  if (st_.charging) {
    // During CC charge, terminal voltage sits ~100 mV above OCV; taper offset near 4.20 V CV phase.
    int chgOffset = 100;
    if (medMv >= 4120) {
      chgOffset = max(0, (4210 - medMv) * 100 / 90);
    }
    compMv -= chgOffset;
  } else if (!st_.vbusIn) {
    // Compensate active AMOLED + BLE load sag so screen-on brightness changes don't look like drain.
    static constexpr int DISP_SAG_MV[4] = {0, 15, 28, 45};
    int loadSag = DISP_SAG_MV[displayLoadLevel < 4 ? displayLoadLevel : 2] + (radioActive ? 12 : 0);
    compMv += loadSag;
  }
  st_.compensatedMv = compMv;

  int estPct = mvToPercent(compMv);
  if (st_.chargeDone || (st_.vbusIn && !st_.charging && medMv >= 4130)) {
    estPct = 100;
  }

  if (!initialized_) {
    // Take 3 quick samples on first update so startup doesn't catch a single noisy read.
    for (int i = 0; i < 2; i++) {
      delay(4);
      int s = (int)pmu_->getBattVoltage();
      if (s >= 2500 && s <= 4500) medMv = pushMedian(s);
    }
    st_.medianMv = medMv;
    compMv = medMv;
    if (st_.charging) {
      int chgOffset = medMv >= 4120 ? max(0, (4210 - medMv) * 100 / 90) : 100;
      compMv -= chgOffset;
    } else if (!st_.vbusIn) {
      static constexpr int DISP_SAG_MV[4] = {0, 15, 28, 45};
      compMv += DISP_SAG_MV[displayLoadLevel < 4 ? displayLoadLevel : 2] + (radioActive ? 12 : 0);
    }
    st_.compensatedMv = compMv;
    estPct = (st_.chargeDone || (st_.vbusIn && !st_.charging && medMv >= 4130)) ? 100 : mvToPercent(compMv);

    // Blend with NVS persisted value if close (same session / short sleep); trust fresh OCV if far off.
    int startPct = estPct;
    if (persistedPct_ >= 0 && abs(estPct - persistedPct_) <= 8) {
      startPct = persistedPct_;
    }
    emaPct_ = (float)startPct;
    displayedPct_ = startPct;
    st_.percent = displayedPct_;
    lastStepMs_ = nowMs ? nowMs : 1;
    initialized_ = true;
    return true;
  }

  // Right after plugging/unplugging USB, wait 4 s for battery voltage to settle before stepping.
  bool settling = stateChangeMs_ != 0 && (nowMs - stateChangeMs_) < 4000;
  float alpha = settling ? 0.04f : 0.12f;
  emaPct_ = emaPct_ * (1.0f - alpha) + (float)estPct * alpha;
  int target = (int)lroundf(emaPct_);

  if (!settling) {
    uint32_t elapsed = nowMs - lastStepMs_;
    int diff = target - displayedPct_;

    if (st_.chargeDone) {
      if (displayedPct_ < 100 && elapsed >= 5000) {
        displayedPct_++;
        lastStepMs_ = nowMs;
      }
    } else if (st_.charging) {
      // While charging, never tick downwards.
      if (diff > 0) {
        uint32_t minInterval = diff >= 6 ? 6000 : 12000;
        if (elapsed >= minInterval) {
          displayedPct_++;
          lastStepMs_ = nowMs;
        }
      }
    } else if (st_.vbusIn) {
      // On USB power but not charging (e.g. full / top-off hold): stay steady unless noticeably lower.
      if (diff >= 2 && medMv >= 4130 && elapsed >= 15000) {
        displayedPct_++;
        lastStepMs_ = nowMs;
      } else if (diff <= -4 && elapsed >= 20000) {
        displayedPct_--;
        lastStepMs_ = nowMs;
      }
    } else {
      // Discharging on battery: never tick upwards; step down smoothly with rate limiting.
      if (diff < 0) {
        uint32_t minInterval = (-diff >= 6) ? 8000 : 18000;
        if (elapsed >= minInterval) {
          displayedPct_--;
          lastStepMs_ = nowMs;
        }
      }
    }
  }

  displayedPct_ = constrain(displayedPct_, 0, 100);
  st_.percent = displayedPct_;
  persistIfNeeded(false);

  return prev.present != st_.present || prev.charging != st_.charging ||
         prev.vbusIn != st_.vbusIn || prev.percent != st_.percent;
}

void BatteryMonitor::printDebug() const {
  Serial.printf("bat: pct=%d%% raw=%dmV med=%dmV comp=%dmV axp=%d%% present=%d chg=%d vbus=%d done=%d\n",
                st_.percent, st_.rawMv, st_.medianMv, st_.compensatedMv, st_.axpPercent,
                (int)st_.present, (int)st_.charging, (int)st_.vbusIn, (int)st_.chargeDone);
}
