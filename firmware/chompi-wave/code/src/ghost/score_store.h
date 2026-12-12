#pragma once

#include <cstddef>
#include <cstdint>
#include "ff.h"
#include "ghost_state.h"

namespace ghost {

constexpr uint8_t kNumGameModes = 3; // Arcade, Endless, EarOnly

struct ModeHighScore {
    uint32_t high_score;
    uint8_t  max_level;
    uint8_t  reserved[3];
};

struct ScoreFilePayload {
    uint32_t      magic;              // 'GHST' (0x54534847)
    uint16_t      version;            // Format version = 1
    uint16_t      reserved;
    ModeHighScore modes[kNumGameModes];
    uint32_t      total_runs;
    uint32_t      global_high_score;
    uint8_t       global_max_level;
    uint8_t       pad[3];
    uint32_t      crc32;              // IEEE 802.3 CRC-32 over bytes [0..43]
};

static_assert(sizeof(ScoreFilePayload) == 48, "Unexpected ScoreFilePayload padding");

class ScoreStore {
public:
    static constexpr const char* kPrimaryPath = "/ghost_scores.bin";
    static constexpr const char* kBackupPath  = "/ghost_scores.bak";
    static constexpr const char* kTempPath    = "/ghost_scores.tmp";

    // Assumes FatFS is already mounted by chompi-wave's SD init.
    // Loads existing records (falling back to .bak if primary is corrupt).
    // Returns true if valid stored data was found; false initializes clean defaults.
    bool Init();

    // Main-loop helper: watches UiSnapshot::high_score_dirty, updates records,
    // and flushes atomically to SD when a run ends. Returns true if a save occurred.
    bool PollAndSave(const UiSnapshot& ui);

    // Manual update + flush API
    bool RecordRun(GameMode mode, uint32_t score, uint8_t level);
    bool Load();
    bool Save();
    bool Reset();

    const ScoreFilePayload& GetData() const { return data_; }
    uint32_t GetHighScore(GameMode mode) const;
    uint8_t  GetMaxLevel(GameMode mode) const;
    FRESULT  GetLastFsResult() const { return last_fres_; }

private:
    static constexpr uint32_t kFileMagic   = 0x54534847u; // "GHST" little-endian
    static constexpr uint16_t kFileVersion = 1u;

    void     SetDefaults();
    bool     ReadAndValidate(const char* path, ScoreFilePayload& out);
    static uint32_t ComputeCrc32(const uint8_t* bytes, size_t len);
    static bool     ValidatePayload(const ScoreFilePayload& p);

    ScoreFilePayload data_{};
    uint32_t         last_saved_seq_ = 0;
    FRESULT          last_fres_      = FR_OK;

    // Kept as aligned members (not stack locals) for STM32H7 SDMMC DMA safety.
    alignas(32) FIL              fil_{};
    alignas(32) ScoreFilePayload io_buf_{};
};

} // namespace ghost
