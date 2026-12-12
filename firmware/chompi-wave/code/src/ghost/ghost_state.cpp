#include "ghost_state.h"

namespace ghost {

void GhostStateMachine::Init(float sample_rate_hz,
                             uint32_t rng_seed,
                             const HostCallbacks& cb) {
    cb_                = cb;
    sample_rate_       = (sample_rate_hz > 0.0f) ? sample_rate_hz : 48000.0f;
    mode_              = GameMode::Arcade;
    input_source_      = InputSource::Mic;
    scale_             = ScaleType::MinorPentatonic;
    level_             = 1;
    lives_             = kStartingLives;
    root_offset_       = 0;
    total_score_       = 0;
    hit_seq_           = 0;
    high_score_seq_    = 0;
    chompi_held_       = false;
    loop_muted_        = false;
    replay_used_       = false;
    paused_            = false;
    feed_pending_      = false;
    last_round_passed_ = false;
    last_hit_          = HitEvent{0, HitGrade::None, 0};
    phrase_            = GhostPhrase{};

    phrase_gen_.Init(rng_seed);
    judge_.Init(sample_rate_);
    SetBpm(100.0f);
    EnterPhase(GamePhase::Idle);
}

void GhostStateMachine::SetBpm(float bpm) {
    if (bpm < 70.0f)  bpm = 70.0f;
    if (bpm > 160.0f) bpm = 160.0f;
    bpm_ = bpm;
    // 16th note = 1/4 of a beat = (60 / bpm) / 4 seconds
    samples_per_step_ = static_cast<uint32_t>((sample_rate_ * 15.0f) / bpm_);
    if (cb_.on_bpm_changed) {
        cb_.on_bpm_changed(cb_.user_data, bpm_);
    }
}

float GhostStateMachine::ComputeArcadeBpm(uint8_t level) const {
    const float target = 96.0f + static_cast<float>(level - 1u) * 4.0f;
    return (target > 144.0f) ? 144.0f : target;
}

uint8_t GhostStateMachine::PhraseBars() const {
    return (phrase_.total_steps >= kMaxPhraseSteps) ? 2u : 1u;
}

void GhostStateMachine::StartNewGame() {
    level_             = 1;
    lives_             = kStartingLives;
    total_score_       = 0;
    paused_            = false;
    feed_pending_      = false;
    last_round_passed_ = false;
    last_hit_          = HitEvent{0, HitGrade::None, 0};

    if (cb_.loop_clear_all) {
        cb_.loop_clear_all(cb_.user_data);
    }
    if (mode_ == GameMode::Arcade) {
        SetBpm(ComputeArcadeBpm(level_));
    }
    StartNextRound(true);
}

void GhostStateMachine::StartNextRound(bool regenerate_phrase) {
    replay_used_ = false;
    if (regenerate_phrase) {
        if (mode_ == GameMode::Arcade) {
            SetBpm(ComputeArcadeBpm(level_));
        }
        phrase_gen_.Generate(level_, scale_, root_offset_, phrase_);
    }
    judge_.BeginRound(phrase_, samples_per_step_, replay_used_);
    EnterPhase(GamePhase::Call);
}

void GhostStateMachine::EnterPhase(GamePhase next) {
    ReleaseGhostNote();
    phase_               = next;
    phase_sample_        = 0;
    last_step_triggered_ = 0xFF;

    const uint8_t bars = PhraseBars();

    switch (next) {
        case GamePhase::Idle:
        case GamePhase::GameOver:
            phase_length_samples_ = 0;
            if (cb_.loop_arm_overdub) {
                cb_.loop_arm_overdub(cb_.user_data, false, bars);
            }
            break;

        case GamePhase::Feed:
            // 2-bar sampling window
            phase_length_samples_ = samples_per_step_ * kMaxPhraseSteps;
            if (cb_.loop_arm_overdub) {
                cb_.loop_arm_overdub(cb_.user_data, false, bars);
            }
            break;

        case GamePhase::Call:
            phase_length_samples_ = samples_per_step_ * phrase_.total_steps;
            if (cb_.loop_arm_overdub) {
                cb_.loop_arm_overdub(cb_.user_data, false, bars);
            }
            break;

        case GamePhase::Response:
            phase_length_samples_ = samples_per_step_ * phrase_.total_steps;
            if (cb_.loop_arm_overdub) {
                cb_.loop_arm_overdub(cb_.user_data, true, bars);
            }
            break;

        case GamePhase::Eval:
            // 1-beat transition window (4 sixteenth steps)
            phase_length_samples_ = samples_per_step_ * 4u;
            if (cb_.loop_arm_overdub) {
                cb_.loop_arm_overdub(cb_.user_data, false, bars);
            }
            break;

        case GamePhase::Jam:
            phase_length_samples_ = samples_per_step_ * kStepsPerBar;
            if (cb_.loop_arm_overdub) {
                cb_.loop_arm_overdub(cb_.user_data, false, bars);
            }
            break;
    }
}

void GhostStateMachine::ProcessAudioBlock(size_t block_size) {
    if (paused_ || phase_ == GamePhase::Idle || phase_ == GamePhase::GameOver) {
        return;
    }

    const uint32_t next_sample = phase_sample_ + static_cast<uint32_t>(block_size);

    // Release Ghost note if gate elapsed within this block
    if (active_ghost_midi_ != 0xFF && next_sample >= ghost_note_off_sample_) {
        ReleaseGhostNote();
    }

    // Trigger 16th-note step boundary if crossed
    const uint8_t current_step = static_cast<uint8_t>(phase_sample_ / samples_per_step_);
    if (current_step != last_step_triggered_) {
        last_step_triggered_ = current_step;
        AdvanceStep(current_step);
    }

    phase_sample_ = next_sample;

    // Handle phase completion
    if (phase_length_samples_ > 0u && phase_sample_ >= phase_length_samples_) {
        switch (phase_) {
            case GamePhase::Feed:
                if (cb_.sampler_set_recording) {
                    cb_.sampler_set_recording(cb_.user_data, false, input_source_);
                }
                feed_pending_ = false;
                StartNextRound(true);
                break;

            case GamePhase::Call:
                EnterPhase(GamePhase::Response);
                break;

            case GamePhase::Response: {
                const RoundResult res = judge_.Finalize();
                last_round_passed_    = res.passed;

                if (res.passed) {
                    total_score_ += res.points;
                    if (cb_.loop_commit_overdub) {
                        cb_.loop_commit_overdub(cb_.user_data);
                    }
                    ++level_;
                    feed_pending_ = (level_ > 1u) && ((level_ % kFeedInterval) == 0u);
                    EnterPhase(GamePhase::Eval);
                } else {
                    if (cb_.loop_discard_overdub) {
                        cb_.loop_discard_overdub(cb_.user_data);
                    }
                    if (mode_ != GameMode::Endless && lives_ > 0u) {
                        --lives_;
                    }

                    if (mode_ != GameMode::Endless && lives_ == 0u) {
                        ++high_score_seq_;
                        if (cb_.trigger_gameover_fx) {
                            cb_.trigger_gameover_fx(cb_.user_data);
                        }
                        EnterPhase(GamePhase::GameOver);
                    } else {
                        if (cb_.trigger_damage_fx) {
                            cb_.trigger_damage_fx(cb_.user_data);
                        }
                        EnterPhase(GamePhase::Eval);
                    }
                }
                break;
            }

            case GamePhase::Eval:
                if (feed_pending_) {
                    EnterPhase(GamePhase::Feed);
                } else {
                    // Advance with a new phrase on pass; replay identical phrase on fail
                    StartNextRound(last_round_passed_);
                }
                break;

            case GamePhase::Jam:
                // Free-running 1-bar groove wrap
                phase_sample_       -= phase_length_samples_;
                last_step_triggered_ = 0xFF;
                break;

            case GamePhase::Idle:
            case GamePhase::GameOver:
                break;
        }
    }
}

void GhostStateMachine::AdvanceStep(uint8_t step_in_phase) {
    // Drive Euclidean backing groove on every 16th step
    if (cb_.groove_step_tick) {
        cb_.groove_step_tick(cb_.user_data, static_cast<uint8_t>(step_in_phase % kStepsPerBar));
    }

    // Play scheduled Ghost notes during CALL
    if (phase_ == GamePhase::Call) {
        for (uint8_t i = 0; i < phrase_.note_count; ++i) {
            const PhraseNote& n = phrase_.notes[i];
            if (n.step == step_in_phase) {
                const uint32_t gate_samples =
                    (static_cast<uint32_t>(n.duration_steps) * samples_per_step_ * 85u) / 100u;
                TriggerGhostNote(n.midi_note, gate_samples);
                break;
            }
        }
    }
}

void GhostStateMachine::TriggerGhostNote(uint8_t midi_note, uint32_t duration_samples) {
    ReleaseGhostNote();
    active_ghost_midi_     = midi_note;
    ghost_note_off_sample_ = phase_sample_ + duration_samples;
    if (cb_.ghost_note_on) {
        cb_.ghost_note_on(cb_.user_data, midi_note, 0.85f);
    }
}

void GhostStateMachine::ReleaseGhostNote() {
    if (active_ghost_midi_ != 0xFF) {
        if (cb_.ghost_note_off) {
            cb_.ghost_note_off(cb_.user_data, active_ghost_midi_);
        }
        active_ghost_midi_ = 0xFF;
    }
}

void GhostStateMachine::SetModeSwitch(bool jam_mode_up) {
    if (jam_mode_up && phase_ != GamePhase::Jam) {
        resume_phase_ = phase_;
        EnterPhase(GamePhase::Jam);
    } else if (!jam_mode_up && phase_ == GamePhase::Jam) {
        // Restart cleanly from CALL if interrupted mid-round
        if (resume_phase_ == GamePhase::Response || resume_phase_ == GamePhase::Call) {
            judge_.BeginRound(phrase_, samples_per_step_, replay_used_);
            EnterPhase(GamePhase::Call);
        } else {
            EnterPhase(resume_phase_);
        }
    }
}

void GhostStateMachine::OnKeyDown(uint8_t key_index) {
    if (key_index >= kNumKeys) return;

    if (chompi_held_ && phase_ != GamePhase::Jam && phase_ != GamePhase::Feed) {
        HandleShiftKey(key_index);
        return;
    }

    const uint8_t midi_note = static_cast<uint8_t>(kBaseMidiNote + key_index);

    if (phase_ == GamePhase::Response) {
        last_hit_ = judge_.RegisterNoteOn(midi_note, static_cast<int32_t>(phase_sample_));
        ++hit_seq_;
    } else if (phase_ == GamePhase::Call && phase_length_samples_ > 0u) {
        // Pre-beat lookahead for early beat-1 hits
        const int32_t rel =
            static_cast<int32_t>(phase_sample_) - static_cast<int32_t>(phase_length_samples_);
        if (rel >= -judge_.LookaheadSamples()) {
            last_hit_ = judge_.RegisterNoteOn(midi_note, rel);
            ++hit_seq_;
        }
    }
}

void GhostStateMachine::OnKeyUp(uint8_t /*key_index*/) {
    // Player voice note-off is handled by GhostApp / chompi-wave's 4-voice player pool.
}

void GhostStateMachine::OnPlayPress() {
    if (phase_ == GamePhase::Idle || phase_ == GamePhase::GameOver) {
        StartNewGame();
    } else {
        paused_ = !paused_;
        if (paused_) {
            ReleaseGhostNote();
        }
    }
}

void GhostStateMachine::OnLoopPress() {
    if (phase_ == GamePhase::Jam) {
        loop_muted_ = !loop_muted_;
        if (cb_.loop_set_muted) {
            cb_.loop_set_muted(cb_.user_data, loop_muted_);
        }
    } else if (phase_ == GamePhase::Response) {
        replay_used_ = true;
        if (cb_.loop_discard_overdub) {
            cb_.loop_discard_overdub(cb_.user_data);
        }
        judge_.BeginRound(phrase_, samples_per_step_, true);
        EnterPhase(GamePhase::Call);
    }
}

void GhostStateMachine::OnChompiHold(bool held) {
    chompi_held_ = held;
    if (phase_ == GamePhase::Feed || phase_ == GamePhase::Jam) {
        if (cb_.sampler_set_recording) {
            cb_.sampler_set_recording(cb_.user_data, held, input_source_);
        }
    }
}

void GhostStateMachine::OnEncoderTimbre(float wavetable_scan, float filter_cutoff) {
    judge_.UpdateTimbre(wavetable_scan, filter_cutoff);
}

void GhostStateMachine::HandleShiftKey(uint8_t key_index) {
    // White keys 1..9: C3=0, D3=2, E3=4, F3=5, G3=7, A3=9, B3=11, C4=12, D4=14
    // Black key 1: C#3=1
    switch (key_index) {
        case 0:  mode_         = GameMode::Arcade;           break;
        case 2:  mode_         = GameMode::Endless;          break;
        case 4:  mode_         = GameMode::EarOnly;          break;
        case 5:  input_source_ = InputSource::Mic;           break;
        case 7:  input_source_ = InputSource::Aux;           break;
        case 9:  scale_        = ScaleType::MinorPentatonic; break;
        case 11: scale_        = ScaleType::Dorian;          break;
        case 12: scale_        = ScaleType::Major;           break;
        case 14: scale_        = ScaleType::Chromatic;       break;
        case 1:
            if (cb_.loop_clear_all) {
                cb_.loop_clear_all(cb_.user_data);
            }
            break;
        default: break;
    }
}

UiSnapshot GhostStateMachine::GetUiSnapshot() const {
    UiSnapshot snap{};
    snap.phase            = phase_;
    snap.mode             = mode_;
    snap.input_source     = input_source_;
    snap.scale            = scale_;
    snap.level            = level_;
    snap.lives            = lives_;
    snap.step_in_bar      = (last_step_triggered_ == 0xFF)
                                ? 0u
                                : static_cast<uint8_t>(last_step_triggered_ % kStepsPerBar);
    snap.beat_index       = static_cast<uint8_t>(snap.step_in_bar / 4u);
    snap.active_ghost_key = (active_ghost_midi_ == 0xFF)
                                ? 0xFF
                                : static_cast<uint8_t>(active_ghost_midi_ - kBaseMidiNote);
    snap.scale_root_key   = root_offset_;
    snap.show_note_hints  = (mode_ != GameMode::EarOnly) && (level_ <= 3u);
    snap.loop_muted       = loop_muted_;
    snap.timbre_in_zone   = judge_.IsTimbreInZone();
    snap.timbre_type      = phrase_.timbre_type;
    snap.last_hit         = last_hit_;
    snap.hit_seq          = hit_seq_;
    snap.total_score      = total_score_;
    snap.high_score_dirty = high_score_seq_;
    return snap;
}

} // namespace ghost
