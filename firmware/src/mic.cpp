#include "mic.h"

#include <ESP_I2S.h>
#include <driver/gpio.h>
#include <Wire.h>

#include "es7210/es7210.h"
#include "pin_config.h"

// ES7210 setup uses Waveshare/Espressif's MIT-licensed driver (src/es7210).
// This board revision routes the audio master clock to GPIO16 (the other revision uses GPIO42).
#ifndef MIC_CH
#define MIC_CH 1  // 0 = left, 1 = right, 2 = average
#endif
#ifndef MIC_MCLK_PIN
#define MIC_MCLK_PIN 16
#endif
static const size_t MAX_SAMPLES = MIC_RATE * 60;  // 60 s

static I2SClass i2s;
static double slotEnergy[4];
static size_t slotFrames = 0;
#ifndef MIC_SLOT
#define MIC_SLOT 0
#endif
static int16_t *buf = nullptr;
static volatile size_t nSamples = 0;
static volatile bool recording = false, stopReq = false;
static volatile uint16_t level = 0;
static bool ready = false;
static TaskHandle_t task = nullptr;

static bool es7210Init() {
  audio_hal_codec_config_t c = {};
  c.adc_input = AUDIO_HAL_ADC_INPUT_ALL;
  c.codec_mode = AUDIO_HAL_CODEC_MODE_ENCODE;
  c.i2s_iface.mode = AUDIO_HAL_MODE_SLAVE;
  c.i2s_iface.fmt = AUDIO_HAL_I2S_NORMAL;
  c.i2s_iface.samples = AUDIO_HAL_16K_SAMPLES;
  c.i2s_iface.bits = AUDIO_HAL_BIT_LENGTH_16BITS;
  esp_err_t r = es7210_adc_init(&Wire, &c);
  r |= es7210_adc_config_i2s(c.codec_mode, &c.i2s_iface);
  // Same gains as the vendor example: mics 1/2 flat, mics 3/4 at 37.5 dB.
  r |= es7210_adc_set_gain((es7210_input_mics_t)(ES7210_INPUT_MIC1 | ES7210_INPUT_MIC2), (es7210_gain_value_t)GAIN_37_5DB);
  r |= es7210_adc_set_gain((es7210_input_mics_t)(ES7210_INPUT_MIC3 | ES7210_INPUT_MIC4), (es7210_gain_value_t)GAIN_37_5DB);
  r |= es7210_adc_ctrl_state(c.codec_mode, AUDIO_HAL_CTRL_START);
  return r == ESP_OK;
}

// ES7210 + I2S on (true) or powered down (false). The codec and the I2S clocks are only needed while
// recording, so they stay off otherwise (the BOOT press that starts push-to-talk turns them on).
static bool hwOn = false;
bool micPower(bool on) {
  if (on == hwOn) return true;
  if (!on) {
    if (recording) return false;
    es7210_adc_ctrl_state(AUDIO_HAL_CODEC_MODE_ENCODE, AUDIO_HAL_CTRL_STOP);
    i2s.end();
    hwOn = false;
    return true;
  }
  bool adc = es7210Init();
  micWriteReg(0x12, 0x02);  // TDM: all four ADC channels on SDOUT1
  i2s.setPins(9 /*BCLK*/, 45 /*WS*/, -1 /*DOUT*/, 10 /*DIN*/, MIC_MCLK_PIN);
  if (!i2s.begin(I2S_MODE_TDM, MIC_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
                 I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3)) return false;
  hwOn = adc;
  return hwOn;
}
bool micIsOn() { return hwOn; }

bool micBegin() {
  if (ready) return true;
  buf = (int16_t *)ps_malloc(MAX_SAMPLES * sizeof(int16_t));
  if (!buf) return false;
  ready = micPower(true);  // probe the hardware once, then rest until needed
  micPower(false);
  return ready;
}

static void captureTask(void *) {
  static int16_t tmp[256 * 4];
  for (int k = 0; k < 4; k++) slotEnergy[k] = 0;
  slotFrames = 0;
  while (!stopReq && nSamples < MAX_SAMPLES) {
    size_t got = i2s.readBytes((char *)tmp, sizeof tmp);
    size_t frames = got / 8;
    uint16_t pk = 0;
    for (size_t i = 0; i < frames && nSamples < MAX_SAMPLES; i++) {
      for (int k = 0; k < 4; k++) slotEnergy[k] += (double)tmp[4 * i + k] * tmp[4 * i + k];
      slotFrames++;
      int16_t m = tmp[4 * i + MIC_SLOT];
      buf[nSamples++] = m;
      uint16_t a = m < 0 ? -m : m;
      if (a > pk) pk = a;
    }
    level = pk;
  }
  recording = false;
  task = nullptr;
  vTaskDelete(nullptr);
}

bool micStart() {
  if (!ready || recording || !micPower(true)) return false;
  nSamples = 0;
  stopReq = false;
  recording = true;
  xTaskCreatePinnedToCore(captureTask, "mic", 4096, nullptr, 2, &task, 0);
  return true;
}

void micStop() {
  stopReq = true;
  uint32_t t0 = millis();
  while (recording && millis() - t0 < 500) delay(5);
  level = 0;
}

bool micRecording() { return recording; }
size_t micSamples() { return nSamples; }
const int16_t *micData() { return buf; }
uint16_t micLevel() { return level; }

void micProbe() {  // call while recording: do the I2S pins actually toggle?
  for (int pin : {9, 45, MIC_MCLK_PIN, 10}) {
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT_OUTPUT);
    int t = 0, l = gpio_get_level((gpio_num_t)pin);
    for (int i = 0; i < 20000; i++) { int v = gpio_get_level((gpio_num_t)pin); if (v != l) t++; l = v; }
    Serial.printf("live gpio%d toggles=%d\n", pin, t);
  }
}

static uint8_t rdReg(uint8_t reg) {
  Wire.beginTransmission(0x40);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)0x40, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0xEE;
}
void micWriteReg(uint8_t reg, uint8_t v) { Wire.beginTransmission(0x40); Wire.write(reg); Wire.write(v); Wire.endTransmission(); }

void micDebug() {
  Serial.printf("slot rms:");
  for (int k = 0; k < 4; k++) Serial.printf(" %d", slotFrames ? (int)sqrt(slotEnergy[k] / slotFrames) : 0);
  Serial.println();
  Serial.print("es7210:");
  for (uint8_t r = 0; r <= 0x4C; r++) { if (r == 0x0b || (r > 0x15 && r < 0x20) || (r > 0x23 && r < 0x40)) continue; Serial.printf(" %02X=%02X", r, rdReg(r)); }
  Serial.println();
  Serial.print("raw:");
  for (size_t i = 0; i < 16 && i < nSamples; i++) Serial.printf(" %d", buf[i]);
  Serial.println();
}

// Dev helper: load raw int16 PCM into the capture buffer (simulates a recording).
void micLoad(const uint8_t *data, size_t bytes) {
  size_t n = bytes / 2;
  if (!buf || n > MAX_SAMPLES) return;
  memcpy(buf, data, n * 2);
  nSamples = n;
}
