#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "ghost_app.h"

namespace {

constexpr float kSr    = 48000.0f;
constexpr float kTwoPi = 6.28318530718f;

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "  FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

uint8_t PopCount16(uint16_t v) {
    uint8_t c = 0;
    while (v) { c += (v & 1u); v >>= 1; }
    return c;
}

// -----------------------------------------------------------------------------
// 1. PhraseGenerator
// -----------------------------------------------------------------------------
void TestPhraseGenerator() {
    ghost::PhraseGenerator gen1, gen2;
    gen1.Init(12345u);
    gen2.Init(12345u);

    ghost::GhostPhrase p1{}, p2{};
    gen1.Generate(1, ghost::ScaleType::MinorPentatonic, 0, p1);
    gen2.Generate(1, ghost::ScaleType::MinorPentatonic, 0, p2);

    // Deterministic seeding
    CHECK(p1.note_count == 3);
    CHECK(p1.total_steps == 16);
    CHECK(p1.timbre_type == ghost::TimbreTargetType::None);
    CHECK(p1.note_count == p2.note_count);

    for (uint8_t i = 0; i < p1.note_count; ++i) {
        CHECK(p1.notes[i].step == p2.notes[i].step);
        CHECK(p1.notes[i].midi_note == p2.notes[i].midi_note);
        // Level 1 uses 8th-note grid and 1-octave span
        CHECK((p1.notes[i].step % 2u) == 0u);
        CHECK(p1.notes[i].midi_note >= ghost::kBaseMidiNote);
        CHECK(p1.notes[i].midi_note <= ghost::kBaseMidiNote + 12);
        if (i > 0) CHECK(p1.notes[i].step > p1.notes[i - 1].step);
    }

    // Level 7 boss round: 2 bars, 9 notes, timbre target active in [0.15, 0.85]
    ghost::GhostPhrase boss{};
    gen1.Generate(7, ghost::ScaleType::Dorian, 2, boss);
    CHECK(boss.total_steps == 32);
    CHECK(boss.note_count == 9);
    CHECK(boss.timbre_type != ghost::TimbreTargetType::None);
    CHECK(boss.timbre_target >= 0.15f && boss.timbre_target <= 0.85f);

    // Scale quantization in C Minor Pentatonic {0, 3, 5, 7, 10}: C#3 (key 1) snaps to C3 (48)
    CHECK(ghost::PhraseGenerator::QuantizeKeyToMidi(1, ghost::ScaleType::MinorPentatonic, 0) == 48);
    CHECK(ghost::PhraseGenerator::QuantizeKeyToMidi(3, ghost::ScaleType::MinorPentatonic, 0) == 51);
}

// -----------------------------------------------------------------------------
// 2. JudgeEngine
// -----------------------------------------------------------------------------
void TestJudgeEngine() {
    ghost::GhostPhrase p{};
    p.note_count       = 3;
    p.total_steps      = 16;
    p.timbre_type      = ghost::TimbreTargetType::FilterCutoff;
    p.timbre_target    = 0.70f;
    p.timbre_tolerance = 0.12f;
    p.notes[0]         = {0, 48, 2};
    p.notes[1]         = {4, 51, 2};
    p.notes[2]         = {8, 55, 2};

    const uint32_t sps = 6000; // 125 ms per 16th @ 48 kHz
    ghost::JudgeEngine judge;
    judge.Init(kSr);

    // Test lookahead (-25 ms = -1200 samples -> Perfect), Good (+75 ms = +3600 samples), Perfect
    judge.BeginRound(p, sps, false);
    auto h0 = judge.RegisterNoteOn(48, -1200);
    auto h1 = judge.RegisterNoteOn(51, static_cast<int32_t>(4 * sps) + 3600);
    auto h2 = judge.RegisterNoteOn(55, static_cast<int32_t>(8 * sps));

    CHECK(h0.grade == ghost::HitGrade::Perfect);
    CHECK(h1.grade == ghost::HitGrade::Good);
    CHECK(h2.grade == ghost::HitGrade::Perfect);

    // Timbre not dialed yet -> fails even with high note accuracy
    judge.UpdateTimbre(0.5f, 0.20f);
    CHECK(!judge.IsTimbreInZone());
    auto res_fail_timbre = judge.Finalize();
    CHECK(res_fail_timbre.percent == 86); // (100 + 60 + 100) / 300 = 86%
    CHECK(!res_fail_timbre.timbre_matched);
    CHECK(!res_fail_timbre.passed);

    // Latch timbre in zone, then drift out: should still pass; test replay penalty halving score
    judge.BeginRound(p, sps, true);
    judge.UpdateTimbre(0.5f, 0.72f);
    CHECK(judge.IsTimbreInZone());
    judge.UpdateTimbre(0.5f, 0.10f); // Drift away after latching
    judge.RegisterNoteOn(48, 0);
    judge.RegisterNoteOn(51, static_cast<int32_t>(4 * sps));
    judge.RegisterNoteOn(55, static_cast<int32_t>(8 * sps));
    auto res_pass = judge.Finalize();
    CHECK(res_pass.passed);
    CHECK(res_pass.points == 150); // 300 / 2 replay penalty

    // Anti-mash: hitting all 3 notes + 2 stray wrong notes -> 300 / 500 = 60% (fail)
    p.timbre_type = ghost::TimbreTargetType::None;
    judge.BeginRound(p, sps, false);
    judge.RegisterNoteOn(48, 0);
    judge.RegisterNoteOn(50, 100); // Stray
    judge.RegisterNoteOn(51, static_cast<int32_t>(4 * sps));
    judge.RegisterNoteOn(53, static_cast<int32_t>(4 * sps) + 100); // Stray
    judge.RegisterNoteOn(55, static_cast<int32_t>(8 * sps));
    auto res_mash = judge.Finalize();
    CHECK(res_mash.stray_count == 2);
    CHECK(res_mash.percent == 60);
    CHECK(!res_mash.passed);
}

// -----------------------------------------------------------------------------
// 3. SampleSlicer (RMS onset + ZCR Kick/Snare/Hat sorting)
// -----------------------------------------------------------------------------
void TestSampleSlicer() {
    auto sdram = std::make_unique<ghost::SampleSlicerSdram>();
    ghost::SampleSlicer slicer;
    slicer.Init(sdram.get(), kSr);
    CHECK(!slicer.HasSample());

    // Fallback synth produces non-zero audio before any sample is captured
    slicer.TriggerRole(ghost::GrooveRole::Kick, 1.0f, false);
    float fallback_energy = 0.0f;
    for (int i = 0; i < 2048; ++i) {
        const float s = slicer.ProcessSample();
        fallback_energy += s * s;
    }
    CHECK(fallback_energy > 1.0f);

    // Record 1.0 second with 3 spaced bursts at distinct frequencies (ZCR proxies):
    //   0.05s: 6000 Hz (bright -> Hat)
    //   0.35s: 120 Hz  (dark   -> Kick)
    //   0.65s: 1000 Hz (mid    -> Snare)
    slicer.SetRecording(true);
    for (uint32_t i = 0; i < 48000; ++i) {
        float x = 0.0f;
        const auto add_burst = [&](uint32_t start, float freq) {
            if (i >= start && i < start + 4800) {
                const float t   = static_cast<float>(i - start) / kSr;
                const float env = std::exp(-t * 25.0f);
                x += std::sin(kTwoPi * freq * t) * env * 0.8f;
            }
        };
        add_burst(2400,  6000.0f);
        add_burst(16800, 120.0f);
        add_burst(31200, 1000.0f);
        slicer.RecordSample(x);
    }
    slicer.SetRecording(false);

    CHECK(slicer.ProcessPendingAnalysis());
    CHECK(slicer.HasSample());

    // Measure zero-crossing counts of replayed Kick vs Hat slices
    auto measure_role_zcr = [&](ghost::GrooveRole role) -> uint32_t {
        // Flush active voices
        for (int i = 0; i < 24000; ++i) (void)slicer.ProcessSample();
        slicer.SetSliceDecay(0.8f);
        slicer.TriggerRole(role, 1.0f, false);
        uint32_t crossings = 0;
        bool prev_pos = true;
        float energy = 0.0f;
        for (int i = 0; i < 3600; ++i) {
            const float s = slicer.ProcessSample();
            energy += s * s;
            const bool cur_pos = (s >= 0.0f);
            if (i > 120 && cur_pos != prev_pos) ++crossings;
            prev_pos = cur_pos;
        }
        CHECK(energy > 0.5f);
        return crossings;
    };

    const uint32_t kick_zc  = measure_role_zcr(ghost::GrooveRole::Kick);
    const uint32_t snare_zc = measure_role_zcr(ghost::GrooveRole::Snare);
    const uint32_t hat_zc   = measure_role_zcr(ghost::GrooveRole::Hat);

    CHECK(kick_zc < snare_zc);
    CHECK(snare_zc < hat_zc);
}

// -----------------------------------------------------------------------------
// 4. GrooveClock (Euclidean masks, swing delay, 2-voice cap)
// -----------------------------------------------------------------------------
void TestGrooveClock() {
    CHECK(PopCount16(ghost::GrooveClock::BuildEuclideanMask(5, 0)) == 5);
    CHECK(PopCount16(ghost::GrooveClock::BuildEuclideanMask(4, 4)) == 4);
    CHECK((ghost::GrooveClock::BuildEuclideanMask(4, 4) & (1u << 4)) != 0u);

    struct Spy {
        int total_triggers = 0;
        int step_triggers  = 0;
    } spy;

    ghost::GrooveCallbacks cb{};
    cb.user_data = &spy;
    cb.trigger_role = [](void* ctx, ghost::GrooveRole, float, bool) {
        auto* s = static_cast<Spy*>(ctx);
        ++s->total_triggers;
        ++s->step_triggers;
    };

    ghost::GrooveClock clock;
    clock.Init(kSr, cb);
    clock.SetBpm(120.0f);   // 6000 samples/step
    clock.SetDensity(1.0f); // High density -> forces 3-way collisions
    clock.SetSwing(1.0f);   // ~2000 samples delay on odd steps

    // Even step 0 fires immediately and respects 2-voice polyphony cap
    spy.step_triggers = 0;
    clock.OnStraightStep(0);
    CHECK(spy.step_triggers >= 1 && spy.step_triggers <= ghost::kSlicerVoices);

    // Odd step 1 must NOT fire immediately when swing > 0
    spy.step_triggers = 0;
    clock.OnStraightStep(1);
    CHECK(spy.step_triggers == 0);

    // Advances across 2000-sample swing delay -> fires
    for (int b = 0; b < 45; ++b) {
        clock.ProcessBlock(48); // 45 * 48 = 2160 samples
    }
    CHECK(spy.step_triggers >= 1 && spy.step_triggers <= ghost::kSlicerVoices);
}

// -----------------------------------------------------------------------------
// 5. LoopRecorder (overdub, 5-layer base fold, undo, damage & tape-stop FX)
// -----------------------------------------------------------------------------
void TestLoopRecorder() {
    auto sdram = std::make_unique<ghost::LoopRecorderSdram>();
    ghost::LoopRecorder loop;
    loop.Init(sdram.get(), kSr);
    loop.SetTempoBpm(120.0f); // 1 bar = 96,000 samples
    loop.SetMixGain(1.0f);

    auto record_one_bar = [&](float freq) {
        loop.BeginBlock();
        loop.SyncBarPhase(0);
        loop.SetOverdubArmed(true, 1);
        float ol = 0.0f, or_ = 0.0f;
        for (uint32_t i = 0; i < 96000; ++i) {
            const float sig = 0.25f * std::sin(kTwoPi * freq * (static_cast<float>(i) / kSr));
            loop.ProcessSample(sig, sig, ol, or_);
        }
        loop.CommitOverdub();
    };

    // Commit 4 stems -> undo depth = 4
    record_one_bar(220.0f);
    CHECK(loop.GetUndoDepth() == 1);

    // Verify playback energy on committed stem
    float energy = 0.0f;
    for (int i = 0; i < 4096; ++i) {
        float ol = 0.0f, or_ = 0.0f;
        loop.ProcessSample(0.0f, 0.0f, ol, or_);
        energy += ol * ol + or_ * or_;
    }
    CHECK(energy > 10.0f);

    record_one_bar(330.0f);
    record_one_bar(440.0f);
    record_one_bar(550.0f);
    CHECK(loop.GetUndoDepth() == 4);

    // 5th commit evicts oldest stem -> main loop folds into double-buffered base
    record_one_bar(660.0f);
    CHECK(loop.ProcessPendingMaintenance());
    loop.BeginBlock(); // Reclaim staging slot
    CHECK(loop.GetUndoDepth() == 4);

    // Undo drops depth to 3
    CHECK(loop.UndoLastStem());
    CHECK(loop.GetUndoDepth() == 3);

    // Game Over tape stop ramps down to stopped state
    loop.TriggerGameOverFx();
    CHECK(!loop.IsTapeStopped());
    for (uint32_t i = 0; i < 70000; ++i) {
        float ol = 0.0f, or_ = 0.0f;
        loop.ProcessSample(0.0f, 0.0f, ol, or_);
    }
    CHECK(loop.IsTapeStopped());

    // ClearAll resets everything to silence
    loop.ClearAll();
    CHECK(loop.GetUndoDepth() == 0);
    float post_clear = 0.0f;
    for (int i = 0; i < 1024; ++i) {
        float ol = 0.0f, or_ = 0.0f;
        loop.ProcessSample(0.0f, 0.0f, ol, or_);
        post_clear += std::fabs(ol) + std::fabs(or_);
    }
    CHECK(post_clear < 1e-6f);
}

// -----------------------------------------------------------------------------
// 6. ScoreStore (FatFS save, load, CRC corruption fallback to .bak)
// -----------------------------------------------------------------------------
void TestScoreStore() {
    f_unlink(ghost::ScoreStore::kPrimaryPath);
    f_unlink(ghost::ScoreStore::kBackupPath);
    f_unlink(ghost::ScoreStore::kTempPath);

    ghost::ScoreStore store;
    CHECK(!store.Init()); // Fresh state
    CHECK(store.RecordRun(ghost::GameMode::Arcade, 1200, 4));
    CHECK(store.RecordRun(ghost::GameMode::Arcade, 1850, 6));

    // Reload from primary
    ghost::ScoreStore reload1;
    CHECK(reload1.Init());
    CHECK(reload1.GetHighScore(ghost::GameMode::Arcade) == 1850);
    CHECK(reload1.GetMaxLevel(ghost::GameMode::Arcade) == 6);

    // Corrupt primary file -> must fall back to .bak (which holds previous 1200 / lv 4)
    FIL corrupt{};
    CHECK(f_open(&corrupt, ghost::ScoreStore::kPrimaryPath, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
    uint8_t junk[48] = {0xDE, 0xAD, 0xBE, 0xEF};
    UINT bw = 0;
    f_write(&corrupt, junk, sizeof(junk), &bw);
    f_close(&corrupt);

    ghost::ScoreStore reload2;
    CHECK(reload2.Init());
    CHECK(reload2.GetHighScore(ghost::GameMode::Arcade) == 1200);
    CHECK(reload2.GetMaxLevel(ghost::GameMode::Arcade) == 4);
}

// -----------------------------------------------------------------------------
// 7. GhostApp End-to-End Integration (Call -> Response -> Pass -> Fail -> GameOver -> Jam)
// -----------------------------------------------------------------------------
void TestGhostAppEndToEnd() {
    f_unlink(ghost::ScoreStore::kPrimaryPath);
    f_unlink(ghost::ScoreStore::kBackupPath);

    auto sdram  = std::make_unique<ghost::GhostSdram>();
    auto scores = std::make_unique<ghost::ScoreStore>();

    struct CapturedNote {
        uint8_t  midi;
        uint32_t sample_offset;
    };

    struct BridgeSpy {
        bool                      capturing_call = false;
        uint32_t                  call_sample    = 0;
        std::vector<CapturedNote> call_notes;
        uint8_t                   last_player_midi = 0;
        int                       player_on_count  = 0;
    } spy;

    ghost::SynthBridge bridge{};
    bridge.user_data = &spy;
    bridge.player_note_on = [](void* ctx, uint8_t midi, float) {
        auto* s = static_cast<BridgeSpy*>(ctx);
        s->last_player_midi = midi;
        ++s->player_on_count;
    };
    bridge.ghost_note_on = [](void* ctx, uint8_t midi, float) {
        auto* s = static_cast<BridgeSpy*>(ctx);
        if (s->capturing_call) {
            s->call_notes.push_back({midi, s->call_sample});
        }
    };

    ghost::GhostApp app;
    app.Init(kSr, 777u, sdram.get(), scores.get(), bridge);
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::Idle);

    constexpr size_t kBlock = 48;
    float zeros[kBlock] = {};
    float player_sig[kBlock];
    float out_l[kBlock], out_r[kBlock];
    for (size_t i = 0; i < kBlock; ++i) player_sig[i] = 0.25f;

    ghost::LedFrame leds{};

    // Start game -> enters Call (Level 1)
    app.OnPlayPress();
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::Call);

    // 1. Run Call phase and capture Ghost's exact notes & timestamps
    spy.capturing_call = true;
    spy.call_sample    = 0;
    while (app.GetUiSnapshot().phase == ghost::GamePhase::Call) {
        app.BeginAudioBlock(kBlock);
        app.MixAudioBlock(zeros, zeros, zeros, zeros, zeros, zeros, out_l, out_r, kBlock);
        spy.call_sample += kBlock;
    }
    spy.capturing_call = false;
    CHECK(spy.call_notes.size() == 3); // Level 1 generates 3 notes
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::Response);

