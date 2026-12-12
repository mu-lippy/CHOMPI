#pragma once

#include <cstdint>
#include <cstddef>

namespace ghost {

constexpr uint8_t  kNumKeys          = 25;
constexpr uint8_t  kBaseMidiNote     = 48;  // C3 .. C5 (25-key CHOMPI range)
constexpr uint8_t  kMaxPhraseNotes   = 12;
constexpr uint8_t  kStepsPerBar      = 16;
constexpr uint8_t  kMaxPhraseSteps   = 32;  // Up to 2 bars

enum class ScaleType : uint8_t {
    MinorPentatonic = 0,
    Dorian,
    Major,
    Chromatic,
    Count
};

enum class TimbreTargetType : uint8_t {
    None = 0,
    WavetableScan,  // PITCH encoder (Page 1)
    FilterCutoff    // EFFECTS encoder (Page 1)
};

struct PhraseNote {
    uint8_t step;           // 0 .. (total_steps - 1)
    uint8_t midi_note;      // kBaseMidiNote .. (kBaseMidiNote + kNumKeys - 1)
    uint8_t duration_steps; // Gate length in 16th-note steps (1..4)
};

struct GhostPhrase {
    PhraseNote       notes[kMaxPhraseNotes];
    uint8_t          note_count;
    uint8_t          total_steps;       // 16 (1 bar) or 32 (2 bars)
    uint8_t          root_midi;         // Scale root for Ear Mode dim LED cue
    ScaleType        scale;
    TimbreTargetType timbre_type;
    float            timbre_target;     // Normalized [0.15, 0.85]
    float            timbre_tolerance;  // Default +/- 0.12
};

class PhraseGenerator {
public:
    void Init(uint32_t seed);
    void Reseed(uint32_t entropy);

    // Generates a level-scaled phrase. Call outside audio ISR or at phase boundary.
    void Generate(uint8_t level,
                  ScaleType scale,
                  uint8_t root_offset, // 0..11 semitones above kBaseMidiNote
                  GhostPhrase& out_phrase);

    // Quantizes any key index (0..24) to the nearest scale degree for Jam Mode.
    static uint8_t QuantizeKeyToMidi(uint8_t key_index,
                                     ScaleType scale,
                                     uint8_t root_offset);

private:
    uint32_t NextRand();
    uint32_t RandRange(uint32_t min_val, uint32_t max_val);
    uint8_t  PickNextDegree(uint8_t current_idx, uint8_t max_idx);

    uint32_t rng_state_ = 0xA341316Cu;
};

} // namespace ghost
