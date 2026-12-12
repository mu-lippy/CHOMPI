#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ghost {

constexpr uint32_t kSlicerSampleRate    = 48000;
constexpr uint32_t kMaxRecordSeconds    = 4;
constexpr uint32_t kSlicerBankSamples   = kSlicerSampleRate * kMaxRecordSeconds; // 192,000 floats (~768 KB)
constexpr uint8_t  kMaxSlices           = 8;
constexpr uint8_t  kSlicerVoices        = 2;

enum class GrooveRole : uint8_t {
    Kick = 0,
    Snare,
    Hat,
    Count
};

// Instantiate globally in main/app with:
//   DSY_SDRAM_BSS ghost::SampleSlicerSdram g_slicer_sdram;
// Total footprint: 2 * 768 KB = ~1.54 MB SDRAM (double-buffered active + staging)
struct SampleSlicerSdram {
    float banks[2][kSlicerBankSamples];
};

struct SliceInfo {
    uint32_t start;  // Sample offset in bank
    uint32_t length; // Sample count
    float    zcr;    // Zero-crossing rate (brightness proxy)
};

class SampleSlicer {
public:
    void Init(SampleSlicerSdram* sdram, float sample_rate_hz = 48000.0f);

    // --- Audio-thread API ---
    void SetRecording(bool active);
    void RecordSample(float input_mono);
    void TriggerRole(GrooveRole role, float velocity = 1.0f, bool alt_slice = false);
    void SetSliceDecay(float norm); // [0.0, 1.0] -> ATTACK encoder Page 2
    float ProcessSample();          // Returns mono mix of the 2 groove voices

    // --- Main-loop API (call periodically outside audio ISR) ---
    // Runs trim, normalize, 10 ms RMS peak detection, and ZCR role assignment.
    // Returns true if a new sample bank was analyzed and swapped live.
    bool ProcessPendingAnalysis();

    // --- Telemetry (safe for main-loop LED metering) ---
    float GetInputLevel() const { return input_level_.load(std::memory_order_relaxed); }
    bool  IsRecording()   const { return recording_; }
    bool  HasSample()     const { return has_sample_.load(std::memory_order_acquire); }

private:
    struct BankMeta {
        SliceInfo slices[kMaxSlices];
        uint8_t   slice_count;
        uint8_t   role_primary[static_cast<uint8_t>(GrooveRole::Count)];
        uint8_t   role_alt[static_cast<uint8_t>(GrooveRole::Count)];
    };

    struct Voice {
        bool       active;
        bool       synth_fallback;
        GrooveRole role;
        uint8_t    bank_idx;
        uint32_t   start;
        uint32_t   end;
        uint32_t   pos;
        float      gain;
        float      env;
        float      env_coeff;
        // Fallback drum synth state
        float      phase;
        float      freq;
        float      hpf_prev;
        uint32_t   age;
    };

    void AnalyzeBank(uint8_t bank_idx, uint32_t raw_len);
    uint8_t AllocateVoice();
    float NextNoise();

    SampleSlicerSdram* sdram_        = nullptr;
    float              sample_rate_  = 48000.0f;
    float              decay_norm_   = 0.55f;

    BankMeta           meta_[2]{};
    Voice              voices_[kSlicerVoices]{};
    uint32_t           voice_age_counter_ = 0;
    uint32_t           noise_rng_         = 0x6D2B79F5u;

    // Recording & double-buffer handoff state
    bool               recording_         = false;
    uint8_t            record_bank_       = 1;
    uint32_t           record_write_pos_  = 0;

    std::atomic<uint8_t>  active_bank_{0};
    std::atomic<bool>     has_sample_{false};
    std::atomic<bool>     analysis_pending_{false};
    std::atomic<uint8_t>  pending_bank_{1};
    std::atomic<uint32_t> pending_len_{0};
    std::atomic<float>    input_level_{0.0f};
};

} // namespace ghost
