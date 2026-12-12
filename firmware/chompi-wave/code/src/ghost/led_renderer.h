#pragma once

#include <cstdint>
#include "ghost_state.h"

namespace ghost {

struct Rgb {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

// Hardware-agnostic LED frame output; map to chompi-wave's RGB driver at 60 Hz.
struct LedFrame {
    Rgb keys[kNumKeys]; // Indices 0..24 (C3..C5)
    Rgb play_key;
    Rgb loop_key;
    Rgb chompi_key;
    Rgb enc_pitch;
    Rgb enc_attack;
    Rgb enc_decay;
    Rgb enc_effects;
    Rgb enc_transport;
    Rgb enc_volume;
};

struct LedRenderInput {
    UiSnapshot ui;
    float      input_level;       // [0.0, 1.0] from SampleSlicer::GetInputLevel()
    bool       chompi_held;       // True while CHOMPI key is held
    uint32_t   pressed_keys_mask; // Bit k = key k (0..24) currently pressed
    uint32_t   hit_seq;           // Increment each time JudgeEngine emits a HitEvent
};

class LedRenderer {
public:
    void Init(float master_brightness = 0.85f);
    void SetMasterBrightness(float brightness);

    // Call in main loop at ~60 Hz (dt_sec ~= 0.0167f)
    void Render(const LedRenderInput& in, float dt_sec, LedFrame& out);

private:
    void RenderLives(uint8_t lives, LedFrame& out) const;
    void RenderShiftMenu(const UiSnapshot& ui, float pulse, LedFrame& out) const;
    void RenderGameOverScore(uint8_t level, float pulse, LedFrame& out) const;
    void RenderVuMeter(float level, LedFrame& out) const;

    static Rgb Scale(Rgb c, float s);
    static Rgb AddClamped(Rgb a, Rgb b);

    float    master_brightness_ = 0.85f;
    float    time_sec_          = 0.0f;

    // Beat flash tracking
    uint8_t  prev_beat_         = 0xFF;
    float    beat_flash_        = 0.0f;

    // Eval phase pass/fail feedback
    uint8_t  prev_level_        = 1;
    uint8_t  prev_lives_        = 3;
    bool     last_eval_passed_  = true;

    // Per-key flash trails (Ghost note cue + player hit feedback)
    uint32_t last_hit_seq_      = 0;
    float    key_flash_[kNumKeys]{};
    Rgb      key_flash_color_[kNumKeys]{};
};

} // namespace ghost
