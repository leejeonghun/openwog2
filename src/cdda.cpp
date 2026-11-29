// cdda.cpp - CD-DA playback from a BIN/CUE image (see cdda.h for the COMBATII mapping).
#include "cdda.h"
#include "audio.h"

#include <SDL.h>
#include <SDL_mixer.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#ifndef _WIN32
#include <sys/types.h>
#endif

namespace {

constexpr std::uint32_t kRawSector     = 2352;            // MODE1/2352 and AUDIO sector size
constexpr std::uint32_t kSectorFrames  = kRawSector / 4;  // 588 stereo 16-bit frames
constexpr std::uint32_t kFramesPerSec  = 75;              // CD MSF frame rate
constexpr std::uint32_t kCdFreq        = 44100;           // Red Book sample rate
constexpr std::uint32_t kReadAhead     = 32;              // sectors held by the audio buffer

namespace fs = std::filesystem;

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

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
        if (is_space(line[i])) { ++i; continue; }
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

// "mm:ss:ff" -> sectors (frames)
std::optional<std::uint32_t> parse_msf(std::string_view s) {
    std::uint32_t v[3] = {0, 0, 0};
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

// The cue names its bin file in the case it was authored with; the Linux file system is not
// case insensitive, so look the name up again ignoring case.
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

struct Track {
    int number = 0;
    bool audio = false;
    std::size_t file = 0;                       // files[] index
    std::uint32_t index01 = 0;                  // sector inside that bin file
    bool has_index01 = false;
    std::optional<std::uint32_t> index00;
    std::uint32_t pregap = 0;
    std::uint32_t length = 0;                   // sectors from INDEX 01 to the track end
};

struct State {
    bool ready = false;
    std::string cue_path;
    std::vector<std::string> files;
    std::vector<Track> tracks;
    std::vector<std::uint8_t> buffer;

    // audio thread (music_hook) <-> game thread, guarded by mtx
    std::mutex mtx;
    std::FILE* fp = nullptr;                    // audio-thread handle for the playing track
    const Track* playing = nullptr;
    bool loop = false;
    bool active = false;
    bool hook_installed = false;
    std::uint64_t pos_q32 = 0;                  // source stereo frame position, 32.32 fixed
    std::uint32_t buf_start = 0;                // first sector in buffer
    std::uint32_t buf_count = 0;
    int mix_freq = 0;
    std::uint16_t mix_fmt = 0;
    int mix_ch = 0;
};

State& state() {
    static State s;
    return s;
}

void close_file(State& s) {
    if (s.fp) {
        std::fclose(s.fp);
        s.fp = nullptr;
    }
    s.buf_start = 0;
    s.buf_count = 0;
}

// sector: counted from the track's INDEX 01. Raw 2352-byte sectors.
bool read_sectors(State& s, std::uint32_t sector, std::uint32_t count) {
    if (!s.fp || !s.playing || count == 0 || sector >= s.playing->length) return false;
    count = std::min(count, s.playing->length - sector);
    const std::int64_t off =
        (static_cast<std::int64_t>(s.playing->index01) + sector) * kRawSector;
#ifdef _WIN32
    if (_fseeki64(s.fp, off, SEEK_SET) != 0) return false;
#else
    if (fseeko(s.fp, static_cast<off_t>(off), SEEK_SET) != 0) return false;
#endif
    if (std::fread(s.buffer.data(), kRawSector, count, s.fp) != count) return false;
    s.buf_start = sector;
    s.buf_count = count;
    return true;
}

bool sample_at(State& s, std::uint32_t frame, std::int32_t& left, std::int32_t& right) {
    const std::uint32_t sector = frame / kSectorFrames;
    if (sector < s.buf_start || sector >= s.buf_start + s.buf_count) {
        if (!read_sectors(s, sector, kReadAhead)) return false;
    }
    const std::size_t off =
        static_cast<std::size_t>(frame - s.buf_start * kSectorFrames) * 4u;
    left  = static_cast<std::int16_t>(static_cast<std::uint16_t>(
        s.buffer[off] | (s.buffer[off + 1] << 8)));
    right = static_cast<std::int16_t>(static_cast<std::uint16_t>(
        s.buffer[off + 2] | (s.buffer[off + 3] << 8)));
    return true;
}

void write16(std::uint8_t*& p, std::int16_t v, bool msb_first) {
    const auto u = static_cast<std::uint16_t>(v);
    *p++ = static_cast<std::uint8_t>(msb_first ? (u >> 8) : (u & 0xFF));
    *p++ = static_cast<std::uint8_t>(msb_first ? (u & 0xFF) : (u >> 8));
}

// Mix_HookMusic callback: fill `len` bytes of the mixer format from the CD track. The
// callback must write the whole stream, so it starts by clearing it.
void SDLCALL music_hook(void* /*udata*/, Uint8* stream, int len) {
    State& s = state();
    std::memset(stream, 0, static_cast<std::size_t>(len));

    std::lock_guard<std::mutex> lock(s.mtx);
    if (!s.active || !s.playing || !s.fp || s.mix_freq <= 0 || s.mix_ch <= 0) return;
    if (s.mix_fmt != AUDIO_S16LSB && s.mix_fmt != AUDIO_S16MSB) return;

    const std::size_t frame_bytes = static_cast<std::size_t>(s.mix_ch) * 2u;
    const std::size_t out_frames = static_cast<std::size_t>(len) / frame_bytes;
    const bool msb_first = s.mix_fmt == AUDIO_S16MSB;
    const std::uint64_t step =
        (static_cast<std::uint64_t>(kCdFreq) << 32) / static_cast<std::uint64_t>(s.mix_freq);
    const std::uint64_t total_frames =
        static_cast<std::uint64_t>(s.playing->length) * kSectorFrames;
    const std::uint64_t total_q32 = total_frames << 32;

    std::uint8_t* out = stream;
    for (std::size_t i = 0; i < out_frames; ++i) {
        if (s.pos_q32 >= total_q32) {
            if (!s.loop) { s.active = false; break; }
            // sub_5AA81 loc_5AAC6 restart: replay from the track's first sector.
            s.pos_q32 = 0;
            s.buf_start = 0;
            s.buf_count = 0;
        }

        const auto f0 = static_cast<std::uint32_t>(s.pos_q32 >> 32);
        const auto frac = static_cast<std::uint32_t>(s.pos_q32);
        std::int32_t a0 = 0, a1 = 0;
        if (!sample_at(s, f0, a0, a1)) { s.active = false; break; }

        std::uint32_t f1 = f0 + 1;
        if (f1 >= total_frames) f1 = s.loop ? 0 : f0;
        std::int32_t b0 = a0, b1 = a1;
        if (f1 != f0) sample_at(s, f1, b0, b1);

        const std::int32_t l =
            a0 + static_cast<std::int32_t>((static_cast<std::int64_t>(b0 - a0) * frac) >> 32);
        const std::int32_t r =
            a1 + static_cast<std::int32_t>((static_cast<std::int64_t>(b1 - a1) * frac) >> 32);

        // CDDA is stereo. Mono is averaged; with more than two channels only the front pair
        // carries the CD and the rest stays silent, which is SDL's own stereo upmix layout
        // (duplicating the right channel into centre/LFE/surround would be heard as a
        // misplaced source on a 5.1 device).
        if (s.mix_ch == 1) {
            write16(out, static_cast<std::int16_t>((l + r) / 2), msb_first);
        } else {
            write16(out, static_cast<std::int16_t>(l), msb_first);
            write16(out, static_cast<std::int16_t>(r), msb_first);
            for (int c = 2; c < s.mix_ch; ++c) write16(out, 0, msb_first);
        }
        s.pos_q32 += step;
    }
}

} // namespace

bool Cdda::init(const char* cue_path) {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mtx);
        if (s.ready) return true;
        // A previous shutdown() or failed attempt may have run: start from an empty table.
        s.files.clear();
        s.tracks.clear();
        s.buffer.clear();
        s.ready = false;
    }

    // The hook needs an open SDL_mixer device; Audio::init() opens it at 44100 Hz S16 stereo
    // (the CD-DA rate) and is idempotent.
    if (!Audio::init()) {
        std::fprintf(stderr, "CD: warning: mixer unavailable, CD audio disabled\n");
        return false;
    }
    int freq = 0, channels = 0;
    Uint16 fmt = 0;
    if (!Mix_QuerySpec(&freq, &fmt, &channels)) {
        std::fprintf(stderr, "CD: warning: Mix_QuerySpec failed, CD audio disabled\n");
        return false;
    }
    if ((fmt != AUDIO_S16LSB && fmt != AUDIO_S16MSB) || channels < 1) {
        std::fprintf(stderr,
                     "CD: warning: mixer format 0x%04x/%d ch is not 16-bit PCM, CD audio disabled\n",
                     static_cast<unsigned>(fmt), channels);
        return false;
    }

    s.cue_path = cue_path ? cue_path : "GENESIS2.cue";
    const fs::path cue = resolve_case(fs::path(s.cue_path));
    std::FILE* cf = std::fopen(cue.string().c_str(), "rb");
    if (!cf) {
        std::fprintf(stderr, "CD: warning: cannot open '%s' in the working directory, CD audio disabled\n",
                     s.cue_path.c_str());
        return false;
    }
    std::string text;
    {
        char buf[4096];
        std::size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof buf, cf)) > 0) text.append(buf, n);
        std::fclose(cf);
    }
    if (!text.empty() && text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3); // UTF-8 BOM

    // ---- cue parse (TRACK / INDEX / PREGAP; the rest is ignored) ----
    const fs::path base = cue.has_parent_path() ? cue.parent_path() : fs::path{"."};
    std::optional<std::size_t> cur_file;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        auto end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string_view line(text.data() + pos, end - pos);
        pos = end + 1;

        const auto tok = tokenize(line);
        if (tok.empty()) continue;
        const auto cmd = upper(tok[0]);

        if (cmd == "FILE") {
            if (tok.size() < 3 || !iequals(tok.back(), "BINARY")) {
                std::fprintf(stderr, "CD: warning: unsupported cue FILE line\n");
                return false;
            }
            s.files.push_back((base / fs::path(tok[1])).string());
            cur_file = s.files.size() - 1;
        } else if (cmd == "TRACK") {
            if (tok.size() < 3 || !cur_file) {
                std::fprintf(stderr, "CD: warning: bad cue TRACK line\n");
                return false;
            }
            Track t;
            const auto n = to_int<int>(tok[1]);
            if (!n) {
                std::fprintf(stderr, "CD: warning: bad cue track number '%s'\n", tok[1].c_str());
                return false;
            }
            t.number = *n;
            t.file = *cur_file;
            if (iequals(tok[2], "AUDIO")) t.audio = true;
            else if (iequals(tok[2], "MODE1/2352")) t.audio = false;
            else {
                std::fprintf(stderr, "CD: warning: unsupported cue track mode '%s'\n", tok[2].c_str());
                return false;
            }
            s.tracks.push_back(t);
        } else if (cmd == "INDEX") {
            if (tok.size() < 3 || s.tracks.empty()) {
                std::fprintf(stderr, "CD: warning: bad cue INDEX line\n");
                return false;
            }
            const auto idx = to_int<int>(tok[1]);
            const auto msf = parse_msf(tok[2]);
            if (!idx || !msf) {
                std::fprintf(stderr, "CD: warning: bad cue INDEX value '%s'\n", tok[2].c_str());
                return false;
            }
            if (*idx == 0) s.tracks.back().index00 = *msf;
            else if (*idx == 1) {
                s.tracks.back().index01 = *msf;
                s.tracks.back().has_index01 = true;
            }
        } else if (cmd == "PREGAP") {
            if (tok.size() < 2 || s.tracks.empty()) continue;
            if (const auto msf = parse_msf(tok[1])) s.tracks.back().pregap = *msf;
        }
    }

    if (s.tracks.empty()) {
        std::fprintf(stderr, "CD: warning: '%s' has no tracks\n", s.cue_path.c_str());
        return false;
    }
    for (const auto& t : s.tracks) {
        if (!t.has_index01) {
            std::fprintf(stderr, "CD: warning: cue track %d has no INDEX 01\n", t.number);
            return false;
        }
    }

    // ---- track lengths: INDEX 01 to the next track's INDEX 01 (or the end of the bin) ----
    std::vector<std::uint32_t> file_sectors;
    for (auto& path : s.files) {
        // Resolve once here: play_track() reopens these paths, and the cue may spell a name
        // in a different case than the file on disk (Linux is case sensitive).
        path = resolve_case(path).string();
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (ec) {
            std::fprintf(stderr, "CD: warning: cannot stat '%s'\n", path.c_str());
            return false;
        }
        file_sectors.push_back(static_cast<std::uint32_t>(size / kRawSector));
    }
    for (std::size_t i = 0; i < s.tracks.size(); ++i) {
        Track& t = s.tracks[i];
        // sub_5AE4A reads the MSCDEX TOC, whose track start is INDEX 01: sub_5AEB5 plays
        // from a track's start address to the next track's start, so any INDEX 00 pregap
        // belongs to the gap and is not part of the track.
        std::uint32_t end = file_sectors[t.file];
        if (i + 1 < s.tracks.size() && s.tracks[i + 1].file == t.file) {
            end = s.tracks[i + 1].index01;
        }
        if (end < t.index01 || t.index01 > file_sectors[t.file]) {
            std::fprintf(stderr, "CD: warning: track %d lies outside its bin file\n", t.number);
            return false;
        }
        t.length = end - t.index01;
    }

    std::lock_guard<std::mutex> lock(s.mtx);
    s.buffer.assign(static_cast<std::size_t>(kReadAhead) * kRawSector, 0);
    s.mix_freq = freq;
    s.mix_fmt = fmt;
    s.mix_ch = channels;
    s.ready = true;

    int audio = 0;
    int first = 0, last = 0;
    for (const auto& t : s.tracks) {
        if (!t.audio || t.length == 0) continue;
        if (audio++ == 0) first = t.number;
        last = t.number;
    }
    if (audio == 0) {
        std::fprintf(stderr, "CD: warning: '%s' has no AUDIO tracks\n", s.cue_path.c_str());
        s.ready = false;
        return false;
    }
    std::fprintf(stderr,
                 "CD: '%s' ready: %d audio tracks (track %d..%d), mixer %d Hz 0x%04x %d ch\n",
                 s.cue_path.c_str(), audio, first, last, freq,
                 static_cast<unsigned>(fmt), channels);
    return true;
}

