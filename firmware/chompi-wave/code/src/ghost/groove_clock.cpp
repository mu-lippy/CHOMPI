#include "groove_clock.h"

namespace ghost {

namespace {

inline float ClampF(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

} // namespace

void GrooveClock::Init(float sample_rate_hz, const GrooveCallbacks& cb) {
    cb_          = cb;
    sample_rate_ = (sample_rate_hz > 0.0f) ? sample_rate_hz : 48000.0f;
    muted_       = false;
    swing_pending_ = false;
    SetBpm(100.0f);
    SetDensity(0.5f);
    SetSwing(0.15f);
}

void GrooveClock::SetBpm(float bpm) {
    bpm_ = ClampF(bpm, 70.0f, 160.0f);
    samples_per_step_ = static_cast<uint32_t>((sample_rate_ * 15.0f) / bpm_);
    // Max swing delay = 33.3% of a 16th note (triplet feel)
    swing_delay_samples_ = static_cast<uint32_t>(
        static_cast<float>(samples_per_step_) * (swing_ * 0.3333f));
}

void GrooveClock::SetSwing(float norm) {
    swing_ = ClampF(norm, 0.0f, 1.0f);
    swing_delay_samples_ = static_cast<uint32_t>(
        static_cast<float>(samples_per_step_) * (swing_ * 0.3333f));
}

void GrooveClock::SetDensity(float norm) {
    density_ = ClampF(norm, 0.0f, 1.0f);
    RebuildPatterns();
}

void GrooveClock::SetMuted(bool muted) {
    muted_ = muted;
    if (muted_) swing_pending_ = false;
}

uint16_t GrooveClock::BuildEuclideanMask(uint8_t pulses, uint8_t rotation) {
    if (pulses == 0) return 0u;
    if (pulses >= kStepsPerBar) return 0xFFFFu;

    const uint8_t rot = rotation % kStepsPerBar;
    uint16_t mask = 0u;

    // Bresenham Euclidean pulse distribution across 16 steps
    for (uint8_t step = 0; step < kStepsPerBar; ++step) {
        const uint8_t shifted = static_cast<uint8_t>((step + kStepsPerBar - rot) % kStepsPerBar);
        if (((static_cast<uint16_t>(shifted) * pulses) % kStepsPerBar) < pulses) {
            mask |= static_cast<uint16_t>(1u << step);
        }
    }
    return mask;
}

void GrooveClock::RebuildPatterns() {
    // Scale pulse counts smoothly across density_ [0.0 .. 1.0]:
    //   Kick : 2 .. 6 pulses, anchored at beat 1 (rot 0)
    //   Snare: 1 .. 4 pulses, rotated to step 4 (beat 2 / 4 backbeat)
    //   Hat  : 4 .. 13 pulses, rotated to step 2 (8th-note offbeats)
    const uint8_t kick_p  = static_cast<uint8_t>(2u + static_cast<uint8_t>(density_ * 4.0f + 0.5f));
    const uint8_t snare_p = static_cast<uint8_t>(1u + static_cast<uint8_t>(density_ * 3.0f + 0.5f));
    const uint8_t hat_p   = static_cast<uint8_t>(4u + static_cast<uint8_t>(density_ * 9.0f + 0.5f));

    kick_mask_  = BuildEuclideanMask(kick_p,  0);
    snare_mask_ = BuildEuclideanMask(snare_p, 4);
    hat_mask_   = BuildEuclideanMask(hat_p,   2);
}

void GrooveClock::OnStraightStep(uint8_t step_16) {
    if (muted_) return;
    const uint8_t s = step_16 % kStepsPerBar;

    // Flush any unconsumed odd step if tempo jumped upward abruptly
    if (swing_pending_) {
        swing_pending_ = false;
        FireStep(pending_step_);
    }

    const bool is_odd_16th = ((s & 1u) != 0u);
    if (is_odd_16th && swing_delay_samples_ > 0u) {
        swing_pending_   = true;
        pending_step_    = s;
        swing_countdown_ = swing_delay_samples_;
    } else {
        FireStep(s);
    }
}

void GrooveClock::ProcessBlock(size_t block_size) {
    if (muted_ || !swing_pending_) return;

    const uint32_t bs = static_cast<uint32_t>(block_size);
    if (swing_countdown_ <= bs) {
        swing_pending_   = false;
        swing_countdown_ = 0;
        FireStep(pending_step_);
    } else {
        swing_countdown_ -= bs;
    }
}

void GrooveClock::FireStep(uint8_t step_16) {
    if (cb_.trigger_role == nullptr) return;

    const uint16_t bit = static_cast<uint16_t>(1u << step_16);
    const bool hit_kick  = (kick_mask_  & bit) != 0u;
    const bool hit_snare = (snare_mask_ & bit) != 0u;
    const bool hit_hat   = (hat_mask_   & bit) != 0u;

    // Accent map: beat 1/3 strong, beat 2/4 backbeat, offbeats medium, odd 16ths soft
    float vel = 0.55f;
    if ((step_16 % 4u) == 0u) {
        vel = (step_16 == 0u) ? 1.0f : 0.92f;
    } else if ((step_16 % 2u) == 0u) {
        vel = 0.72f;
    }

    // Use alternate ZCR slices on syncopated/odd steps for timbral movement
    const bool alt = ((step_16 & 1u) != 0u) || (step_16 == 10u) || (step_16 == 14u);

    // Respect 2-voice slicer budget: prioritize Kick + Snare over Hat on 3-way collisions
    uint8_t fired = 0;
    if (hit_kick) {
        cb_.trigger_role(cb_.user_data, GrooveRole::Kick, vel, alt);
        ++fired;
    }
    if (hit_snare) {
        cb_.trigger_role(cb_.user_data, GrooveRole::Snare, vel * 0.95f, alt);
        ++fired;
    }
    if (hit_hat && fired < kSlicerVoices) {
        cb_.trigger_role(cb_.user_data, GrooveRole::Hat, vel * 0.78f, alt);
    }
}

} // namespace ghost
