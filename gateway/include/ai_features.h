#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace ColdBoxAI {
constexpr uint8_t UNKNOWN = 255;
constexpr size_t NODE_FEATURE_COUNT = 8;
constexpr size_t SHOCK_FEATURE_COUNT = 7;

// [E7 On-device AI] Feature extraction for the box model (8 features), computed on the ESP32 from 1 Hz node snapshots.
// Same feature order/formulas as the friend's node_model.py. Inputs are 1 Hz
// snapshots; unlike the collector, firmware cannot average 20 Hz gas samples.
class NodeFeatureWindow {
 public:
  void reset() { *this = NodeFeatureWindow{}; }
  bool push(float product, float air, float rh, float gas, bool lid,
            uint32_t lidMs, uint32_t uptimeMs, float out[NODE_FEATURE_COUNT]) {
    if (!isfinite(product) || !isfinite(air) || !isfinite(rh) || !isfinite(gas) ||
        rh < 0 || rh > 100 || gas < 0 || gas > 4095) return false;
    const uint32_t bucket = uptimeMs / 1000;
    if (seen_ && bucket == bucket_) return false; // Not another elapsed second.
    if (seen_ && (bucket < bucket_ || bucket - bucket_ > 5)) reset();
    // Bound forward-fill to 4 missing seconds. A long outage needs new warm-up.
    if (seen_) for (uint32_t i = 1; i < bucket - bucket_; ++i) append(previous_, previousGas_);
    append(product, gas);
    seen_ = true; bucket_ = bucket; previous_ = product; previousGas_ = gas;
    // A fixed first-minute baseline is causal only after the minute completes.
    if (gasCount_ < 60) return false;
    if (baseline_ <= 1.0f) { reset(); return false; }
    if (tempCount_ < 31) return false;
    float sum = 0;
    for (size_t i = 0; i < 30; ++i) sum += temps_[(write_ + 30 - i) % 31];
    out[0] = product; out[1] = air; out[2] = rh;
    out[3] = (gas - baseline_) / baseline_;
    out[4] = sum / 30.0f;
    out[5] = product - temps_[write_]; // pandas diff(30): 31 observations.
    out[6] = lid ? 1.0f : 0.0f; out[7] = lidMs / 1000.0f;
    return true;
  }
  uint8_t baselineSamples() const { return gasCount_; }
 private:
  void append(float temp, float gas) {
    temps_[write_] = temp; write_ = (write_ + 1) % 31;
    if (tempCount_ < 31) ++tempCount_;
    if (gasCount_ < 60) {
      gasSum_ += gas; ++gasCount_;
      if (gasCount_ == 60) baseline_ = gasSum_ / 60.0f;
    }
  }
  float temps_[31] = {}, gasSum_ = 0, baseline_ = 0, previous_ = 0, previousGas_ = 0;
  uint32_t bucket_ = 0;
  size_t write_ = 0, tempCount_ = 0;
  uint8_t gasCount_ = 0;
  bool seen_ = false;
};

// [E7 On-device AI] Feature vector (7 values) for the shock/motion model.
struct ShockFeatures {
  float values[SHOCK_FEATURE_COUNT] = {};
  int64_t sampleUs = 0;
  uint32_t generation = 0;
};

// [E7 On-device AI] 25-sample sliding window (slide 10) over the 50 Hz MPU-6050 data.
class ShockFeatureWindow {
 public:
  void reset() {
    ++generation_; count_ = write_ = stride_ = 0; previousUs_ = 0;
  }
  uint32_t generation() const { return generation_; }
  bool push(float norm, float gyroMagnitude, int64_t sampleUs, ShockFeatures &out) {
    if (!isfinite(norm) || !isfinite(gyroMagnitude) || norm < 0 ||
        norm > 14 || gyroMagnitude < 0 || gyroMagnitude > 900 || sampleUs <= 0) {
      reset(); return false;
    }
    if (previousUs_ && (sampleUs - previousUs_ < 10000 || sampleUs - previousUs_ > 35000)) reset();
    const float jerk = count_ ? fabsf(norm - previousNorm_) : 0.0f;
    previousNorm_ = norm; previousUs_ = sampleUs;
    norms_[write_] = norm; gyros_[write_] = gyroMagnitude; jerks_[write_] = jerk;
    write_ = (write_ + 1) % 25; if (count_ < 25) ++count_; ++stride_;
    if (count_ < 25 || stride_ < 10) return false;
    stride_ = 0;
    float sum = 0, hi = norms_[0], lo = norms_[0], dyn = 0, jerkMax = 0, gyroSq = 0;
    for (size_t i = 0; i < 25; ++i) {
      const float n = norms_[i]; sum += n;
      hi = fmaxf(hi, n); lo = fminf(lo, n); dyn = fmaxf(dyn, fabsf(n - 1));
      jerkMax = fmaxf(jerkMax, jerks_[i]); gyroSq += gyros_[i] * gyros_[i];
    }
    const float mean = sum / 25.0f;
    float variance = 0;
    for (float n : norms_) variance += (n - mean) * (n - mean);
    out.values[0] = mean; out.values[1] = sqrtf(variance / 25.0f);
    out.values[2] = hi; out.values[3] = lo; out.values[4] = dyn;
    // Training's jerk is |norm[n]-norm[n-1]| per sample, NOT g/s.
    out.values[5] = jerkMax; out.values[6] = sqrtf(gyroSq / 25.0f);
    out.sampleUs = sampleUs; out.generation = generation_;
    return true;
  }
 private:
  float norms_[25] = {}, gyros_[25] = {}, jerks_[25] = {}, previousNorm_ = 0;
  size_t count_ = 0, write_ = 0, stride_ = 0;
  int64_t previousUs_ = 0;
  uint32_t generation_ = 0;
};

// [E7 On-device AI] Counts a Shock event when the model output rises into class 2.
// These rules validate/count model outputs; they do not classify acceleration.
class ShockEventLatch {
 public:
  bool update(uint8_t prediction, uint32_t generation) {
    if (!seen_ || generation != generation_) active_ = false;
    generation_ = generation; seen_ = true;
    const bool next = prediction == 2;
    const bool rising = next && !active_;
    active_ = next;
    return rising;
  }
 private:
  uint32_t generation_ = 0;
  bool seen_ = false, active_ = false;
};
} // namespace ColdBoxAI
