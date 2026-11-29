// cdfs.cpp - ISO9660 filesystem reader for BIN/CUE CD images.
#include "cdfs.h"

#include <SDL.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#ifndef _WIN32
#include <sys/types.h>
#endif

struct CdfsFile {
    std::uint32_t lba = 0;   // data-track relative sector
    std::uint32_t size = 0;
    std::uint64_t pos = 0;
    bool eof = false;
};

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kRawSize = 2352;
constexpr std::size_t kUserSize = 2048;
constexpr std::size_t kUserOffset = 16;       // sync (12) + header (4)
constexpr std::uint32_t kFramesPerSec = 75;
constexpr std::uint32_t kBulkChunk = 16;

enum class TrackMode { Mode1, Audio };

struct Track {
    int number = 0;
    TrackMode mode = TrackMode::Audio;
    std::size_t file = 0;
    std::uint32_t index01 = 0;
    std::optional<std::uint32_t> index00;
    std::uint32_t pregap = 0;
    std::uint32_t length = 0;
    std::uint32_t start_lba = 0;
    bool has_index01 = false;
};

struct DirRec {
    std::string name;
    std::uint32_t lba = 0;
    std::uint32_t size = 0;
    bool is_dir = false;
};

bool is_space(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(a[i])) !=
            std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string upper(std::string_view s) {
    std::string r(s);
    for (char& c : r) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

std::vector<std::string> tokenize(std::string_view line) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < line.size()) {
        if (is_space(line[i])) {
            ++i;
            continue;
        }
        std::string tok;
        if (line[i] == '"') {
            ++i;
            while (i < line.size() && line[i] != '"') tok += line[i++];
            if (i < line.size()) ++i;
        } else {
            while (i < line.size() && !is_space(line[i])) tok += line[i++];
        }
        out.push_back(std::move(tok));
    }
    return out;
}

template <typename T>
std::optional<T> to_int(std::string_view s) {
    T v{};
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

std::optional<std::uint32_t> parse_msf(std::string_view s) {
    std::array<std::uint32_t, 3> v{};
    for (int i = 0; i < 3; ++i) {
        const auto pos = s.find(':');
        if (i < 2 && pos == std::string_view::npos) return std::nullopt;
        const auto n = to_int<std::uint32_t>(s.substr(0, pos));
        if (!n) return std::nullopt;
        v[i] = *n;
        if (i < 2) s.remove_prefix(pos + 1);
    }
    if (v[1] >= 60 || v[2] >= kFramesPerSec) return std::nullopt;
    return (v[0] * 60 + v[1]) * kFramesPerSec + v[2];
}

fs::path resolve_case(const fs::path& p) {
    std::error_code ec;
    if (fs::exists(p, ec)) return p;
    const auto dir = p.has_parent_path() ? p.parent_path() : fs::path{"."};
    const auto want = p.filename().string();
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (iequals(e.path().filename().string(), want)) return e.path();
    }
    return p;
}

struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f) std::fclose(f);
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

int seek64(std::FILE* f, std::int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, static_cast<off_t>(off), SEEK_SET);
#endif
}

class BinFiles {
public:
    void init(const std::vector<std::string>* paths) {
        paths_ = paths;
        handles_.clear();
        handles_.resize(paths ? paths->size() : 0);
        chunk_.resize(kBulkChunk * kRawSize);
    }

    void reset() {
        paths_ = nullptr;
        handles_.clear();
        chunk_.clear();
    }

    bool read_raw(const Track& t, std::uint32_t rel, std::uint32_t count, void* out) {
        if (count == 0) return true;
        if (rel > t.length || count > t.length - rel) return false;
        std::FILE* f = get(t.file);
        if (!f) return false;
        const auto off = (static_cast<std::int64_t>(t.index01) + rel) *
                         static_cast<std::int64_t>(kRawSize);
        if (seek64(f, off) != 0) return false;
        return std::fread(out, kRawSize, count, f) == count;
    }

