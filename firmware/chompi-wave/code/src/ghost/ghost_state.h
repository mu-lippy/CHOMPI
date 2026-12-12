#pragma once

#include <cstddef>
#include <cstdint>
#include "phrase_gen.h"
#include "judge_engine.h"

namespace ghost {

enum class GamePhase : uint8_t {
    Idle = 0,
    Feed,       // 2-bar mic/aux sampling window
    Call,       // Ghost plays phrase
    Response,   // Player echoes phrase
    Eval,       // 1-beat transition cue (lock loop or fail FX)
    Jam,        // MODE switch Up: free performance over earned loop
    GameOver
};

enum class GameMode : uint8_t {
    Arcade = 0, // Escalating BPM, 3 lives
    Endless,    // No fail state
    EarOnly     // No LED note hints from Level 1
};

enum class InputSource : uint8_t {
    Mic = 0,
    Aux
};

// Plain function pointers avoid std::function overhead/allocation in audio ISR.
struct HostCallbacks {
    void* user_data = nullptr;

    // Ghost 2-voice wavetable pool
    void (*ghost_note_on)(void* ctx, uint8_t midi_note, float velocity)    = nullptr;
    void (*ghost_note_off)(void* ctx, uint8_t midi_note)                   = nullptr;

    // Stereo SDRAM loop buffer & fail FX
    void (*loop_arm_overdub)(void* ctx, bool armed, uint8_t phrase_bars)   = nullptr;
    void (*loop_commit_overdub)(void* ctx)                                 = nullptr;
    void (*loop_discard_overdub)(void* ctx)                                = nullptr;
    void (*loop_clear_all)(void* ctx)                                      = nullptr;
    void (*loop_set_muted)(void* ctx, bool muted)                          = nullptr;

    // Sample capture & Groove trigger
    void (*sampler_set_recording)(void* ctx, bool active, InputSource src) = nullptr;
    void (*groove_step_tick)(void* ctx, uint8_t step_16)                   = nullptr;

    // Audio feedback cues (bitcrush on damage, tape-stop on game over)
    void (*trigger_damage_fx)(void* ctx)                                   = nullptr;
    void (*trigger_gameover_fx)(void* ctx)                                 = nullptr;

    // Tempo sync notification (keeps GrooveClock & LoopRecorder locked on Arcade BPM ramps)
    void (*on_bpm_changed)(void* ctx, float bpm)                           = nullptr;
};

// POD snapshot written in audio thread, read in main loop by led_renderer & SD logger.
struct UiSnapshot {
    GamePhase        phase;
    GameMode         mode;
    InputSource      input_source;
    ScaleType        scale;
    uint8_t          level;
    uint8_t          lives;
    uint8_t          beat_index;         // 0..3
    uint8_t          step_in_bar;        // 0..15
    uint8_t          active_ghost_key;   // 0..24, or 0xFF if none
    uint8_t          scale_root_key;     // 0..11
    bool             show_note_hints;
    bool             loop_muted;
    bool             timbre_in_zone;
    TimbreTargetType timbre_type;
    HitEvent         last_hit;
    uint32_t         hit_seq;            // Incremented on every judged key hit
    uint32_t         total_score;
    uint32_t         high_score_dirty;   // Incremented on GameOver to trigger SD save
};

class GhostStateMachine {
public:
    static constexpr uint8_t kStartingLives = 3;
    static constexpr uint8_t kFeedInterval  = 4; // Feed Round every 4 levels

    void Init(float sample_rate_hz, uint32_t rng_seed, const HostCallbacks& cb);

    // --- Audio-thread API (call inside chompi-wave AudioCallback) ---
    void ProcessAudioBlock(size_t block_size);

    // Hardware event hooks (call from audio-rate control polling or lock-free queue)
    void SetModeSwitch(bool jam_mode_up);
    void OnKeyDown(uint8_t key_index);
    void OnKeyUp(uint8_t key_index);
    void OnPlayPress();
    void OnLoopPress();
    void OnChompiHold(bool held);
    void OnEncoderTimbre(float wavetable_scan, float filter_cutoff);
    void SetBpm(float bpm);

    // --- Main-loop API ---
    UiSnapshot GetUiSnapshot() const;

private:
    void    EnterPhase(GamePhase next);
    void    AdvanceStep(uint8_t step_in_phase);
    void    StartNewGame();
    void    StartNextRound(bool regenerate_phrase);
    void    TriggerGhostNote(uint8_t midi_note, uint32_t duration_samples);
    void    ReleaseGhostNote();
    void    HandleShiftKey(uint8_t key_index);
    float   ComputeArcadeBpm(uint8_t level) const;
    uint8_t PhraseBars() const;

    HostCallbacks   cb_{};
    PhraseGenerator phrase_gen_{};
    JudgeEngine     judge_{};
    GhostPhrase     phrase_{};

    float       sample_rate_           = 48000.0f;
    float       bpm_                   = 100.0f;
    uint32_t    samples_per_step_      = 7200; // 16th note @ 100 BPM, 48 kHz

    GamePhase   phase_                 = GamePhase::Idle;
    GamePhase   resume_phase_          = GamePhase::Idle;
    GameMode    mode_                  = GameMode::Arcade;
    InputSource input_source_          = InputSource::Mic;
    ScaleType   scale_                 = ScaleType::MinorPentatonic;

    uint8_t     level_                 = 1;
    uint8_t     lives_                 = kStartingLives;
    uint8_t     root_offset_           = 0;
    uint32_t    total_score_           = 0;
    uint32_t    hit_seq_               = 0;
    uint32_t    high_score_seq_        = 0;

    uint32_t    phase_sample_          = 0;
    uint32_t    phase_length_samples_  = 0;
    uint8_t     last_step_triggered_   = 0xFF;

    uint8_t     active_ghost_midi_     = 0xFF;
    uint32_t    ghost_note_off_sample_ = 0;

    bool        chompi_held_           = false;
    bool        loop_muted_            = false;
    bool        replay_used_           = false;
    bool        paused_                = false;
    bool        feed_pending_          = false;
    bool        last_round_passed_     = false;

    HitEvent    last_hit_{0, HitGrade::None, 0};
};

} // namespace ghost
