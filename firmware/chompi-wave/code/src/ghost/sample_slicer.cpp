#include "sample_slicer.h"

#include <cmath>

namespace ghost {

namespace {

constexpr float    kTwoPi              = 6.28318530718f;
constexpr float    kTrimThreshold      = 0.01f;    // -40 dBFS
constexpr float    kNormTargetPeak     = 0.89125f; // -1 dBFS
constexpr uint32_t kRmsFrameSamples    = 480;      // 10 ms @ 48 kHz
constexpr uint32_t kMaxRmsFrames       = kSlicerBankSamples / kRmsFrameSamples; // 400
constexpr uint32_t kMinPeakGapFrames   = 12;       // 120 ms minimum peak spacing
constexpr uint32_t kMinValidRecordLen  = 2400;     // 50 ms minimum usable sample
constexpr uint32_t kZcrEvalMaxSamples  = 4800;     // 100 ms transient brightness window
constexpr uint32_t kFadeInSamples      = 96;       // 2 ms de-click attack

inline float ClampF(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void SortU32Ascending(uint32_t* arr, uint8_t len) {
    for (uint8_t i = 1; i < len; ++i) {
        const uint32_t key = arr[i];
        int8_t j = static_cast<int8_t>(i) - 1;
        while (j >= 0 && arr[j] > key) {
            arr[j + 1] = arr[j];
            --j;
        }
        arr[j + 1] = key;
    }
}

} // namespace

void SampleSlicer::Init(SampleSlicerSdram* sdram, float sample_rate_hz) {
    sdram_       = sdram;
    sample_rate_ = (sample_rate_hz > 0.0f) ? sample_rate_hz : 48000.0f;
    decay_norm_  = 0.55f;
    recording_   = false;
    record_bank_ = 1;
    record_write_pos_ = 0;

    active_bank_.store(0, std::memory_order_relaxed);
    has_sample_.store(false, std::memory_order_relaxed);
    analysis_pending_.store(false, std::memory_order_relaxed);
    input_level_.store(0.0f, std::memory_order_relaxed);

    for (uint8_t v = 0; v < kSlicerVoices; ++v) {
        voices_[v] = Voice{};
    }
}

void SampleSlicer::SetSliceDecay(float norm) {
    decay_norm_ = ClampF(norm, 0.0f, 1.0f);
}

void SampleSlicer::SetRecording(bool active) {
    if (sdram_ == nullptr) return;

    if (active && !recording_) {
        // Skip starting a new capture if the inactive bank is still being analyzed
        if (analysis_pending_.load(std::memory_order_acquire)) {
            return;
        }
        const uint8_t live = active_bank_.load(std::memory_order_acquire);
        record_bank_      = static_cast<uint8_t>(1u - live);
        record_write_pos_ = 0;

        // Silence any voice still reading from the bank about to be overwritten
        for (uint8_t v = 0; v < kSlicerVoices; ++v) {
            if (voices_[v].active && !voices_[v].synth_fallback &&
                voices_[v].bank_idx == record_bank_) {
                voices_[v].active = false;
            }
        }
        recording_ = true;
    } else if (!active && recording_) {
        recording_ = false;
        if (record_write_pos_ >= kMinValidRecordLen) {
            pending_bank_.store(record_bank_, std::memory_order_relaxed);
            pending_len_.store(record_write_pos_, std::memory_order_relaxed);
            analysis_pending_.store(true, std::memory_order_release);
        }
    }
}

void SampleSlicer::RecordSample(float input_mono) {
    // Track input meter continuously for Feed Round LED feedback
    const float abs_in = std::fabs(input_mono);
    const float prev   = input_level_.load(std::memory_order_relaxed);
    const float coeff  = (abs_in > prev) ? 0.15f : 0.0005f;
    input_level_.store(prev + coeff * (abs_in - prev), std::memory_order_relaxed);

    if (!recording_ || sdram_ == nullptr) return;

    if (record_write_pos_ < kSlicerBankSamples) {
        sdram_->banks[record_bank_][record_write_pos_++] = input_mono;
        if (record_write_pos_ >= kSlicerBankSamples) {
            // Auto-commit when 4-second buffer fills
            SetRecording(false);
        }
    }
}

uint8_t SampleSlicer::AllocateVoice() {
    for (uint8_t i = 0; i < kSlicerVoices; ++i) {
        if (!voices_[i].active) return i;
    }
    // Steal oldest voice
    uint8_t oldest = 0;
    for (uint8_t i = 1; i < kSlicerVoices; ++i) {
        if (voices_[i].age < voices_[oldest].age) {
            oldest = i;
        }
    }
    return oldest;
}

void SampleSlicer::TriggerRole(GrooveRole role, float velocity, bool alt_slice) {
    const uint8_t role_idx = static_cast<uint8_t>(role);
    if (role_idx >= static_cast<uint8_t>(GrooveRole::Count)) return;

    const uint8_t v_idx = AllocateVoice();
    Voice& v = voices_[v_idx];

    v.active   = true;
    v.role     = role;
    v.gain     = ClampF(velocity, 0.0f, 1.0f);
    v.env      = 1.0f;
    v.age      = ++voice_age_counter_;
    v.phase    = 0.0f;
    v.hpf_prev = 0.0f;

    if (has_sample_.load(std::memory_order_acquire) && sdram_ != nullptr) {
        const uint8_t bank = active_bank_.load(std::memory_order_acquire);
        const BankMeta& m  = meta_[bank];
        if (m.slice_count > 0) {
            const uint8_t s_idx = alt_slice ? m.role_alt[role_idx] : m.role_primary[role_idx];
            const SliceInfo& sl = m.slices[(s_idx < m.slice_count) ? s_idx : 0];

            v.synth_fallback = false;
            v.bank_idx       = bank;
            v.start          = sl.start;
            v.end            = sl.start + sl.length;
            v.pos            = sl.start;

            // Map decay_norm_ [0..1] to 45 ms .. 480 ms (scaled shorter for hats)
            float decay_sec = 0.045f + (decay_norm_ * decay_norm_) * 0.435f;
            if (role == GrooveRole::Hat) decay_sec *= 0.45f;
            v.env_coeff = std::exp(-4.6f / (decay_sec * sample_rate_));
            return;
        }
    }

    // Synthesized percussive fallback before any sample is recorded
    v.synth_fallback = true;
    v.pos            = 0;
    if (role == GrooveRole::Kick) {
        v.freq      = 145.0f;
        v.env_coeff = std::exp(-5.0f / (0.14f * sample_rate_));
    } else if (role == GrooveRole::Snare) {
        v.freq      = 190.0f;
        v.env_coeff = std::exp(-5.0f / (0.11f * sample_rate_));
    } else {
        v.freq      = 0.0f;
        v.env_coeff = std::exp(-5.0f / (0.038f * sample_rate_));
    }
}

float SampleSlicer::NextNoise() {
    uint32_t x = noise_rng_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    noise_rng_ = x;
    return (static_cast<float>(x) * (2.0f / 4294967295.0f)) - 1.0f;
}

float SampleSlicer::ProcessSample() {
    float out = 0.0f;

    for (uint8_t i = 0; i < kSlicerVoices; ++i) {
        Voice& v = voices_[i];
        if (!v.active) continue;

        float s = 0.0f;

        if (!v.synth_fallback) {
            if (v.pos >= v.end || v.env < 0.001f) {
                v.active = false;
                continue;
            }
            const float raw = sdram_->banks[v.bank_idx][v.pos];
            const uint32_t elapsed = v.pos - v.start;
            const float fade_in = (elapsed < kFadeInSamples)
                                      ? (static_cast<float>(elapsed) / static_cast<float>(kFadeInSamples))
                                      : 1.0f;
            s = raw * fade_in * v.env * v.gain;
            ++v.pos;
            v.env *= v.env_coeff;
        } else {
            if (v.env < 0.001f) {
                v.active = false;
                continue;
            }
            if (v.role == GrooveRole::Kick) {
                // Exponential pitch drop 145 Hz -> 44 Hz
                v.freq = 44.0f + (v.freq - 44.0f) * 0.9985f;
                v.phase += (kTwoPi * v.freq) / sample_rate_;
                if (v.phase >= kTwoPi) v.phase -= kTwoPi;
                s = std::sin(v.phase) * v.env * v.gain * 0.85f;
            } else if (v.role == GrooveRole::Snare) {
                v.phase += (kTwoPi * v.freq) / sample_rate_;
                if (v.phase >= kTwoPi) v.phase -= kTwoPi;
                const float n  = NextNoise();
                const float hp = n - v.hpf_prev * 0.65f;
                v.hpf_prev     = n;
                const float body = std::sin(v.phase) * (v.env * v.env);
                s = (body * 0.45f + hp * 0.35f) * v.env * v.gain;
            } else {
                const float n  = NextNoise();
                const float hp = n - v.hpf_prev * 0.92f;
                v.hpf_prev     = n;
                s = hp * 0.25f * v.env * v.gain;
            }
            v.env *= v.env_coeff;
        }

        out += s;
    }

    return out;
}

bool SampleSlicer::ProcessPendingAnalysis() {
    if (!analysis_pending_.load(std::memory_order_acquire) || sdram_ == nullptr) {
        return false;
    }

    const uint8_t  bank = pending_bank_.load(std::memory_order_relaxed);
    const uint32_t len  = pending_len_.load(std::memory_order_relaxed);

    AnalyzeBank(bank, len);

    // Publish newly analyzed bank atomically to audio thread
    active_bank_.store(bank, std::memory_order_release);
    has_sample_.store(true, std::memory_order_release);
    analysis_pending_.store(false, std::memory_order_release);
    return true;
}

void SampleSlicer::AnalyzeBank(uint8_t bank_idx, uint32_t raw_len) {
    float* buf = sdram_->banks[bank_idx];
    if (raw_len > kSlicerBankSamples) raw_len = kSlicerBankSamples;

    // 1. Trim leading silence below -40 dBFS and measure peak
    uint32_t trim_start = 0;
    while (trim_start < raw_len && std::fabs(buf[trim_start]) < kTrimThreshold) {
        ++trim_start;
    }
    if (trim_start + kMinValidRecordLen > raw_len) {
        trim_start = 0; // Very quiet recording: keep full take
    }

    float peak = 0.0f;
    for (uint32_t i = trim_start; i < raw_len; ++i) {
        const float a = std::fabs(buf[i]);
        if (a > peak) peak = a;
    }

    // 2. Peak-normalize to -1 dBFS
    if (peak > 1e-5f) {
        const float scale = kNormTargetPeak / peak;
        for (uint32_t i = trim_start; i < raw_len; ++i) {
            buf[i] *= scale;
        }
    }

    const uint32_t trim_len   = raw_len - trim_start;
    const uint32_t num_frames = trim_len / kRmsFrameSamples;

    // 3. Compute 10 ms RMS energy envelope
    float rms[kMaxRmsFrames];
    uint32_t frame_count = (num_frames > kMaxRmsFrames) ? kMaxRmsFrames : num_frames;
    float rms_sum = 0.0f;

    for (uint32_t f = 0; f < frame_count; ++f) {
        const uint32_t base = trim_start + f * kRmsFrameSamples;
        float acc = 0.0f;
        for (uint32_t k = 0; k < kRmsFrameSamples; ++k) {
            const float x = buf[base + k];
            acc += x * x;
        }
        rms[f] = std::sqrt(acc / static_cast<float>(kRmsFrameSamples));
        rms_sum += rms[f];
    }

    const float mean_rms  = (frame_count > 0) ? (rms_sum / static_cast<float>(frame_count)) : 0.0f;
    const float peak_gate = (mean_rms * 1.30f > 0.06f) ? (mean_rms * 1.30f) : 0.06f;

    // 4. Greedy local-maxima peak selection with 120 ms minimum spacing
    uint32_t peak_frames[kMaxSlices];
    uint8_t  peak_count = 0;

    bool used[kMaxRmsFrames] = {};

    while (peak_count < kMaxSlices && frame_count >= 3) {
        int32_t best_f   = -1;
        float   best_val = peak_gate;

        for (uint32_t f = 0; f < frame_count; ++f) {
            if (used[f]) continue;
            const float left  = (f > 0) ? rms[f - 1] : 0.0f;
            const float right = (f + 1 < frame_count) ? rms[f + 1] : 0.0f;
            if (rms[f] >= left && rms[f] >= right && rms[f] > best_val) {
                best_val = rms[f];
                best_f   = static_cast<int32_t>(f);
            }
        }

        if (best_f < 0) break;

        // Back up 1 frame if prior frame is rising so transient attack stays intact
        uint32_t onset_f = static_cast<uint32_t>(best_f);
        if (onset_f > 0 && rms[onset_f - 1] > rms[onset_f] * 0.25f) {
            --onset_f;
        }
        peak_frames[peak_count++] = onset_f;

        // Suppress frames within +/- kMinPeakGapFrames
        const uint32_t lo = (best_f > static_cast<int32_t>(kMinPeakGapFrames))
                                ? static_cast<uint32_t>(best_f - kMinPeakGapFrames)
                                : 0;
        const uint32_t hi = (static_cast<uint32_t>(best_f) + kMinPeakGapFrames < frame_count)
                                ? (static_cast<uint32_t>(best_f) + kMinPeakGapFrames)
                                : (frame_count - 1);
        for (uint32_t m = lo; m <= hi; ++m) {
            used[m] = true;
        }
    }

    BankMeta& m = meta_[bank_idx];
    m.slice_count = 0;

    if (peak_count >= 2) {
        SortU32Ascending(peak_frames, peak_count);
        for (uint8_t i = 0; i < peak_count; ++i) {
            const uint32_t start = trim_start + peak_frames[i] * kRmsFrameSamples;
            const uint32_t end   = (i + 1 < peak_count)
                                       ? (trim_start + peak_frames[i + 1] * kRmsFrameSamples)
                                       : raw_len;
            if (end > start) {
                m.slices[m.slice_count].start  = start;
                m.slices[m.slice_count].length = end - start;
                m.slices[m.slice_count].zcr    = 0.0f;
                ++m.slice_count;
            }
        }
    } else {
        // Fallback for drones/pads: divide into up to 8 equal slices (min 50 ms each)
        uint8_t eq_count = kMaxSlices;
        while (eq_count > 1 && (trim_len / eq_count) < kMinValidRecordLen) {
            --eq_count;
        }
        const uint32_t step = trim_len / eq_count;
        for (uint8_t i = 0; i < eq_count; ++i) {
            m.slices[i].start  = trim_start + i * step;
            m.slices[i].length = (i + 1 == eq_count) ? (raw_len - m.slices[i].start) : step;
            m.slices[i].zcr    = 0.0f;
        }
        m.slice_count = eq_count;
    }

    // 5. Compute Zero-Crossing Rate (ZCR) per slice over first 100 ms
    uint8_t order[kMaxSlices];
    for (uint8_t i = 0; i < m.slice_count; ++i) {
        order[i] = i;
        const uint32_t eval_len = (m.slices[i].length < kZcrEvalMaxSamples)
                                      ? m.slices[i].length
                                      : kZcrEvalMaxSamples;
        if (eval_len <= 1) {
            m.slices[i].zcr = 0.0f;
            continue;
        }

        uint32_t crossings = 0;
        const uint32_t s0  = m.slices[i].start;
        bool prev_pos      = (buf[s0] >= 0.0f);
        for (uint32_t k = 1; k < eval_len; ++k) {
            const bool cur_pos = (buf[s0 + k] >= 0.0f);
            if (cur_pos != prev_pos) {
                ++crossings;
                prev_pos = cur_pos;
            }
        }
        m.slices[i].zcr = static_cast<float>(crossings) / static_cast<float>(eval_len - 1);
    }

    // 6. Insertion-sort slice indices by ascending ZCR (darkest -> brightest)
    for (uint8_t i = 1; i < m.slice_count; ++i) {
        const uint8_t key_idx = order[i];
        const float   key_zcr = m.slices[key_idx].zcr;
        int8_t j = static_cast<int8_t>(i) - 1;
        while (j >= 0 && m.slices[order[j]].zcr > key_zcr) {
            order[j + 1] = order[j];
            --j;
        }
        order[j + 1] = key_idx;
    }

    // 7. Map ZCR ranks to Kick (low), Snare (mid), Hat (high) + alternates
    const uint8_t n    = m.slice_count;
    const uint8_t low  = 0;
    const uint8_t mid  = n / 2;
    const uint8_t high = (n > 0) ? static_cast<uint8_t>(n - 1) : 0;

    m.role_primary[static_cast<uint8_t>(GrooveRole::Kick)]  = order[low];
    m.role_primary[static_cast<uint8_t>(GrooveRole::Snare)] = order[mid];
    m.role_primary[static_cast<uint8_t>(GrooveRole::Hat)]   = order[high];

    m.role_alt[static_cast<uint8_t>(GrooveRole::Kick)]  = order[(low + 1 < n) ? (low + 1) : low];
    m.role_alt[static_cast<uint8_t>(GrooveRole::Snare)] = order[(mid > 0) ? (mid - 1) : mid];
    m.role_alt[static_cast<uint8_t>(GrooveRole::Hat)]   = order[(high > 0) ? (high - 1) : high];
}

} // namespace ghost
