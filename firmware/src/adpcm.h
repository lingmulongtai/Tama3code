#pragma once
#include <stdint.h>
#include <stddef.h>

// Standard IMA/DVI 4-bit ADPCM encoder for real-time 16 kHz mono BLE audio streaming.
// Each packet embeds its own (predictor, stepIndex) header so even if a BLE notification
// drops over the air, the next packet decodes cleanly without drift or clicks.
//
// Packet wire format (little-endian):
//   [0..1] uint16_t sessionId
//   [2..3] uint16_t seq
//   [4..5] int16_t  initPredictor
//   [6]    uint8_t  initStepIndex (0..88)
//   [7]    uint8_t  reserved (0)
//   [8..]  uint8_t  nibbles (2 samples/byte: low nibble = sample 0, high nibble = sample 1)

struct ImaAdpcmState {
  int32_t predictor = 0;
  int8_t stepIndex = 0;

  void reset() {
    predictor = 0;
    stepIndex = 0;
  }
};

static constexpr int8_t IMA_INDEX_TABLE[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static constexpr int16_t IMA_STEP_TABLE[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

static inline uint8_t imaEncodeSample(ImaAdpcmState &st, int16_t sample) {
  int32_t step = IMA_STEP_TABLE[st.stepIndex];
  int32_t diff = (int32_t)sample - st.predictor;
  uint8_t nibble = 0;
  if (diff < 0) {
    nibble = 8;
    diff = -diff;
  }

  int32_t vpdiff = step >> 3;
  if (diff >= step) {
    nibble |= 4;
    diff -= step;
    vpdiff += step;
  }
  step >>= 1;
  if (diff >= step) {
    nibble |= 2;
    diff -= step;
    vpdiff += step;
  }
  step >>= 1;
  if (diff >= step) {
    nibble |= 1;
    vpdiff += step;
  }

  if (nibble & 8) st.predictor -= vpdiff;
  else st.predictor += vpdiff;
  if (st.predictor > 32767) st.predictor = 32767;
  else if (st.predictor < -32768) st.predictor = -32768;

  int nextIdx = (int)st.stepIndex + IMA_INDEX_TABLE[nibble];
  if (nextIdx < 0) nextIdx = 0;
  else if (nextIdx > 88) nextIdx = 88;
  st.stepIndex = (int8_t)nextIdx;
  return nibble;
}

// Encode `sampleCount` (must be even) PCM16 samples into `outBuf` (needs 8 + sampleCount/2 bytes).
// Returns total packet size in bytes.
static inline size_t imaBuildAudioPacket(ImaAdpcmState &st, uint16_t sessionId, uint16_t seq,
                                         const int16_t *pcm, size_t sampleCount, uint8_t *outBuf) {
  int16_t initPred = (int16_t)st.predictor;
  uint8_t initIdx = (uint8_t)st.stepIndex;

  outBuf[0] = (uint8_t)(sessionId & 0xFF);
  outBuf[1] = (uint8_t)((sessionId >> 8) & 0xFF);
  outBuf[2] = (uint8_t)(seq & 0xFF);
  outBuf[3] = (uint8_t)((seq >> 8) & 0xFF);
  outBuf[4] = (uint8_t)(initPred & 0xFF);
  outBuf[5] = (uint8_t)((initPred >> 8) & 0xFF);
  outBuf[6] = initIdx;
  outBuf[7] = 0;

  size_t pairs = sampleCount >> 1;
  for (size_t i = 0; i < pairs; i++) {
    uint8_t lo = imaEncodeSample(st, pcm[i * 2]);
    uint8_t hi = imaEncodeSample(st, pcm[i * 2 + 1]);
    outBuf[8 + i] = (uint8_t)((hi << 4) | (lo & 0x0F));
  }
  return 8 + pairs;
}
