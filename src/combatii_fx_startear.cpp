// sub_23074 -- startear.nsp (Star Tearer, sub_2A75A kind 1)
// ASM 26961..27501.
//
// Original structure (calling convention eax=x, edx=y - screen coordinates passed by sub_2A75A):
//   1FEA4("startear.nsp") -> 1033B(5) -> 1124A(camera on the caster)
//   (1) 25 frames: x fixed at 0ABh, frame (i%4); fall speed (esi) += 2 every 5 frames,
//       y (ecx) += speed.  (loc_230A6)
//   (2) 4F4CD(32h) -> 15 frames: speed -= 2 every 3 frames, y -= speed (rise); when i%4==0
//       word ptr dword_BA838 (camera fine y) = -4, otherwise 0 (screen shake).
//       Frame is again (i%4).  (loc_23117)
//   (3) lay out 30 particles (loc_231F1): positions [0]=9Ch, [1]=BAh, [2]=0ABh,
//       y[0]=y[1]=current y, y[2]=y+14h, the other 27 at
//       x = 499BD(118h)+3Ch, y = 499BD(32h)+y-19h. Then 5F945(0,100h) snapshots the DAC,
//       overwrites the stack palette from unk_12824F (= master+3) and 5FC21(0,100h,master,delta)
//       builds delta[i] = palette[1]-master[i], which pal_shift_fade(pct) reproduces.
//       4F4CD(33h).
//   (4) 15 frames (loc_23296): n=0..0x1C step 2 (ASM increments [esp+3C0h] twice per iter at
//       23327 and 233A5): pct starts at 0 and adds 3/frame (ends at 45), 5FD1C(0,0FEh,master,delta,pct).
//       drift starts at -8 (var_8 at 3C4h) and adds +2 when n%10==0 (-6,-4,-2). X[0]-=2, X[1]+=2,
//       all 30 Y[j]+=drift. Drawn frame = j<3 ? j+4 : (Y[j]%7)+0Eh via 1FFFE.
//   (4->5) split X[0..2]/Y[0..2] into 0..5 at +-8; m (word@3BCh) keeps old Y[1] before split.
//   (5) 20 frames (loc_234DA): pct continues from 45 (+3/frame, ends at 105), X[0,2,4]-=2,
//       X[1,3,5]+=2, drift+=2 when m%10==0 then m++, Y[j]+=drift. Frame = j<6 ? j+7 : (Y[j]%7)+0Eh.
//   (6) 1 frame (loc_23619): 46 particles X=rand(FAh)+28h, Y=rand(64h)-3Ch; e=0,3,..45: X[e]-=2,
//       X[e+1]+=2; esi = (m%10==0) ? 2 : 0; Y[j]+=esi; frame = j<1Eh ? (Y[j]%6)+0Eh : (Y[j]%7)+16h.
//   (7) 50 frames (loc_2373D): 46 particles X=rand(122h)+14h, Y=rand(C8h); pct starts at 105
//       (5FD1C clamps >100 to 100), if (pct>0) pct-=3, draw (Y[j]%7)+0Eh at (X[j], Y[j]-1Eh), Y[j]++.
//   (8) 1FFCD (release table) -> dword_7001C=0Ch / dword_BA838=0 (restore camera fine) -> 45559.
//
// Port notes:
//   - Stack variables follow the resolved COMBATII.EXE [esp+...] displacements (0x300 Y[46],
//     0x35C X[46], 0x3B8 phase-5 counter, 0x3BC m, 0x3C0 n, 0x3C4 drift, 0x3C8 pct).
//   - sub_1FFFE maps to battle_fx_blit_1fffe (5EE51 + frame xo/yo).
//   - pal_shift_fade matches 5FD1C: upper clamp 100, no lower clamp, signed 8-bit delta, end 0FEh.
#include "combatii.h"
#include "combatii_internal.h"
#include <cstdint>

