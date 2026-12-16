// sub_356DB: sarah.nsp (V-weapon edi 6, single arrow snipe)
// ASM: dasm/COMBATII_code.ASM 50610..51300. Called from sub_302E6 with edi=6
//   (after f-arrow.ssp 32h and growl.ssp 33h, with eax = unit).
//
// Original flow:
//   1. Target
//      - word_F14D8 == 1 (auto): sub_2EA0C(unit, 7) scores the hostiles on the
//        straight ray and takes the best, and dword_F0648[0] [0]/[1] becomes the target
//        tile (battle_weapon_collect_2ea0c).
//      - Otherwise (player): sub_13F8A -> 1A452 (width 1, length 7) / 1A552 sweep the
//        ray, keep cells whose 1093D (tile attribute) != 0, mark candidates through
//        13D02 and pick one with the 4A483 cursor; it enters F0648 only if it passes
//        1A1F8 (occupant) and 13CBD (E8 reach). A cursor cancel (-1) returns -1.
//   2. Per-facing start offsets and step (local tables at COMBATII.LST 34C1C/34C24/34C30):
//        xoff  = {8, 5, -5, 40}     (var_3C, facing 0..3)
//        yoff  = {32, -5, -30, -5}  (var_34)
//        frame = {20, 0, 30, 10}    (var_44: sarah.nsp frame block start)
//        pose  = {7, 5, 8, 9}       (var_2C: final four poses)
//      facing 1 (west):  step=(-8, 0), x rand 0,   y rand 0Bh,
//                        count = (10971(unit.x) + xoff[1] - 10971(tx)) / 8
//      facing 3 (east):  step=(+8, 0),             y rand 0Bh,
//                        count = (10971(tx) - 10971(unit.x) - xoff[3]) / 8
//      facing 2 (north): step=(0, -8), x rand 0Dh,
//                        count = (10988(unit.y) + yoff[2] - 10988(ty)) / 8
//      facing 0 (south): step=(0, +8), x rand 0Dh,
//                        count = (10988(ty) - 10988(unit.y) - yoff[0]) / 8
//      count += 4 (particle life = frames travelled); the division truncates toward zero,
//      as `sar 3` does.
//   3. Setup: zero the 10 particle slots -> 1FEA4 (sarah.nsp) -> 103A8 (weather freeze) ->
//      save facing (var_18) -> 11EE4 (release the old cell) -> 2CBA1 (register depth) ->
//      1033B(5) -> 44D6E(1) (map dim) -> 200DE(unit, 3) (camera 3 tiles ahead) ->
//      4x { 30824(0, 0Ah); inc ebx; 499E4 } (mix 0x60..0xFF of the palette 10% toward 0).
//   4. Nine passes:
//      - poses 5 and 6 for 3 frames each: 3555A (target wobble) -> 454B3 -> 12F2A (caster) ->
//        35594 (particles) -> 5E9E8 -> 499E4.
//      - 4F4CD(32h) then respawn exactly one empty slot:
//          x = 10971(unit.x) + xoff[f] + 499BD(var_10),
//          y = 10988(unit.y) + yoff[f] + 499BD(var_14), counter = count.
//      - 3 more frames in the current pose.
//   5. While any particle slot is alive: toggle dword_BA838 between 5 and -5 and run one
//      frame:
//      454B3 -> 3555A -> 12F2A -> 35594 -> 5E9E8 -> 499E4 (3555A after the world pass here).
//   6. 4F4CD(15h) -> poses 7, 5, 8, 9 for 3 frames each (no particles, wobble 5/-5):
//      toggle -> 3555A (pose index 0 only) -> 454B3 -> 12F2A -> 5E9E8 -> 499E4.
//   7. Snipe trail: anchor = 10971(unit.x)+xoff[f], 10988(unit.y)+yoff[f]; base frame =
//      frame[f]. 1033B(0Fh), dword_BA838 = 0.
//      - cx = 3..6: anchor += step, blit frame+cx, 12F2A, 5E9E8, 499E4.
//      - 4F4CD(33h), count -= 3, 1033B(5), cx = 0..count-1: anchor += step, 12F2A,
//        blit frame+7, 5E9E8, 499E4.
//      - 2 frames: toggle dword_BA838 between 2 and -2, anchor += step, blit frame+8+cx.
//   8. Tail: dword_BA838=0 -> 44D6E(0) -> 5F9AE(0,100h, master) -> 44D75 -> 11E04
//      (re-register occupancy) -> restore facing -> 12124 (caster) -> 12124 (target) ->
//      damage (1D770 -> x5 + 0BB8 -> 2CACA -> 45BFB damage number -> [48h] -= fin ->
//      45ED2 knockback) -> 287AF (hit pace) -> 1ED45 -> 1FFCD -> 103A0 -> 1.
//
// Port mapping: 1FEA4 -> battle_nsp_load, 1FFCD -> battle_nsp_release,
//   5EE51 -> fx_blit_nsp, 454B3 -> battle_fx_world, 454D5 -> battle_fx_overlay,
//   5E9E8 -> battle_fx_commit, 12F2A -> battle_draw_unit_now,
//   2CBA1 -> battle_highlight_add_depth, 44D75 -> battle_highlight_clear,
//   44D6E -> battle_dim_row0_, 30824 -> fx_pal_mix(0x60,0x100,0,..),
//   1033B -> game_timer_set, 499E4 -> wait_game_tick, 499BD -> combat_rand,
//   4F4CD -> sfx, 10971/10988 -> TILE_ANCHOR, 200DE(unit,3) -> camera_center_on(caster
//   tile + 3 along the facing), 103A8/103A0 -> weather_tick_enabled_, 1D770/2CACA/45BFB/45ED2/1ED45 ->
//   battle_damage / battle_weapon_2caca / play_hp_change / run_unit_hp_trigger,
//   287AF -> game_timer_set(6) (same hit-pace approximation as the other weapon bodies).
//
// Approximations:
//   - sub_35594's three frame branches (counter > 4 -> frame, > 2 -> frame+1, else
//     frame+2) and slot advance (x += var_C, y += var_8, counter--) are carried over.
//     Six stacked push arguments make the register labels ambiguous (var_10/var_14 read
//     as both rand range and step), so the step comes from the var_C/var_8 values in
//     step 2, matching the observed per-frame flow along the facing.
//   - sub_3555A's wobble counter (var_4) is a byte local of sub_356DB, zeroed at entry and
//     set to 4 by sub_35594 (ASM 50562-50563) when a particle counter is 3..4 (frame
//     base+1 branch). While it is > 0 the target pose is repainted by sub_1214F and [65h]
//     receives +6 (odd counter) or -6 (even), then the counter is decremented; at 0 [65h]
//     is cleared. The port keeps that byte across the particle frames.
//   - 11EE4/11E04 (release and re-register occupancy) become A.fx_sprite_hidden, which the
//     port's CC998 occupancy reads.
//   - 287AF is a 24-frame hit pace; replaced by game_timer_set(6) as in the other bodies
//     (damage and triggers are unchanged).
//   - Damage is applied after the presentation, as in the original.
#include "combatii.h"
#include "combatii_internal.h"

