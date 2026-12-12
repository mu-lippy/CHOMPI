#include "led_renderer.h"

#include <cmath>

namespace ghost {

namespace {

constexpr float kTwoPi = 6.28318530718f;

// 15 white key indices on 25-key C3..C5 layout
constexpr uint8_t kWhiteKeyCount = 15;
constexpr uint8_t kWhiteKeys[kWhiteKeyCount] = {
    0, 2, 4, 5, 7, 9, 11, 12, 14, 16, 17, 19, 21, 23, 24
};

// Top 3 black keys: F#4 (18), G#4 (20), A#4 (22)
constexpr uint8_t kLifeKeys[3] = {18, 20, 22};

// Palette
constexpr Rgb kOff    {0.00f, 0.00f, 0.00f};
constexpr Rgb kWhite  {1.00f, 1.00f, 1.00f};
constexpr Rgb kBlue   {0.10f, 0.35f, 1.00f};
constexpr Rgb kCyan   {0.00f, 0.90f, 1.00f};
constexpr Rgb kTeal   {0.00f, 0.70f, 0.55f};
constexpr Rgb kAmber  {1.00f, 0.55f, 0.00f};
constexpr Rgb kGreen  {0.05f, 0.95f, 0.20f};
constexpr Rgb kYellow {1.00f, 0.85f, 0.00f};
constexpr Rgb kRed    {1.00f, 0.05f, 0.05f};
constexpr Rgb kPurple {0.75f, 0.10f, 1.00f};
constexpr Rgb kGold   {1.00f, 0.72f, 0.08f};

inline float Clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

} // namespace

Rgb LedRenderer::Scale(Rgb c, float s) {
    s = Clamp01(s);
    return Rgb{c.r * s, c.g * s, c.b * s};
}

Rgb LedRenderer::AddClamped(Rgb a, Rgb b) {
    return Rgb{Clamp01(a.r + b.r), Clamp01(a.g + b.g), Clamp01(a.b + b.b)};
}

void LedRenderer::Init(float master_brightness) {
    master_brightness_ = Clamp01(master_brightness);
    time_sec_          = 0.0f;
    prev_beat_         = 0xFF;
    beat_flash_        = 0.0f;
    prev_level_        = 1;
    prev_lives_        = GhostStateMachine::kStartingLives;
    last_eval_passed_  = true;
    last_hit_seq_      = 0;

    for (uint8_t k = 0; k < kNumKeys; ++k) {
        key_flash_[k]       = 0.0f;
        key_flash_color_[k] = kOff;
    }
}

void LedRenderer::SetMasterBrightness(float brightness) {
    master_brightness_ = Clamp01(brightness);
}

void LedRenderer::RenderLives(uint8_t lives, LedFrame& out) const {
    for (uint8_t i = 0; i < 3; ++i) {
        out.keys[kLifeKeys[i]] = (i < lives) ? kRed : Scale(kRed, 0.06f);
    }
}

void LedRenderer::RenderVuMeter(float level, LedFrame& out) const {
    // Logarithmic-ish response for mic/aux headroom
    const float scaled = Clamp01(std::sqrt(Clamp01(level)) * 1.15f);
    const float lit_f  = scaled * static_cast<float>(kWhiteKeyCount);

    for (uint8_t i = 0; i < kWhiteKeyCount; ++i) {
        const float seg = Clamp01(lit_f - static_cast<float>(i));
        if (seg <= 0.01f) continue;

        Rgb col = kGreen;
        if (i >= 12)     col = kRed;
        else if (i >= 9) col = kYellow;

        out.keys[kWhiteKeys[i]] = Scale(col, seg);
    }
}

void LedRenderer::RenderGameOverScore(uint8_t level, float pulse, LedFrame& out) const {
    if (level == 0) return;

    const bool    gold_wrap = (level > kWhiteKeyCount);
    const uint8_t count     = gold_wrap
                                  ? static_cast<uint8_t>(((level - 1u) % kWhiteKeyCount) + 1u)
                                  : level;

    // Base fill in Cyan when wrapped above 15; Gold bar overlays wrapped count
    if (gold_wrap) {
        for (uint8_t i = 0; i < kWhiteKeyCount; ++i) {
            out.keys[kWhiteKeys[i]] = Scale(kCyan, 0.25f);
        }
    }
    const Rgb bar_col = gold_wrap ? kGold : kCyan;
    for (uint8_t i = 0; i < count; ++i) {
        const float b = (i + 1u == count) ? (0.55f + 0.45f * pulse) : 0.85f;
        out.keys[kWhiteKeys[i]] = Scale(bar_col, b);
    }
}

void LedRenderer::RenderShiftMenu(const UiSnapshot& ui, float pulse, LedFrame& out) const {
    // White keys 1..3 (indices 0, 2, 4): GameMode
    const uint8_t mode_sel = static_cast<uint8_t>(ui.mode);
    for (uint8_t i = 0; i < 3; ++i) {
        out.keys[kWhiteKeys[i]] = (i == mode_sel) ? kCyan : Scale(kWhite, 0.14f);
    }

    // White keys 4..5 (indices 5, 7): InputSource
    const uint8_t src_sel = static_cast<uint8_t>(ui.input_source);
    for (uint8_t i = 0; i < 2; ++i) {
        out.keys[kWhiteKeys[3 + i]] = (i == src_sel) ? kAmber : Scale(kWhite, 0.14f);
    }

    // White keys 6..9 (indices 9, 11, 12, 14): ScaleType
    const uint8_t scale_sel = static_cast<uint8_t>(ui.scale);
    for (uint8_t i = 0; i < 4; ++i) {
        out.keys[kWhiteKeys[5 + i]] = (i == scale_sel) ? kGreen : Scale(kWhite, 0.14f);
    }

    // Black key 1 (C#3, index 1): Clear loop buffer
    out.keys[1] = Scale(kRed, 0.40f + 0.60f * pulse);
}

void LedRenderer::Render(const LedRenderInput& in, float dt_sec, LedFrame& out) {
    out = LedFrame{};
    if (dt_sec < 0.0f) dt_sec = 0.0f;
    if (dt_sec > 0.1f) dt_sec = 0.1f;

    time_sec_ += dt_sec;
    if (time_sec_ > 3600.0f) time_sec_ -= 3600.0f;

    const float slow_pulse = 0.5f + 0.5f * std::sin(time_sec_ * kTwoPi * 1.2f);
    const float fast_pulse = 0.5f + 0.5f * std::sin(time_sec_ * kTwoPi * 3.5f);

    const UiSnapshot& ui = in.ui;

    // Track pass vs fail transition for Eval LED cue
    if (ui.level > prev_level_) {
        last_eval_passed_ = true;
    } else if (ui.lives < prev_lives_) {
        last_eval_passed_ = false;
    }
    prev_level_ = ui.level;
    prev_lives_ = ui.lives;

    // 1. Update beat flash envelope
    if (ui.beat_index != prev_beat_) {
        prev_beat_  = ui.beat_index;
        beat_flash_ = 1.0f;
    } else {
        beat_flash_ = Clamp01(beat_flash_ - dt_sec * 6.5f);
    }

    // 2. Decay per-key flash trails and ingest fresh hit events
    for (uint8_t k = 0; k < kNumKeys; ++k) {
        if (key_flash_[k] > 0.0f) {
            key_flash_[k] = Clamp01(key_flash_[k] - dt_sec * 3.2f);
        }
    }

    if (in.hit_seq != last_hit_seq_) {
        last_hit_seq_ = in.hit_seq;
        if (ui.last_hit.midi_note >= kBaseMidiNote) {
            const uint8_t k = static_cast<uint8_t>(ui.last_hit.midi_note - kBaseMidiNote);
            if (k < kNumKeys) {
                key_flash_[k] = 1.0f;
                switch (ui.last_hit.grade) {
                    case HitGrade::Perfect: key_flash_color_[k] = kGreen;  break;
                    case HitGrade::Good:    key_flash_color_[k] = kYellow; break;
                    case HitGrade::Miss:    key_flash_color_[k] = kRed;    break;
                    default:                key_flash_color_[k] = kWhite;  break;
                }
            }
        }
    }

    // 3. Clock / Beat LED on PLAY key
    if (ui.phase == GamePhase::Idle || ui.phase == GamePhase::GameOver) {
        out.play_key = Scale(kWhite, 0.20f + 0.65f * slow_pulse);
    } else if (ui.phase == GamePhase::Jam) {
        const Rgb base = Scale(kGreen, 0.25f);
        const Rgb beat = (ui.beat_index == 0) ? Scale(kWhite, beat_flash_) : Scale(kBlue, 0.45f * beat_flash_);
        out.play_key   = AddClamped(base, beat);
    } else {
        out.play_key = (ui.beat_index == 0)
                           ? Scale(kWhite, 0.25f + 0.75f * beat_flash_)
                           : Scale(kBlue, 0.12f + 0.38f * beat_flash_);
    }

    // 4. Phase-specific transport & keyboard rendering
    switch (ui.phase) {
        case GamePhase::Idle:
            out.loop_key   = Scale(kCyan, 0.12f);
            out.chompi_key = Scale(kPurple, 0.15f);
            RenderLives(ui.lives, out);
            break;

        case GamePhase::Feed:
            out.chompi_key = Scale(kRed, 0.25f + 0.75f * fast_pulse);
            out.loop_key   = Scale(kRed, 0.25f + 0.75f * fast_pulse);
            RenderVuMeter(in.input_level, out);
            break;

        case GamePhase::Call:
            out.loop_key   = kCyan;
            out.chompi_key = Scale(kPurple, 0.12f);

            if (ui.show_note_hints) {
                if (ui.active_ghost_key < kNumKeys) {
                    key_flash_[ui.active_ghost_key]       = 1.0f;
                    key_flash_color_[ui.active_ghost_key] = kCyan;
                }
            } else {
                // Ear Mode: dimly illuminate scale root octave(s)
                if (ui.scale_root_key < kNumKeys) {
                    out.keys[ui.scale_root_key] = Scale(kCyan, 0.14f);
                }
                if (ui.scale_root_key + 12 < kNumKeys) {
                    out.keys[ui.scale_root_key + 12] = Scale(kCyan, 0.14f);
                }
            }
            break;

        case GamePhase::Response:
            out.loop_key   = kAmber;
            out.chompi_key = Scale(kPurple, 0.12f);

            if (!ui.show_note_hints && ui.scale_root_key < kNumKeys) {
                out.keys[ui.scale_root_key] = Scale(kAmber, 0.10f);
            }
            break;

        case GamePhase::Eval:
            out.loop_key   = last_eval_passed_
                                 ? Scale(kGreen, 0.45f + 0.55f * fast_pulse)
                                 : Scale(kRed, 0.45f + 0.55f * fast_pulse);
            out.chompi_key = Scale(kPurple, 0.10f);
            RenderLives(ui.lives, out);
            break;

        case GamePhase::Jam:
            out.loop_key   = ui.loop_muted ? Scale(kRed, 0.25f) : kTeal;
            out.chompi_key = in.chompi_held ? kRed : Scale(kPurple, 0.35f);

            if (in.chompi_held) {
                RenderVuMeter(in.input_level, out);
            } else {
                if (ui.scale_root_key < kNumKeys) {
                    out.keys[ui.scale_root_key] = Scale(kTeal, 0.18f);
                }
                if (ui.scale_root_key + 12 < kNumKeys) {
                    out.keys[ui.scale_root_key + 12] = Scale(kTeal, 0.18f);
                }
                for (uint8_t k = 0; k < kNumKeys; ++k) {
                    if ((in.pressed_keys_mask & (1u << k)) != 0u) {
                        out.keys[k] = kCyan;
                    }
                }
            }
            break;

        case GamePhase::GameOver:
            out.loop_key   = Scale(kRed, 0.20f);
            out.chompi_key = kOff;
            RenderLives(0, out);
            RenderGameOverScore(ui.level, slow_pulse, out);
            break;
    }

    // 5. Composite per-key hit / Ghost note trails (outside Feed / GameOver / Jam)
    if (ui.phase == GamePhase::Call || ui.phase == GamePhase::Response) {
        for (uint8_t k = 0; k < kNumKeys; ++k) {
            if (key_flash_[k] > 0.01f) {
                out.keys[k] = AddClamped(out.keys[k], Scale(key_flash_color_[k], key_flash_[k]));
            }
        }
    }

    // 6. Timbre Boss encoder cue (Level 7+ during Call/Response)
    if ((ui.phase == GamePhase::Call || ui.phase == GamePhase::Response) &&
        ui.timbre_type != TimbreTargetType::None) {
        const Rgb timbre_col = ui.timbre_in_zone
                                   ? kGreen
                                   : Scale(kPurple, 0.25f + 0.75f * fast_pulse);
        if (ui.timbre_type == TimbreTargetType::WavetableScan) {
            out.enc_pitch = timbre_col;
        } else if (ui.timbre_type == TimbreTargetType::FilterCutoff) {
            out.enc_effects = timbre_col;
        }
    }

    // 7. Shift menu overlay (MODE Down + Hold CHOMPI, outside Feed)
    if (in.chompi_held && ui.phase != GamePhase::Jam && ui.phase != GamePhase::Feed) {
        for (uint8_t k = 0; k < kNumKeys; ++k) out.keys[k] = kOff;
        out.chompi_key = kWhite;
        RenderShiftMenu(ui, fast_pulse, out);
    }

    // 8. Apply global master brightness
    for (uint8_t k = 0; k < kNumKeys; ++k) {
        out.keys[k] = Scale(out.keys[k], master_brightness_);
    }
    out.play_key      = Scale(out.play_key, master_brightness_);
    out.loop_key      = Scale(out.loop_key, master_brightness_);
    out.chompi_key    = Scale(out.chompi_key, master_brightness_);
    out.enc_pitch     = Scale(out.enc_pitch, master_brightness_);
    out.enc_attack    = Scale(out.enc_attack, master_brightness_);
    out.enc_decay     = Scale(out.enc_decay, master_brightness_);
    out.enc_effects   = Scale(out.enc_effects, master_brightness_);
    out.enc_transport = Scale(out.enc_transport, master_brightness_);
    out.enc_volume    = Scale(out.enc_volume, master_brightness_);
}

} // namespace ghost
