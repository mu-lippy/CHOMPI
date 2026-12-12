#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "ghost_app.h"

namespace {

constexpr uint32_t kSampleRate = 48000;
constexpr size_t   kBlockSize  = 48;    // 1 ms blocks (matches Daisy default)
constexpr float    kTwoPi      = 6.28318530718f;

inline float ClampF(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// -----------------------------------------------------------------------------
// Lightweight 6-voice wavetable synth (0..3 player, 4..5 ghost)
// -----------------------------------------------------------------------------
class SimpleWavetableSynth {
public:
    static constexpr uint8_t  kPlayerVoices = 4;
    static constexpr uint8_t  kGhostVoices  = 2;
    static constexpr uint8_t  kTotalVoices  = kPlayerVoices + kGhostVoices;
    static constexpr uint32_t kTableSize    = 256;
    static constexpr uint8_t  kNumFrames    = 4;

    void Init(float sample_rate) {
        sr_ = sample_rate;
        for (uint32_t i = 0; i < kTableSize; ++i) {
            const float ph = (kTwoPi * static_cast<float>(i)) / static_cast<float>(kTableSize);
            // Frame 0: warm sine + 2nd harmonic
            tables_[0][i] = 0.80f * std::sin(ph) + 0.20f * std::sin(2.0f * ph);
            // Frame 1: soft triangle/odd harmonics
            tables_[1][i] = 0.72f * std::sin(ph) - 0.18f * std::sin(3.0f * ph) + 0.08f * std::sin(5.0f * ph);
            // Frame 2: band-limited saw-ish (6 harmonics)
            float saw = 0.0f;
            for (int h = 1; h <= 6; ++h) {
                saw += std::sin(static_cast<float>(h) * ph) / static_cast<float>(h);
            }
            tables_[2][i] = saw * 0.55f;
            // Frame 3: hollow/bell harmonic mix (distinct Ghost lead timbre)
            tables_[3][i] = 0.55f * std::sin(ph) + 0.25f * std::sin(2.0f * ph) +
                            0.18f * std::sin(4.0f * ph) + 0.12f * std::sin(7.0f * ph);
        }
        for (uint8_t v = 0; v < kTotalVoices; ++v) {
            voices_[v] = Voice{};
        }
    }

    void NoteOn(bool is_ghost, uint8_t midi, float velocity) {
        const uint8_t start = is_ghost ? kPlayerVoices : 0;
        const uint8_t count = is_ghost ? kGhostVoices : kPlayerVoices;

        uint8_t chosen = start;
        uint32_t oldest_age = 0xFFFFFFFFu;
        bool found_free = false;

        for (uint8_t i = start; i < start + count; ++i) {
            if (!voices_[i].active) {
                chosen = i;
                found_free = true;
                break;
            }
            if (voices_[i].age < oldest_age) {
                oldest_age = voices_[i].age;
                chosen = i;
            }
        }
        (void)found_free;

        Voice& v  = voices_[chosen];
        v.active  = true;
        v.gate    = true;
        v.midi    = midi;
        v.vel     = ClampF(velocity, 0.0f, 1.0f);
        v.phase   = 0.0f;
        v.env     = 0.0f;
        v.lpf     = 0.0f;
        v.age     = ++age_counter_;
        v.wt_pos  = is_ghost ? 2.85f : 1.55f;
        v.pan     = is_ghost ? -0.25f : 0.20f;

        const float detune = is_ghost ? 1.003f : 1.0f;
        const float freq   = 440.0f * std::pow(2.0f, (static_cast<float>(midi) - 69.0f) / 12.0f) * detune;
        v.phase_inc        = (freq * static_cast<float>(kTableSize)) / sr_;
    }

    void NoteOff(bool is_ghost, uint8_t midi) {
        const uint8_t start = is_ghost ? kPlayerVoices : 0;
        const uint8_t count = is_ghost ? kGhostVoices : kPlayerVoices;
        for (uint8_t i = start; i < start + count; ++i) {
            if (voices_[i].active && voices_[i].midi == midi) {
                voices_[i].gate = false;
            }
        }
    }

    void RenderBlock(float* player_l, float* player_r,
                     float* ghost_l,  float* ghost_r,
                     size_t block_size) {
        for (size_t i = 0; i < block_size; ++i) {
            float pl = 0.0f, pr = 0.0f, gl = 0.0f, gr = 0.0f;

            for (uint8_t idx = 0; idx < kTotalVoices; ++idx) {
                Voice& v = voices_[idx];
                if (!v.active) continue;

                // Simple AR envelope
                if (v.gate) {
                    v.env += (1.0f - v.env) * 0.015f; // ~2 ms attack
                } else {
                    v.env *= 0.99915f; // ~160 ms release
                    if (v.env < 0.0005f) {
                        v.active = false;
                        continue;
                    }
                }

                const float raw = SampleWavetable(v.phase, v.wt_pos);
                v.phase += v.phase_inc;
                if (v.phase >= static_cast<float>(kTableSize)) {
                    v.phase -= static_cast<float>(kTableSize);
                }

                // Envelope-modulated 1-pole low-pass
                const bool is_ghost = (idx >= kPlayerVoices);
                const float cutoff  = is_ghost ? (0.18f + 0.35f * v.env) : (0.12f + 0.28f * v.env);
                v.lpf += cutoff * (raw - v.lpf);

                const float sig = v.lpf * v.env * v.vel * (is_ghost ? 0.36f : 0.32f);
                const float g_l = 0.707f * (1.0f - v.pan * 0.5f);
                const float g_r = 0.707f * (1.0f + v.pan * 0.5f);

                if (is_ghost) {
                    gl += sig * g_l;
                    gr += sig * g_r;
                } else {
                    pl += sig * g_l;
                    pr += sig * g_r;
                }
            }

            player_l[i] = pl;
            player_r[i] = pr;
            ghost_l[i]  = gl;
            ghost_r[i]  = gr;
        }
    }

private:
    struct Voice {
        bool     active    = false;
        bool     gate      = false;
        uint8_t  midi      = 0;
        float    vel       = 0.0f;
        float    phase     = 0.0f;
        float    phase_inc = 0.0f;
        float    env       = 0.0f;
        float    lpf       = 0.0f;
        float    wt_pos    = 0.0f;
        float    pan       = 0.0f;
        uint32_t age       = 0;
    };

    float SampleWavetable(float phase, float wt_pos) const {
        const uint8_t  f0   = static_cast<uint8_t>(ClampF(wt_pos, 0.0f, static_cast<float>(kNumFrames - 1)));
        const uint8_t  f1   = (f0 + 1u < kNumFrames) ? static_cast<uint8_t>(f0 + 1u) : f0;
        const float    fmix = wt_pos - static_cast<float>(f0);

        const uint32_t i0   = static_cast<uint32_t>(phase) % kTableSize;
        const uint32_t i1   = (i0 + 1u) % kTableSize;
        const float    frac = phase - std::floor(phase);

        const float s0 = tables_[f0][i0] + frac * (tables_[f0][i1] - tables_[f0][i0]);
        const float s1 = tables_[f1][i0] + frac * (tables_[f1][i1] - tables_[f1][i0]);
        return s0 + fmix * (s1 - s0);
    }

    float    sr_          = 48000.0f;
    uint32_t age_counter_ = 0;
    float    tables_[kNumFrames][kTableSize]{};
    Voice    voices_[kTotalVoices]{};
};

// -----------------------------------------------------------------------------
// Minimal 16-bit Stereo PCM WAV Writer
// -----------------------------------------------------------------------------
bool WriteWav16Stereo(const char* path,
                      const std::vector<int16_t>& interleaved_pcm,
                      uint32_t sample_rate) {
    FILE* fp = std::fopen(path, "wb");
    if (!fp) return false;

    const uint16_t num_channels    = 2;
    const uint16_t bits_per_sample = 16;
    const uint32_t byte_rate       = sample_rate * num_channels * (bits_per_sample / 8u);
    const uint16_t block_align     = num_channels * (bits_per_sample / 8u);
    const uint32_t data_bytes      = static_cast<uint32_t>(interleaved_pcm.size() * sizeof(int16_t));
    const uint32_t riff_size       = 36u + data_bytes;

    auto write_u16 = [&](uint16_t v) {
        uint8_t b[2] = {static_cast<uint8_t>(v & 0xFFu), static_cast<uint8_t>((v >> 8) & 0xFFu)};
        std::fwrite(b, 1, 2, fp);
    };
    auto write_u32 = [&](uint32_t v) {
        uint8_t b[4] = {
            static_cast<uint8_t>(v & 0xFFu),
            static_cast<uint8_t>((v >> 8) & 0xFFu),
            static_cast<uint8_t>((v >> 16) & 0xFFu),
            static_cast<uint8_t>((v >> 24) & 0xFFu)
        };
        std::fwrite(b, 1, 4, fp);
    };

    std::fwrite("RIFF", 1, 4, fp);
    write_u32(riff_size);
    std::fwrite("WAVE", 1, 4, fp);

    std::fwrite("fmt ", 1, 4, fp);
    write_u32(16u);
    write_u16(1u); // PCM
    write_u16(num_channels);
    write_u32(sample_rate);
    write_u32(byte_rate);
    write_u16(block_align);
    write_u16(bits_per_sample);

    std::fwrite("data", 1, 4, fp);
    write_u32(data_bytes);
    if (!interleaved_pcm.empty()) {
        std::fwrite(interleaved_pcm.data(), sizeof(int16_t), interleaved_pcm.size(), fp);
    }

    std::fclose(fp);
    return true;
}

// Synthetic mic input for Feed Round: 4 spaced percussive bursts spanning low/mid/high ZCR
float GenerateFeedSourceSample(uint32_t local_sample, uint32_t& noise_state) {
    noise_state ^= noise_state << 13;
    noise_state ^= noise_state >> 17;
    noise_state ^= noise_state << 5;
    const float noise = (static_cast<float>(noise_state) * (2.0f / 4294967295.0f)) - 1.0f;

    float x = 0.0f;
    // Burst 1 @ 0.10 s: Low thump (95 Hz -> 48 Hz) -> Kick
    if (local_sample >= 4800 && local_sample < 14400) {
        const float t   = static_cast<float>(local_sample - 4800) / static_cast<float>(kSampleRate);
        const float env = std::exp(-t * 18.0f);
        const float f   = 48.0f + 47.0f * std::exp(-t * 30.0f);
        x += std::sin(kTwoPi * f * t) * env * 0.90f;
    }
    // Burst 2 @ 0.45 s: Woody mid knock (680 Hz + bit of noise) -> Snare
    if (local_sample >= 21600 && local_sample < 31200) {
        const float t   = static_cast<float>(local_sample - 21600) / static_cast<float>(kSampleRate);
        const float env = std::exp(-t * 24.0f);
        x += (0.70f * std::sin(kTwoPi * 680.0f * t) + 0.30f * noise) * env * 0.85f;
    }
    // Burst 3 @ 0.80 s: Bright metallic tick (5200 Hz + crisp noise) -> Hat
    if (local_sample >= 38400 && local_sample < 45600) {
        const float t   = static_cast<float>(local_sample - 38400) / static_cast<float>(kSampleRate);
        const float env = std::exp(-t * 38.0f);
        x += (0.55f * std::sin(kTwoPi * 5200.0f * t) + 0.45f * noise) * env * 0.80f;
    }
    // Burst 4 @ 1.15 s: Secondary mid-low tom (240 Hz) -> alt Kick/Snare
    if (local_sample >= 55200 && local_sample < 64800) {
        const float t   = static_cast<float>(local_sample - 55200) / static_cast<float>(kSampleRate);
        const float env = std::exp(-t * 20.0f);
        x += std::sin(kTwoPi * 240.0f * t) * env * 0.82f;
    }
    return x;
}

const char* PhaseName(ghost::GamePhase p) {
    switch (p) {
        case ghost::GamePhase::Idle:     return "IDLE";
        case ghost::GamePhase::Feed:     return "FEED";
        case ghost::GamePhase::Call:     return "CALL";
        case ghost::GamePhase::Response: return "RESPONSE";
        case ghost::GamePhase::Eval:     return "EVAL";
        case ghost::GamePhase::Jam:      return "JAM";
        case ghost::GamePhase::GameOver: return "GAMEOVER";
    }
    return "?";
}

struct CapturedNote {
    uint8_t  midi;
    uint32_t on_sample;
    uint32_t off_sample;
    bool     on_sent;
    bool     off_sent;
};

struct RenderContext {
    SimpleWavetableSynth       synth;
    bool                       capturing_call = false;
    uint32_t                   call_sample    = 0;
    std::vector<CapturedNote>  phrase_notes;
};

} // namespace

int main(int argc, char** argv) {
    const char* out_path = (argc > 1) ? argv[1] : "/tmp/ghost_demo.wav";

    // Clean any previous stub score files
    f_unlink(ghost::ScoreStore::kPrimaryPath);
    f_unlink(ghost::ScoreStore::kBackupPath);
    f_unlink(ghost::ScoreStore::kTempPath);

    auto sdram  = std::make_unique<ghost::GhostSdram>();
    auto scores = std::make_unique<ghost::ScoreStore>();
    RenderContext ctx{};
    ctx.synth.Init(static_cast<float>(kSampleRate));

    ghost::SynthBridge bridge{};
    bridge.user_data = &ctx;
    bridge.player_note_on = [](void* u, uint8_t midi, float vel) {
        static_cast<RenderContext*>(u)->synth.NoteOn(false, midi, vel);
    };
    bridge.player_note_off = [](void* u, uint8_t midi) {
        static_cast<RenderContext*>(u)->synth.NoteOff(false, midi);
    };
    bridge.ghost_note_on = [](void* u, uint8_t midi, float vel) {
        auto* c = static_cast<RenderContext*>(u);
        c->synth.NoteOn(true, midi, vel);
        if (c->capturing_call) {
            c->phrase_notes.push_back(CapturedNote{midi, c->call_sample, c->call_sample + 7200u, false, false});
        }
    };
    bridge.ghost_note_off = [](void* u, uint8_t midi) {
        auto* c = static_cast<RenderContext*>(u);
        c->synth.NoteOff(true, midi);
        if (c->capturing_call && !c->phrase_notes.empty()) {
            for (auto it = c->phrase_notes.rbegin(); it != c->phrase_notes.rend(); ++it) {
                if (it->midi == midi) {
                    it->off_sample = c->call_sample;
                    break;
                }
            }
        }
    };

    ghost::GhostApp app;
    app.Init(static_cast<float>(kSampleRate), 20261209u, sdram.get(), scores.get(), bridge);
    app.SetGrooveDensity(0.55f);
    app.SetGrooveSwing(0.22f);
    app.SetSliceDecay(0.65f);
    app.SetLoopBalance(0.52f);
    app.SetMasterGain(0.90f);

    // Reserve ~45 s stereo PCM
    std::vector<int16_t> pcm;
    pcm.reserve(static_cast<size_t>(kSampleRate) * 2u * 45u);

    float in_l[kBlockSize], in_r[kBlockSize];
    float player_l[kBlockSize], player_r[kBlockSize];
    float ghost_l[kBlockSize], ghost_r[kBlockSize];
    float out_l[kBlockSize], out_r[kBlockSize];

    ghost::LedFrame leds{};
    uint32_t total_samples     = 0;
    uint32_t block_counter     = 0;
    uint32_t phase_sample      = 0;
    uint32_t feed_noise_state  = 0x13579BDFu;
    bool     feed_rec_active   = false;
    bool     feed_rec_done     = false;
    uint32_t gameover_tail_rem = kSampleRate * 2u; // 2.0 s tail after entering GameOver

    // Start Arcade run
    app.OnPlayPress();
    ghost::GamePhase prev_phase = ghost::GamePhase::Idle;

    constexpr uint32_t kMaxSamples = kSampleRate * 55u;

    while (total_samples < kMaxSamples) {
        const ghost::UiSnapshot ui = app.GetUiSnapshot();

        // Detect phase transitions and print audition log
        if (ui.phase != prev_phase) {
            const double sec = static_cast<double>(total_samples) / static_cast<double>(kSampleRate);
            std::printf("[%6.2fs] Phase -> %-8s | Lv=%u  Lives=%u  Score=%u\n",
                        sec, PhaseName(ui.phase), ui.level, ui.lives, ui.total_score);

            // Release any held player keys on phase exit
            for (const auto& n : ctx.phrase_notes) {
                if (n.on_sent && !n.off_sent && n.midi >= ghost::kBaseMidiNote) {
                    app.OnKeyUp(static_cast<uint8_t>(n.midi - ghost::kBaseMidiNote));
                }
            }

            prev_phase   = ui.phase;
            phase_sample = 0;

            if (ui.phase == ghost::GamePhase::Call) {
                ctx.phrase_notes.clear();
                ctx.capturing_call = true;
                ctx.call_sample    = 0;
            } else {
                ctx.capturing_call = false;
            }

            if (ui.phase == ghost::GamePhase::Feed) {
                feed_rec_active = true;
                feed_rec_done   = false;
                app.OnChompiHold(true);
            }
        }

        // Feed Round: inject synthetic percussive bursts for 1.5 s, then release to trigger auto-slicer
        if (ui.phase == ghost::GamePhase::Feed && feed_rec_active) {
            for (size_t i = 0; i < kBlockSize; ++i) {
                const float s = GenerateFeedSourceSample(phase_sample + static_cast<uint32_t>(i), feed_noise_state);
                in_l[i] = s;
                in_r[i] = s;
            }
            if (phase_sample >= (kSampleRate * 3u) / 2u) {
                app.OnChompiHold(false);
                feed_rec_active = false;
                feed_rec_done   = true;
            }
        } else {
            std::memset(in_l, 0, sizeof(in_l));
            std::memset(in_r, 0, sizeof(in_r));
        }

        // Response behavior:
        //   Levels 1..3: Echo Ghost accurately (+/- ~10 ms human jitter) to stack 3 stereo overdubs
        //   Level 4+   : Intentionally misfire 1 wrong note per round to trigger bitcrush damage & GameOver tape-stop
        if (ui.phase == ghost::GamePhase::Response) {
            if (ui.level <= 3) {
                for (size_t idx = 0; idx < ctx.phrase_notes.size(); ++idx) {
                    auto& n = ctx.phrase_notes[idx];
                    // Slight deterministic timing offset (+6 ms / -4 ms) inside Perfect window
                    const int32_t jitter = (idx % 2u == 0u) ? 288 : -192;
                    const uint32_t trig_on = (static_cast<int32_t>(n.on_sample) + jitter > 0)
                                                 ? static_cast<uint32_t>(static_cast<int32_t>(n.on_sample) + jitter)
                                                 : 0u;
                    if (!n.on_sent && phase_sample >= trig_on) {
                        if (n.midi >= ghost::kBaseMidiNote) {
                            app.OnKeyDown(static_cast<uint8_t>(n.midi - ghost::kBaseMidiNote), 0.92f);
                        }
                        n.on_sent = true;
                    }
                    if (n.on_sent && !n.off_sent && phase_sample >= n.off_sample) {
                        if (n.midi >= ghost::kBaseMidiNote) {
                            app.OnKeyUp(static_cast<uint8_t>(n.midi - ghost::kBaseMidiNote));
                        }
                        n.off_sent = true;
                    }
                }
            } else {
                // Intentional bad note near beat 2 to trigger fail + damage FX (and eventually GameOver)
                if (phase_sample == 24000u) {
                    app.OnKeyDown(1, 0.85f); // C#3 clash
                } else if (phase_sample == 31200u) {
                    app.OnKeyUp(1);
                }
            }
        }

        // Run audio callback sequence
        app.BeginAudioBlock(kBlockSize);
        ctx.synth.RenderBlock(player_l, player_r, ghost_l, ghost_r, kBlockSize);
        app.MixAudioBlock(in_l, in_r, player_l, player_r, ghost_l, ghost_r, out_l, out_r, kBlockSize);

        // Encode 16-bit interleaved stereo PCM
        for (size_t i = 0; i < kBlockSize; ++i) {
            const float l = ClampF(out_l[i], -1.0f, 1.0f);
            const float r = ClampF(out_r[i], -1.0f, 1.0f);
            pcm.push_back(static_cast<int16_t>(std::lrintf(l * 32767.0f)));
            pcm.push_back(static_cast<int16_t>(std::lrintf(r * 32767.0f)));
        }

        total_samples += static_cast<uint32_t>(kBlockSize);
        phase_sample  += static_cast<uint32_t>(kBlockSize);
        if (ctx.capturing_call) {
            ctx.call_sample += static_cast<uint32_t>(kBlockSize);
        }

        // Main loop tick at ~60 Hz (every 16 ms = 16 blocks)
        if ((++block_counter % 16u) == 0u || feed_rec_done) {
            app.ProcessMainLoop(0.016f, leds);
            feed_rec_done = false;
        }

        // Drain 2.0 s Game Over tape-stop tail, then exit
        if (ui.phase == ghost::GamePhase::GameOver) {
            if (gameover_tail_rem <= kBlockSize) break;
            gameover_tail_rem -= static_cast<uint32_t>(kBlockSize);
        }
    }

    if (!WriteWav16Stereo(out_path, pcm, kSampleRate)) {
        std::fprintf(stderr, "Failed to write WAV to %s\n", out_path);
        return 1;
    }

    const double dur_sec = static_cast<double>(total_samples) / static_cast<double>(kSampleRate);
    std::printf("\nWrote %s (%.2f s, 48 kHz 16-bit stereo)\n", out_path, dur_sec);
    std::printf("Saved SD High Score: %u (Max Level %u)\n",
                scores->GetHighScore(ghost::GameMode::Arcade),
                scores->GetMaxLevel(ghost::GameMode::Arcade));
    return 0;
}