    bool read_user(const Track& t, std::uint32_t rel, std::uint32_t count, void* out) {
        static constexpr std::array<std::uint8_t, 12> kSync{
            0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
        };
        auto* dst = static_cast<std::uint8_t*>(out);
        while (count > 0) {
            const std::uint32_t n = std::min(count, kBulkChunk);
            if (!read_raw(t, rel, n, chunk_.data())) return false;
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint8_t* s = chunk_.data() + i * kRawSize;
                if (std::memcmp(s, kSync.data(), kSync.size()) != 0) return false;
                if (s[15] != 1) return false; // MODE1 only
                std::memcpy(dst, s + kUserOffset, kUserSize);
                dst += kUserSize;
            }
            rel += n;
            count -= n;
        }
        return true;
    }

private:
    std::FILE* get(std::size_t idx) {
        if (!paths_ || idx >= handles_.size()) return nullptr;
        auto& h = handles_[idx];
        if (!h) h.reset(std::fopen((*paths_)[idx].c_str(), "rb"));
        return h.get();
    }

    const std::vector<std::string>* paths_ = nullptr;
    std::vector<FilePtr> handles_;
    std::vector<std::uint8_t> chunk_;
};

struct State {
    std::recursive_mutex mtx;
    std::string error;
    std::string cue_path;
    bool opened = false;
    std::uint64_t generation = 0;

    std::vector<std::string> files;
    std::vector<Track> tracks;
    const Track* data_track = nullptr;

    BinFiles data_io;
    DirRec root;
    std::unordered_map<std::uint32_t, std::vector<DirRec>> dir_cache;
    std::array<std::uint8_t, kUserSize> sec{};
    std::uint32_t sec_lba = ~0u;
    std::vector<std::unique_ptr<CdfsFile>> handles;

    bool fail(const char* fmt, ...) {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        error = buf;
        return false;
    }

    void clear_image_state() {
        opened = false;
        ++generation;
        cue_path.clear();
        handles.clear();
        dir_cache.clear();
        data_io.reset();
        files.clear();
        tracks.clear();
        data_track = nullptr;
        root = DirRec{};
        sec_lba = ~0u;
    }

    bool parse_cue(std::string_view text, const fs::path& base_dir) {
        std::optional<std::size_t> cur_file;
        std::size_t pos = 0;
        bool first = true;
        while (pos <= text.size()) {
            auto end = text.find('\n', pos);
            if (end == std::string_view::npos) end = text.size();
            std::string_view line = text.substr(pos, end - pos);
            pos = end + 1;
            if (first) {
                if (line.starts_with("\xEF\xBB\xBF")) line.remove_prefix(3); // UTF-8 BOM
                first = false;
            }

            const auto tok = tokenize(line);
            if (tok.empty()) continue;
            const auto cmd = upper(tok[0]);

            if (cmd == "FILE") {
                if (tok.size() < 3) return fail("cue: bad FILE line");
                if (!iequals(tok.back(), "BINARY"))
                    return fail("cue: unsupported FILE type '%s'", tok.back().c_str());
                files.push_back((base_dir / fs::path(tok[1])).string());
                cur_file = files.size() - 1;
            } else if (cmd == "TRACK") {
                if (tok.size() < 3 || !cur_file) return fail("cue: bad TRACK line");
                Track t;
                const auto n = to_int<int>(tok[1]);
                if (!n) return fail("cue: bad track number '%s'", tok[1].c_str());
                t.number = *n;
                t.file = *cur_file;
                if (iequals(tok[2], "AUDIO")) t.mode = TrackMode::Audio;
                else if (iequals(tok[2], "MODE1/2352")) t.mode = TrackMode::Mode1;
                else return fail("cue: unsupported track mode '%s'", tok[2].c_str());
                tracks.push_back(t);
            } else if (cmd == "INDEX") {
                if (tok.size() < 3 || tracks.empty()) return fail("cue: bad INDEX line");
                const auto idx = to_int<int>(tok[1]);
                const auto msf = parse_msf(tok[2]);
                if (!idx || !msf) return fail("cue: bad INDEX value");
                if (*idx == 0) tracks.back().index00 = *msf;
                else if (*idx == 1) {
                    tracks.back().index01 = *msf;
                    tracks.back().has_index01 = true;
                }
            } else if (cmd == "PREGAP") {
                if (tok.size() < 2 || tracks.empty()) return fail("cue: bad PREGAP line");
                const auto msf = parse_msf(tok[1]);
                if (!msf) return fail("cue: bad PREGAP value");
                tracks.back().pregap = *msf;
            }
        }

        if (tracks.empty()) return fail("cue: no tracks");
        for (const auto& t : tracks) {
            if (!t.has_index01) return fail("cue: track %d has no INDEX 01", t.number);
        }
        return true;
    }

