// cdda.h - CD-DA (Red Book) audio playback from the GENESIS2 BIN/CUE image.
//
// COMBATII.EXE reaches the CD through MSCDEX:
//   sub_5A8C3           initialise the driver, build the audio-track table (sub_5AE4A)
//   sub_5AEB5(track, n) play one track from its TOC start to its TOC end; n is the loop
//                       flag (dword_7000C). sub_4F369 always passes 1.
//   sub_5AF1B           stop (sub_5AF42 sends the MSCDEX stop request)
//   sub_5AA81           poll: when the drive reports not-busy and dword_7000C == 1, restart
//                       the finished track from the beginning
//
// The port keeps the same call sites and the same track numbering (the cue TRACK number:
// byte_FF0B7 + 2, so BGM 0 is track 2), but streams the track's 2352-byte sectors out of
// GENESIS2.bin through a Mix_HookMusic callback. A finished track restarts from its first
// sector inside that callback when the loop flag is set, which is the audible result of
// sub_5AA81's polling loop.
//
// Mix_HookMusic is exclusive with Mix_PlayMusic; this project only uses Mix_PlayChannel, so
// the two do not conflict.
#pragma once

class Cdda {
public:
    // sub_5A8C3: open the image and cache the track table. cue_path is resolved against the
    // current working directory (the shipped image is GENESIS2.cue/GENESIS2.bin in cwd).
    // Also makes sure the SDL_mixer device is open; failure leaves every call a silent no-op.
    static bool init(const char* cue_path = "GENESIS2.cue");
    // sub_5AF1B: stop playback and remove the mixer hook. Call before Mix_CloseAudio.
    static void shutdown();

    // sub_5AEB5: play the whole track, looping when loop is true.
    static bool play_track(int track, bool loop);
    static void stop();                  // sub_5AF1B
    static bool is_playing();            // dword_70014
    static int  current_track();         // word_70008 (0 when idle)

    Cdda() = delete;
};
