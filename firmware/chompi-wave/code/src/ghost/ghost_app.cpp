#include "ghost_app.h"

namespace ghost {

namespace {

inline float Clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

} // namespace

float GhostApp::SoftClip(float x) {
    if (x > 1.5f)  return 1.0f;
    if (x < -1.5f) return -1.0f;
    return x - (x * x * x) * (4.0f / 27.0f);
}

void GhostApp::Init(float sample_rate_hz,
                    uint32_t rng_seed,
                    GhostSdram* sdram,
                    ScoreStore* scores,
                    const SynthBridge& bridge) {
    bridge_ = bridge;
    scores_ = scores;

    for (uint8_t k = 0; k < kNumKeys; ++k) {
        active_key_midi_[k] = 0xFF;
    }
    pressed_keys_mask_.store(0u, std::memory_order_relaxed);
    chompi_held_.store(false, std::memory_order_relaxed);

    master_gain_  = 0.85f;
    loop_balance_ = 0.50f;
    groove_gain_  = 0.65f;
    last_tap_ms_  = 0;
    active_src_   = InputSource::Mic;

    slicer_.Init(sdram ? &sdram->slicer : nullptr, sample_rate_hz);
    loop_.Init(sdram ? &sdram->loop : nullptr, sample_rate_hz);
    leds_.Init(0.85f);

    GrooveCallbacks gcb{};
    gcb.user_data    = this;
    gcb.trigger_role = &GhostApp::CbGrooveTriggerRole;
    groove_.Init(sample_rate_hz, gcb);

    HostCallbacks hcb{};
    hcb.user_data             = this;
    hcb.ghost_note_on         = &GhostApp::CbGhostNoteOn;
    hcb.ghost_note_off        = &GhostApp::CbGhostNoteOff;
    hcb.loop_arm_overdub      = &GhostApp::CbLoopArmOverdub;
    hcb.loop_commit_overdub   = &GhostApp::CbLoopCommitOverdub;
    hcb.loop_discard_overdub  = &GhostApp::CbLoopDiscardOverdub;
    hcb.loop_clear_all        = &GhostApp::CbLoopClearAll;
    hcb.loop_set_muted        = &GhostApp::CbLoopSetMuted;
    hcb.sampler_set_recording = &GhostApp::CbSamplerSetRecording;
    hcb.groove_step_tick      = &GhostApp::CbGrooveStepTick;
    hcb.trigger_damage_fx     = &GhostApp::CbTriggerDamageFx;
    hcb.trigger_gameover_fx   = &GhostApp::CbTriggerGameOverFx;
    hcb.on_bpm_changed        = &GhostApp::CbBpmChanged;
    fsm_.Init(sample_rate_hz, rng_seed, hcb);

    if (scores_ != nullptr) {
        scores_->Init();
    }
}

void GhostApp::BeginAudioBlock(size_t block_size) {
    loop_.BeginBlock();
    fsm_.ProcessAudioBlock(block_size);
    groove_.ProcessBlock(block_size);
}

void GhostApp::MixAudioBlock(const float* in_l,
                             const float* in_r,
                             const float* player_l,
                             const float* player_r,
                             const float* ghost_l,
                             const float* ghost_r,
                             float* out_l,
                             float* out_r,
                             size_t block_size) {
    // Balance curve: loop_balance_ 0.5 = unity both; 0.0 = synth only; 1.0 = loop full / synth 0.35
    const float loop_lvl  = Clamp01(loop_balance_ * 2.0f);
    const float synth_lvl = Clamp01(1.35f - loop_balance_ * 1.0f);
    loop_.SetMixGain(loop_lvl);

    for (size_t i = 0; i < block_size; ++i) {
        float mono_in = 0.0f;
        if (in_l != nullptr && in_r != nullptr) {
            mono_in = (active_src_ == InputSource::Mic) ? in_l[i] : 0.5f * (in_l[i] + in_r[i]);
        } else if (in_l != nullptr) {
            mono_in = in_l[i];
        }
        slicer_.RecordSample(mono_in);

        const float pl = player_l ? player_l[i] : 0.0f;
        const float pr = player_r ? player_r[i] : 0.0f;
        const float gl = ghost_l  ? ghost_l[i]  : 0.0f;
        const float gr = ghost_r  ? ghost_r[i]  : 0.0f;

        float ll = 0.0f;
        float lr = 0.0f;
        loop_.ProcessSample(pl, pr, ll, lr);

        const float drv = slicer_.ProcessSample() * groove_gain_;

        const float sum_l = (pl * synth_lvl) + gl + ll + drv;
        const float sum_r = (pr * synth_lvl) + gr + lr + drv;

        out_l[i] = SoftClip(sum_l * master_gain_);
        out_r[i] = SoftClip(sum_r * master_gain_);
    }
}

void GhostApp::ReleaseAllPlayerKeys() {
    for (uint8_t k = 0; k < kNumKeys; ++k) {
        if (active_key_midi_[k] != 0xFF) {
            if (bridge_.player_note_off) {
                bridge_.player_note_off(bridge_.user_data, active_key_midi_[k]);
            }
            active_key_midi_[k] = 0xFF;
        }
    }
    pressed_keys_mask_.store(0u, std::memory_order_relaxed);
}

void GhostApp::SetModeSwitch(bool jam_mode_up) {
    ReleaseAllPlayerKeys();
    fsm_.SetModeSwitch(jam_mode_up);
    if (jam_mode_up) {
        loop_.ResetFx();
        loop_.SyncBarPhase(0);
    }
}

void GhostApp::OnKeyDown(uint8_t key_index, float velocity) {
    if (key_index >= kNumKeys) return;

    const UiSnapshot ui = fsm_.GetUiSnapshot();
    const bool shift_active = chompi_held_.load(std::memory_order_relaxed) &&
                              ui.phase != GamePhase::Jam &&
                              ui.phase != GamePhase::Feed;

    fsm_.OnKeyDown(key_index);

    // Shift menu key presses change settings; do not trigger synth audio
    if (shift_active) {
        const UiSnapshot after = fsm_.GetUiSnapshot();
        if (after.input_source != active_src_) {
            active_src_ = after.input_source;
            if (bridge_.select_input_source) {
                bridge_.select_input_source(bridge_.user_data, active_src_);
            }
        }
        return;
    }

    const uint8_t midi = (ui.phase == GamePhase::Jam)
                             ? PhraseGenerator::QuantizeKeyToMidi(key_index, ui.scale, ui.scale_root_key)
                             : static_cast<uint8_t>(kBaseMidiNote + key_index);

    if (active_key_midi_[key_index] != 0xFF && bridge_.player_note_off) {
        bridge_.player_note_off(bridge_.user_data, active_key_midi_[key_index]);
    }
    active_key_midi_[key_index] = midi;

    uint32_t mask = pressed_keys_mask_.load(std::memory_order_relaxed);
    mask |= (1u << key_index);
    pressed_keys_mask_.store(mask, std::memory_order_relaxed);

    if (bridge_.player_note_on) {
        bridge_.player_note_on(bridge_.user_data, midi, Clamp01(velocity));
    }
}

void GhostApp::OnKeyUp(uint8_t key_index) {
    if (key_index >= kNumKeys) return;

    fsm_.OnKeyUp(key_index);

    uint32_t mask = pressed_keys_mask_.load(std::memory_order_relaxed);
    mask &= ~(1u << key_index);
    pressed_keys_mask_.store(mask, std::memory_order_relaxed);

    if (active_key_midi_[key_index] != 0xFF) {
        if (bridge_.player_note_off) {
            bridge_.player_note_off(bridge_.user_data, active_key_midi_[key_index]);
        }
        active_key_midi_[key_index] = 0xFF;
    }
}

void GhostApp::OnPlayPress() {
    const UiSnapshot before = fsm_.GetUiSnapshot();
    if (before.phase == GamePhase::Idle || before.phase == GamePhase::GameOver) {
        loop_.ResetFx();
        loop_.SyncBarPhase(0);
    }
    fsm_.OnPlayPress();
}

void GhostApp::OnLoopPress() {
    fsm_.OnLoopPress();
}

void GhostApp::OnChompiHold(bool held) {
    chompi_held_.store(held, std::memory_order_relaxed);
    fsm_.OnChompiHold(held);
}

void GhostApp::SetTimbreParams(float wavetable_scan, float filter_cutoff) {
    fsm_.OnEncoderTimbre(Clamp01(wavetable_scan), Clamp01(filter_cutoff));
}

void GhostApp::SetSliceDecay(float norm) {
    slicer_.SetSliceDecay(norm);
}

void GhostApp::SetGrooveDensity(float norm) {
    groove_.SetDensity(norm);
}

void GhostApp::SetGrooveSwing(float norm) {
    groove_.SetSwing(norm);
}

void GhostApp::SetMasterGain(float norm) {
    master_gain_ = Clamp01(norm);
}

void GhostApp::SetLoopBalance(float norm) {
    loop_balance_ = Clamp01(norm);
}

void GhostApp::ApplyBpmToSubsystems(float bpm) {
    groove_.SetBpm(bpm);
    loop_.SetTempoBpm(bpm);
}

void GhostApp::SetBpm(float bpm) {
    const UiSnapshot ui = fsm_.GetUiSnapshot();
    // BPM is game-controlled during active Arcade runs; unlocked in Idle/Jam/Endless/EarOnly
    if (ui.mode == GameMode::Arcade &&
        ui.phase != GamePhase::Idle &&
        ui.phase != GamePhase::Jam &&
        ui.phase != GamePhase::GameOver) {
        return;
    }
    fsm_.SetBpm(bpm);
    ApplyBpmToSubsystems(bpm);
}

void GhostApp::OnTapTempo(uint32_t now_ms) {
    if (last_tap_ms_ != 0 && now_ms > last_tap_ms_) {
        const uint32_t delta_ms = now_ms - last_tap_ms_;
        // Accept intervals corresponding to 70..160 BPM (375..857 ms)
        if (delta_ms >= 375u && delta_ms <= 857u) {
            const float bpm = 60000.0f / static_cast<float>(delta_ms);
            SetBpm(bpm);
        }
    }
    last_tap_ms_ = now_ms;
}

bool GhostApp::UndoLastLoopStem() {
    return loop_.UndoLastStem();
}

void GhostApp::ProcessMainLoop(float dt_sec, LedFrame& out_leds) {
    slicer_.ProcessPendingAnalysis();
    loop_.ProcessPendingMaintenance();

    const UiSnapshot ui = fsm_.GetUiSnapshot();
    if (scores_ != nullptr) {
        scores_->PollAndSave(ui);
    }

    LedRenderInput lin{};
    lin.ui                = ui;
    lin.input_level       = slicer_.GetInputLevel();
    lin.chompi_held       = chompi_held_.load(std::memory_order_relaxed);
    lin.pressed_keys_mask = pressed_keys_mask_.load(std::memory_order_relaxed);
    lin.hit_seq           = ui.hit_seq;

    leds_.Render(lin, dt_sec, out_leds);
}

// --- Static callback trampolines ---

void GhostApp::CbGhostNoteOn(void* ctx, uint8_t midi, float vel) {
    auto* self = static_cast<GhostApp*>(ctx);
    if (self->bridge_.ghost_note_on) {
        self->bridge_.ghost_note_on(self->bridge_.user_data, midi, vel);
    }
}

void GhostApp::CbGhostNoteOff(void* ctx, uint8_t midi) {
    auto* self = static_cast<GhostApp*>(ctx);
    if (self->bridge_.ghost_note_off) {
        self->bridge_.ghost_note_off(self->bridge_.user_data, midi);
    }
}

void GhostApp::CbLoopArmOverdub(void* ctx, bool armed, uint8_t phrase_bars) {
    auto* self = static_cast<GhostApp*>(ctx);
    if (armed) {
        self->loop_.SyncBarPhase(0);
    }
    self->loop_.SetOverdubArmed(armed, phrase_bars);
}

void GhostApp::CbLoopCommitOverdub(void* ctx) {
    static_cast<GhostApp*>(ctx)->loop_.CommitOverdub();
}

void GhostApp::CbLoopDiscardOverdub(void* ctx) {
    static_cast<GhostApp*>(ctx)->loop_.DiscardOverdub();
}

void GhostApp::CbLoopClearAll(void* ctx) {
    static_cast<GhostApp*>(ctx)->loop_.ClearAll();
}

void GhostApp::CbLoopSetMuted(void* ctx, bool muted) {
    static_cast<GhostApp*>(ctx)->loop_.SetMuted(muted);
}

void GhostApp::CbSamplerSetRecording(void* ctx, bool active, InputSource src) {
    auto* self = static_cast<GhostApp*>(ctx);
    if (src != self->active_src_) {
        self->active_src_ = src;
        if (self->bridge_.select_input_source) {
            self->bridge_.select_input_source(self->bridge_.user_data, src);
        }
    }
    self->slicer_.SetRecording(active);
}

void GhostApp::CbGrooveStepTick(void* ctx, uint8_t step_16) {
    static_cast<GhostApp*>(ctx)->groove_.OnStraightStep(step_16);
}

void GhostApp::CbTriggerDamageFx(void* ctx) {
    static_cast<GhostApp*>(ctx)->loop_.TriggerDamageFx();
}

void GhostApp::CbTriggerGameOverFx(void* ctx) {
    static_cast<GhostApp*>(ctx)->loop_.TriggerGameOverFx();
}

void GhostApp::CbBpmChanged(void* ctx, float bpm) {
    static_cast<GhostApp*>(ctx)->ApplyBpmToSubsystems(bpm);
}

void GhostApp::CbGrooveTriggerRole(void* ctx, GrooveRole role, float vel, bool alt) {
    static_cast<GhostApp*>(ctx)->slicer_.TriggerRole(role, vel, alt);
}

} // namespace ghost