    bool resolve_lengths() {
        std::vector<std::uint32_t> file_sectors;
        for (auto& path : files) {
            path = resolve_case(path).string();
            std::error_code ec;
            const auto sz = fs::file_size(path, ec);
            if (ec) return fail("cannot open bin file: %s", path.c_str());
            file_sectors.push_back(static_cast<std::uint32_t>(sz / kRawSize));
        }

        std::uint32_t files_before = 0;
        std::uint32_t pregaps = 0;
        std::optional<std::size_t> prev;
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            auto& t = tracks[i];
            if (prev != t.file) {
                if (prev) files_before += file_sectors[*prev];
                prev = t.file;
            }
            pregaps += t.pregap;
            t.start_lba = files_before + pregaps + t.index01;

            std::uint32_t end = file_sectors[t.file];
            if (i + 1 < tracks.size() && tracks[i + 1].file == t.file) {
                end = tracks[i + 1].index00.value_or(tracks[i + 1].index01);
            }
            if (end < t.index01 || t.index01 > file_sectors[t.file]) {
                return fail("track %d is outside of its bin file", t.number);
            }
            t.length = end - t.index01;
        }
        return true;
    }

    static bool parse_record(const std::uint8_t* r, std::size_t rsize, DirRec& out) {
        if (rsize < 34) return false;
        const std::size_t len = r[0];
        if (len < 34 || len > rsize) return false;
        auto u32 = [&](std::size_t o) -> std::uint32_t {
            return static_cast<std::uint32_t>(r[o]) |
                   (static_cast<std::uint32_t>(r[o + 1]) << 8) |
                   (static_cast<std::uint32_t>(r[o + 2]) << 16) |
                   (static_cast<std::uint32_t>(r[o + 3]) << 24);
        };
        const std::size_t name_len = r[32];
        if (33 + name_len > len) return false;

        out.lba = u32(2);
        out.size = u32(10);
        out.is_dir = (r[25] & 0x02) != 0;
        if (name_len == 1 && r[33] == 0) {
            out.name = ".";
        } else if (name_len == 1 && r[33] == 1) {
            out.name = "..";
        } else {
            out.name.assign(reinterpret_cast<const char*>(r + 33), name_len);
            if (const auto semi = out.name.find(';'); semi != std::string::npos) {
                out.name.resize(semi);
            }
            if (!out.name.empty() && out.name.back() == '.') {
                out.name.pop_back();
            }
        }
        return true;
    }

    bool mount_iso() {
        std::array<std::uint8_t, kUserSize> s{};
        for (std::uint32_t lba = 16; lba < 16 + 32; ++lba) {
            if (!data_io.read_user(*data_track, lba, 1, s.data())) {
                return fail("cannot read volume descriptor (track %d)", data_track->number);
            }
            if (std::memcmp(s.data() + 1, "CD001", 5) != 0) {
                return fail("no ISO9660 signature");
            }
            const unsigned type = s[0];
            if (type == 1) {
                if (!parse_record(s.data() + 156, 34, root) || !root.is_dir) {
                    return fail("bad root directory record");
                }
                root.name.clear();
                return true;
            }
            if (type == 255) break;
        }
        return fail("primary volume descriptor not found");
    }

    const std::vector<DirRec>* read_dir(const DirRec& dir) {
        if (const auto it = dir_cache.find(dir.lba); it != dir_cache.end()) {
            return &it->second;
        }
        const std::uint32_t sectors = (dir.size + kUserSize - 1) / kUserSize;
        if (sectors == 0 || sectors > 4096) {
            fail("bad directory size");
            return nullptr;
        }
        std::vector<std::uint8_t> buf(static_cast<std::size_t>(sectors) * kUserSize);
        if (!data_io.read_user(*data_track, dir.lba, sectors, buf.data())) {
            fail("cannot read directory sectors");
            return nullptr;
        }

        std::vector<DirRec> entries;
        for (std::uint32_t i = 0; i < sectors; ++i) {
            const std::uint8_t* sector = buf.data() + static_cast<std::size_t>(i) * kUserSize;
            std::size_t off = 0;
            while (off < kUserSize) {
                const std::size_t len = sector[off];
                if (len == 0) break; // sector-end padding
                if (off + len > kUserSize) {
                    fail("directory record crosses sector boundary");
                    return nullptr;
                }
                DirRec r;
                if (parse_record(sector + off, len, r) && r.name != "." && r.name != "..") {
                    entries.push_back(std::move(r));
                }
                off += len;
            }
        }
        return &dir_cache.emplace(dir.lba, std::move(entries)).first->second;
    }

    bool lookup(std::string_view path, DirRec& out) {
        if (!opened || !data_track) return fail("image is not open or has no MODE1/2352 data track");
        DirRec cur = root;
        std::size_t i = 0;
        while (i < path.size()) {
            const auto j = path.find_first_of("/\\", i);
            const auto comp = path.substr(i, j == std::string_view::npos ? j : j - i);
            i = (j == std::string_view::npos) ? path.size() : j + 1;
            if (comp.empty() || comp == ".") continue;
            if (!cur.is_dir) {
                std::string p(path);
                return fail("not a directory in path: %s", p.c_str());
            }
            const auto* entries = read_dir(cur);
            if (!entries) return false;
            const auto it = std::find_if(entries->begin(), entries->end(), [&](const DirRec& e) {
                return iequals(e.name, comp);
            });
            if (it == entries->end()) {
                std::string p(path);
                return fail("not found: %s", p.c_str());
            }
            cur = *it;
        }
        out = std::move(cur);
        return true;
    }

    const std::uint8_t* load_sector(std::uint32_t lba) {
        if (sec_lba != lba) {
            if (!data_io.read_user(*data_track, lba, 1, sec.data())) {
                fail("sector read failed (lba %u)", lba);
                return nullptr;
            }
            sec_lba = lba;
        }
        return sec.data();
    }
};

