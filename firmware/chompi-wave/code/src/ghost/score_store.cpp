#include "score_store.h"

#include <cstring>

namespace ghost {

namespace {

constexpr size_t kCrcPayloadBytes = offsetof(ScoreFilePayload, crc32);

inline uint8_t ModeIndex(GameMode mode) {
    const uint8_t idx = static_cast<uint8_t>(mode);
    return (idx < kNumGameModes) ? idx : 0u;
}

} // namespace

uint32_t ScoreStore::ComputeCrc32(const uint8_t* bytes, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(bytes[i]);
        for (uint8_t bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

bool ScoreStore::ValidatePayload(const ScoreFilePayload& p) {
    if (p.magic != kFileMagic || p.version != kFileVersion) {
        return false;
    }
    const uint32_t expected = ComputeCrc32(
        reinterpret_cast<const uint8_t*>(&p), kCrcPayloadBytes);
    return p.crc32 == expected;
}

void ScoreStore::SetDefaults() {
    std::memset(&data_, 0, sizeof(data_));
    data_.magic   = kFileMagic;
    data_.version = kFileVersion;
    data_.crc32   = ComputeCrc32(
        reinterpret_cast<const uint8_t*>(&data_), kCrcPayloadBytes);
}

bool ScoreStore::Init() {
    last_saved_seq_ = 0;
    last_fres_      = FR_OK;
    if (Load()) {
        return true;
    }
    SetDefaults();
    return false;
}

bool ScoreStore::ReadAndValidate(const char* path, ScoreFilePayload& out) {
    last_fres_ = f_open(&fil_, path, FA_READ);
    if (last_fres_ != FR_OK) {
        return false;
    }

    UINT bytes_read = 0;
    last_fres_ = f_read(&fil_, &io_buf_, sizeof(io_buf_), &bytes_read);
    f_close(&fil_);

    if (last_fres_ != FR_OK || bytes_read != sizeof(io_buf_)) {
        return false;
    }
    if (!ValidatePayload(io_buf_)) {
        return false;
    }

    out = io_buf_;
    return true;
}

bool ScoreStore::Load() {
    ScoreFilePayload loaded{};
    if (ReadAndValidate(kPrimaryPath, loaded)) {
        data_ = loaded;
        return true;
    }
    // Primary missing or corrupted (e.g., power loss mid-write): try backup
    if (ReadAndValidate(kBackupPath, loaded)) {
        data_ = loaded;
        return true;
    }
    return false;
}

bool ScoreStore::Save() {
    data_.magic   = kFileMagic;
    data_.version = kFileVersion;
    data_.crc32   = ComputeCrc32(
        reinterpret_cast<const uint8_t*>(&data_), kCrcPayloadBytes);

    io_buf_ = data_;

    // 1. Write complete payload to temporary file
    last_fres_ = f_open(&fil_, kTempPath, FA_CREATE_ALWAYS | FA_WRITE);
    if (last_fres_ != FR_OK) {
        return false;
    }

    UINT bytes_written = 0;
    last_fres_ = f_write(&fil_, &io_buf_, sizeof(io_buf_), &bytes_written);
    if (last_fres_ == FR_OK) {
        last_fres_ = f_sync(&fil_);
    }
    const FRESULT close_res = f_close(&fil_);
    if (last_fres_ == FR_OK) {
        last_fres_ = close_res;
    }

    if (last_fres_ != FR_OK || bytes_written != sizeof(io_buf_)) {
        f_unlink(kTempPath);
        return false;
    }

    // 2. Rotate existing primary -> backup (best-effort; ignore missing files)
    f_unlink(kBackupPath);
    f_rename(kPrimaryPath, kBackupPath);

    // 3. Promote temp -> primary
    last_fres_ = f_rename(kTempPath, kPrimaryPath);
    if (last_fres_ != FR_OK) {
        // Restore backup if promotion failed
        f_rename(kBackupPath, kPrimaryPath);
        return false;
    }

    return true;
}

bool ScoreStore::RecordRun(GameMode mode, uint32_t score, uint8_t level) {
    const uint8_t idx = ModeIndex(mode);
    ++data_.total_runs;

    if (score > data_.modes[idx].high_score) {
        data_.modes[idx].high_score = score;
    }
    if (level > data_.modes[idx].max_level) {
        data_.modes[idx].max_level = level;
    }
    if (score > data_.global_high_score) {
        data_.global_high_score = score;
    }
    if (level > data_.global_max_level) {
        data_.global_max_level = level;
    }

    return Save();
}

bool ScoreStore::PollAndSave(const UiSnapshot& ui) {
    if (ui.high_score_dirty == last_saved_seq_) {
        return false;
    }
    // Advance sequence regardless of SD presence so a missing card doesn't spin writes
    last_saved_seq_ = ui.high_score_dirty;
    return RecordRun(ui.mode, ui.total_score, ui.level);
}

bool ScoreStore::Reset() {
    SetDefaults();
    return Save();
}

uint32_t ScoreStore::GetHighScore(GameMode mode) const {
    return data_.modes[ModeIndex(mode)].high_score;
}

uint8_t ScoreStore::GetMaxLevel(GameMode mode) const {
    return data_.modes[ModeIndex(mode)].max_level;
}

} // namespace ghost
