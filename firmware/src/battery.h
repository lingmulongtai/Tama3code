#pragma once
#include <Arduino.h>

#define XPOWERS_CHIP_AXP2101
#include "XPowersLib.h"

// Stabilized battery percentage estimator for AXP2101 + single-cell LiPo.
// Combines OCV lookup table, charging/display load compensation, median spike
// rejection, EMA smoothing, state-aware monotonic clamping, and NVS persistence
// so battery percentage does not jump around under load or after reboot.
struct BatteryStatus {
  bool present = false;
  bool charging = false;
  bool vbusIn = false;
  bool chargeDone = false;
  int percent = 0;         // stabilized 0..100
  int rawMv = 0;           // latest AXP2101 VBAT in mV
  int medianMv = 0;        // spike-rejected VBAT in mV
  int compensatedMv = 0;   // load/charge compensated OCV estimate in mV
  int axpPercent = 0;      // raw AXP2101 gauge reading (for diagnostics)
};

class BatteryMonitor {
 public:
  void begin(XPowersPMU *pmu, bool pmuOk);

  // Call periodically (~1 s). displayLoadLevel: 0=off, 1=dim/low, 2=mid, 3=high.
  // Returns true if user-visible state changed.
  bool update(uint32_t nowMs, uint8_t displayLoadLevel, bool radioActive);

  // Persist current stabilized percent before sleep if needed.
  void persistIfNeeded(bool force = false);

  const BatteryStatus &status() const { return st_; }
  void printDebug() const;

 private:
  static int mvToPercent(int mv);
  int pushMedian(int mv);

  XPowersPMU *pmu_ = nullptr;
  bool pmuOk_ = false;
  BatteryStatus st_;

  static constexpr int MEDIAN_N = 7;
  int mvBuf_[MEDIAN_N] = {};
  int mvCount_ = 0;
  int mvIdx_ = 0;

  float emaPct_ = -1.0f;
  int displayedPct_ = -1;
  int persistedPct_ = -1;
  uint32_t lastStepMs_ = 0;
  uint32_t lastPersistMs_ = 0;
  bool prevCharging_ = false;
  bool prevVbus_ = false;
  uint32_t stateChangeMs_ = 0;
  bool initialized_ = false;
};