int CombatII::battle_fx_356db_anim(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    auto& A = units_[(size_t)unit_index];

    // ---- 1. target selection (battle_weapon_356db gameplay kept as is) ----
    int n = 0;
    int sel_tx = 0, sel_ty = 0;                                  // cursor/auto selected tile
    if (battle_f14d8_ == 1) {
        n = battle_weapon_collect_2ea0c(unit_index, 7);           // sub_2EA0C(unit, 7)
        if (n > 0 && !battle_target_list_.empty()) {
            const int t0 = battle_target_list_[0];                // loc_3573D reads F0648[0] tile
            sel_tx = (int)(int8_t)units_[(size_t)t0].x;
            sel_ty = (int)(int8_t)units_[(size_t)t0].y;
        }
    } else {
        // Manual 4A483 path: the cursor loop already filled F0648 through 1A1F8 (a rejected
        // click leaves its hostile in the list). The clicked tile drives the animation
        // geometry; F0648[0] is the wobble/damage target.
        n = (int)battle_target_list_.size();
        if (n > 0) {
            const int t0 = battle_target_list_[0];
            sel_tx = battle_pick_tx_ >= 0 ? battle_pick_tx_ : (int)(int8_t)units_[(size_t)t0].x;
            sel_ty = battle_pick_ty_ >= 0 ? battle_pick_ty_ : (int)(int8_t)units_[(size_t)t0].y;
        }
    }
    if (n <= 0 || battle_target_list_.empty()) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 356db unit=%d no target -> -1\n", A.id);
        return -1;
    }
    const int ti = battle_target_list_[0];
    if (ti < 0 || (size_t)ti >= units_.size() || !units_[(size_t)ti].active) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 356db unit=%d target gone -> -1\n", A.id);
        return -1;
    }
    const int tx = sel_tx;
    const int ty = sel_ty;
    const int f = (int)A.facing & 3;
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 356db unit=%d -> target=%d facing=%d\n",
                A.id, units_[(size_t)ti].id, f);

    // ---- 2. per-facing tables (COMBATII.LST 34C1C / 34C24 / 34C2C / 34C30) ----
    static const int kXOff[4] = {8, 5, -5, 40};              // var_3C
    static const int kYOff[4] = {32, -5, -30, -5};           // var_34
    static const int kFrameBase[4] = {20, 0, 30, 10};        // var_44
    static const uint8_t kPose[4] = {7, 5, 8, 9};            // var_2C
    // sub_10971 / sub_10988
    auto sx_of = [&](int t) {
        return (t - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X;
    };
    auto sy_of = [&](int t) {
        return (t - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y;
    };
    const int ux = (int)(int8_t)A.x;
    const int uy = (int)(int8_t)A.y;
    int step_x = 0, step_y = 0;      // var_C / var_8
    int rand_x = 0, rand_y = 0;      // var_10 / var_14
    int count = 0;                   // var_28
    switch (f) {
        case 1:                                          // west
            step_x = -8; rand_y = 0x0B;
            count = (sx_of(ux) + kXOff[1] - sx_of(tx)) / 8;
            break;
        case 3:                                          // east
            step_x = 8; rand_y = 0x0B;
            count = (sx_of(tx) - sx_of(ux) - kXOff[3]) / 8;
            break;
        case 2:                                          // north
            step_y = -8; rand_x = 0x0D;
            count = (sy_of(uy) + kYOff[2] - sy_of(ty)) / 8;
            break;
        default:                                         // south
            step_y = 8; rand_x = 0x0D;
            count = (sy_of(ty) - sy_of(uy) - kYOff[0]) / 8;
            break;
    }
    count += 4;

    // ---- 10 particle slots (var_50 counter / var_78 x / var_64 y) ----
    int px[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int py[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int pcnt[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

    // ---- 3. setup ----
    const bool loaded = battle_nsp_load("sarah.nsp");        // sub_1FEA4
    const int nframes = (int)magic_frames_.size();
    if (loaded && nframes > 0) {
        weather_tick_enabled_ = false;                       // sub_103A8
        const int saved_facing = (int)A.facing;              // var_18
        A.fx_sprite_hidden = true;                           // sub_11EE4
        battle_highlight_add_depth(unit_index);              // sub_2CBA1
        game_timer_set(5);                                   // sub_1033B(5)
        battle_dim_row0_ = true;                             // sub_44D6E(1)
        {
            int cam_x = 0, cam_y = 0;
            if (battle_camera_ahead_200de((int)(uint8_t)A.facing, ux, uy, 3, cam_x, cam_y))
                camera_center_on(cam_x, cam_y);              // sub_200DE(unit, 3)
        }
        for (int i = 0; i < 4 && !should_exit_; ++i) {       // `cmp bx,4; jl`
            fx_pal_mix(0x60, 0x100, 0, 0x0A);                // sub_30824(0, 0Ah)
            wait_retrace(2);                                 // 30824 = 5F945 + 5FD1C
            video_.present();
            wait_game_tick();                                // sub_499E4
        }

        int shake = 0;                                       // var_4 (byte), zeroed at entry
        auto blit = [&](int frame, int x, int y) {           // sub_5EE51
            if (frame < 0 || frame >= (int)magic_frames_.size()) return;
            const MagicFxFrame& e = magic_frames_[(size_t)frame];
            fx_blit_nsp(frame, x + e.xo, y + e.yo);
        };
        // sub_35594: counter > 4 -> frame, > 2 -> frame+1, else frame+2; then counter--.
        // The 3..4 branch also stores 4 into the caller's var_4 through the second stack arg
        // (ASM 50562-50563), which arms the target wobble below.
        auto draw_particles = [&]() {
            for (int i = 0; i < 10; ++i) {
                if (pcnt[i] <= 0) continue;
                const int c = pcnt[i];
                const int fb = kFrameBase[f] + (c > 4 ? 0 : (c > 2 ? 1 : 2));
                if (c > 2 && c <= 4) shake = 4;               // mov byte ptr [eax], 4
                blit(fb, px[i], py[i]);
                px[i] += step_x;
                py[i] += step_y;
                --pcnt[i];
            }
        };
        // sub_3555A(&var_4): target [65h] wobble. A non-zero counter repaints the target pose
        // through sub_1214F and applies +6 on odd counters / -6 on even ones, then decrements;
        // 0 clears [65h] without touching the pose.
        auto wobble_target = [&]() {
            if (ti < 0 || (size_t)ti >= units_.size()) return;
            auto& T = units_[(size_t)ti];
            if (shake > 0) {
                T.anim_frame = (T.sprite_type < 0x12C) ? (uint8_t)0x0A : (uint8_t)0x00; // sub_1214F
                T.walk_off_x = (int8_t)(T.walk_off_x + ((shake & 1) ? 6 : -6));
                --shake;
            } else {
                T.walk_off_x = 0;
            }
        };
        // 454B3 -> 12F2A (caster) -> particles -> 5E9E8 -> 499E4
        auto unit_frame = [&](int pose) {
            A.anim_frame = (uint8_t)pose;
            battle_fx_world();                               // sub_454B3
            battle_fx_overlay();                             // sub_454D5
            battle_draw_unit_now(unit_index);                // sub_12F2A
            draw_particles();                                // sub_35594
            battle_fx_commit();                              // sub_5E9E8
            wait_game_tick();                                // sub_499E4
        };

        // ---- 4. nine passes ----
        for (int pass = 0; pass < 9 && !should_exit_; ++pass) {   // `cmp di,9; jl`
            for (int pose = 5; pose <= 6 && !should_exit_; ++pose) {
                for (int k = 0; k < 3 && !should_exit_; ++k) {     // `cmp si,3; jl`
                    wobble_target();                            // sub_3555A
                    unit_frame(pose);
                }
            }
            sfx(0x32);                                          // sub_4F4CD(32h)
            // Respawn exactly one empty slot, then leave (loc_35B23 -> loc_35B30).
            for (int i = 0; i < 10 && !should_exit_; ++i) {
                if (pcnt[i] != 0) continue;
                px[i] = sx_of(ux) + kXOff[f] + combat_rand(rand_x);
                py[i] = sy_of(uy) + kYOff[f] + combat_rand(rand_y);
                pcnt[i] = count;
                break;
            }
            for (int k = 0; k < 3 && !should_exit_; ++k) {
                wobble_target();
                unit_frame(6);
            }
        }

        // ---- 5. drain the remaining particles (loc_35BAE) ----
        for (int guard = 0; guard < 0x4000 && !should_exit_; ++guard) {
            cam_fine_y_ = (cam_fine_y_ == 5) ? (int16_t)-5 : (int16_t)5; // toggle dword_BA838
            int i = 0;
            for (; i < 10; ++i) if (pcnt[i] != 0) break;          // first live slot
            if (i == 10) break;                                  // all slots empty -> `cmp ax,0Ah; jz`
            // ASM loc_35BE1: 454B3 -> 3555A -> 12F2A -> 35594 -> 5E9E8 -> 499E4. Unlike the
            // nine passes above, 3555A runs after the world pass here.
            battle_fx_world();                                   // sub_454B3
            battle_fx_overlay();                                 // sub_454D5 (fall-through)
            wobble_target();                                     // sub_3555A
            battle_draw_unit_now(unit_index);                    // sub_12F2A
            draw_particles();                                    // sub_35594
            battle_fx_commit();                                  // sub_5E9E8
            wait_game_tick();                                    // sub_499E4
        }
        if (should_exit_) {
            pal_load_range(0, 256, &battle_master_palette_[0][0]);
            battle_dim_row0_ = false;
            battle_highlight_clear();
            A.fx_sprite_hidden = false;
            // The wobble can be mid-way here (unlike the original, which has no early exit),
            // so clear the target's [64h]/[65h] the same way sub_12124 does.
            if (ti >= 0 && (size_t)ti < units_.size()) reset_unit_pose(units_[(size_t)ti]);
            battle_nsp_release();
            weather_tick_enabled_ = true;
            return 1;
        }

        // ---- 6. final four poses (no particles) ----
        sfx(0x15);                                               // sub_4F4CD(15h)
        for (int c = 0; c < 4 && !should_exit_; ++c) {           // `cmp cx,4; jl`
            A.anim_frame = kPose[c];
            for (int k = 0; k < 3 && !should_exit_; ++k) {
                cam_fine_y_ = (cam_fine_y_ == 5) ? (int16_t)-5 : (int16_t)5;
                if (c == 0) wobble_target();                     // `test cx,cx; jnz` -> sub_3555A
                battle_fx_world();
                battle_fx_overlay();
                battle_draw_unit_now(unit_index);
                battle_fx_commit();
                wait_game_tick();
            }
        }

        // ---- 7. snipe trail ----
        int ax = sx_of(ux) + kXOff[f];
        int ay = sy_of(uy) + kYOff[f];
        const int fi = kFrameBase[f];
        game_timer_set(0x0F);                                    // sub_1033B(0Fh)
        cam_fine_y_ = 0;
        for (int c = 3; c <= 6 && !should_exit_; ++c) {          // `cmp cx,6; jle`
            ax += step_x;
            ay += step_y;
            battle_fx_world();                                   // sub_454B3
            battle_fx_overlay();
            blit(fi + c, ax, ay);                                // sub_5EE51, then 12F2A
            battle_draw_unit_now(unit_index);
            battle_fx_commit();
            wait_game_tick();
        }
        sfx(0x33);                                               // sub_4F4CD(33h)
        count -= 3;                                              // `sub ebx,3`
        game_timer_set(5);                                       // sub_1033B(5)
        for (int c = 0; c < count && !should_exit_; ++c) {       // `cmp cx,var_28; jl`
            ax += step_x;
            ay += step_y;
            battle_fx_world();
            battle_fx_overlay();
            battle_draw_unit_now(unit_index);
            blit(fi + 7, ax, ay);
            battle_fx_commit();
            wait_game_tick();
        }
        for (int c = 0; c < 2 && !should_exit_; ++c) {           // `cmp cx,2; jl`
            cam_fine_y_ = (cam_fine_y_ == 2) ? (int16_t)-2 : (int16_t)2;
            ax += step_x;
            ay += step_y;
            battle_fx_world();
            battle_fx_overlay();
            battle_draw_unit_now(unit_index);
            blit(fi + 8 + c, ax, ay);
            battle_fx_commit();
            wait_game_tick();
        }

        // ---- 8. tail ----
        cam_fine_y_ = 0;                                         // dword_BA838 = 0
        battle_dim_row0_ = false;                                // sub_44D6E(0)
        wait_retrace(1);                                         // sub_5F9AE waits before writing the DAC
        pal_load_range(0, 256, &battle_master_palette_[0][0]);   // sub_5F9AE(0,100h, unk_12824C)
        battle_highlight_clear();                                // sub_44D75
        A.fx_sprite_hidden = false;                              // sub_11E04
        A.facing = (int8_t)saved_facing;                         // `mov al,[var_18]; mov [63h],al`
        reset_unit_pose(A);                                      // sub_12124 (caster)
        if (ti >= 0 && (size_t)ti < units_.size()) reset_unit_pose(units_[(size_t)ti]);
    } else if (battle_trace_) {
        fprintf(stderr, "COMBAT: warning: 356DB unit=%d sarah.nsp missing (presentation skipped)\n", A.id);
    }

    // ---- damage (tail of step 8: 12124 caster/target -> 1D770 -> x5 + 0BB8 -> 2CACA ->
    //      45BFB/HP/45ED2 -> 287AF -> 1ED45 -> 1FFCD -> 103A0) ----
    if (should_exit_) return 1;
    if (ti < 0 || (size_t)ti >= units_.size() || !units_[(size_t)ti].active) return -1;
    reset_unit_pose(A);                                          // sub_12124(caster), ASM 51266
    reset_unit_pose(units_[(size_t)ti]);                         // sub_12124(target), ASM 51269
    const int base = battle_damage(unit_index, ti, 0, 0, 0);      // sub_1D770(ebx=0, ecx=0)
    const int tmp = 5 * base + 0x0BB8;
    const int fin = battle_weapon_2caca(unit_index, tmp);         // sub_2CACA
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 356db unit=%d -> target=%d base=%d tmp=%d final=%d\n",
                A.id, units_[(size_t)ti].id, base, tmp, fin);
    std::vector<BattleDamageFx> fx;
    fx.reserve(1);
    battle_damage_fx_prepare(unit_index, ti, 0, fin, fx);        // 45BFB + [48h] -= fin + 45ED2
    const std::vector<int> targets{ti};
    battle_damage_fx_play(fx, targets);                          // sub_287AF
    battle_damage_fx_triggers(targets, unit_index);              // sub_1ED45(caster)
    battle_nsp_release();                                        // sub_1FFCD
    weather_tick_enabled_ = true;                                // sub_103A0
    return 1;
}
