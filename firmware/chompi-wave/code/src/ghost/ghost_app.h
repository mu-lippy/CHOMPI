#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "ghost_state.h"
#include "groove_clock.h"
#include "led_renderer.h"
#include "loop_recorder.h"
#include "sample_slicer.h"
#include "score_store.h"

namespace ghost {

// Allocate once in external 64 MB SDRAM (~23 MB total):
//   DSY_SDRAM_BSS ghost::GhostSdram g_ghost_sdram;
struct GhostSdram {
    SampleSlicerSdram slicer;
    LoopRecorderSdram loop;
};

// Bridge into chompi-wave's wavetable voice pool (0..3 player, 4..5 ghost) and codec mux.
struct SynthBridge {
    void* user_data = nullptr;

    void (*player_note_on)(void* ctx, uint8_t midi_note, float velocity)  = nullptr;
    void (*player_note_off)(void* ctx, uint8_t midi_note)                 = nullptr;
    void (*ghost_note_on)(void* ctx, uint8_t midi_note, float velocity)   = nullptr;
    void (*ghost_note_off)(void* ctx, uint8_t midi_note)                  = nullptr;

    // Optional: route CHOMPI hardware codec input mux when user switches Mic vs Aux
    void (*select_input_source)(void* ctx, InputSource src)               = nullptr;
};

class GhostApp {
public:
    // `scores` should live in DMA-accessible SRAM (DMA_BUFFER_MEM_SECTION); may be nullptr if no SD.
    void Init(float sample_rate_hz,
              uint32_t rng_seed,
              GhostSdram* sdram,
              ScoreStore* scores,
              const SynthBridge& bridge);

    // --- Audio-thread API (call inside chompi-wave AudioCallback) ---
    // 1. Advance FSM, groove clock, and fire Ghost note-on/off BEFORE rendering wavetables.
    void BeginAudioBlock(size_t block_size);

    // 2. Capture mic/aux sample, mix groove + loop + player/ghost voices into stereo out.
    void MixAudioBlock(const float* in_l,
                       const float* in_r,
                       const float* player_l,
                       const float* player_r,
                       const float* ghost_l,
                       const float* ghost_r,
                       float* out_l,
                       float* out_r,
                       size_t block_size);

    // --- Hardware control hooks (call from control scan / audio thread) ---
    void SetModeSwitch(bool jam_mode_up);
    void OnKeyDown(uint8_t key_index, float velocity = 0.9f);
    void OnKeyUp(uint8_t key_index);
    void OnPlayPress();
    void OnLoopPress();
    void OnChompiHold(bool held);

    // Encoder parameters (all normalized [0.0, 1.0] except BPM)
    void SetTimbreParams(float wavetable_scan, float filter_cutoff);
    void SetSliceDecay(float norm);       // ATTACK Page 2
    void SetGrooveDensity(float norm);    // DECAY Page 2 (turn)
    void SetGrooveSwing(float norm);      // DECAY Page 2 (alt/press-turn)
    void SetMasterGain(float norm);       // VOLUME Page 1
    void SetLoopBalance(float norm);      // VOLUME Page 2 (0 = synth heavy, 1 = loop heavy)
    void SetBpm(float bpm);               // TRANSPORT turn (ignored while Arcade is running)
    void OnTapTempo(uint32_t now_ms);     // TRANSPORT press
    bool UndoLastLoopStem();              // Optional shortcut for Jam Mode

    // --- Main-loop API (call in while(1) outside AudioCallback) ---
    // Runs slicer analysis, SDRAM loop folding, SD high-score save, and 60 Hz LED render.
    void ProcessMainLoop(float dt_sec, LedFrame& out_leds);

    UiSnapshot  GetUiSnapshot() const { return fsm_.GetUiSnapshot(); }
    ScoreStore* GetScoreStore() const { return scores_; }

private:
    static float SoftClip(float x);
    void ApplyBpmToSubsystems(float bpm);
    void ReleaseAllPlayerKeys();

    // Static trampolines for HostCallbacks / GrooveCallbacks
    static void CbGhostNoteOn(void* ctx, uint8_t midi, float vel);
    static void CbGhostNoteOff(void* ctx, uint8_t midi);
    static void CbLoopArmOverdub(void* ctx, bool armed, uint8_t phrase_bars);
    static void CbLoopCommitOverdub(void* ctx);
    static void CbLoopDiscardOverdub(void* ctx);
    static void CbLoopClearAll(void* ctx);
    static void CbLoopSetMuted(void* ctx, bool muted);
    static void CbSamplerSetRecording(void* ctx, bool active, InputSource src);
    static void CbGrooveStepTick(void* ctx, uint8_t step_16);
    static void CbTriggerDamageFx(void* ctx);
    static void CbTriggerGameOverFx(void* ctx);
    static void CbBpmChanged(void* ctx, float bpm);
    static void CbGrooveTriggerRole(void* ctx, GrooveRole role, float vel, bool alt);

    SynthBridge       bridge_{};
    ScoreStore*       scores_ = nullptr;

    GhostStateMachine fsm_{};
    SampleSlicer      slicer_{};
    GrooveClock       groove_{};
    LoopRecorder      loop_{};
    LedRenderer       leds_{};

    // Active MIDI note per physical key (0xFF = released) prevents stuck notes on scale/mode change
    uint8_t           active_key_midi_[kNumKeys]{};
    std::atomic<uint32_t> pressed_keys_mask_{0};
    std::atomic<bool>     chompi_held_{false};

    float             master_gain_   = 0.85f;
    float             loop_balance_  = 0.50f;
    float             groove_gain_   = 0.65f;
    uint32_t          last_tap_ms_   = 0;
    InputSource       active_src_    = InputSource::Mic;
};

} // namespace ghost