    // 2. Echo exact notes back during Response phase
    uint32_t resp_sample = 0;
    size_t   next_note   = 0;
    while (app.GetUiSnapshot().phase == ghost::GamePhase::Response) {
        while (next_note < spy.call_notes.size() &&
               resp_sample >= spy.call_notes[next_note].sample_offset) {
            const uint8_t key = static_cast<uint8_t>(spy.call_notes[next_note].midi - ghost::kBaseMidiNote);
            app.OnKeyDown(key, 0.9f);
            app.OnKeyUp(key);
            ++next_note;
        }
        app.BeginAudioBlock(kBlock);
        app.MixAudioBlock(zeros, zeros, player_sig, player_sig, zeros, zeros, out_l, out_r, kBlock);
        resp_sample += kBlock;
    }
    CHECK(next_note == spy.call_notes.size());
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::Eval);
    CHECK(app.GetUiSnapshot().level == 2);
    CHECK(app.GetUiSnapshot().total_score == 300);

    // Advance through Eval into Level 2 Call
    while (app.GetUiSnapshot().phase == ghost::GamePhase::Eval) {
        app.BeginAudioBlock(kBlock);
        app.MixAudioBlock(zeros, zeros, zeros, zeros, zeros, zeros, out_l, out_r, kBlock);
    }
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::Call);

    // 3. Play nothing for 3 rounds -> exhaust all 3 lives -> GameOver
    for (int safety = 0; safety < 60000 && app.GetUiSnapshot().phase != ghost::GamePhase::GameOver; ++safety) {
        app.BeginAudioBlock(kBlock);
        app.MixAudioBlock(zeros, zeros, zeros, zeros, zeros, zeros, out_l, out_r, kBlock);
    }
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::GameOver);
    CHECK(app.GetUiSnapshot().lives == 0);

    // Main loop flushes high score to SD stub and renders GameOver LEDs
    app.ProcessMainLoop(0.0167f, leds);
    CHECK(scores->GetHighScore(ghost::GameMode::Arcade) == 300);
    CHECK(scores->GetMaxLevel(ghost::GameMode::Arcade) == 2);
    CHECK(leds.keys[0].b > 0.1f); // Level 2 lights white keys 0 & 2

    // 4. Flip Mode Switch Up -> Jam Mode quantizes out-of-scale key press (C#3 -> C3)
    app.SetModeSwitch(true);
    CHECK(app.GetUiSnapshot().phase == ghost::GamePhase::Jam);
    app.OnKeyDown(1, 0.9f); // C#3
    CHECK(spy.last_player_midi == 48); // Quantized to C3 in Minor Pentatonic
    app.OnKeyUp(1);
}

} // namespace

int main() {
    struct TestCase {
        const char* name;
        void (*fn)();
    };

    const TestCase suite[] = {
        {"PhraseGenerator",  TestPhraseGenerator},
        {"JudgeEngine",      TestJudgeEngine},
        {"SampleSlicer",     TestSampleSlicer},
        {"GrooveClock",      TestGrooveClock},
        {"LoopRecorder",     TestLoopRecorder},
        {"ScoreStore",       TestScoreStore},
        {"GhostAppEndToEnd", TestGhostAppEndToEnd},
    };

    for (const auto& t : suite) {
        const int before = g_failures;
        t.fn();
        std::printf("[%s] %s\n", (g_failures == before) ? "PASS" : "FAIL", t.name);
    }

    std::printf("\nResult: %s (%d failures)\n", g_failures == 0 ? "ALL PASSED" : "FAILED", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