State& state() {
    static State s;
    return s;
}

} // namespace

bool Cdfs::init(const char* cue_path) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);

    const std::string want_cue = cue_path ? cue_path : "GENESIS2.cue";
    if (s.opened && s.cue_path == want_cue) return true;

    s.clear_image_state();
    s.error.clear();
    if (want_cue.empty()) {
        s.fail("empty cue path");
        return false;
    }

    const fs::path cue = resolve_case(fs::path(want_cue));
    FilePtr cf(std::fopen(cue.string().c_str(), "rb"));
    if (!cf) {
        s.fail("cannot open cue file: %s", want_cue.c_str());
        std::fprintf(stderr, "CDFS: warning: cannot open '%s' in the working directory, CD filesystem disabled\n",
                     want_cue.c_str());
        return false;
    }

    std::string text;
    {
        char buf[4096];
        std::size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), cf.get())) > 0) {
            text.append(buf, n);
        }
    }

    const fs::path base = cue.has_parent_path() ? cue.parent_path() : fs::path{"."};
    if (!s.parse_cue(text, base) || !s.resolve_lengths()) {
        std::fprintf(stderr, "CDFS: warning: %s\n", s.error.c_str());
        s.clear_image_state();
        return false;
    }

    s.data_io.init(&s.files);

    const auto it = std::find_if(s.tracks.begin(), s.tracks.end(), [](const Track& t) {
        return t.mode == TrackMode::Mode1;
    });
    if (it == s.tracks.end()) {
        s.fail("image has no MODE1/2352 data track");
        std::fprintf(stderr, "CDFS: warning: %s\n", s.error.c_str());
        s.clear_image_state();
        return false;
    }

    s.data_track = &*it;
    if (!s.mount_iso()) {
        std::fprintf(stderr, "CDFS: warning: %s\n", s.error.c_str());
        s.clear_image_state();
        return false;
    }

    s.cue_path = want_cue;
    s.opened = true;
    std::fprintf(stderr, "CDFS: '%s' ready: data track %d (%u sectors)\n",
                 s.cue_path.c_str(), s.data_track->number, s.data_track->length);
    return true;
}

