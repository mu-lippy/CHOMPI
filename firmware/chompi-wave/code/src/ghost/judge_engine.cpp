#include "judge_engine.h"

namespace ghost {

namespace {

inline int32_t AbsI32(int32_t v) {
    return (v < 0) ? -v : v;
}

inline float AbsF32(float v) {
    return (v < 0.0f) ? -v : v;
}

} // namespace

void JudgeEngine::Init(float sample_rate_hz) {
    sample_rate_            = (sample_rate_hz > 0.0f) ? sample_rate_hz : 48000.0f;
    perfect_window_samples_ = static_cast<int32_t>((kPerfectMs * 0.001f * sample_rate_) + 0.5f);
    good_window_samples_    = static_cast<int32_t>((kGoodMs * 0.001f * sample_rate_) + 0.5f);
}

void JudgeEngine::BeginRound(const GhostPhrase& phrase,
                             uint32_t samples_per_step,
                             bool replay_penalty) {
    phrase_           = &phrase;
    samples_per_step_ = (samples_per_step > 0u) ? samples_per_step : 6000u;
    replay_penalty_   = replay_penalty;

    perfect_count_    = 0;
    good_count_       = 0;
    stray_count_      = 0;

    for (uint8_t i = 0; i < kMaxPhraseNotes; ++i) {
        matched_[i] = false;
    }

    const bool has_timbre = (phrase.timbre_type != TimbreTargetType::None);
    timbre_in_zone_       = !has_timbre;
    timbre_ever_matched_  = !has_timbre;
}

HitEvent JudgeEngine::RegisterNoteOn(uint8_t midi_note, int32_t response_sample_pos) {
    HitEvent ev{};
    ev.midi_note       = midi_note;
    ev.grade           = HitGrade::Miss;
    ev.timing_error_ms = 0;

    if (phrase_ == nullptr || phrase_->note_count == 0) {
        return ev;
    }

    int8_t  best_idx        = -1;
    int32_t best_err        = 0;
    int32_t best_abs_err    = good_window_samples_ + 1;

    // Diagnostic offset against nearest unmatched note (even if wrong pitch)
    int32_t nearest_any_err = 0;
    int32_t nearest_any_abs = good_window_samples_ + 1;

    for (uint8_t i = 0; i < phrase_->note_count; ++i) {
        if (matched_[i]) continue;

        const PhraseNote& target = phrase_->notes[i];
        const int32_t target_sample =
            static_cast<int32_t>(static_cast<uint32_t>(target.step) * samples_per_step_);
        const int32_t err     = response_sample_pos - target_sample;
        const int32_t abs_err = AbsI32(err);

        if (abs_err < nearest_any_abs) {
            nearest_any_abs = abs_err;
            nearest_any_err = err;
        }

        if (target.midi_note == midi_note && abs_err <= good_window_samples_) {
            if (abs_err < best_abs_err) {
                best_abs_err = abs_err;
                best_err     = err;
                best_idx     = static_cast<int8_t>(i);
            }
        }
    }

    if (best_idx >= 0) {
        matched_[best_idx] = true;
        ev.timing_error_ms = static_cast<int16_t>(
            (static_cast<float>(best_err) * 1000.0f) / sample_rate_);

        if (best_abs_err <= perfect_window_samples_) {
            ev.grade = HitGrade::Perfect;
            ++perfect_count_;
        } else {
            ev.grade = HitGrade::Good;
            ++good_count_;
        }
    } else {
        ++stray_count_;
        if (nearest_any_abs <= good_window_samples_) {
            ev.timing_error_ms = static_cast<int16_t>(
                (static_cast<float>(nearest_any_err) * 1000.0f) / sample_rate_);
        }
    }

    return ev;
}

void JudgeEngine::UpdateTimbre(float wavetable_scan, float filter_cutoff) {
    if (phrase_ == nullptr || phrase_->timbre_type == TimbreTargetType::None) {
        timbre_in_zone_      = true;
        timbre_ever_matched_ = true;
        return;
    }

    const float current = (phrase_->timbre_type == TimbreTargetType::WavetableScan)
                              ? wavetable_scan
                              : filter_cutoff;

    timbre_in_zone_ = (AbsF32(current - phrase_->timbre_target) <= phrase_->timbre_tolerance);
    if (timbre_in_zone_) {
        timbre_ever_matched_ = true;
    }
}

RoundResult JudgeEngine::Finalize() {
    RoundResult res{};

    if (phrase_ == nullptr || phrase_->note_count == 0) {
        res.timbre_matched = true;
        res.passed         = true;
        return res;
    }

    const uint8_t hit_count = static_cast<uint8_t>(perfect_count_ + good_count_);
    res.perfect_count       = perfect_count_;
    res.good_count          = good_count_;
    res.miss_count          = (phrase_->note_count > hit_count)
                                  ? static_cast<uint8_t>(phrase_->note_count - hit_count)
                                  : 0;
    res.stray_count         = stray_count_;

    const uint32_t earned_pts =
        (static_cast<uint32_t>(perfect_count_) * 100u) +
        (static_cast<uint32_t>(good_count_) * 60u);

    // Include stray hits in denominator so mashing keys cannot pass a round
    const uint32_t denom_pts =
        static_cast<uint32_t>(phrase_->note_count + stray_count_) * 100u;

    res.percent = (denom_pts > 0u)
                      ? static_cast<uint8_t>((earned_pts * 100u) / denom_pts)
                      : 0u;

    // Replay penalty halves awarded score without blocking level progression
    const uint32_t final_pts = replay_penalty_ ? (earned_pts / 2u) : earned_pts;
    res.points               = static_cast<uint16_t>(final_pts);

    res.timbre_matched = (phrase_->timbre_type == TimbreTargetType::None) || timbre_ever_matched_;
    res.passed         = (res.percent >= kPassThreshold) && res.timbre_matched;

    return res;
}

} // namespace ghost
