#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ghost {

constexpr uint32_t kLoopSampleRate = 48000;
constexpr uint32_t kMaxLoopSeconds = 8; // Covers 2 bars at 70 BPM (6.86 s)
constexpr uint32_t kMaxLoopFrames  = kLoopSampleRate * kMaxLoopSeconds; // 384,000 stereo frames
constexpr uint8_t  kMaxUndoStems   = 4;
constexpr uint8_t  kLoopPoolSlots  = 5; // 4 undo stems + 1 staging slot

// Instantiate globally in main/app with:
//   DSY_SDRAM_BSS ghost::LoopRecorderSdram g_loop_sdram;
// Total footprint: 7 stereo buffers * 3.072 MB = ~21.5 MB of 64 MB Daisy Seed SDRAM
// (2 double-buffered base mix buffers + 4 undo stems + 1 lock-free staging slot).
struct LoopRecorderSdram {
    float base[2][2][kMaxLoopFrames];
    float pool[kLoopPoolSlots][2][kMaxLoopFrames];
};

class LoopRecorder {
public:
    void Init(LoopRecorderSdram* sdram, float sample_rate_hz = 48000.0f);

    // --- Audio-thread API ---
    void SetTempoBpm(float bpm);
    void SetMuted(bool muted);
    void SetMixGain(float gain); // [0.0, 1.0] -> VOLUME encoder Page 2

    // Lock loop playback phase to GhostStateMachine bar start (call on Call/Response/Jam entry)
    void SyncBarPhase(uint8_t bar_index = 0);

    // Wire directly to GhostStateMachine HostCallbacks
    void SetOverdubArmed(bool armed, uint8_t phrase_bars = 1);
    void CommitOverdub();
    void DiscardOverdub();
    void ClearAll();
    bool UndoLastStem(); // Drops newest committed stem (O(1))

    // Audio cues for fail / game over
    void TriggerDamageFx();
    void TriggerGameOverFx();
    void ResetFx();

    // Call once per block before per-sample ProcessSample() to reclaim completed folds
    void BeginBlock();

    // Feed live player synth stereo sample; outputs stereo loop playback + active FX
    void ProcessSample(float player_l, float player_r, float& out_l, float& out_r);

    // --- Main-loop API (call periodically outside audio ISR) ---
    // Folds evicted oldest stem into double-buffered base mix when >4 layers stack.
    bool ProcessPendingMaintenance();

    // --- Telemetry ---
    uint8_t GetUndoDepth() const { return undo_count_; }
    bool    IsMuted()      const { return muted_; }
    bool    IsTapeStopped() const { return gameover_active_ && tape_speed_ <= 0.001f; }

private:
    static constexpr uint8_t kInvalidSlot = 0xFF;

    struct SlotMeta {
        uint32_t length_frames;
        uint8_t  bars; // 1 or 2
    };

    void ReadStereoInterpolated(const float buf[2][kMaxLoopFrames],
                                uint32_t len,
                                double norm_pos,
                                float& out_l,
                                float& out_r) const;
    static float SoftClip(float x);

    LoopRecorderSdram* sdram_           = nullptr;
    float              sample_rate_     = 48000.0f;
    double             samples_per_bar_ = 115200.0; // 100 BPM @ 48 kHz
    double             loop_phase_bars_ = 0.0;      // [0.0, 2.0)

    float              mix_gain_        = 0.85f;
    bool               muted_           = false;

    // Stem management (audio thread owned)
    SlotMeta           slot_meta_[kLoopPoolSlots]{};
    uint8_t            undo_slots_[kMaxUndoStems]{};
    uint8_t            undo_count_      = 0;
    uint8_t            staging_slot_    = 0;

    bool               overdub_armed_       = false;
    uint8_t            staging_bars_        = 1;
    uint32_t           staging_write_pos_   = 0;
    uint32_t           staging_target_len_  = 0;

    // Double-buffered base mix handoff (audio thread <-> main loop)
    std::atomic<uint8_t>  active_base_{0};
    std::atomic<bool>     base_active_{false};
    std::atomic<uint32_t> clear_epoch_{0};

    std::atomic<bool>     fold_pending_{false};
    std::atomic<bool>     fold_done_{false};
    std::atomic<uint8_t>  fold_slot_{kInvalidSlot};
    std::atomic<uint32_t> fold_len_{0};
    std::atomic<uint8_t>  fold_bars_{1};
    std::atomic<bool>     fold_reset_base_{true};
    std::atomic<uint32_t> fold_epoch_{0};

    // Damage FX (bitcrush + pitch dip + low-level glitch cue)
    bool               damage_active_    = false;
    uint32_t           damage_pos_       = 0;
    uint32_t           damage_len_       = 15360; // 320 ms
    uint32_t           crush_counter_    = 0;
    float              crush_hold_l_     = 0.0f;
    float              crush_hold_r_     = 0.0f;
    float              cue_phase_        = 0.0f;

    // Game Over FX (tape stop)
    bool               gameover_active_  = false;
    uint32_t           gameover_pos_     = 0;
    uint32_t           gameover_len_     = 64800; // 1.35 s
    float              tape_speed_       = 1.0f;
    float              lpf_l_            = 0.0f;
    float              lpf_r_            = 0.0f;
};

} // namespace ghost