int CombatII::battle_fx_23074(int unit_index, int tx, int ty, int k) {
    (void)k;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    if (!battle_nsp_load("startear.nsp") || magic_frames_.empty()) return 0;   // sub_1FEA4

    camera_center_on(tx, ty);                          // sub_1124A
    game_timer_set(5);                                 // sub_1033B(5)

    constexpr int kStarX = 0xAB;                       // `mov eax,0ABh`
    int y = 0;                                         // ecx
    int speed = 0;                                     // esi (fall/rise speed)

    // ---- (1) star fall (25 frames) ----
    for (int i = 0; i < 0x19 && !should_exit_; ++i) {
        if (i % 5 == 0) speed += 2;                    // `idiv 5; test edx,edx; add esi,2`
        y += speed;                                    // `add ecx, esi`
        const int f = i % 4;                           // `idiv 4; imul edx,0Ch`
        battle_fx_blit_1fffe(f, kStarX, y);            // sub_1FFFE
        battle_fx_present_454b3();                     // 454B3 + 5E9E8
        wait_game_tick();                              // sub_499E4
    }
    sfx(0x32);                                         // sub_4F4CD(32h)

    // ---- (2) rise + screen shake (15 frames) ----
    for (int i = 0; i < 0x0F && !should_exit_; ++i) {
        if (i % 3 == 0) speed -= 2;                    // `idiv 3; test edx,edx; sub esi,2`
        y -= speed;                                    // `sub ecx, esi`
        // loc_2314D: word BA838 = 0FFFCh when i%4==0, otherwise 0.
        cam_fine_y_ = (i % 4 == 0) ? -4 : 0;
        const int f = i % 4;
        battle_fx_blit_1fffe(f, kStarX, y);            // sub_1FFFE
        battle_fx_present_454b3();
        wait_game_tick();
    }

    // ---- (3) lay out 30 particles (loc_231F1) ----
    constexpr int kN = 30;
    constexpr int kM = 0x2E;                           // 46 particles
    int16_t X[kM] = {}, Y[kM] = {};                    // [esp+0x35C], [esp+0x300]
    X[0] = 0x9C; X[1] = 0xBA; X[2] = kStarX;           // var_70 / var_70+2 / var_6C
    Y[0] = (int16_t)y; Y[1] = (int16_t)y; Y[2] = (int16_t)(y + 0x14);
    for (int i = 3; i < kN; ++i) {
        X[i] = (int16_t)(combat_rand(0x118) + 0x3C);   // sub_499BD(118h)+3Ch
        Y[i] = (int16_t)(combat_rand(0x32) + y - 0x19);// sub_499BD(32h)+y-19h
    }
    sfx(0x33);                                         // sub_4F4CD(33h)

    // ---- (4) palette strobe + upward drift (loc_23296: 15 frames, n=0..28 step 2) ----
    int16_t pct = 0;                                   // word@[esp+0x3C8]
    int32_t drift = -8;                                // dword@[esp+0x3C4]
    for (int16_t n = 0; n < 0x1E && !should_exit_; ++n) {
        wait_retrace(2);                               // loc_23296: 5E943 + 5FD1C(5E943)
        pal_shift_fade(pct, 0xFE);                     // 5FD1C(0,0FEh,...,pct)
        pct = (int16_t)(pct + 3);                      // add word [esp+3C8h], 3
        X[0] = (int16_t)(X[0] - 2);
        X[1] = (int16_t)(X[1] + 2);
        if ((n % 10) == 0) drift += 2;                 // add dword [esp+3C4h], 2
        ++n;                                           // ASM 23327 increments [esp+3C0h] before particle loop
        for (int j = 0; j < kN; ++j) {
            Y[j] = (int16_t)(Y[j] + (int16_t)drift);
            const int f = (j < 3) ? (j + 4) : (((int)Y[j] % 7) + 0x0E);
            battle_fx_blit_1fffe(f, X[j], Y[j]);
        }
        battle_fx_present_454b3();
        wait_game_tick();
    }

    // ---- (4->5) split first 3 particles into 6 (ASM 233C2..234D5) ----
    int16_t m = Y[1];                                  // word@[esp+0x3BC]: reused from Y[1] temp
    {
        const int16_t x0 = X[0], x1 = X[1], x2 = X[2];
        const int16_t y0 = Y[0], y1 = Y[1], y2 = Y[2];
        X[0] = (int16_t)(x0 - 8); X[1] = (int16_t)(x0 + 8);
        X[2] = (int16_t)(x1 - 8); X[3] = (int16_t)(x1 + 8);
        X[4] = (int16_t)(x2 - 8); X[5] = (int16_t)(x2 + 8);
        Y[0] = (int16_t)(y0 - 8); Y[1] = (int16_t)(y0 + 8);
        Y[2] = (int16_t)(y1 - 8); Y[3] = (int16_t)(y1 + 8);
        Y[4] = (int16_t)(y2 - 8); Y[5] = (int16_t)(y2 + 8);
    }

    // ---- (5) spread (20 frames, loc_234DA) ----
    for (int c = 0; c < 0x14 && !should_exit_; ++c) {
        wait_retrace(2);                               // loc_234DA: 5E943 + 5FD1C(5E943)
        pal_shift_fade(pct, 0xFE);
        pct = (int16_t)(pct + 3);                      // ends at 105
        for (int p = 0; p < 6; p += 2) {
            X[p]     = (int16_t)(X[p] - 2);
            X[p + 1] = (int16_t)(X[p + 1] + 2);
        }
        if ((m % 10) == 0) drift += 2;
        m = (int16_t)(m + 1);
        for (int j = 0; j < kN; ++j) {
            Y[j] = (int16_t)(Y[j] + (int16_t)drift);
            const int f = (j < 6) ? (j + 7) : (((int)Y[j] % 7) + 0x0E);
            battle_fx_blit_1fffe(f, X[j], Y[j]);
        }
        battle_fx_present_454b3();
        wait_game_tick();
    }

    // ---- (6) re-lay 46 particles + one frame (loc_23619 / loc_236BA) ----
    for (int k = 0; k < kM; ++k) {
        X[k] = (int16_t)(combat_rand(0xFA) + 0x28);    // sub_499BD(0FAh)+28h
        Y[k] = (int16_t)(combat_rand(0x64) - 0x3C);    // sub_499BD(64h)-3Ch
    }
    const int16_t esi = ((m % 10) == 0) ? 2 : 0;
    for (int e = 0; e < kM; e += 3) {
        X[e] = (int16_t)(X[e] - 2);
        if (e + 1 < kM) X[e + 1] = (int16_t)(X[e + 1] + 2); // e==45 writes dead slot 0x3B8
    }
    for (int j = 0; j < kM; ++j) {
        Y[j] = (int16_t)(Y[j] + esi);
        const int f = (j < 0x1E) ? (((int)Y[j] % 6) + 0x0E)
                                 : (((int)Y[j] % 7) + 0x16);
        battle_fx_blit_1fffe(f, X[j], Y[j]);
    }
    battle_fx_present_454b3();
    wait_game_tick();

    // ---- (7) rising afterglow (50 frames, loc_2373D / loc_23777) ----
    for (int k = 0; k < kM; ++k) {
        X[k] = (int16_t)(combat_rand(0x122) + 0x14);   // sub_499BD(122h)+14h
        Y[k] = (int16_t)combat_rand(0xC8);             // sub_499BD(0C8h)
    }
    for (int i = 0; i < 0x32 && !should_exit_; ++i) {
        wait_retrace(2);                               // loc_23777: 5E943 + 5FD1C(5E943)
        pal_shift_fade(pct, 0xFE);                     // starts at 105 (5FD1C clamps >100 to 100)
        if (pct > 0) pct = (int16_t)(pct - 3);
        for (int j = 0; j < kM; ++j) {
            const int f = ((int)Y[j] % 7) + 0x0E;
            battle_fx_blit_1fffe(f, X[j], Y[j] - 0x1E);
            Y[j] = (int16_t)(Y[j] + 1);
        }
        battle_fx_present_454b3();
        wait_game_tick();
    }

    battle_nsp_release();                               // sub_1FFCD
    cam_fine_x_ = CAM_FINE_X_REST;                      // dword_7001C = 0Ch
    cam_fine_y_ = CAM_FINE_Y_REST;                      // dword_BA838 = 0
    present_cutscene_frame();                           // sub_45559
    return 1;
}
