#include "audio.h"
#include "cdda.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>
#include <SDL.h>

bool Audio::initialized_ = false;
Mix_Chunk* Audio::current_chunk_ = nullptr;
int Audio::current_channel_ = -1;

// dword_1124B0 slots: 4F460 loads a sample into a slot and 4F4CD starts it later. The port
// keeps the decoded chunks alive for the process lifetime; 5CD0D stops the channel that is
// playing (it does not clear the loaded slot), and re-loading the same path is free.
static std::map<std::string, Mix_Chunk*> g_chunk_cache;

bool Audio::init() {
    if (initialized_) return true;

    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
            fprintf(stderr, "AUDIO: warning: SDL_InitSubSystem(AUDIO) failed: %s\n", SDL_GetError());
            return false;
        }
    }

    // 44100 Hz, 16-bit stereo, 2048-frame buffer. allowed_changes = 0 pins the mixer to this
    // format: otherwise SDL_mixer may adopt the output device's channel count (6 on a 5.1
    // Windows WASAPI device), and Mix_HookMusic would have to place the stereo CD samples in
    // a surround layout. With the format fixed, SDL converts the mixer output to the device,
    // and CD-DA is copied at its native Red Book rate without resampling. The 22050 Hz source
    // samples (VOC/MAGICSPR) are converted by SDL and Mix_LoadWAV_RW, so their pitch is kept.
    if (Mix_OpenAudioDevice(44100, MIX_DEFAULT_FORMAT, 2, 2048, nullptr, 0) < 0) {
        fprintf(stderr, "AUDIO: warning: Mix_OpenAudioDevice failed: %s\n", Mix_GetError());
        return false;
    }

    // 5CB97 searches channels 2..7 (maximum 6 SFX voices) and drops the sample when all are
    // busy; channels 0/1 stay free for the non-SFX paths.
    Mix_AllocateChannels(8);
    initialized_ = true;
    return true;
}

void Audio::shutdown() {
    if (!initialized_) return;
    // Mix_HookMusic must be removed while the mixer is still open; shutdown() waits for a
    // running callback, so do this before Mix_CloseAudio() and before freeing the chunks.
    Cdda::shutdown();
    stop();
    for (auto& kv : g_chunk_cache) {
        if (kv.second) Mix_FreeChunk(kv.second);
    }
    g_chunk_cache.clear();
    Mix_CloseAudio();
    initialized_ = false;
}

// ---- Convert raw 8-bit unsigned PCM (22050 Hz mono) to a Mix_Chunk (TTL.LST method) ----
static Mix_Chunk* load_raw_pcm_as_chunk(const uint8_t* pcm_data, size_t pcm_len,
                                        int src_rate = 22050, int src_channels = 1) {
    int mix_freq = 0;
    Uint16 mix_format = 0;
    int mix_channels = 0;

    if (!Mix_QuerySpec(&mix_freq, &mix_format, &mix_channels)) {
        fprintf(stderr, "AUDIO: warning: Mix_QuerySpec failed: %s\n", Mix_GetError());
        return nullptr;
    }

    SDL_AudioCVT cvt;
    if (SDL_BuildAudioCVT(&cvt, AUDIO_U8, src_channels, src_rate,
                          mix_format, mix_channels, mix_freq) < 0) {
        fprintf(stderr, "AUDIO: warning: SDL_BuildAudioCVT failed: %s\n", SDL_GetError());
        return nullptr;
    }

    cvt.len = (int)pcm_len;
    cvt.buf = (Uint8*)SDL_malloc(cvt.len * cvt.len_mult);
    if (!cvt.buf) return nullptr;

    memcpy(cvt.buf, pcm_data, pcm_len);

    if (SDL_ConvertAudio(&cvt) < 0) {
        fprintf(stderr, "AUDIO: warning: SDL_ConvertAudio failed: %s\n", SDL_GetError());
        SDL_free(cvt.buf);
        return nullptr;
    }

    Mix_Chunk* chunk = (Mix_Chunk*)SDL_malloc(sizeof(Mix_Chunk));
    if (!chunk) {
        SDL_free(cvt.buf);
        return nullptr;
    }

    chunk->allocated = 1;
    chunk->abuf = cvt.buf;
    chunk->alen = cvt.len_cvt;
    chunk->volume = MIX_MAX_VOLUME;

    return chunk;
}

