#pragma once

#include <cstdint>
#include "phrase_gen.h"

namespace ghost {

enum class HitGrade : uint8_t {
    None = 0,
    Perfect,  // Exact pitch, |offset| <= 50 ms
    Good,     // Exact pitch, 50 ms < |offset| <= 110 ms
    Miss      // Wrong pitch, out of window, or stray note
};

struct HitEvent {
    uint8_t  midi_note;
    HitGrade grade;
    int16_t  timing_error_ms; // Negative = early, positive = late
};

struct RoundResult {
    uint16_t points;
    uint8_t  percent;          // 0..100
    uint8_t  perfect_count;
    uint8_t  good_count;
    uint8_t  miss_count;
    uint8_t  stray_count;
    bool     timbre_matched;
    bool     passed;           // percent >= 75 && timbre_matched
};

class JudgeEngine {
public:
    static constexpr float   kPerfectMs       = 50.0f;
    static constexpr float   kGoodMs          = 110.0f;
    static constexpr uint8_t kPassThreshold   = 75;

    void Init(float sample_rate_hz);

    // Resets state for a new Response attempt against `phrase`.
    void BeginRound(const GhostPhrase& phrase,
                    uint32_t samples_per_step,
                    bool replay_penalty);

    // Call during RESPONSE or within the final kGoodMs lookahead tail of CALL.
    // `response_sample_pos` may be negative during CALL lookahead.
    HitEvent RegisterNoteOn(uint8_t midi_note, int32_t response_sample_pos);

    // Feed live normalized [0.0, 1.0] knob values from PITCH and EFFECTS encoders.
    void UpdateTimbre(float wavetable_scan, float filter_cutoff);

    // Evaluates missed notes and final pass/fail at the end of RESPONSE.
    RoundResult Finalize();

    int32_t LookaheadSamples() const { return good_window_samples_; }
    bool    IsTimbreInZone()   const { return timbre_in_zone_; }

private:
    const GhostPhrase* phrase_ = nullptr;

    float    sample_rate_            = 48000.0f;
    uint32_t samples_per_step_       = 6000;
    int32_t  perfect_window_samples_ = 2400;
    int32_t  good_window_samples_    = 5280;

    bool     matched_[kMaxPhraseNotes] = {};
    uint8_t  perfect_count_          = 0;
    uint8_t  good_count_             = 0;
    uint8_t  stray_count_            = 0;
    bool     replay_penalty_         = false;

    bool     timbre_in_zone_         = true;
    bool     timbre_ever_matched_    = true;
};

} // namespace ghost
