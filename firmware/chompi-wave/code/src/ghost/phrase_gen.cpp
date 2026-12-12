#include "phrase_gen.h"

namespace ghost {

namespace {

struct ScaleDef {
    uint8_t intervals[12];
    uint8_t length;
};

constexpr ScaleDef kScales[static_cast<uint8_t>(ScaleType::Count)] = {
    {{0, 3, 5, 7, 10}, 5},                                   // MinorPentatonic
    {{0, 2, 3, 5, 7, 9, 10}, 7},                             // Dorian
    {{0, 2, 4, 5, 7, 9, 11}, 7},                             // Major
    {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}, 12}             // Chromatic
};

bool IsInScale(uint8_t semitone_from_root, ScaleType scale) {
    const uint8_t idx = static_cast<uint8_t>(scale);
    if (idx >= static_cast<uint8_t>(ScaleType::Count)) return true;
    const ScaleDef& def = kScales[idx];
    for (uint8_t i = 0; i < def.length; ++i) {
        if (def.intervals[i] == semitone_from_root) return true;
    }
    return false;
}

uint8_t ClampU8(int32_t v, uint8_t lo, uint8_t hi) {
    if (v < static_cast<int32_t>(lo)) return lo;
    if (v > static_cast<int32_t>(hi)) return hi;
    return static_cast<uint8_t>(v);
}

void InsertionSortU8(uint8_t* arr, uint8_t len) {
    for (uint8_t i = 1; i < len; ++i) {
        const uint8_t key = arr[i];
        int8_t j = static_cast<int8_t>(i) - 1;
        while (j >= 0 && arr[j] > key) {
            arr[j + 1] = arr[j];
            --j;
        }
        arr[j + 1] = key;
    }
}

} // namespace

void PhraseGenerator::Init(uint32_t seed) {
    rng_state_ = (seed != 0u) ? seed : 0xA341316Cu;
}

void PhraseGenerator::Reseed(uint32_t entropy) {
    rng_state_ ^= (entropy * 0x9E3779B9u);
    if (rng_state_ == 0u) rng_state_ = 0xA341316Cu;
}

uint32_t PhraseGenerator::NextRand() {
    // xorshift32
    uint32_t x = rng_state_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state_ = x;
    return x;
}

uint32_t PhraseGenerator::RandRange(uint32_t min_val, uint32_t max_val) {
    if (max_val <= min_val) return min_val;
    const uint32_t span = (max_val - min_val) + 1u;
    return min_val + (NextRand() % span);
}

uint8_t PhraseGenerator::PickNextDegree(uint8_t current_idx, uint8_t max_idx) {
    if (max_idx == 0) return 0;

    const uint32_t roll = NextRand() % 100u;
    int32_t delta = 0;

    if (roll < 70u) {
        // 70%: stepwise motion (+/- 1 degree)
        delta = (NextRand() & 1u) ? 1 : -1;
    } else if (roll < 95u) {
        // 25%: 3rd / 4th / 5th leap (+/- 2..4 degrees)
        const int32_t mag = static_cast<int32_t>(RandRange(2u, 4u));
        delta = (NextRand() & 1u) ? mag : -mag;
    } else {
        // 5%: wide / octave leap (+/- 5..7 degrees)
        const int32_t mag = static_cast<int32_t>(RandRange(5u, 7u));
        delta = (NextRand() & 1u) ? mag : -mag;
    }

    int32_t next = static_cast<int32_t>(current_idx) + delta;

    // Reflect off bounds to keep contour active rather than stalling on limits
    if (next < 0) {
        next = -next;
    } else if (next > static_cast<int32_t>(max_idx)) {
        next = static_cast<int32_t>(max_idx) - (next - static_cast<int32_t>(max_idx));
    }

    return ClampU8(next, 0, max_idx);
}

uint8_t PhraseGenerator::QuantizeKeyToMidi(uint8_t key_index,
                                           ScaleType scale,
                                           uint8_t root_offset) {
    if (key_index >= kNumKeys) key_index = kNumKeys - 1;
    const uint8_t raw_midi = static_cast<uint8_t>(kBaseMidiNote + key_index);
    const uint8_t root_mod = root_offset % 12u;

    const uint8_t rel = static_cast<uint8_t>((raw_midi - kBaseMidiNote + 12u - root_mod) % 12u);
    if (IsInScale(rel, scale)) return raw_midi;

    // Search outward for nearest in-scale note within keyboard range
    const uint8_t max_midi = static_cast<uint8_t>(kBaseMidiNote + kNumKeys - 1);
    for (uint8_t dist = 1; dist <= 6; ++dist) {
        if (raw_midi >= kBaseMidiNote + dist) {
            const uint8_t down = static_cast<uint8_t>(raw_midi - dist);
            const uint8_t r = static_cast<uint8_t>((down - kBaseMidiNote + 12u - root_mod) % 12u);
            if (IsInScale(r, scale)) return down;
        }
        if (raw_midi + dist <= max_midi) {
            const uint8_t up = static_cast<uint8_t>(raw_midi + dist);
            const uint8_t r = static_cast<uint8_t>((up - kBaseMidiNote + 12u - root_mod) % 12u);
            if (IsInScale(r, scale)) return up;
        }
    }

    return raw_midi;
}