void Cdfs::shutdown() {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    s.clear_image_state();
    s.error.clear();
}

bool Cdfs::is_open() noexcept {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return s.opened;
}

const char* Cdfs::last_error() noexcept {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return s.error.c_str();
}

int Cdfs::track_count() noexcept {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return static_cast<int>(s.tracks.size());
}

int Cdfs::data_track() noexcept {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return s.data_track ? s.data_track->number : 0;
}

CdfsFile* Cdfs::open_file(const char* path) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    DirRec r;
    if (!path || !s.lookup(path, r)) return nullptr;
    if (r.is_dir) {
        s.fail("is a directory: %s", path);
        return nullptr;
    }
    auto f = std::make_unique<CdfsFile>();
    f->lba = r.lba;
    f->size = r.size;
    s.handles.push_back(std::move(f));
    return s.handles.back().get();
}

std::size_t Cdfs::read(void* ptr, std::size_t size, std::size_t count, CdfsFile* f) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    if (!f || !ptr || size == 0 || count == 0 || !s.opened || !s.data_track) return 0;
    if (count > SIZE_MAX / size) count = SIZE_MAX / size;

    const std::uint64_t want = static_cast<std::uint64_t>(size) * count;
    const std::uint64_t avail = (f->pos < f->size) ? (f->size - f->pos) : 0;
    const std::uint64_t n = std::min<std::uint64_t>(want, avail);
    auto* dst = static_cast<std::uint8_t*>(ptr);
    std::uint64_t done = 0;

    while (done < n) {
        const auto lba = f->lba + static_cast<std::uint32_t>(f->pos / kUserSize);
        const auto off = static_cast<std::size_t>(f->pos % kUserSize);
        const std::uint64_t left = n - done;

        if (off == 0 && left >= kUserSize) {
            const auto sectors = static_cast<std::uint32_t>(left / kUserSize);
            if (!s.data_io.read_user(*s.data_track, lba, sectors, dst + done)) {
                s.fail("read failed (lba %u)", lba);
                break;
            }
            const std::uint64_t bytes = static_cast<std::uint64_t>(sectors) * kUserSize;
            done += bytes;
            f->pos += bytes;
        } else {
            const std::uint8_t* sec_buf = s.load_sector(lba);
            if (!sec_buf) break;
            const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(left, kUserSize - off));
            std::memcpy(dst + done, sec_buf + off, chunk);
            done += chunk;
            f->pos += chunk;
        }
    }
    if (done < want) f->eof = true;
    return static_cast<std::size_t>(done / size);
}

int Cdfs::seek(CdfsFile* f, std::int64_t offset, int whence) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    if (!f) return -1;
    std::int64_t base = 0;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = static_cast<std::int64_t>(f->pos); break;
        case SEEK_END: base = f->size; break;
        default: return -1;
    }
    const auto np = base + offset;
    if (np < 0 || np > static_cast<std::int64_t>(f->size)) return -1;
    f->pos = static_cast<std::uint64_t>(np);
    f->eof = false;
    return 0;
}

std::int64_t Cdfs::tell(const CdfsFile* f) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return f ? static_cast<std::int64_t>(f->pos) : -1;
}

std::int64_t Cdfs::size(const CdfsFile* f) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return f ? static_cast<std::int64_t>(f->size) : -1;
}

bool Cdfs::eof(const CdfsFile* f) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    return !f || f->eof;
}

int Cdfs::getc_file(CdfsFile* f) {
    std::uint8_t c = 0;
    return read(&c, 1, 1, f) == 1 ? c : -1;
}

char* Cdfs::gets_file(char* buf, int n, CdfsFile* f) {
    if (!buf || n <= 0) return nullptr;
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    int i = 0;
    while (i < n - 1) {
        const int c = getc_file(f);
        if (c < 0) break;
        buf[i++] = static_cast<char>(c);
        if (c == '\n') break;
    }
    if (i == 0) return nullptr;
    buf[i] = '\0';
    return buf;
}

