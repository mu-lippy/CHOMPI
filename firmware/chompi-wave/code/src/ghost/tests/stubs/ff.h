#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

using UINT = unsigned int;

enum FRESULT : uint8_t {
    FR_OK = 0,
    FR_DISK_ERR,
    FR_NO_FILE,
    FR_DENIED
};

constexpr uint8_t FA_READ          = 0x01;
constexpr uint8_t FA_WRITE         = 0x02;
constexpr uint8_t FA_CREATE_ALWAYS = 0x08;

struct FIL {
    FILE* fp = nullptr;
};

inline void ff_host_map_path(const char* path, char* out, size_t out_cap) {
    const char* name = (path && path[0] == '/') ? (path + 1) : (path ? path : "null");
    std::snprintf(out, out_cap, "/tmp/chompi_test_%s", name);
}

inline FRESULT f_open(FIL* fp, const char* path, uint8_t mode) {
    if (!fp || !path) return FR_DISK_ERR;
    char mapped[256];
    ff_host_map_path(path, mapped, sizeof(mapped));
    const char* fmode = (mode & FA_WRITE) ? "wb" : "rb";
    fp->fp = std::fopen(mapped, fmode);
    return fp->fp ? FR_OK : FR_NO_FILE;
}

inline FRESULT f_read(FIL* fp, void* buff, UINT btr, UINT* br) {
    if (!fp || !fp->fp || !buff || !br) return FR_DISK_ERR;
    *br = static_cast<UINT>(std::fread(buff, 1, btr, fp->fp));
    return std::ferror(fp->fp) ? FR_DISK_ERR : FR_OK;
}

inline FRESULT f_write(FIL* fp, const void* buff, UINT btw, UINT* bw) {
    if (!fp || !fp->fp || !buff || !bw) return FR_DISK_ERR;
    *bw = static_cast<UINT>(std::fwrite(buff, 1, btw, fp->fp));
    return (*bw == btw && !std::ferror(fp->fp)) ? FR_OK : FR_DISK_ERR;
}

inline FRESULT f_sync(FIL* fp) {
    if (!fp || !fp->fp) return FR_DISK_ERR;
    return (std::fflush(fp->fp) == 0) ? FR_OK : FR_DISK_ERR;
}

inline FRESULT f_close(FIL* fp) {
    if (!fp || !fp->fp) return FR_OK;
    const int rc = std::fclose(fp->fp);
    fp->fp = nullptr;
    return (rc == 0) ? FR_OK : FR_DISK_ERR;
}

inline FRESULT f_unlink(const char* path) {
    if (!path) return FR_DISK_ERR;
    char mapped[256];
    ff_host_map_path(path, mapped, sizeof(mapped));
    return (std::remove(mapped) == 0) ? FR_OK : FR_NO_FILE;
}

inline FRESULT f_rename(const char* old_path, const char* new_path) {
    if (!old_path || !new_path) return FR_DISK_ERR;
    char src[256], dst[256];
    ff_host_map_path(old_path, src, sizeof(src));
    ff_host_map_path(new_path, dst, sizeof(dst));
    return (std::rename(src, dst) == 0) ? FR_OK : FR_NO_FILE;
}
