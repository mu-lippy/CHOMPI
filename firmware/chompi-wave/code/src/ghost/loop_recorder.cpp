#include "loop_recorder.h"

#include <cmath>

namespace ghost {

namespace {

constexpr float    kPi              = 3.14159265359f;
constexpr float    kTwoPi           = 6.28318530718f;
constexpr uint32_t kSeamFadeFrames  = 64;     // 1.33 ms de-click fade at loop boundaries
constexpr uint32_t kBaseCanonical   = 192000; // Canonical 2-bar fold length (4 s @ 48 kHz)

inline float ClampF(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

} // namespace

float LoopRecorder::SoftClip(float x) {
    // Fast cubic soft-clipper for headroom when stacking many stems
    if (x > 1.5f)  return 1.0f;
    if (x < -1.5f) return -1.0f;
    return x - (x * x * x) * (4.0f / 27.0f);
}

void LoopRecorder::Init(LoopRecorderSdram* sdram, float sample_rate_hz) {
    sdram_        = sdram;
    sample_rate_  = (sample_rate_hz > 0.0f) ? sample_rate_hz : 48000.0f;
    damage_len_   = static_cast<uint32_t>(sample_rate_ * 0.32f);
    gameover_len_ = static_cast<uint32_t>(sample_rate_ * 1.35f);

    SetTempoBpm(100.0f);
    mix_gain_ = 0.85f;
    muted_    = false;

    for (uint8_t i = 0; i < kLoopPoolSlots; ++i) {
        slot_meta_[i] = SlotMeta{0, 1};
    }

    undo_count_   = 0;
    staging_slot_ = 0;
    overdub_armed_ = false;
    loop_phase_bars_ = 0.0;

    active_base_.store(0, std::memory_order_relaxed);
    base_active_.store(false, std::memory_order_relaxed);
    clear_epoch_.store(0, std::memory_order_relaxed);
    fold_pending_.store(false, std::memory_order_relaxed);
    fold_done_.store(false, std::memory_order_relaxed);
    fold_slot_.store(kInvalidSlot, std::memory_order_relaxed);

    ResetFx();
}

void LoopRecorder::SetTempoBpm(float bpm) {
    bpm = ClampF(bpm, 70.0f, 160.0f);
    // 1 bar = 4 beats = (240 / bpm) seconds
    samples_per_bar_ = (static_cast<double>(sample_rate_) * 240.0) / static_cast<double>(bpm);
}

void LoopRecorder::SetMuted(bool muted) {
    muted_ = muted;
}

void LoopRecorder::SetMixGain(float gain) {
    mix_gain_ = ClampF(gain, 0.0f, 1.0f);
}

void LoopRecorder::SyncBarPhase(uint8_t bar_index) {
    loop_phase_bars_ = (bar_index & 1u) ? 1.0 : 0.0;
}

void LoopRecorder::ResetFx() {
    damage_active_   = false;
    damage_pos_      = 0;
    crush_counter_   = 0;
    crush_hold_l_    = 0.0f;
    crush_hold_r_    = 0.0f;
    gameover_active_ = false;
    gameover_pos_    = 0;
    tape_speed_      = 1.0f;
    lpf_l_           = 0.0f;
    lpf_r_           = 0.0f;
}

void LoopRecorder::TriggerDamageFx() {
    damage_active_ = true;
    damage_pos_    = 0;
    crush_counter_ = 0;
    cue_phase_     = 0.0f;
}

void LoopRecorder::TriggerGameOverFx() {
    gameover_active_ = true;
    gameover_pos_    = 0;
    tape_speed_      = 1.0f;
    cue_phase_       = 0.0f;
}

void LoopRecorder::BeginBlock() {
    // Reclaim folded stem slot once main-loop fold finishes
    if (fold_done_.load(std::memory_order_acquire)) {
        const uint8_t freed = fold_slot_.load(std::memory_order_relaxed);
        fold_slot_.store(kInvalidSlot, std::memory_order_relaxed);
        fold_done_.store(false, std::memory_order_release);
        if (staging_slot_ == kInvalidSlot && freed < kLoopPoolSlots) {
            staging_slot_ = freed;
        }
    }
}

void LoopRecorder::SetOverdubArmed(bool armed, uint8_t phrase_bars) {
    if (!armed) {
        overdub_armed_ = false;
        return;
    }

    if (sdram_ == nullptr || staging_slot_ == kInvalidSlot) {
        overdub_armed_ = false;
        return;
    }

    staging_bars_ = (phrase_bars >= 2) ? 2 : 1;
    uint32_t target = static_cast<uint32_t>(samples_per_bar_ * static_cast<double>(staging_bars_));
    if (target < kSeamFadeFrames * 2) target = kSeamFadeFrames * 2;
    if (target > kMaxLoopFrames)      target = kMaxLoopFrames;

    staging_target_len_ = target;
    staging_write_pos_  = 0;
    overdub_armed_      = true;
}

void LoopRecorder::DiscardOverdub() {
    overdub_armed_     = false;
    staging_write_pos_ = 0;
}

void LoopRecorder::CommitOverdub() {
    overdub_armed_ = false;
    if (sdram_ == nullptr || staging_slot_ == kInvalidSlot) return;

    uint32_t len = staging_write_pos_;
    if (len < kSeamFadeFrames * 2) return;
    if (len > kMaxLoopFrames) len = kMaxLoopFrames;

    // De-click tail of newly recorded stem (64 frames, O(1) in ISR)
    float* lbuf = sdram_->pool[staging_slot_][0];
    float* rbuf = sdram_->pool[staging_slot_][1];
    for (uint32_t i = 0; i < kSeamFadeFrames; ++i) {
        const float g = static_cast<float>(kSeamFadeFrames - 1 - i) / static_cast<float>(kSeamFadeFrames);
        const uint32_t idx = len - kSeamFadeFrames + i;
        lbuf[idx] *= g;
        rbuf[idx] *= g;
    }

    slot_meta_[staging_slot_].length_frames = len;
    slot_meta_[staging_slot_].bars          = staging_bars_;

    if (undo_count_ < kMaxUndoStems) {
        undo_slots_[undo_count_++] = staging_slot_;

        // Pick next unused slot in [0..kLoopPoolSlots-1] as staging
        const uint8_t folding = fold_slot_.load(std::memory_order_acquire);
        uint8_t next_free = kInvalidSlot;
        for (uint8_t s = 0; s < kLoopPoolSlots; ++s) {
            if (s == folding) continue;
            bool in_use = false;
            for (uint8_t u = 0; u < undo_count_; ++u) {
                if (undo_slots_[u] == s) { in_use = true; break; }
            }
            if (!in_use) { next_free = s; break; }
        }
        staging_slot_ = next_free;
    } else {
        // Queue oldest stem to fold into base mix in main loop
        if (fold_pending_.load(std::memory_order_acquire)) {
            // Previous fold somehow still active: overwrite oldest slot directly
            const uint8_t reuse = undo_slots_[0];
            for (uint8_t u = 0; u + 1 < kMaxUndoStems; ++u) {
                undo_slots_[u] = undo_slots_[u + 1];
            }
            undo_slots_[kMaxUndoStems - 1] = staging_slot_;
            staging_slot_ = reuse;
            return;
        }

        const uint8_t evicted = undo_slots_[0];
        for (uint8_t u = 0; u + 1 < kMaxUndoStems; ++u) {
            undo_slots_[u] = undo_slots_[u + 1];
        }
        undo_slots_[kMaxUndoStems - 1] = staging_slot_;
        staging_slot_ = kInvalidSlot; // Reclaimed in BeginBlock() once fold finishes

        const uint32_t epoch = clear_epoch_.load(std::memory_order_relaxed);
        fold_slot_.store(evicted, std::memory_order_relaxed);
        fold_len_.store(slot_meta_[evicted].length_frames, std::memory_order_relaxed);
        fold_bars_.store(slot_meta_[evicted].bars, std::memory_order_relaxed);
        fold_reset_base_.store(!base_active_.load(std::memory_order_acquire), std::memory_order_relaxed);
        fold_epoch_.store(epoch, std::memory_order_relaxed);
        fold_pending_.store(true, std::memory_order_release);
    }
}

bool LoopRecorder::UndoLastStem() {
    if (undo_count_ == 0) return false;
    const uint8_t dropped = undo_slots_[--undo_count_];
    if (staging_slot_ == kInvalidSlot) {
        staging_slot_ = dropped;
    }
    return true;
}

void LoopRecorder::ClearAll() {
    clear_epoch_.fetch_add(1, std::memory_order_acq_rel);
    base_active_.store(false, std::memory_order_release);
    undo_count_        = 0;
    overdub_armed_     = false;
    staging_write_pos_ = 0;

    // Avoid reclaiming a slot currently being read by main-loop fold
    const uint8_t folding = fold_slot_.load(std::memory_order_acquire);
    staging_slot_ = (folding == 0) ? 1 : 0;
    ResetFx();
}

void LoopRecorder::ReadStereoInterpolated(const float buf[2][kMaxLoopFrames],
                                          uint32_t len,
                                          double norm_pos,
                                          float& out_l,
                                          float& out_r) const {
    if (len < 2) {
        out_l = 0.0f;
        out_r = 0.0f;
        return;
    }

    const double   fpos = norm_pos * static_cast<double>(len);
    const uint32_t idx0 = static_cast<uint32_t>(fpos) % len;
    const uint32_t idx1 = (idx0 + 1u < len) ? (idx0 + 1u) : 0u;
    const float    frac = static_cast<float>(fpos - std::floor(fpos));

    out_l = buf[0][idx0] + frac * (buf[0][idx1] - buf[0][idx0]);
    out_r = buf[1][idx0] + frac * (buf[1][idx1] - buf[1][idx0]);
}

void LoopRecorder::ProcessSample(float player_l, float player_r, float& out_l, float& out_r) {
    out_l = 0.0f;
    out_r = 0.0f;
    if (sdram_ == nullptr) return;

    // 1. Capture live player synth into staging buffer during Response phase
    if (overdub_armed_ && staging_slot_ != kInvalidSlot) {
        if (staging_write_pos_ < staging_target_len_) {
            const float fade_in = (staging_write_pos_ < kSeamFadeFrames)
                                      ? (static_cast<float>(staging_write_pos_) / static_cast<float>(kSeamFadeFrames))
                                      : 1.0f;
            sdram_->pool[staging_slot_][0][staging_write_pos_] = player_l * fade_in;
            sdram_->pool[staging_slot_][1][staging_write_pos_] = player_r * fade_in;
            ++staging_write_pos_;
        }
    }

    // 2. Compute effective playback speed (Damage pitch dip + Game Over tape stop)
    float speed = 1.0f;
    float damage_env = 0.0f;

    if (damage_active_) {
        const float progress = static_cast<float>(damage_pos_) / static_cast<float>(damage_len_);
        damage_env = 1.0f - progress;
        speed *= (1.0f - 0.24f * std::sin(progress * kPi));
        if (++damage_pos_ >= damage_len_) {
            damage_active_ = false;
        }
    }

    if (gameover_active_) {
        if (gameover_pos_ < gameover_len_) {
            const float rem = 1.0f - (static_cast<float>(gameover_pos_) / static_cast<float>(gameover_len_));
            tape_speed_ = rem * rem;
            ++gameover_pos_;
        } else {
            tape_speed_ = 0.0f;
        }
        speed *= tape_speed_;
    }

    // 3. Sum active layers (base + up to 4 undo stems + any currently folding stem)
    float sum_l = 0.0f;
    float sum_r = 0.0f;

    if (!muted_ && speed > 0.0005f) {
        const double norm_1bar = loop_phase_bars_ - std::floor(loop_phase_bars_);
        const double norm_2bar = loop_phase_bars_ * 0.5;

        if (base_active_.load(std::memory_order_acquire)) {
            const uint8_t b = active_base_.load(std::memory_order_acquire);
            float bl = 0.0f, br = 0.0f;
            ReadStereoInterpolated(sdram_->base[b], kBaseCanonical, norm_2bar, bl, br);
            sum_l += bl;
            sum_r += br;
        }

        for (uint8_t u = 0; u < undo_count_; ++u) {
            const uint8_t s = undo_slots_[u];
            const SlotMeta& m = slot_meta_[s];
            float sl = 0.0f, sr = 0.0f;
            ReadStereoInterpolated(sdram_->pool[s], m.length_frames,
                                   (m.bars == 2) ? norm_2bar : norm_1bar, sl, sr);
            sum_l += sl;
            sum_r += sr;
        }

        // Keep evicted stem audible until double-buffered base fold swaps cleanly
        if (fold_pending_.load(std::memory_order_acquire)) {
            const uint8_t fs = fold_slot_.load(std::memory_order_relaxed);
            if (fs < kLoopPoolSlots) {
                const SlotMeta& m = slot_meta_[fs];
                float fl = 0.0f, fr = 0.0f;
                ReadStereoInterpolated(sdram_->pool[fs], m.length_frames,
                                       (m.bars == 2) ? norm_2bar : norm_1bar, fl, fr);
                sum_l += fl;
                sum_r += fr;
            }
        }
    }

    // Advance bar phase
    loop_phase_bars_ += static_cast<double>(speed) / samples_per_bar_;
    if (loop_phase_bars_ >= 2.0) {
        loop_phase_bars_ -= 2.0;
    }

    // 4. Apply Damage FX (bitcrush + sample-rate decimation + subtle fail cue)
    if (damage_active_) {
        const float cue_freq = 110.0f + 130.0f * damage_env;
        cue_phase_ += (kTwoPi * cue_freq) / sample_rate_;
        if (cue_phase_ >= kTwoPi) cue_phase_ -= kTwoPi;
        const float cue = ((cue_phase_ < kPi) ? 1.0f : -1.0f) * 0.14f * damage_env;

        const uint32_t hold_n = 1u + static_cast<uint32_t>(damage_env * 14.0f);
        if (crush_counter_ == 0) {
            const float steps = 4.0f + (1.0f - damage_env) * 28.0f;
            crush_hold_l_ = std::round((sum_l + cue) * steps) / steps;
            crush_hold_r_ = std::round((sum_r + cue) * steps) / steps;
        }
        if (++crush_counter_ >= hold_n) crush_counter_ = 0;

        sum_l = crush_hold_l_;
        sum_r = crush_hold_r_;
    }

    // 5. Apply Game Over tape-stop darkening filter + descending motor tail
    if (gameover_active_) {
        if (tape_speed_ > 0.001f) {
            const float cue_freq = 45.0f + 175.0f * tape_speed_;
            cue_phase_ += (kTwoPi * cue_freq) / sample_rate_;
            if (cue_phase_ >= kTwoPi) cue_phase_ -= kTwoPi;
            const float tail = std::sin(cue_phase_) * 0.16f * tape_speed_;
            sum_l += tail;
            sum_r += tail;
        }
        const float coeff = ClampF(0.03f + tape_speed_ * 0.65f, 0.02f, 0.70f);
        lpf_l_ += coeff * (sum_l - lpf_l_);
        lpf_r_ += coeff * (sum_r - lpf_r_);
        sum_l = lpf_l_ * tape_speed_;
        sum_r = lpf_r_ * tape_speed_;
    }

    out_l = SoftClip(sum_l * mix_gain_);
    out_r = SoftClip(sum_r * mix_gain_);
}

bool LoopRecorder::ProcessPendingMaintenance() {
    if (!fold_pending_.load(std::memory_order_acquire) || sdram_ == nullptr) {
        return false;
    }

    const uint8_t  slot       = fold_slot_.load(std::memory_order_relaxed);
    const uint32_t src_len    = fold_len_.load(std::memory_order_relaxed);
    const uint8_t  src_bars   = fold_bars_.load(std::memory_order_relaxed);
    const bool     reset_base = fold_reset_base_.load(std::memory_order_relaxed);
    const uint32_t req_epoch  = fold_epoch_.load(std::memory_order_relaxed);

    if (slot < kLoopPoolSlots && src_len >= 2) {
        const uint8_t cur_base  = active_base_.load(std::memory_order_acquire);
        const uint8_t next_base = static_cast<uint8_t>(1u - cur_base);

        float* dst_l = sdram_->base[next_base][0];
        float* dst_r = sdram_->base[next_base][1];
        const float* prev_l = sdram_->base[cur_base][0];
        const float* prev_r = sdram_->base[cur_base][1];

        for (uint32_t i = 0; i < kBaseCanonical; ++i) {
            const double norm_2bar = static_cast<double>(i) / static_cast<double>(kBaseCanonical);
            const double norm_src  = (src_bars == 2)
                                         ? norm_2bar
                                         : (norm_2bar * 2.0 - std::floor(norm_2bar * 2.0));

            float sl = 0.0f, sr = 0.0f;
            ReadStereoInterpolated(sdram_->pool[slot], src_len, norm_src, sl, sr);

            // Slight 0.90 attenuation on old base keeps stacked mixes clear
            const float bl = reset_base ? 0.0f : (prev_l[i] * 0.90f);
            const float br = reset_base ? 0.0f : (prev_r[i] * 0.90f);

            dst_l[i] = SoftClip(bl + sl);
            dst_r[i] = SoftClip(br + sr);
        }

        // Only publish if ClearAll() did not occur mid-fold
        if (clear_epoch_.load(std::memory_order_acquire) == req_epoch) {
            active_base_.store(next_base, std::memory_order_release);
            base_active_.store(true, std::memory_order_release);
        }
    }

    fold_pending_.store(false, std::memory_order_release);
    fold_done_.store(true, std::memory_order_release);
    return true;
}

} // namespace ghost