int Cdfs::close_file(CdfsFile* f) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    auto& h = s.handles;
    const auto it = std::find_if(h.begin(), h.end(), [f](const std::unique_ptr<CdfsFile>& p) {
        return p.get() == f;
    });
    if (it == h.end()) return -1;
    h.erase(it);
    return 0;
}

bool Cdfs::stat(const char* path, CdfsDirEntry* out) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    DirRec r;
    if (!path || !s.lookup(path, r)) return false;
    if (out) {
        out->name = r.name;
        out->size = r.size;
        out->is_dir = r.is_dir;
    }
    return true;
}

bool Cdfs::exists(const char* path) {
    return stat(path, nullptr);
}

bool Cdfs::list_dir(const char* path, std::vector<CdfsDirEntry>& out) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    DirRec r;
    if (!path || !s.lookup(path, r)) return false;
    if (!r.is_dir) return s.fail("not a directory: %s", path);
    const auto* entries = s.read_dir(r);
    if (!entries) return false;
    out.clear();
    out.reserve(entries->size());
    for (const auto& e : *entries) {
        out.push_back({e.name, e.size, e.is_dir});
    }
    return true;
}

bool Cdfs::read_file(const char* path, std::vector<std::uint8_t>& out) {
    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);
    out.clear();
    CdfsFile* f = open_file(path);
    if (!f) return false;
    const std::size_t sz = f->size;
    out.resize(sz);
    bool ok = true;
    if (sz > 0) {
        const std::size_t got = read(out.data(), 1, sz, f);
        ok = (got == sz);
    }
    close_file(f);
    if (!ok) out.clear();
    return ok;
}

SDL_RWops* Cdfs::rw_from_file(const char* path) {
    struct Ctx {
        std::uint64_t generation;
        CdfsFile* file;
    };

    State& s = state();
    std::lock_guard<std::recursive_mutex> lk(s.mtx);

    CdfsFile* f = open_file(path);
    if (!f) return nullptr;
    SDL_RWops* rw = SDL_AllocRW();
    if (!rw) {
        close_file(f);
        s.fail("SDL_AllocRW failed");
        return nullptr;
    }

    const std::uint64_t gen = s.generation;
    rw->type = SDL_RWOPS_UNKNOWN;
    rw->hidden.unknown.data1 = new Ctx{gen, f};
    rw->size = [](SDL_RWops* c) -> Sint64 {
        auto* x = static_cast<Ctx*>(c->hidden.unknown.data1);
        State& st = state();
        std::lock_guard<std::recursive_mutex> lock(st.mtx);
        if (!st.opened || st.generation != x->generation) return -1;
        return Cdfs::size(x->file);
    };
    rw->seek = [](SDL_RWops* c, Sint64 off, int whence) -> Sint64 {
        auto* x = static_cast<Ctx*>(c->hidden.unknown.data1);
        State& st = state();
        std::lock_guard<std::recursive_mutex> lock(st.mtx);
        if (!st.opened || st.generation != x->generation) return -1;
        const int w = (whence == RW_SEEK_SET) ? SEEK_SET :
                      (whence == RW_SEEK_CUR) ? SEEK_CUR : SEEK_END;
        return Cdfs::seek(x->file, off, w) == 0 ? Cdfs::tell(x->file) : -1;
    };
    rw->read = [](SDL_RWops* c, void* p, std::size_t sz, std::size_t n) -> std::size_t {
        auto* x = static_cast<Ctx*>(c->hidden.unknown.data1);
        State& st = state();
        std::lock_guard<std::recursive_mutex> lock(st.mtx);
        if (!st.opened || st.generation != x->generation) return 0;
        return Cdfs::read(p, sz, n, x->file);
    };
    rw->write = [](SDL_RWops*, const void*, std::size_t, std::size_t) -> std::size_t {
        SDL_SetError("CD image is read-only");
        return 0;
    };
    rw->close = [](SDL_RWops* c) -> int {
        auto* x = static_cast<Ctx*>(c->hidden.unknown.data1);
        {
            State& st = state();
            std::lock_guard<std::recursive_mutex> lock(st.mtx);
            if (st.opened && st.generation == x->generation) {
                Cdfs::close_file(x->file);
            }
        }
        delete x;
        SDL_FreeRW(c);
        return 0;
    };
    return rw;
}