// Decode a MAGICSPR/town sample. Three containers occur: RIFF, Creative VOC and headerless
// raw PCM behind a 0x40-byte header.
static Mix_Chunk* load_chunk_from_file(const std::string& filepath) {
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) {
        fprintf(stderr, "AUDIO: warning: Cannot open file '%s'\n", filepath.c_str());
        return nullptr;
    }

    fseek(fp, 0, SEEK_END);
    long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    std::vector<uint8_t> buffer((size_t)(file_size > 0 ? file_size : 0));
    if (file_size <= 0 || fread(buffer.data(), 1, (size_t)file_size, fp) != (size_t)file_size) {
        fclose(fp);
        return nullptr;
    }
    fclose(fp);

    Mix_Chunk* chunk = nullptr;
    if (file_size >= 4 && memcmp(buffer.data(), "RIFF", 4) == 0) {
        SDL_RWops* rw = SDL_RWFromMem(buffer.data(), (int)file_size);
        chunk = Mix_LoadWAV_RW(rw, 1);
    } else if (file_size >= 26 && memcmp(buffer.data(), "Creative Voice File", 19) == 0) {
        uint16_t header_size = (uint16_t)buffer[0x14] | ((uint16_t)buffer[0x15] << 8);
        const uint8_t* pcm_data = buffer.data() + header_size;
        size_t pcm_len = (size_t)file_size - header_size;
        if (pcm_len > 6 && pcm_data[0] == 1) {
            uint8_t tc = pcm_data[4];
            int rate = (256 - tc > 0) ? (1000000 / (256 - tc)) : 22050;
            chunk = load_raw_pcm_as_chunk(pcm_data + 6, pcm_len - 6, rate, 1);
        } else {
            chunk = load_raw_pcm_as_chunk(pcm_data, pcm_len, 22050, 1);
        }
    } else {
        // sub_5CA62: MAGICSPR samples carry a 0x40-byte header. The original does
        // `filelength - 0x40`, seeks to 0x40 and reads the rest as 8-bit PCM.
        const size_t skip = (file_size > 0x40) ? 0x40 : 0;
        fprintf(stderr, "AUDIO: Loading '%s' as Raw 8-Bit PCM (22050Hz Mono, %ld bytes, skip %zu)\n",
                filepath.c_str(), file_size, skip);
        chunk = load_raw_pcm_as_chunk(buffer.data() + skip, (size_t)file_size - skip, 22050, 1);
    }

    if (!chunk) fprintf(stderr, "AUDIO: warning: Failed to process sound '%s'\n", filepath.c_str());
    return chunk;
}

Mix_Chunk* Audio::play_voc(const std::string& filepath, int volume) {
    if (!initialized_) {
        if (!init()) return nullptr;
    }

    stop();

    Mix_Chunk* chunk = load_chunk_from_file(filepath);
    if (!chunk) return nullptr;

    Mix_VolumeChunk(chunk, volume);
    current_channel_ = Mix_PlayChannel(-1, chunk, 0);
    current_chunk_ = chunk;

    return chunk;
}

static Mix_Chunk* cached_chunk(const std::string& filepath) {
    auto it = g_chunk_cache.find(filepath);
    if (it != g_chunk_cache.end()) return it->second;
    Mix_Chunk* chunk = load_chunk_from_file(filepath);
    if (!chunk) return nullptr;
    g_chunk_cache[filepath] = chunk;
    return chunk;
}

bool Audio::preload_cached(const std::string& filepath) {
    if (!initialized_) {
        if (!init()) return false;
    }
    return cached_chunk(filepath) != nullptr;
}

bool Audio::play_cached(const std::string& filepath, int volume) {
    if (!initialized_) {
        if (!init()) return false;
    }

    Mix_Chunk* chunk = cached_chunk(filepath);
    if (!chunk) return false;

    // sub_5CB97: play only on a free channel in 2..7; no free channel -> drop the sound.
    int channel = -1;
    for (int c = 2; c < 8; ++c) {
        if (!Mix_Playing(c)) { channel = c; break; }
    }
    if (channel < 0) return false;
    Mix_VolumeChunk(chunk, volume);
    return Mix_PlayChannel(channel, chunk, 0) >= 0;
}

bool Audio::play_cached_loop_channel0(const std::string& filepath, int volume) {
    if (!initialized_) {
        if (!init()) return false;
    }

    Mix_Chunk* chunk = cached_chunk(filepath);
    if (!chunk) return false;
    Mix_HaltChannel(0);
    Mix_VolumeChunk(chunk, volume);
    // sub_5CC20: loop count 3E7h is never decremented by the mixer's `cmp ...,3E7h`
    // special case, so the sample repeats until 5CD0D(0) stops channel 0.
    return Mix_PlayChannel(0, chunk, -1) >= 0;
}

void Audio::stop_channel0() {
    if (!initialized_) return;
    Mix_HaltChannel(0);
}

void Audio::stop_sfx_channels() {
    if (!initialized_) return;
    for (int c = 2; c < 8; ++c) Mix_HaltChannel(c);
}

void Audio::stop() {
    if (current_channel_ != -1) {
        Mix_HaltChannel(current_channel_);
        current_channel_ = -1;
    }
    if (current_chunk_) {
        Mix_FreeChunk(current_chunk_);
        current_chunk_ = nullptr;
    }
}

void Audio::free_chunk(Mix_Chunk* chunk) {
    if (chunk) {
        Mix_FreeChunk(chunk);
    }
}
