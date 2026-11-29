// cdfs.h - Read-only ISO9660 filesystem reader for BIN/CUE CD images.
//
// COMBATII.EXE reaches CD files through MSCDEX drive assignment:
//   sub_5A8C3 / sub_5ACF3  query MSCDEX (INT 2Fh AX=1500h) for the first CD drive letter
//   sub_49703              records CWD (unk_FB2D1) and "<CD_DRIVE>:\\GENESIS2\\" (byte_FB1D2)
//   sub_4981D(dir, file)   opens CWD\<dir><file> first; on failure opens <CD>\GENESIS2\<dir><file>
//
// This module mounts the first MODE1/2352 data track of GENESIS2.cue/GENESIS2.bin in the
// current working directory (matching Cdda::init) and exposes case-insensitive ISO9660 access.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct SDL_RWops;
struct CdfsFile;

struct CdfsDirEntry {
    std::string name;
    std::uint32_t size = 0;
    bool is_dir = false;
};

class Cdfs {
public:
    // Open the BIN/CUE image and mount its first MODE1/2352 ISO9660 data track.
    // cue_path is resolved against the current working directory (default: "GENESIS2.cue").
    static bool init(const char* cue_path = "GENESIS2.cue");
    static void shutdown();
    static bool is_open() noexcept;
    static const char* last_error() noexcept;

    static int track_count() noexcept;
    static int data_track() noexcept; // 1-based track number, or 0 if unavailable

    // Case-insensitive ISO9660 path operations ('/' and '\\' both accepted, e.g. "GENESIS2/SCENARIO/IM05.MAP").
    static CdfsFile* open_file(const char* path);
    static std::size_t read(void* ptr, std::size_t size, std::size_t count, CdfsFile* f);
    static int seek(CdfsFile* f, std::int64_t offset, int whence);
    static std::int64_t tell(const CdfsFile* f);
    static std::int64_t size(const CdfsFile* f);
    static bool eof(const CdfsFile* f);
    static int getc_file(CdfsFile* f);
    static char* gets_file(char* buf, int n, CdfsFile* f);
    static int close_file(CdfsFile* f);

    static bool stat(const char* path, CdfsDirEntry* out);
    static bool exists(const char* path);
    static bool list_dir(const char* path, std::vector<CdfsDirEntry>& out);

    // Read an entire file from the CD image into `out`.
    static bool read_file(const char* path, std::vector<std::uint8_t>& out);

    // Read-only SDL_RWops wrapper. Close before Cdfs::shutdown() for normal lifetime.
    static SDL_RWops* rw_from_file(const char* path);

    Cdfs() = delete;
};