void PhraseGenerator::Generate(uint8_t level,
                               ScaleType scale,
                               uint8_t root_offset,
                               GhostPhrase& out_phrase) {
    if (level < 1) level = 1;

    const uint8_t root_mod = root_offset % 12u;
    const uint8_t max_midi = static_cast<uint8_t>(kBaseMidiNote + kNumKeys - 1);

    out_phrase.scale     = scale;
    out_phrase.root_midi = static_cast<uint8_t>(kBaseMidiNote + root_mod);

    // 1. Difficulty curve: phrase length, note count, octave span, rhythmic grid
    const uint8_t total_steps = (level <= 4) ? kStepsPerBar : kMaxPhraseSteps;
    out_phrase.total_steps    = total_steps;

    // Lv1: 3 notes -> Lv8+: 10 notes (hard-capped at kMaxPhraseNotes)
    uint8_t target_notes = static_cast<uint8_t>(2u + level);
    if (target_notes > 10u) target_notes = 10u;
    if (target_notes > kMaxPhraseNotes) target_notes = kMaxPhraseNotes;

    const uint8_t octave_span = (level <= 4) ? 12u : 24u;
    uint8_t upper_midi = static_cast<uint8_t>(out_phrase.root_midi + octave_span);
    if (upper_midi > max_midi) upper_midi = max_midi;

    // 2. Build playable scale pitch pool
    uint8_t pitch_pool[kNumKeys];
    uint8_t pool_count = 0;

    // If root_mod is high on a 1-octave level, allow notes down to kBaseMidiNote
    // so the pool always spans at least ~1 octave of scale degrees.
    const uint8_t lower_midi = (upper_midi - out_phrase.root_midi < 10u)
                                   ? kBaseMidiNote
                                   : out_phrase.root_midi;

    for (uint8_t m = lower_midi; m <= upper_midi; ++m) {
        const uint8_t rel = static_cast<uint8_t>((m - kBaseMidiNote + 12u - root_mod) % 12u);
        if (IsInScale(rel, scale) && pool_count < kNumKeys) {
            pitch_pool[pool_count++] = m;
        }
    }

    if (pool_count == 0) {
        pitch_pool[0] = out_phrase.root_midi;
        pool_count    = 1;
    }

    // 3. Build rhythmic step candidates according to level grid
    // Lv1-2: 8th-note grid (step % 2 == 0)
    // Lv3-5: 8th-note grid + selected 16th upbeats (steps 3, 7, 11, 15, ...)
    // Lv6+ : full 16th-note grid
    uint8_t step_pool[kMaxPhraseSteps];
    uint8_t step_pool_count = 0;

    for (uint8_t s = 0; s < total_steps; ++s) {
        bool allowed = false;
        if (level <= 2) {
            allowed = ((s % 2u) == 0u);
        } else if (level <= 5) {
            allowed = ((s % 2u) == 0u) || ((s % 4u) == 3u);
        } else {
            allowed = true;
        }
        if (allowed) {
            step_pool[step_pool_count++] = s;
        }
    }

    if (target_notes > step_pool_count) {
        target_notes = step_pool_count;
    }

    // Reserve beat 1 (step 0) on early levels (and 75% of the time on higher levels)
    uint8_t chosen_steps[kMaxPhraseNotes];
    uint8_t chosen_count = 0;
    uint8_t shuffle_start = 0;

    const bool anchor_beat_one = (level <= 3) || ((NextRand() % 100u) < 75u);
    if (anchor_beat_one && step_pool_count > 0 && step_pool[0] == 0u) {
        chosen_steps[chosen_count++] = 0u;
        shuffle_start = 1u;
    }

    // Partial Fisher-Yates shuffle on remaining candidate steps
    for (uint8_t i = shuffle_start; i < step_pool_count && chosen_count < target_notes; ++i) {
        const uint8_t j = static_cast<uint8_t>(RandRange(i, step_pool_count - 1u));
        const uint8_t tmp = step_pool[i];
        step_pool[i] = step_pool[j];
        step_pool[j] = tmp;
        chosen_steps[chosen_count++] = step_pool[i];
    }

    InsertionSortU8(chosen_steps, chosen_count);

    // 4. Assign Markov pitches and non-overlapping gate durations
    // Start near root (degree 0..2) for melodic stability
    uint8_t max_start = (pool_count > 3) ? 2u : static_cast<uint8_t>(pool_count - 1u);
    uint8_t degree_idx = static_cast<uint8_t>(RandRange(0u, max_start));

    out_phrase.note_count = chosen_count;

    for (uint8_t i = 0; i < chosen_count; ++i) {
        if (i > 0) {
            degree_idx = PickNextDegree(degree_idx, static_cast<uint8_t>(pool_count - 1u));
        }

        const uint8_t step = chosen_steps[i];
        const uint8_t next_step = (i + 1u < chosen_count) ? chosen_steps[i + 1u] : total_steps;
        const uint8_t gap = static_cast<uint8_t>(next_step - step);

        uint8_t max_dur = (gap > 4u) ? 4u : gap;
        if (max_dur < 1u) max_dur = 1u;

        // Longer, more legato notes on lower levels; tighter staccato on higher levels
        uint8_t dur = max_dur;
        if (level >= 4 && max_dur > 1u) {
            dur = static_cast<uint8_t>(RandRange(1u, max_dur));
        }

        out_phrase.notes[i].step           = step;
        out_phrase.notes[i].midi_note      = pitch_pool[degree_idx];
        out_phrase.notes[i].duration_steps = dur;
    }

    // 5. Timbre Boss parameters (Level 7+)
    if (level >= 7) {
        out_phrase.timbre_type = (NextRand() & 1u)
                                     ? TimbreTargetType::WavetableScan
                                     : TimbreTargetType::FilterCutoff;
        // Uniform in [0.15, 0.85]
        out_phrase.timbre_target    = 0.15f + (static_cast<float>(RandRange(0u, 700u)) * 0.001f);
        out_phrase.timbre_tolerance = 0.12f;
    } else {
        out_phrase.timbre_type      = TimbreTargetType::None;
        out_phrase.timbre_target    = 0.5f;
        out_phrase.timbre_tolerance = 1.0f;
    }
}

} // namespace ghost