void Cdda::shutdown() {
    State& s = state();
    // Remove the hook before taking mtx: Mix_HookMusic waits for a running callback, and the
    // callback takes mtx. Holding it here would deadlock against the audio thread.
    if (s.hook_installed) {
        Mix_HookMusic(nullptr, nullptr); // returns after the callback has finished
        s.hook_installed = false;
    }
    {
        std::lock_guard<std::mutex> lock(s.mtx);
        if (s.active) std::fprintf(stderr, "CD: stop (sub_5AF1B)\n");
        s.active = false;
        s.playing = nullptr;
        s.loop = false;
        close_file(s);
        s.ready = false;
    }
}

bool Cdda::play_track(int track, bool loop) {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mtx);
        if (!s.ready) return false;

        const Track* t = nullptr;
        for (const auto& cand : s.tracks) {
            if (cand.number == track && cand.audio) t = &cand;
        }
        if (!t || t->length == 0) {
            std::fprintf(stderr, "CD: warning: track %d is not a playable audio track\n", track);
            return false;
        }

        close_file(s);
        // Do not leave the previous track marked active if the new FILE cannot be opened.
        s.active = false;
        s.playing = nullptr;
        s.loop = false;
        s.fp = std::fopen(s.files[t->file].c_str(), "rb");
        if (!s.fp) {
            std::fprintf(stderr, "CD: warning: cannot open '%s'\n", s.files[t->file].c_str());
            return false;
        }
        s.playing = t;
        s.loop = loop;
        s.active = true;
        s.pos_q32 = 0;
    }
    // Install the hook outside mtx (see Cdda::shutdown). Playback starts at once; the first
    // callback only sees the already-published state above.
    if (!s.hook_installed) {
        Mix_HookMusic(music_hook, nullptr);
        s.hook_installed = true;
    }
    std::fprintf(stderr, "CD: play track=%d loop=%d (sub_5AEB5)\n", track, loop ? 1 : 0);
    return true;
}

void Cdda::stop() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mtx);
    if (s.active) std::fprintf(stderr, "CD: stop (sub_5AF1B)\n");
    s.active = false;
    s.playing = nullptr;
    s.loop = false;
    close_file(s);
}

bool Cdda::is_playing() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mtx);
    return s.active;
}

int Cdda::current_track() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mtx);
    return s.playing ? s.playing->number : 0;
}
