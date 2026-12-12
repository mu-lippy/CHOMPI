#pragma once

#include <cstddef>
#include <cstdint>
#include "sample_slicer.h"

namespace ghost {

struct GrooveCallbacks {
    void* user_data = nullptr;
    void (*trigger_role)(void* ctx, GrooveRole role, float velocity, bool alt_slice) = nullptr;
};

class GrooveClock {
public:
    static constexpr uint8_t kStepsPerBar = 16;

    void Init(float sample_rate_hz, const GrooveCallbacks& cb);

    // Parameter controls (audio-thread safe)
    void SetBpm(float bpm);            // 70..160 BPM
    void SetDensity(float norm);       // [0.0, 1.0] -> DECAY encoder Page 2 (Euclidean pulse count)
    void SetSwing(float norm);         // [0.0, 1.0] -> 50% straight .. 66.7% triplet swing on odd 16ths
    void SetMuted(bool muted);

    // Synced entry point: call from HostCallbacks::groove_step_tick(step_16).
    // Even steps fire immediately; odd steps schedule a sample-accurate swing delay.
    void OnStraightStep(uint8_t step_16);

    // Call once per audio block to fire delayed odd-step swing triggers.
    void ProcessBlock(size_t block_size);

    // Utility: generates a 16-bit Euclidean trigger mask (bit s = step s active).
    static uint16_t BuildEuclideanMask(uint8_t pulses, uint8_t rotation);

    // Inspect active masks (useful for LED debugging)
    uint16_t GetKickMask()  const { return kick_mask_; }
    uint16_t GetSnareMask() const { return snare_mask_; }
    uint16_t GetHatMask()   const { return hat_mask_; }

private:
    void RebuildPatterns();
    void FireStep(uint8_t step_16);

    GrooveCallbacks cb_{};

    float    sample_rate_          = 48000.0f;
    float    bpm_                  = 100.0f;
    uint32_t samples_per_step_     = 7200;
    float    density_              = 0.5f;
    float    swing_                = 0.15f;
    uint32_t swing_delay_samples_  = 0;
    bool     muted_                = false;

    uint16_t kick_mask_            = 0;
    uint16_t snare_mask_           = 0;
    uint16_t hat_mask_             = 0;

    bool     swing_pending_        = false;
    uint8_t  pending_step_         = 0;
    uint32_t swing_countdown_      = 0;
};

} // namespace ghost
