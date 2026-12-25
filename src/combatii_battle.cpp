// combatii_battle: battle rules (to-hit/damage), ATB scheduler, hit and death effects.
#include "combatii.h"
#include "audio.h"
#include "cdda.h"
#include "devutil.h"
#include "combatii_internal.h"
#include "battle_tables.h"
#include "combat_class_names.h"
#include "combatii_item_full_data.h"
#include "combat_form_tables.h"
#include "combatii_progression_tables.h"
#include <cmath>
#include <cstdio>
#include <cstring>

// sub_113DD (dword_D6620 head): a record enters the death list only through sub_1DB1D's
// loc_1DD65. Summons ([12h] >= 0Ah) leave at loc_1DBE3, and a unit with a [77h] link is
// restored to its base form by sub_1808A (loc_1DCF7/loc_1DD35) instead of leaving a corpse.
static bool battle_has_corpse_record(const std::vector<CombatUnitPlacement>& units) {
    return std::any_of(units.begin(), units.end(), [](const CombatUnitPlacement& o) {
        return !o.active && o.hp <= 0 &&
               o.sprite_type >= 0 && o.sprite_type < 0x12C &&   // 1DB1D: large sprites leave no corpse
               o.unit_kind_0d != 2 &&                            // undead never enter the corpse list
               o.item_use_12 < 0x0A &&                           // summons (loc_1DBE3)
               o.stored_77 == nullptr;                           // [77h] link (sub_1808A)
    });
}

// The original leaves the target/confirm choice to each F13B0 handler:
//   28982                   -> one 4A483 unit click (no 4A815)
//   28B24 / 28C8A / 2B031  -> 4A483 centre click, then 4A815 confirm
//   2A1C6 / 29722 / 29F4D / 2A75A / 2C36A -> 4A815 confirm at the caster
//   2BC3B                   -> no cursor and no confirmation
static MagicAimMode battle_magic_aim_mode(int r_code) {
    const int q1 = (r_code < 0) ? -1 : r_code / 3;
    switch (q1) {
        case 26: // Revible (2BC3B)
            return MagicAimMode::Immediate;
        case 3: case 4: case 5: case 6:
        case 10: case 11: case 12: case 13:
        case 17: case 18: case 19: case 20:
        case 24: case 25: case 27: case 33:
        case 35: case 36: case 37: case 38: case 39: case 40: case 41:
        case 45: case 48:
            return MagicAimMode::ConfirmOnly;
        // 23 = sub_2BBB7 and 42 = sub_2BFEA both call sub_2B1D0 with the 28B24 path.
        case 2: case 9: case 16: case 22: case 23:
        case 28: case 29: case 30: case 31: case 32: case 34: case 42: case 47:
            return MagicAimMode::AreaCenter;
        default:
            return MagicAimMode::Single;
    }
}

// sub_4C72A tail: read unk_74FA8 after the sub_4BFCA id normalization.
// Returns the 1-based spell id, or 0 for an empty/non-base slot.
static int battle_magic_ring_value(int g, int b, int c) {
    if (g < 0 || g > 6 || b < 0 || b > 7 || c < 0 || c > 7) return 0;
    const int v = (int)kMagicRingMap[g][b][c];
    return (v != 0 && (v - 1) % 3 == 0) ? v : 0;
}

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ---- VM command timeline playback ----
// The original moves the screen inside the sub_52E55 handlers and waits in
// sub_50339 (camera interpolation), sub_516D0 (move effect) and sub_482A5 (dialogue box).
// The port replays recorded events in order to reproduce the same sequence.

// ==== Event battle effects (0x07 sub_51C74 -> sub_1E61D / 0x0A sub_5211D / death sub_1DB1D) ====

// sub_44AB6: first 0x4C frames of battle.syb (projectiles) / last 0x39 frames (explosions).
// sub_11BB8: wea_effc.syb (0x78 frames) / chr_effc.syb (0x24 frames).
// sub_4F25F builds 12-byte records {w,h,xo,yo,ptr}; the battle.syb bank is stride-corrected
// by sub_10031 for the 320px rows and then drawn by sub_5F3FD.
void CombatII::load_effect_sprites() {
    if (effect_sprites_loaded_) return;
    effect_sprites_loaded_ = true;
    auto load_one = [&](const char* name, int count, std::vector<TerrainOverlayFrame>& out) {
        out.clear();
        std::string p = game_path(name);
        if (!file_exists(p.c_str())) {
            std::string alt = file_find_case_insensitive(std::string(GAME_DATA_DIR) + "/", name);
            if (!alt.empty()) p = alt;
        }
        if (!file_exists(p.c_str())) {
            fprintf(stderr, "COMBAT: warning: %s not found - battle effect skipped\n", name);
            return;
        }
        SPRParser spr;
        if (!spr.load(p, false)) {
            fprintf(stderr, "COMBAT: warning: %s parse failed: %s\n", name, spr.error().c_str());
            return;
        }
        const int n = std::min<int>((int)spr.count(), count);
        out.resize((size_t)count);
        for (int i = 0; i < n; i++) {
            const SpriteEntry* se = spr.get(i);
            if (!se || !se->pixel_data || se->data_size <= 0) continue;
            TerrainOverlayFrame& fr = out[(size_t)i];
            fr.w = se->word0; fr.h = se->word2; fr.x = se->x_offset; fr.y = se->y_offset;
            fr.rle.assign(se->pixel_data, se->pixel_data + se->data_size);
        }
        fprintf(stderr, "COMBAT: %s loaded %d/%d frames\n", name, n, count);
    };
    // sub_4F25F is called twice (ebx=0 for 0x4C frames, ebx=0x4C for 0x39): bank 0 holds
    // 0x4C frames, bank 1 0x39 - 0x85 in total. unk_FA400 maps to battle_effects_[0x4C+i].
    load_one("BATTLE.SYB", 0x85, battle_effects_);
    load_one("WEA_EFFC.SYB", 0x78, wea_effc_);
    load_one("CHR_EFFC.SYB", 0x24, chr_effc_);

    // sub_44AB6 calls sub_10031 for each of the first 0x4C BATTLE.SYB entries.
    // This converts the RLE cursor from 320px rows to the 480px scratch-canvas stride:
    // at each 320px boundary, 160 is added to that run's skip.
    // sub_11BB8 (2717-2743) also applies sub_10031 to all 0x78 WEA_EFFC and 0x24 CHR_EFFC
    // frames: the trail (sub_1E2EA -> 5F3FD) is drawn on the 480-wide scratch canvas.
    auto convert_stride = [&](std::vector<TerrainOverlayFrame>& bank) {
        for (TerrainOverlayFrame& fr : bank)
            spr_convert_stride_480(fr.rle.data(), fr.rle.size());
    };
    convert_stride(battle_effects_);
    convert_stride(wea_effc_);
    convert_stride(chr_effc_);
}

// ---- loc_1E8E5 per-class hit effect (sub_47372/47712/4798A/47A96/47E79/47F3C/47FDC) ----
// sub_1E61D dispatches on wc/class through the table at loc_1E8CD..loc_1E984 and calls one of
// seven routines. All of them draw 12-byte {w,h,xo,yo,ptr} records from BATTLE.SYB via
// sub_5F3FD. unk_FA070 holds the first 0x4C frames and unk_FA400 the last 0x39, so the port
// keeps that second bank at battle_effects_[0x4C+i]. Frame index = (VA - 0xFA070)/12, e.g.
// unk_FA160 = 20, unk_FA190 = 24, unk_FA1C0 = 28, unk_FA070+2Ch = 0x2C, unk_FA400 = bank 0x4C.
// 47372/47712/47A96 read the target tile from dword_FA8B0+2 / word_FA8B4
// (battle_atk_tx_/battle_atk_ty_) and use the per-frame anchors of the ASM, not the caster.
// sub_5F3FD: draw frame (bank, idx) at (x, y), adding the record's [+4]/[+6] offsets.
void CombatII::fx_blit_battle_spr(int bank, int idx, int x, int y) {
    const int fi = (bank == 0) ? idx : 0x4C + idx;
    if (fi < 0 || (size_t)fi >= battle_effects_.size()) return;
    const TerrainOverlayFrame& fr = battle_effects_[(size_t)fi];
    if (fr.rle.empty()) return;
    blit_sprite_480(x + fr.x, y + fr.y, fr.rle.data());
}

// sub_47372 (wc 0Bh: i-piece/i-shoot/shoot family): flies unk_FA160[facing] towards the
//   selected tile in 8px steps, swaps to unk_FA190[facing] after the third frame, then draws
//   the six unk_FA400 impact frames at (sub_10971(tx+1), sub_10988(ty)).
//   Target tile = dword_FA8B0+2 (x) / word_FA8B4 (y) -> battle_atk_tx_/battle_atk_ty_.
//   A facing above 3 skips the direction table: the step stays 0, the start coordinates are
//   uninitialized in the original (the port uses 0) and the frame count is the unit's y byte.
void CombatII::battle_fx_47372(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    auto tile_x = [&](int t) { return (t - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X; }; // sub_10971
    auto tile_y = [&](int t) { return (t - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y; }; // sub_10988
    weather_tick_enabled_ = false;                                 // sub_103A8 (byte_70006 = 0)
    const int tx = battle_atk_tx_;                                 // dword_FA8B0+2
    const int ty = battle_atk_ty_;                                 // word_FA8B4
    const int ux = (int)(int8_t)A.x;                               // movsx dx, byte [esi]
    const int uy = (int)(int8_t)A.y;                               // movsx ax, byte [esi+1]
    const int facing = (int)(uint8_t)A.facing;                     // [63h], and eax,0FFh
    int x = 0, y = 0, step_x = 0, step_y = 0;
    int count = uy;                                                // var_1C = unit.y before the jump table
    if (facing <= 3) {                                             // cmp al,3 / ja loc_47521
        switch (facing) {
            case 0:                                                // loc_473DA
                x = tile_x(ux) + 0x18;
                y = tile_y(uy) + 0x10;
                step_y = 8;
                count = (tile_y(ty) - y) >> 3;
                break;
            case 1:                                                // loc_47433
                y = tile_y(uy) + 4;
                x = tile_x(ux) - 0x0C;
                step_x = -8;
                count = (x - tile_x(tx + 1)) >> 3;
                break;
            case 2:                                                // loc_4747E
                x = tile_x(ux) + 0x18;
                y = tile_y(uy - 1) - 0x0C;
                step_y = -8;
                count = (y - tile_y(ty)) >> 3;
                break;
            default:                                               // loc_474D1
                y = tile_y(uy) + 4;
                x = tile_x(ux + 1) + 0x24;
                step_x = 8;
                count = (tile_x(tx + 1) - x) >> 3;
                break;
        }
    }
    A.anim_frame = 5;                                              // loc_47521: [64h]=5
    game_timer_set(0x1E);                                          // sub_1033B(1Eh)
    for (int i = 0; i < 2 && !should_exit_; ++i) {                  // loc_47531: 2 frames (5 -> 7)
        battle_fx_present_454b3();                                 // sub_45559 = 454B3 + 5E9E8
        A.anim_frame = (uint8_t)(A.anim_frame + 1);
        wait_game_tick();                                          // sub_499E4
    }
    battle_fx_present_454b3();                                     // call sub_45559 after the loop
    // The ASM flight loop (loc_47562) has no wait: it only blits and calls sub_5E9E8. Leaving the
    // pose loop's 0x1E period would stretch each flight frame to ~171ms, so drop to one tick.
    game_timer_set(1);
    for (int f = 0; f < count && !should_exit_; ++f) {              // loc_47562: flight, 8px steps
        x += step_x;
        y += step_y;
        // ASM 74566/74572: frames 0..2 use unk_FA160, from frame 3 on unk_FA190 (permanent swap).
        const int base = (f <= 2) ? 20 : 24;
        battle_fx_world();
        const int jx = combat_rand(3) - 1;                         // ASM order: x first (sub_499BD)
        const int jy = combat_rand(3) - 1;                         // then y
        fx_blit_battle_spr(0, base + facing, x + jx, y + jy);      // +-1px jitter
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();                                          // port pacing (the ASM only presents)
    }
    const int ix = (int)(int16_t)tile_x(tx + 1);                    // var_8: sub_10971(tx+1)
    const int iy = (int)(int16_t)tile_y(ty);                        // var_4: sub_10988(ty)
    game_timer_set(0x0C);                                          // mov eax,0Ch / sub_1033B
    for (int i = 0; i < 6 && !should_exit_; ++i) {                  // loc_47665: unk_FA400 entry i
        battle_fx_world();
        fx_blit_battle_spr(1, i, ix, iy);
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();
    }
    A.anim_frame = 0;                                              // mov byte [esi+64h],0
    battle_fx_present_454b3();                                     // sub_45559 = 454B3 + 5E9E8
    weather_tick_enabled_ = true;                                  // sub_103A0 (byte_70006 = 1)
}

// sub_47712 (class 0A1): the fall is always straight down, independent of the facing. It
//   starts at (sub_10971(ax)+0Ch, sub_10988(ay)+8) with a fixed x, moves 8px per frame to
//   sub_10988(ty)+8, swaps unk_FA160 to unk_FA190 after the third frame, then draws the six
//   unk_FA400 impact frames at (sub_10971(tx)+0Ch, sub_10988(ty)+8).
//   Target tile = dword_FA8B0+2 / word_FA8B4 -> battle_atk_tx_/battle_atk_ty_.
void CombatII::battle_fx_47712(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    auto tile_x = [&](int t) { return (t - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X; }; // sub_10971
    auto tile_y = [&](int t) { return (t - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y; }; // sub_10988
    weather_tick_enabled_ = false;                                 // sub_103A8
    const int tx = battle_atk_tx_;                                 // dword_FA8B0+2
    const int ty = battle_atk_ty_;                                 // word_FA8B4
    const int ux = (int)(int8_t)A.x;
    const int uy = (int)(int8_t)A.y;
    const int facing = (int)(uint8_t)A.facing;
    const int x = tile_x(ux) + 0x0C;                                // var_20: fixed for the whole fall
    int y = tile_y(uy) + 8;                                        // var_C
    const int count = (tile_y(ty) + 8 - y) >> 3;                    // var_4
    A.anim_frame = 5;                                              // mov byte [edi+64h],5
    game_timer_set(0x1E);                                          // sub_1033B(1Eh)
    for (int i = 0; i < 2 && !should_exit_; ++i) {                  // loc_477B5
        battle_fx_present_454b3();                                 // sub_45559 = 454B3 + 5E9E8
        A.anim_frame = (uint8_t)(A.anim_frame + 1);
        wait_game_tick();                                          // sub_499E4
    }
    battle_fx_present_454b3();                                     // call sub_45559 after the loop
    // ASM 74777: the x/y offsets ([+4]/[+6]) come from the facing record, but the sprite pointer
    // is read from entry 0 of the bank (`mov ebx,[esp+34h+var_30]; mov ebx,[ebx+8]`). Every
    // facing therefore draws the entry-0 sprite with the facing record's offsets.
    auto blit_facing_offsets_entry0_sprite = [&](int base_i, int px, int py) {
        const int off_i = base_i + facing;
        if (off_i < 0 || (size_t)off_i >= battle_effects_.size()) return;
        if (base_i < 0 || (size_t)base_i >= battle_effects_.size()) return;
        const TerrainOverlayFrame& off = battle_effects_[(size_t)off_i];
        const TerrainOverlayFrame& spr = battle_effects_[(size_t)base_i];
        if (spr.rle.empty()) return;
        blit_sprite_480(px + off.x, py + off.y, spr.rle.data());
    };
    // The ASM flight loop (loc_477E7) has no wait: it only blits and calls sub_5E9E8. Drop the
    // pose loop's 0x1E period to one tick so the fall keeps the original speed.
    game_timer_set(1);
    for (int f = 0; f < count && !should_exit_; ++f) {              // loc_477E7
        y += 8;
        // ASM 74745/74751: frames 0..2 use unk_FA160, from frame 3 on unk_FA190.
        const int base = (f <= 2) ? 20 : 24;
        battle_fx_world();
        const int jx = combat_rand(3) - 1;                         // ASM order: x first (sub_499BD)
        const int jy = combat_rand(3) - 1;                         // then y
        blit_facing_offsets_entry0_sprite(base, x + jx, y + jy);   // +-1px jitter
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();                                          // port pacing (the ASM only presents)
    }
    const int ix = tile_x(tx) + 0x0C;                               // var_24: 10971(tx)+0Ch
    const int iy = tile_y(ty) + 8;                                  // var_10: 10988(ty)+8
    game_timer_set(0x0C);
    for (int i = 0; i < 6 && !should_exit_; ++i) {                  // loc_478DE: unk_FA400 entry i
        battle_fx_world();
        fx_blit_battle_spr(1, i, ix, iy);
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();
    }
    A.anim_frame = 0;                                              // mov byte [edi+64h],0
    battle_fx_present_454b3();                                     // sub_45559 = 454B3 + 5E9E8
    weather_tick_enabled_ = true;                                  // sub_103A0
}

// sub_4798A(eax=unit, edx=mode): 0 = unk_FA070 + 0x2C+facing*8 (8 frames),
//   1 = unk_FA400 + 0x1D+facing*7 (7 frames). Stamps each frame at a fixed anchor and redraws the unit.
void CombatII::battle_fx_4798a(int unit_index, int mode) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    const int dir = (int)A.facing & 3;
    const int ax = (A.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 12;
    const int ay = (A.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y;
    game_timer_set(0x0C);                                          // sub_1033B(0Ch)
    const int base = (mode == 0) ? (0x2C + dir * 8) : (0x1D + dir * 7);
    const int count = (mode == 0) ? 8 : 7;
    for (int i = 0; i < count && !should_exit_; ++i) {
        battle_fx_world();
        fx_blit_battle_spr(mode == 0 ? 0 : 1, base + i, ax, ay);
        battle_draw_unit_now(unit_index);                           // sub_12F2A
        battle_fx_commit();
        wait_game_tick();
    }
}

// sub_47A96 (wc 0Ch): a trail of up to three projectiles (1000-byte slots) that fly to the
//   selected tile in 4px steps. total = N + 0Ch frames. Slot 2 joins at frame 6 and slot 3 at
//   frame 0Ch; the leading slot drops out at total-0Bh and the next at total-5. Every drawn
//   slot uses the same unk_FA1C0 + facing*12 record, jittered by +-1px.
//   Target tile = dword_FA8B0+2 / word_FA8B4 -> battle_atk_tx_/battle_atk_ty_.
//   A facing above 3 zeroes the step; the original's start coordinates are uninitialized (the
//   port uses 0) and total = unit.y + 0Ch (ASM 74936-74947).
void CombatII::battle_fx_47a96(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    auto tile_x = [&](int t) { return (t - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X; }; // sub_10971
    auto tile_y = [&](int t) { return (t - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y; }; // sub_10988
    weather_tick_enabled_ = false;                                 // sub_103A8
    const int tx = battle_atk_tx_;                                 // dword_FA8B0+2
    const int ty = battle_atk_ty_;                                 // word_FA8B4
    const int ux = (int)(int8_t)A.x;
    const int uy = (int)(int8_t)A.y;
    const int facing = (int)(uint8_t)A.facing;
    int base_x = 0, base_y = 0, step_x = 0, step_y = 0;
    int count = uy;                                                // var_1C = unit.y before the jump table
    if (facing <= 3) {                                             // cmp al,3 / ja loc_47C5C
        switch (facing) {
            case 0:                                                // loc_47B02
                base_x = tile_x(ux) + 0x18;
                base_y = tile_y(uy) + 0x0C;
                step_y = 4;
                count = (tile_y(ty) - base_y) >> 2;
                break;
            case 1:                                                // loc_47B60
                base_y = tile_y(uy) + 4;
                base_x = tile_x(ux) - 8;
                step_x = -4;
                count = (base_x - tile_x(tx + 1)) >> 2;
                break;
            case 2:                                                // loc_47BB2
                base_x = tile_x(ux) + 0x18;
                base_y = tile_y(uy - 1) - 8;
                step_y = -4;
                count = (base_y - tile_y(ty)) >> 2;
                break;
            default:                                               // loc_47C06
                base_y = tile_y(uy) + 4;
                base_x = tile_x(ux + 1) + 0x20;
                step_x = 4;
                count = (tile_x(tx + 1) - base_x) >> 2;
                break;
        }
    }
    int slot_x[3] = { base_x, base_x, base_x };                     // loc_47C5E copies the base into all 3 slots
    int slot_y[3] = { base_y, base_y, base_y };
    A.anim_frame = 5;                                              // mov byte [edi+64h],5
    game_timer_set(0x1E);                                          // sub_1033B(1Eh)
    for (int i = 0; i < 2 && !should_exit_; ++i) {                  // loc_47C8C
        battle_fx_present_454b3();                                 // sub_45559 = 454B3 + 5E9E8
        A.anim_frame = (uint8_t)(A.anim_frame + 1);
        wait_game_tick();                                          // sub_499E4
    }
    battle_fx_present_454b3();                                     // call sub_45559 after the loop
    const int total = count + 0x0C;                                // add ecx,0Ch
    int active = 1;                                                // var_8: 1 -> 2 at frame 6, 3 at frame 0Ch
    int first = 0;                                                 // var_18: leading slot still drawn
    game_timer_set(1);                                             // mov eax,1 / sub_1033B
    for (int f = 0; f < total && !should_exit_; ++f) {              // loc_47CDE
        if (f == 6) active = 2;                                    // cmp ax,6
        else if (f == 0x0C) active = 3;                            // cmp ax,0Ch
        if (f == total - 0x0B) first = 1;                          // lea ebx,[edx-0Bh]
        else if (f == total - 5) first = 2;                        // sub edx,5
        battle_fx_world();
        for (int s = first; s < active; ++s) {                     // loc_47D38
            slot_x[s] += step_x;
            slot_y[s] += step_y;
            const int jx = combat_rand(3) - 1;                     // ASM order: x first (sub_499BD)
            const int jy = combat_rand(3) - 1;                     // then y
            fx_blit_battle_spr(0, 28 + facing,                     // unk_FA1C0 + facing
                               slot_x[s] + jx, slot_y[s] + jy);    // +-1px jitter
        }
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();                                          // sub_499E4 (one tick; timer = 1)
    }
    battle_fx_present_454b3();                                     // sub_45559 = 454B3 + 5E9E8
    weather_tick_enabled_ = true;                                  // sub_103A0
}

// sub_47E79 (wc 10h): stamps the five unk_FA400 frames 0Ch..10h over every target, holds the
// last frame for one extra tick, and freezes the weather phase for the duration
// (sub_103A8 at the start, sub_103A0 at the end; ASM 75232/75286).
void CombatII::battle_fx_47e79(int unit_index) {
    (void)unit_index;
    weather_tick_enabled_ = false;                                 // sub_103A8 (byte_70006 = 0)
    game_timer_set(0x10);                                          // sub_1033B(10h)
    for (int i = 0; i < 5 && !should_exit_; ++i) {                  // cmp bx,5; jl
        battle_fx_world();
        for (int ti : battle_target_list_) {
            if (ti < 0 || (size_t)ti >= units_.size()) continue;
            const auto& T = units_[(size_t)ti];
            const int tx = (T.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 12;
            const int ty = (T.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y;
            fx_blit_battle_spr(1, 0x0C + i, tx, ty);
        }
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();
    }
    wait_game_tick();                                              // sub_499E4: frame 10h held
    weather_tick_enabled_ = true;                                  // sub_103A0 (byte_70006 = 1)
}

// sub_47F3C (wc 13h): alternates frames 0x28 (facing < 2) / 0x2A at the sub_135EB centre, 9 times.
void CombatII::battle_fx_47f3c(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    int cx = 0, cy = 0;
    unit_screen_center(A, cx, cy);                                  // sub_135EB
    const int base = ((int)A.facing < 2) ? 0x28 : 0x2A;
    game_timer_set(3);
    for (int i = 0; i < 9 && !should_exit_; ++i) {
        battle_fx_world();
        fx_blit_battle_spr(0, base + (i & 1), cx, cy);
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();
        present_cutscene_frame();                                   // sub_45559
        wait_game_tick();
    }
}

// sub_47FDC (class 5Ch): sub_200DE(unit, 4) centres 4 tiles towards the facing first, then 32
// passes stamp unk_FA400 frame 15h + (cx & 7) at a fixed anchor: the loop counter `and cl,7`
// wraps, so 15h..1Ch repeats four times (ASM 75368/75390).
void CombatII::battle_fx_47fdc(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    {   // sub_200DE(unit, 4): direction 0..3 -> (x,y+4)/(x-4,y)/(x,y-4)/(x+4,y); > 3 does nothing
        static const int kDx[4] = { 0, -1, 0, 1 };
        static const int kDy[4] = { 1, 0, -1, 0 };
        const int f = (int)A.facing;                                 // [63h], not masked
        if (f >= 0 && f <= 3)
            camera_center_on((int)(int8_t)A.x + kDx[f] * 4, (int)(int8_t)A.y + kDy[f] * 4);
    }
    const int ax = (A.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 12;
    const int ay = (A.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y + 8;
    game_timer_set(0x0C);
    for (int i = 0; i < 0x20 && !should_exit_; ++i) {
        battle_fx_world();
        fx_blit_battle_spr(1, 0x15 + (i & 7), ax, ay);               // unk_FA400+15h+(cx&7)
        battle_fx_overlay();
        battle_fx_commit();
        wait_game_tick();
    }
}

// x86emu probe_46e27_var8.py (run_2ef4a_call_capture): at the 42854 call the
// uninitialized word at [esp+28Ch-8] is 0. The original's cmp var_8,8 therefore
// takes loc_47059 and selects group 9 for 0x91/0x94..0x98. The event path uses the
// same zeroed caller slot.
constexpr int kSub46E27StackVar8 = 0;

// sub_46E27: interpolates a small BATTLE.SYB projectile from attacker towards the tile in
// dword_FA8B0+2 / word_FA8B4. unk_FA070 is a table of 4-direction groups of 12-byte records:
// loc_47063 computes base = unk_FA070 + var_8*30h (four records per group) and then indexes
// base + facing*12, so the drawn record is var_8*4 + facing. var_8 (the class group) also
// selects the pose reset, the direction override and the 1/6-tick pacing.
void CombatII::play_weapon_class5_projectile_at(CombatUnitPlacement& attacker,
                                                int tx, int ty, bool reaches_target,
                                                int stack_var8) {
    const bool linked = attacker.code_b >= 1 && attacker.code_b <= 4 && attacker.linked_class >= 0;
    const int effect_class = linked ? attacker.linked_class : attacker.combat_class;
    // sub_46F15..46FE5: frame_group (var_8) selects the BATTLE.SYB record group
    // (base = unk_FA070 + var_8*30h, four direction records per group) and, for 8/9,
    // the direction override. It also drives the pose reset (<4) and the 6-vs-1 timer.
    int frame_group = -1;
    bool override_direction = false;
    if (effect_class >= 0x15 && effect_class <= 0x18) {
        frame_group = effect_class - 0x15;
    } else if (effect_class >= 0x35 && effect_class <= 0x38) {
        frame_group = 4;
    } else if (effect_class == 0x8C || effect_class == 0x8D ||
               effect_class == 0x92 || effect_class == 0x93) {
        frame_group = 8;
        override_direction = true;
    } else if (effect_class == 0x90) {
        frame_group = 9;
    } else if (effect_class == 0x91 ||
               (effect_class >= 0x94 && effect_class <= 0x98)) {
        // 0x91/0x94..0x98 enter at loc_46FE5 without a group store; the original
        // tests the inherited var_8 slot against 8. The x86emu probe pins the
        // sub_2EF4A caller slot to 0, so loc_47059 selects group 9.
        frame_group = (stack_var8 == 8) ? 8 : 9;
        override_direction = true;
    } else {
        return;
    }

    // sub_46E27 starts at sub_10971(A.x)+0x0C and uses sub_10988(A.y)-2.
    const int source_x = (attacker.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ +
                         TILE_ANCHOR_X + CENTER_ADD_X;
    const int source_y = (attacker.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ +
                         TILE_ANCHOR_Y - 2;
    int target_x = 0, target_y = 0;
    const int target_oi = battle_unit_index_at(tx, ty); // sub_11DB2
    if (target_oi >= 0 && (size_t)target_oi < units_.size()) {
        unit_screen_center(units_[(size_t)target_oi], target_x, target_y); // sub_135EB: target centre
    } else {
        target_x = (tx - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ +
                   TILE_ANCHOR_X + CENTER_ADD_X;                         // 10971 + 0Ch
        target_y = (ty - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ +
                   TILE_ANCHOR_Y - 2;                                    // 10988 - 2
    }

    // loc_46EC5 bounds test: [x-16, x-16+0x120) / [y-4, y-4+0xC0).
    if ((uint16_t)(target_x - 0x10) >= 0x120 ||
        (uint16_t)(target_y - 4) >= 0xC0) return;
    const int source_x16 = (int16_t)source_x;
    const int source_y16 = (int16_t)source_y;
    target_x = (int16_t)target_x;
    target_y = (int16_t)target_y;
    if (source_x16 == target_x && source_y16 == target_y) return;

    // loc_46FE5..4704E: classes 0x8C/0x8D/0x91..0x98 replace the facing byte with
    // the larger absolute tile delta (equal |dx|/|dy| falls through to the y axis;
    // an equal coordinate selects north). 0x90 keeps the facing byte.
    int direction = attacker.facing & 3;
    if (override_direction) {
        const int dx = tx - attacker.x;
        const int dy = ty - attacker.y;
        if (std::abs(dx) > std::abs(dy))
            direction = (attacker.x < tx) ? 3 : 1;
        else
            direction = (attacker.y < ty) ? 0 : 2;
    }
    const size_t frame_index = (size_t)(frame_group * 4 + direction); // unk_FA070 + group*30h + facing*12
    if (frame_index >= battle_effects_.size()) return;
    const TerrainOverlayFrame& projectile = battle_effects_[frame_index];
    if (projectile.rle.empty()) return;

    // loc_47085-47157: direction bit 0 selects the matching tile axis; var_18 = 4 * |delta|.
    const int tile_delta = (direction & 1) ? tx - attacker.x : ty - attacker.y;
    const int steps = std::abs(tile_delta) * 4;
    if (steps <= 0 && reaches_target) return;
    // var_1C/var_4 hold signed 16-bit screen coordinates scaled by 100. The ASM's
    // idiv deltas are proportional to (target*100 - source*100); a dodge with a zero
    // facing-axis tile delta still flies until the viewport edge, so keep its divisor nonzero.
    int current_x = (int16_t)(source_x16 * 100);
    int current_y = (int16_t)(source_y16 * 100);
    const int interpolation_divisor = std::max(1, steps);
    const int step_x = ((target_x - source_x16) * 100) / interpolation_divisor;
    const int step_y = ((target_y - source_y16) * 100) / interpolation_divisor;

    const bool old_weather_tick = weather_tick_enabled_;
    weather_tick_enabled_ = false; // sub_103A8/sub_103A0: freeze the weather phase during flight
    if (frame_group < 4) reset_unit_pose(attacker); // 4715E: sub_12124 for classes 15h..18h
    game_timer_set(frame_group == 8 ? 6 : 1);       // 47170..47187: var_8==8 -> 6, else 1
    auto blit_battle_projectile = [&](int x, int y) {
        uint8_t* dest = video_.get_backbuffer();
        if (!dest || projectile.rle.size() < 2) return;
        const std::vector<uint8_t>& rle = projectile.rle;
        const uint16_t chunks = (uint16_t)(rle[0] | (rle[1] << 8));
        size_t pos = 2;
        int64_t rel = 0;
        for (uint16_t i = 0; i < chunks; ++i) {
            if (pos + 4 > rle.size()) break;
            const uint16_t skip = (uint16_t)(rle[pos] | (rle[pos + 1] << 8));
            const size_t payload = (size_t)rle[pos + 2] * 4u + rle[pos + 3];
            pos += 4;
            rel += skip;
            if (pos + payload > rle.size()) break;
            for (size_t b = 0; b < payload; ++b) {
                // sub_5F3FD writes into a 480x400 canvas whose displayed window is
                // columns 0..319 and rows 100..299. The +100-row canvas baseline
                // cancels when cropped, but each RLE row still has a 480px stride.
                const int64_t canvas_x_raw = (int64_t)x + rel + (int64_t)b;
                int64_t row_offset = canvas_x_raw / 480;
                int64_t canvas_x = canvas_x_raw % 480;
                if (canvas_x < 0) { canvas_x += 480; --row_offset; }
                const int64_t screen_y = (int64_t)y + row_offset;
                if (canvas_x < SCREEN_W && screen_y >= 0 && screen_y < SCREEN_H)
                    dest[(size_t)screen_y * SCREEN_W + (size_t)canvas_x] = rle[pos + b];
            }
            rel += (int64_t)payload;
            pos += payload;
        }
    };
    int remaining = steps;
    for (;;) {
        // loc_4718C: hit/guard stops at the target via the distance counter; dodge flies
        // off-screen.
        if (reaches_target && --remaining < 0) break;
        current_x = (int16_t)(current_x + step_x);
        current_y = (int16_t)(current_y + step_y);
        const int draw_x = current_x / 100 + projectile.x;
        const int draw_y = current_y / 100 + projectile.y;

        render_battle_frame(); // the original restores the previous background; the port redraws the world
        blit_battle_projectile(draw_x, draw_y); // sub_5F3FD on 480px rows, cropped to the 320x200 viewport
        render_overlay();
        video_.present();
        wait_game_tick();

        // sub_47289..loc_472A6: stop when the metadata-offset position leaves the screen.
        if (draw_x <= 0 || draw_x >= SCREEN_W || draw_y <= 0 || draw_y >= SCREEN_H ||
            should_exit_ || skip_cutscene_) break;
    }
    // loc_472AC..loc_47350: only var_8 == 9 runs the impact block (0x90 directly, and
    // 0x91/0x94..0x98 when the inherited slot test gives 9). Every other group jumps straight
    // to loc_47350 (sub_103A0).
    if (frame_group == 9) {
        game_timer_set(0x10);                                  // mov eax,10h; sub_1033B
        for (int di = 0; di < 6 && !should_exit_; ++di) {      // loc_472C7: cmp di,6
            // Odd passes rest at 0, even passes sit at -((6-di)/2): -3, 0, -2, 0, -1, 0.
            // This is the low word of dword_BA838 (the port's cam_fine_y_).
            cam_fine_y_ = (int16_t)((di & 1) ? 0 : -((6 - di) / 2));
            battle_fx_454b3();                                 // sub_454B3 at the shaken camera
            fx_blit_battle_spr(1, di + 6, target_x, target_y); // unk_FA400 + (di+6)*12 (+4/+6/+8)
            battle_fx_commit();                                // sub_5E9E8
            wait_game_tick();                                  // sub_499E4
        }
        // The last pass (di=5, odd) already leaves 0; this also covers a quit in mid-loop.
        cam_fine_y_ = CAM_FINE_Y_REST;
    }
    weather_tick_enabled_ = old_weather_tick;                  // loc_47350: sub_103A0
    // sub_1E61D loc_1E989 immediately resets the outer attack timer to 0x10 ticks.
}

// Compatibility wrapper for callers that already hold the target unit. sub_46E27 itself
// works from the selected tile (FA8B0/FA8B4), so the unit form only supplies that tile.
void CombatII::play_weapon_class5_projectile(CombatUnitPlacement& attacker,
                                              const CombatUnitPlacement& target,
                                              bool reaches_target) {
    play_weapon_class5_projectile_at(attacker, target.x, target.y, reaches_target,
                                     kSub46E27StackVar8);
}

// sub_499BD(n): random value in 0..n-1. The original uses the C runtime rand, whose sequence
// cannot be reproduced, so the port uses a deterministic LCG.
int CombatII::combat_rand(int n) {
    if (n <= 0) return 0;              // sub_499BD: test ax,ax / jz -> no rand_ call
    combat_rng_ = combat_rng_ * 1103515245u + 12345u;
    return (int)((combat_rng_ >> 16) % (uint32_t)n);
}

// ---- sub_4F369 / sub_4F3AE / sub_4F427 / sub_4F450 (system-menu music/SFX toggles) ----
//   sub_4F369: word_FDAE8 == 1 and byte_FF0B7 < 0x12 -> track = byte_FF0B7 + 2 (the byte is
//              the high byte of dword unk_FF0B4), sub_5AEB5(track, 1), sub_5AA81 x3, then
//              clears word ptr dword_BA834. That word is the FPM animation frame counter
//              incremented by sub_10AEB (0..0x5A); the port's FPM view is static, so there
//              is no equivalent counter state to clear.
//   sub_4F3AE: word_FDAE8 == 0 -> sub_5AF1B (stop the CD).
//   sub_4F427: byte_FF0B8 > 0 and word_FDAE6 == 1 -> sub_5CC20(0Ah, 0, 3E7h).
//   sub_4F450: byte_FF0B8 > 0 -> sub_5CD0D(0) (stop SFX channel 0).
// sub_5AEB5 starts the track at its TOC start with the loop flag set (sub_4F369 passes 1);
// sub_5AA81 restarts it when the drive reports not-busy. Cdda::play_track starts the same
// whole-track playback and wraps at the track end in its mixer callback, which is the audible
// result of the 5AA81 poll loop without depending on the battle frame loop.
void CombatII::battle_music_start_4f369() {
    if (!battle_music_on_) return;                        // cmp word_FDAE8,1 / jnz
    if ((int8_t)battle_bgm_id_ >= 0x12) return;           // cmp byte_FF0B7,12h / jge
    const int track = (int8_t)battle_bgm_id_ + 2;         // mov eax,[unk_FF0B4]; sar 18h; add 2
    battle_bgm_current_track_ = track;
    battle_bgm_active_ = Cdda::play_track(track, true);   // sub_5AEB5(track, 1) + 3x sub_5AA81
    if (battle_trace_)
        fprintf(stderr, "COMBAT: music start track=%d loop=1 (sub_4F369/sub_5AEB5)\n", track);
}

void CombatII::battle_music_stop_4f3ae() {
    if (battle_music_on_) return;                         // cmp word_FDAE8,0 / jnz
    Cdda::stop();                                         // sub_5AF1B (sub_5AF42)
    battle_bgm_active_ = false;
    if (battle_trace_) fprintf(stderr, "COMBAT: music stop (sub_4F3AE/sub_5AF1B)\n");
}

// sub_4F3BD: byte_FF0B8 > 0 -> sub_5CD0D(0) (stop SFX channel 0), copy
// off_75480[unk_FF0B5>>24] into the MAGICSPR name buffer, then sub_5CA62 loads it into sample
// slot 0. unk_FF0B5+3 is byte_FF0B8, so the table index is the SFX id itself (sar 18h
// sign-extends the byte). off_75480's six contiguous pointers are {"OPTION 보기",
// "rain-out.bsp", "stream.bsp", "wat-fall.bsp", "wind.bsp", "sea.bsp"}; the sixth is also
// labelled off_75494 because sub_54743 references it directly.
// sub_4F427 starts slot 0; the port keeps the loaded path and starts it on channel 0 there.
void CombatII::battle_sfx_start_4f3bd() {
    const int id = (int8_t)battle_sfx_id_;
    if (id <= 0) return;                                  // cmp byte_FF0B8,0 / jle
    static const char* const kSamples[] = {
        "OPTION 보기", "rain-out.bsp", "stream.bsp", "wat-fall.bsp", "wind.bsp", "sea.bsp",
    };
    if (id >= (int)(sizeof(kSamples) / sizeof(kSamples[0]))) {
        if (battle_trace_) fprintf(stderr, "COMBAT: sfx sample id=%d outside off_75480 (4F3BD)\n", id);
        return;
    }
    Audio::stop_channel0();                               // sub_5CD0D(0)
    battle_sfx_sample_path_ = game_path((std::string("MAGICSPR/") + kSamples[id]).c_str());
    if (battle_trace_)
        fprintf(stderr, "COMBAT: sfx sample id=%d '%s' (sub_4F3BD -> 5CA62 slot 0)\n",
                id, kSamples[id]);
}

void CombatII::battle_sfx_preview_4f427() {
    if ((int8_t)battle_sfx_id_ <= 0) return;              // cmp byte_FF0B8,0 / jle (signed)
    if (!battle_sfx_on_) return;                          // cmp word_FDAE6,1 / jnz
    if (battle_sfx_sample_path_.empty()) return;          // slot 0 was never loaded
    if (battle_trace_)
        fprintf(stderr, "COMBAT: sfx start sample=0 channel=0 loop=3E7 (sub_4F427 -> 5CC20)\n");
    Audio::play_cached_loop_channel0(battle_sfx_sample_path_);
}

void CombatII::battle_sfx_stop_4f450() {
    if ((int8_t)battle_sfx_id_ <= 0) return;              // cmp byte_FF0B8,0 / jle (signed)
    Audio::stop_channel0();                               // sub_5CD0D(0)
    if (battle_trace_) fprintf(stderr, "COMBAT: sfx stop channel=0 (sub_4F450)\n");
}

// sub_4F4CD(id) -> sub_5CB97(0x0A, id+1, 1): starts the sample that 4F460 loaded into slot
// id+1. Only word_FDAE6 == 1 (system-menu SFX on) produces sound.
void CombatII::sfx(int id) {
    if (!battle_sfx_on_) return;                 // word_FDAE6 (system menu SFX toggle)
    const int slot = id + 1;
    if (slot >= 0 && (size_t)slot < battle_ssp_slot_path_.size() &&
        !battle_ssp_slot_path_[(size_t)slot].empty()) {
        if (script_trace_) fprintf(stderr, "COMBAT: sfx %d -> slot %d (sub_4F4CD)\n", id, slot);
        Audio::play_cached(battle_ssp_slot_path_[(size_t)slot]);
    } else if (script_trace_) {
        fprintf(stderr, "COMBAT: sfx %d (sub_4F4CD, slot %d empty)\n", id, slot);
    }
}

// sub_1E4E1(caster, target, f8): elemental impact overlay.  Frame index is
// ((caster[15h] & 7) >> 1) * 3 + 0x15 + f8 into the CHR_EFFC descriptor table (unk_BB878,
// 12 bytes per entry: +0 x offset, +2 y offset, +4 frame data).  It is drawn at the target's
// sub_135EB centre plus the entry offsets through sub_5F3FD (480-stride canvas).
void CombatII::battle_fx_1e4e1(int caster_index, int target_index, int f8) {
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return;
    if (target_index < 0 || (size_t)target_index >= units_.size()) return;
    const int bits = (int)(units_[(size_t)caster_index].combat_flags_15 & 7);
    if (bits == 0) return;                                            // test dl,7 ; jz 1E55F
    const int idx = ((bits >> 1) * 3) + 0x15 + f8;
    if (idx < 0 || (size_t)idx >= chr_effc_.size()) return;
    const TerrainOverlayFrame& fr = chr_effc_[(size_t)idx];
    if (fr.rle.empty()) return;
    int cx = 0, cy = 0;
    unit_screen_center(units_[(size_t)target_index], cx, cy);         // sub_135EB
    blit_sprite_480(cx + fr.x, cy + fr.y, fr.rle.data());             // sub_5F3FD
}

// sub_135EB: screen centre of a unit's (facing, pose 0) frame.
//   x = sub_10971(tile x) + 12 + entry[4] + entry[2]/2
//   y = sub_10988(tile y) + 2 + entry[5] + entry[3]/2
// The port keeps the sub_10971/10988 output on the same convention as render_sprites sx/sy
// (without walk_off).
void CombatII::unit_screen_center(const CombatUnitPlacement& u, int& cx, int& cy) {
    // sub_135EB uses sub_10971/sub_10988 (= +4/+4) unchanged; this is not the unit anchor.
    const int sx = (u.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X;
    const int sy = (u.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y;
    const NC2Frame* f = nc2_frame_for(u.sprite_type, u.facing & 3, 0);
    if (f) { cx = sx + CENTER_ADD_X + f->x_off + f->w / 2; cy = sy + CENTER_ADD_Y + f->y_off + f->h / 2; }
    else   { cx = sx + CENTER_ADD_X;                       cy = sy + CENTER_ADD_Y + 6; }
}

// sub_174CF: 5 when [+5C] is 1..4 and the linked unit ([+77h]) class is 0x17, else
// unk_72793[[+11h]*3].
int CombatII::weapon_class(const CombatUnitPlacement& u) const {
    if (u.code_b >= 1 && u.code_b <= 4 && u.linked_class == 0x17) return 5;
    return weapon_class_for_type(u.combat_class);
}

// sub_184A4(item, column) = ITEM.DAT[(item-1)*66 + column] as an unsigned byte; item 0 gives 0.
int CombatII::battle_lookup_184a4(int type, int column) const {
    if (type <= 0 || column < 0) return 0;
    const size_t off = (size_t)(type - 1) * 66u + (size_t)column;
    return off < battle_lookup_table_.size() ? battle_lookup_table_[off] : 0;
}

// Narrow condition under which the WC1 scan may use a vector lookup instead of the list/grid walk.
bool CombatII::battle_wc1_static_occupancy_unambiguous() const {
    if (!battle_sce_snapshot_complete_ || !battle_wc1_occupancy_state_known_ ||
        map_w_ == 0 || map_h_ == 0) return false;
    const size_t map_cells = (size_t)map_w_ * (size_t)map_h_;
    if (map_cells > 10000u) return false;
    std::vector<uint8_t> occupied(map_cells, 0);
    for (const CombatUnitPlacement& unit : units_) {
        if (!unit.active) continue;
        // Membership follows loc_4F0D3 (every surviving record is in CC968[[+0Eh]-1]); the
        // outer SCE group and a [+77h] link do not change it, so linked and group-0 units take
        // part in the modeled occupancy exactly like ordinary ones.
        if (unit.hp <= 0 || !unit.occupancy_hp_known || !unit.battle_list_membership_modeled ||
            unit.memory_army < 1 || unit.memory_army > 4 ||
            unit.x < 0 || unit.y < 0 || unit.x >= (int)map_w_ || unit.y >= (int)map_h_ ||
            unit.sprite_type < 0 || unit.sprite_type >= 0x12C ||
            !char_file_name_for_type(unit.sprite_type)) return false;
        // sub_11E04 uses the D66A8 footprint (not the NC2 render frame's tile_w/tile_h).
        // Require the complete NC2 descriptor set for drawing, but derive occupancy from the
        // same raw table entry the original uses. This also covers large WC1 units.
        const auto nc2_it = nc2_chars_.find(unit.sprite_type);
        if (nc2_it == nc2_chars_.end() || !nc2_it->second ||
            nc2_it->second->count() != NC2Parser::DIR_COUNT * NC2Parser::POSE_COUNT) return false;
        int foot_w = 1, foot_h = 1;
        if (!battle_d66a8_footprint(unit.sprite_type, (int)unit.facing & 3,
                                    &foot_w, &foot_h) ||
            foot_w < 1 || foot_h < 1) return false;
        const int ux = (int)(int8_t)unit.x, uy = (int)(int8_t)unit.y;
        // sub_11E04 only writes when the base tile itself passes the padded guard.
        if (ux < 2 || ux >= (int)map_w_ - 2 || uy < 4 || uy >= (int)map_h_ - 4) return false;
        for (int row = 0; row < foot_h; ++row) {
            const int cy = uy - row;
            for (int col = 0; col < foot_w; ++col) {
                const int cx = ux + col;
                if (cx < 0 || cy < 0 || cx >= (int)map_w_ || cy >= (int)map_h_) return false;
                const size_t tile = (size_t)cy * map_w_ + (size_t)cx;
                if (occupied[tile] != 0) return false;
                occupied[tile] = 1;
            }
        }
    }
    return true;
}

// sub_516D0 clears each selected unit with sub_11EE4, then either group-0 sub_16D3E or
// group!=0 sub_50BAF updates occupancy and writes final footprints with sub_11E04. sub_16CF3
// links a mover to an existing occupant on its committed tile; sub_16AEF removes it from the
// old tile while stepping. Therefore routes of different selected movers may share tiles. The
// WC1 shortcut still rejects self-revisits, stationary-unit tiles, and any unproven final
// occupancy, now using the D66A8 footprint instead of a 1x1 base cell.
bool CombatII::battle_wc1_group0_move_preserves_occupancy(const VmEvent& ev, const char** reject_reason) const {
    auto reject = [&](const char* reason) {
        if (reject_reason) *reject_reason = reason;
        return false;
    };
    if (!ev.walk_occupancy_preserving_candidate || ev.walk_units.empty())
        return reject("VM 0x05 is not a complete modeled batch");
    const bool group0 = ev.walk_group == 0;
    if (group0 != ev.walk_sets_start_tile)
        return reject("VM 0x05 walk group/start-tile mismatch");
    if (!battle_sce_snapshot_complete_ || !battle_wc1_occupancy_state_known_)
        return reject("occupancy snapshot/latch is not valid before VM 0x05");
    if (!battle_wc1_static_occupancy_unambiguous())
        return reject("pre-move static occupancy or loaded class-0 descriptors are unproven");

    const size_t map_cells = (size_t)map_w_ * (size_t)map_h_;
    std::vector<int> initial_occupant(map_cells, -1);
    std::vector<int> final_occupant(map_cells, -1);
    std::vector<uint8_t> moving(units_.size(), 0);
    std::vector<uint8_t> vacates_start(units_.size(), 0);
    for (const VmWalkUnit& walk : ev.walk_units) {
        if (walk.unit_index < 0 || (size_t)walk.unit_index >= units_.size())
            return reject("VM 0x05 contains an unresolved unit reference");
        const size_t ui = (size_t)walk.unit_index;
        if (moving[ui] != 0) return reject("VM 0x05 selects the same unit more than once");
        moving[ui] = 1;
        const CombatUnitPlacement& unit = units_[ui];
        if (!unit.active || !unit.battle_list_membership_modeled ||
            unit.memory_army < 1 || unit.memory_army > 4)
            return reject("VM 0x05 unit is outside the modeled ordinary army lists");
        if (group0) {
            if (walk.path.empty() || walk.path.size() > 31 ||
                ev.walk_frames < (int)walk.path.size() + 1)
                return reject("VM 0x05 group-0 path length is outside the proven batch format");
            if (walk.path.front().first != unit.x || walk.path.front().second != unit.y)
                return reject("VM 0x05 path start differs from the current unit tile");
        } else {
            // sub_50BAF reads exactly one destination and keeps the current start tile.
            if (walk.path.size() != 1 || ev.walk_frames < 2)
                return reject("VM 0x05 non-group path is outside the proven batch format");
        }
        if (walk.path.back().first != unit.x || walk.path.back().second != unit.y)
            vacates_start[ui] = 1;
    }
    for (size_t ui = 0; ui < units_.size(); ++ui) {
        const CombatUnitPlacement& unit = units_[ui];
        if (!unit.active) continue;
        int foot_w = 1, foot_h = 1;
        if (!battle_d66a8_footprint(unit.sprite_type, (int)unit.facing & 3,
                                    &foot_w, &foot_h) || foot_w < 1 || foot_h < 1)
            return reject("pre-move unit footprint descriptor is unavailable");
        const int ux = (int)(int8_t)unit.x, uy = (int)(int8_t)unit.y;
        if (ux < 2 || ux >= (int)map_w_ - 2 || uy < 4 || uy >= (int)map_h_ - 4)
            return reject("pre-move unit base is outside the CC998 interior");
        for (int row = 0; row < foot_h; ++row) {
            const int cy = uy - row;
            for (int col = 0; col < foot_w; ++col) {
                const int cx = ux + col;
                if (cx < 0 || cy < 0 || cx >= (int)map_w_ || cy >= (int)map_h_)
                    return reject("pre-move unit footprint leaves the occupancy map");
                const size_t tile = (size_t)cy * map_w_ + (size_t)cx;
                if (initial_occupant[tile] >= 0)
                    return reject("pre-move unit footprints are not unique in the occupancy map");
                initial_occupant[tile] = (int)ui;
            }
        }
    }

    for (const VmWalkUnit& walk : ev.walk_units) {
        std::vector<uint8_t> path_seen(map_cells, 0);
        int previous_x = -1, previous_y = -1;
        for (size_t pi = 0; pi < walk.path.size(); ++pi) {
            const auto& point = walk.path[pi];
            const int x = point.first, y = point.second;
            // SCE and BattleUnit coordinates are signed bytes; also require the exact interior
            // accepted by sub_11DB2/sub_11F74 so no edge clipping or CC998 omission is ambiguous.
            if (x < 0 || x > 127 || y < 0 || y > 127 || x >= (int)map_w_ || y >= (int)map_h_ ||
                x < 2 || x >= (int)map_w_ - 2 || y < 4 || y >= (int)map_h_ - 4)
                return reject("VM 0x05 path leaves the signed-byte CC998 interior");
            if (previous_x >= 0 && std::abs(x - previous_x) + std::abs(y - previous_y) != 1)
                return reject("VM 0x05 path contains a non-adjacent step");
            previous_x = x;
            previous_y = y;

            const size_t tile = (size_t)y * map_w_ + (size_t)x;
            if (path_seen[tile] != 0)
                return reject("VM 0x05 unit revisits a path tile");
            path_seen[tile] = 1;

            int facing = (int)(int8_t)units_[(size_t)walk.unit_index].facing & 3;
            if (group0 && pi + 1 < walk.path.size()) {
                const auto& next = walk.path[pi + 1];
                const int f = walk_facing_toward(x, y, next.first, next.second);
                if (f >= 0) facing = f;
            } else if (pi + 1 == walk.path.size()) {
                facing = walk.load & 3;
            }
            int foot_w = 1, foot_h = 1;
            if (!battle_d66a8_footprint(units_[(size_t)walk.unit_index].sprite_type, facing,
                                        &foot_w, &foot_h) || foot_w < 1 || foot_h < 1)
                return reject("VM 0x05 path footprint descriptor is unavailable");
            for (int row = 0; row < foot_h; ++row) {
                const int cy = y - row;
                for (int col = 0; col < foot_w; ++col) {
                    const int cx = x + col;
                    if (cx < 0 || cy < 0 || cx >= (int)map_w_ || cy >= (int)map_h_)
                        return reject("VM 0x05 path footprint leaves the occupancy map");
                    const size_t cell = (size_t)cy * map_w_ + (size_t)cx;
                    const int occupant = initial_occupant[cell];
                    const bool occupant_will_vacate = occupant >= 0 &&
                        (size_t)occupant < vacates_start.size() && vacates_start[(size_t)occupant] != 0;
                    if (occupant >= 0 && occupant != walk.unit_index && !occupant_will_vacate)
                        return reject("VM 0x05 path crosses a stationary unit's pre-move footprint");
                }
            }
        }
        const auto& endpoint = walk.path.back();
        const int ex = endpoint.first, ey = endpoint.second;
        int foot_w = 1, foot_h = 1;
        if (!battle_d66a8_footprint(units_[(size_t)walk.unit_index].sprite_type,
                                    walk.load & 3, &foot_w, &foot_h) ||
            foot_w < 1 || foot_h < 1)
            return reject("VM 0x05 final footprint descriptor is unavailable");
        if (ex < 2 || ex >= (int)map_w_ - 2 || ey < 4 || ey >= (int)map_h_ - 4)
            return reject("VM 0x05 final base is outside the CC998 interior");
        for (int row = 0; row < foot_h; ++row) {
            const int cy = ey - row;
            for (int col = 0; col < foot_w; ++col) {
                const int cx = ex + col;
                if (cx < 0 || cy < 0 || cx >= (int)map_w_ || cy >= (int)map_h_)
                    return reject("VM 0x05 final footprint leaves the occupancy map");
                const size_t tile = (size_t)cy * map_w_ + (size_t)cx;
                if (final_occupant[tile] >= 0)
                    return reject("VM 0x05 movers have overlapping final footprints");
                final_occupant[tile] = walk.unit_index;
            }
        }
    }
    if (reject_reason) *reject_reason = nullptr;
    return true;
}

void CombatII::battle_wc1_occupancy_unknown(const char* reason, uint32_t offset) {
    if (!battle_wc1_occupancy_state_known_) return;
    battle_wc1_occupancy_state_known_ = false;
    if (battle_trace_ || script_trace_) {
        if (offset == 0xFFFFFFFFu)
            fprintf(stderr, "COMBAT: WC1 occupancy latch closed: %s\n",
                    reason ? reason : "unmodeled mutation");
        else
            fprintf(stderr, "COMBAT: WC1 occupancy latch closed: %s @0x%X\n",
                    reason ? reason : "unmodeled mutation", offset);
    }
}

// Keeps the latch when full static 1x1 uniqueness still holds after a verified 1x1
// add/remove/move: each tile then has a unique occupant regardless of vector order, so the
// unmodeled CC968 ordering does not matter. If the gate breaks, close fail-closed until the
// next complete snapshot.
void CombatII::battle_wc1_occupancy_preserve_or_close(const char* reason, uint32_t offset) {
    if (!battle_wc1_occupancy_state_known_) return;
    if (battle_sce_snapshot_complete_ && battle_wc1_static_occupancy_unambiguous()) {
        if (battle_trace_ || script_trace_) {
            if (offset == 0xFFFFFFFFu)
                fprintf(stderr, "COMBAT: WC1 occupancy preserved after %s\n",
                        reason ? reason : "verified 1x1 mutation");
            else
                fprintf(stderr, "COMBAT: WC1 occupancy preserved after %s @0x%X\n",
                        reason ? reason : "verified 1x1 mutation", offset);
        }
        return;
    }
    if (battle_trace_ || script_trace_) {
        // Gate-failure diagnostics (trace only, for latch analysis after Spawn 1-5).
        for (size_t i = 0; i < units_.size(); ++i) {
            const auto& u = units_[i];
            if (!u.active) continue;
            const auto nc2_it = nc2_chars_.find(u.sprite_type);
            const bool nc2_ok = nc2_it != nc2_chars_.end() && nc2_it->second &&
                nc2_it->second->count() == NC2Parser::DIR_COUNT * NC2Parser::POSE_COUNT;
            int bad_dir = -1, bad_pose = -1;
            if (nc2_ok) {
                for (int d = 0; d < NC2Parser::DIR_COUNT && bad_dir < 0; ++d)
                    for (int p = 0; p < NC2Parser::POSE_COUNT; ++p) {
                        const NC2Frame* f = nc2_it->second->frame(d, p);
                        if (!f || f->tile_w != 1 || f->tile_h != 1) { bad_dir = d; bad_pose = p; break; }
                    }
            }
            fprintf(stderr, "COMBAT: WC1 gate check unit idx=%zu id=%d active=%d hp=%d hp_known=%d membership=%d group=%d mem_army=%d pos=(%d,%d) type=%d linked=%d nc2_ok=%d bad=(%d,%d) name=%s\n",
                    i, u.id, u.active ? 1 : 0, u.hp, u.occupancy_hp_known ? 1 : 0,
                    u.battle_list_membership_modeled ? 1 : 0, u.group, u.memory_army,
                    u.x, u.y, u.sprite_type, u.linked_class, nc2_ok ? 1 : 0, bad_dir, bad_pose,
                    char_file_name_for_type(u.sprite_type) ? char_file_name_for_type(u.sprite_type) : "(null)");
        }
    }
    battle_wc1_occupancy_unknown(reason, offset);
}

// sub_11DB2(x, y): the original returns the occupant pointer from CC998; the port scans vectors.
// sub_11CA9 initialises the four CC968 linked-list heads/tails and the 10,000-cell CC998 grid;
// sub_1134F/sub_1137A append and unlink list entries. sub_11FC4 walks the four lists in order and
// writes each unk_D66A8 descriptor footprint into the grid via sub_11E04, clearing it with
// sub_11EE4 on movement. sub_11DB2 is not a flat lookup either: it applies the x-2/y-4 offsets
// and the dword_BA842/word_BA840 guards before reading the grid. The port models the grid by
// scanning active units: each base tile must pass the sub_11E04 guard, then the unit occupies
// its current facing/pose D66A8 footprint (x..x+w-1, y-h+1..y). frame_nt/frame_mt are render
// frames and do not replace this occupancy descriptor.
int CombatII::battle_cc998_occupant(int x, int y, bool apply_guard,
                                    const std::vector<uint8_t>* ignore) const {
    if (map_w_ <= 0 || map_h_ <= 0) return -1;
    if (apply_guard) {
        // sub_11DB2: (x-2) and (y-4) are zero-extended 16-bit values compared against W-4
        // and H-8. This rejects x < 2, y < 4, x >= W-2 and y >= H-4. Large footprints can
        // extend below/left of that padded origin, but sub_11DB2 does not reach those cells.
        if ((uint32_t)(x - 2) >= (uint32_t)(map_w_ - 4)) return -1;
        if ((uint32_t)(y - 4) >= (uint32_t)(map_h_ - 8)) return -1;
    } else if (x < 0 || y < 0 || x >= (int)map_w_ || y >= (int)map_h_) {
        return -1;
    }
    // sub_11E04 writes x..x+w-1, y-h+1..y and sub_11EE4 clears the same rectangle. The
    // footprint is selected with the unit's current [63h] facing and [64h] pose; the base
    // must itself pass sub_11E04's x in [2,W-3], y in [4,H-5] guard or nothing was written.
    // Valid final footprints do not overlap, so the last matching entry is only a deterministic
    // fallback for transient/overlapping states.
    int found = -1;
    for (size_t i = 0; i < units_.size(); ++i) {
        const auto& u = units_[i];
        if (ignore && i < ignore->size() && (*ignore)[i]) continue;   // sub_11EE4 already cleared this unit
        if (!u.active || u.hp <= 0 || u.fx_sprite_hidden) continue;   // sub_11EE4 cleared the cell
        const int ux = (int)(int8_t)u.x, uy = (int)(int8_t)u.y;
        // sub_11F74(x, y, 0) clears only the single CC998 cell at the unit's base tile; the
        // rest of a multi-tile footprint stays occupied.
        if (u.fx_base_cell_cleared && x == u.fx_base_clear_x && y == u.fx_base_clear_y) continue;
        if (ux < 2 || ux >= (int)map_w_ - 2 || uy < 4 || uy >= (int)map_h_ - 4) continue;
        // sub_15EB5 holds a walking unit in the one cell sub_11F74 wrote (no footprint until
        // sub_11E04 on arrival).
        if (u.walk_single_cell) {
            if (x == ux && y == uy) found = (int)i;
            continue;
        }
        // sub_11E04 has no 1x1 fallback: a missing descriptor leaves width/height zero and
        // writes nothing, so such a unit is absent from CC998.
        uint8_t raw[13];
        if (!battle_d66a8_raw(u.sprite_type, (int)u.facing & 3, (int)u.anim_frame, raw)) continue;
        const int w = raw[0], h = raw[1];
        if (w < 1 || h < 1) continue;
        if (x >= ux && x < ux + w && y <= uy && y > uy - h) found = (int)i;
    }
    return found;
}

int CombatII::battle_unit_index_at(int x, int y) const {
    return battle_cc998_occupant(x, y, true);
}

int CombatII::battle_unit_index_at_footprint(int x, int y) const {
    return battle_cc998_occupant(x, y, true);
}

// sub_17531: the attacker's damage class (selects a column of unk_72982 / item column 0x3A+class).
//   Map kind 4 (byte_BA84E) maps class 0x86->6, 0x88->4, 0x8A->5 and everything else to -1.
//   unk_73B5A[class*9]==1 gives -1. unk_72793[class*3+1] 1..4 -> 0..3, 5 -> -2, 6+ -> that value.
//   If the result is 0, use [+15] bit 1 -> 0, bit 2 -> 1, bit 4 -> 2, else the weapon-class jump table.
int CombatII::battle_damage_class(const CombatUnitPlacement& u) const {
    const int cls = u.combat_class;
    if (sce_map_kind_ == 4) {
        if (cls == 0x86) return 6;
        if (cls == 0x88) return 4;
        if (cls == 0x8A) return 5;
        return -1;
    }
    if (kBattleClassData[cls][2] == 1) return -1;
    const int wc = weapon_class(u);
    const int table_value = (cls < kWeaponClassCount) ? kWeaponClassTable[cls][1] : 0;   // off_72794[class*3]
    switch (table_value) {
    case 0:  break;
    case 1:  return 0;
    case 2:  return 1;
    case 3:  return 2;
    case 4:  return 3;
    case 5:  return -2;
    default: return table_value;                                   // loc_17628 (eax = value as is)
    }
    if (u.combat_flags_15 & 1) return 0;                           // loc_17628 (eax = 0)
    if (u.combat_flags_15 & 2) return 1;
    if (u.combat_flags_15 & 4) return 2;
    static constexpr int kByWeaponClass[13] = { -1, 4, -1, 5, 6, 7, -1, 4, 5, 6, 0, -1, 7 };  // off_174FD
    return (wc >= 0 && wc <= 12) ? kByWeaponClass[wc] : 0;
}

// sub_1762C(target, damage_class): table value plus the two equipped items' signed-byte (cbw)
//   adjustments. unk_72982[damage_class + class*8], with damage_class a signed 16-bit value: -1
//   would read the previous class's last byte, but sub_1D770 calls this only when
//   damage_class >= 0, so the -1 column (0x39) is never read here.
int CombatII::battle_damage_adjustment(const CombatUnitPlacement& u, int damage_class) const {
    if (u.combat_flags_1e & 0x40) return 10;
    const long index = (long)u.combat_class * 8 + damage_class;
    // sub_3F184 overwrites unk_72982[index] with 0x64 for the duration of a 3EBB4 call.
    // The port substitutes the value locally instead of writing the global const table
    // (the 1762C call path reached from 3EBB4).
    int table_value;
    if (battle_ai_damage_adjust_index_ >= 0 &&
        index == battle_ai_damage_adjust_index_) {
        table_value = battle_ai_damage_adjust_value_;
    } else {
        table_value = (index >= 0 && index < kBattleDamageAdjustSize) ? kBattleDamageAdjustTable[index] : 0;
    }
    const int column = damage_class + 0x3A;
    const int sum = table_value + (int8_t)battle_lookup_184a4(u.combat_type_5b, column) +
                                  (int8_t)battle_lookup_184a4(u.combat_type_5d, column);
    return (int16_t)sum;
}

// sub_1D6B1(attacker) -> critical kind 0 (normal) / 1 / 2; updates the attacker's
//   [+2C]/[+2D] pattern row/column.
//   [+13] bit 0x20: class table unk_73B58[class*9]==1 ? 2 : 1. bit 0x40: 2.
//   Otherwise, while [+2D]==0, set [+2C]=rand(12). If pattern unk_74144[[+2C]*20 + [+2D]]
//   (a signed byte) is greater than (item [+5B] column 0x31) + 3 the result is 0, else
//   (class table==1 ? 2 : 1). Then [+2D] = ([+2D]+1) % 20.
// unk_74144 requires combat_hit_pattern.h (extracted from COMBATII.EXE); without it the pattern
// test is treated as "no critical" and a warning is printed once (not ported).
int CombatII::battle_hit_kind(CombatUnitPlacement& a) {
    const bool class_flag = kBattleClassData[a.combat_class][0] == 1;
    if (a.combat_flags_13 & 0x20) return class_flag ? 2 : 1;
    if (a.combat_flags_13 & 0x40) return 2;
    if (a.hit_seq_2d == 0) { a.hit_seq_2c = (uint8_t)combat_rand(12); a.hit_seq_2d = 0; }
    const int limit = (int8_t)battle_lookup_184a4(a.combat_type_5b, 0x31) + 3;
    const int column = a.hit_seq_2d;
    a.hit_seq_2d = (uint8_t)((column + 1) % 20);
#ifdef G2_HAVE_HIT_PATTERN
    const size_t index = (size_t)a.hit_seq_2c * 20u + (size_t)column;
    const int pattern = index < (size_t)kBattleHitPatternSize ? (int8_t)kBattleHitPattern[index] : 0;
    if (pattern > limit) return 0;
    return class_flag ? 2 : 1;
#else
    static bool warned = false;
    if (!warned) {
        warned = true;
        fprintf(stderr, "COMBAT: warning: combat_hit_pattern.h (unk_74144) missing - critical pattern not ported, always a normal hit\n");
    }
    (void)limit; (void)column;
    return 0;
#endif
}

// sub_1D770(attacker, target, ebx=hit_kind, ecx=area_mode, guard bonus): damage x100
//   (negative = healing). The guard bonus is what sub_1DDF0 adds to [target+46h] temporarily.
//   The byte_E518D inversion is applied inside the sub_44913 AI dispatch. Large-unit occupancy
//   and the contact trigger are handled by the move/attack callers; sub_17E17 runs after the
//   damage is stored (battle_attack_execute), not inside this calculation.
int CombatII::battle_damage(int attacker_index, int target_index, int hit_kind, int area_mode, int def_bonus) {
    if (attacker_index < 0 || target_index < 0 || (size_t)attacker_index >= units_.size() ||
        (size_t)target_index >= units_.size()) return 0;
    const CombatUnitPlacement& att = units_[(size_t)attacker_index];
    const CombatUnitPlacement& tgt = units_[(size_t)target_index];

    // ---- Target-side base value cx ----
    const int tgt_def = (int16_t)(tgt.combat_value_46 + def_bonus);          // [esi+46h]
    int bx = tgt_def;
    if (tgt.combat_flags_1e & 0x40) bx = bx * 70 / 100;
    int spread = (int16_t)bx / 5;
    if ((int16_t)spread <= 0) spread = 1;
    const int bx16 = (int16_t)bx;
    int cx;
    if (att.facing == tgt.facing)                        cx = (combat_rand(spread) >> 1) + (bx16 >> 1);
    else if (((att.facing + tgt.facing) & 1) != 0)       cx = bx16 * 7 / 10 + combat_rand(spread);
    else                                                 cx = bx16 * 9 / 10 + combat_rand(spread);
    cx = (int16_t)cx;
    if (tgt.combat_type_5d == 0x78) cx = tgt_def;
    if (tgt.combat_flags_15 & 0x40) cx += 0x14;
    if (tgt.combat_flags_14 & 2) { cx = (int16_t)cx; cx += cx >> 1; }
    cx = (int16_t)cx;

    // ---- Nearby-unit adjustment (ecx != 0): diamond of radius 1 (5 cells) around the target, ----
    //      excluding the attacker and including the target itself. Same side as the target:
    //      +defense*15%; hostile: -defense*15% (walk sub_1AC08/1AC59, test with sub_1201D).
    if (area_mode != 0) {
        // sub_1D770 ASM 19731: `mov edx, [esi+44h]; sar edx,10h` takes the high word of
        // dword[+44h] = [+46h] (defense, including any temporary guard bonus added by sub_1DDF0).
        // Then `shl eax,4; sub eax,edx; idiv 64h` = defense*15/100.
        const int step = (int16_t)tgt_def * 15 / 100;
        static constexpr int kDx[5] = { 0, -1, 0, 1, 0 };
        static constexpr int kDy[5] = { -1, 0, 0, 0, 1 };
        for (int k = 0; k < 5; ++k) {
            const int other = battle_unit_index_at(tgt.x + kDx[k], tgt.y + kDy[k]);
            if (other < 0 || other == attacker_index) continue;
            if (battle_armies_hostile(battle_effective_army(tgt),
                                      battle_effective_army(units_[(size_t)other]),
                                      battle_hostility_inverted_)) cx -= step;
            else                                                                     cx += step;
        }
        cx = (int16_t)cx;
    }

    // ---- Attacker-side value (word +0x44) ----
    int atk = (int16_t)att.combat_value_44;
    if (att.combat_flags_1e & 0x40) atk = atk * 70 / 100;
    if (att.combat_flags_15 & 8) atk += 0x14;
    if (att.combat_flags_15 & 1)      atk += 0x0F;
    else if (att.combat_flags_15 & 2) atk += 5;
    else if (att.combat_flags_15 & 4) atk += 0x0A;
    if (att.combat_flags_14 & 2) atk += atk >> 1;
    if (area_mode != 0) {                                    // army morale (dword_F0BA0 / +2)
        const int army = battle_effective_army(att); // effective [+0Eh] when modeled; raw+1 fallback for remapped/VM-converted records.
        if (army >= 1 && army <= 2)  atk = (int)morale_lo_ * atk / 100;
        else if (army == 3)          atk = (int)morale_hi_ * atk / 100;
    }
    if (hit_kind == 1 && kBattleClassData[tgt.combat_class][6] == 0) atk = atk * 150 / 100;

    int damage;
    if (kBattleClassData[att.combat_class][2] == 1) {        // class that ignores defense
        damage = (tgt.unit_kind_0d == 2 || tgt.code_b >= 7) ? 0 : atk * 100;
    } else {
        damage = (atk - cx) * 100;
    }
    if (tgt.combat_flags_13 & 1) damage = damage * 70 / 100;

    int damage_class = battle_damage_class(att);                          // sub_17531(attacker)
    if (hit_kind == 1) { if (damage < 1000) damage = 1000; }
    else if (damage < 100) damage = 100;
    if (battle_item_18ef9(att.combat_type_5b)) damage_class = -1;

    int adjust = damage_class;
    if (damage_class >= 0) {
        adjust = battle_damage_adjustment(tgt, damage_class);              // sub_1762C(target)
        damage = adjust * damage / 10;
    }
    if (adjust > 0 && tgt.combat_value_43 < 0x32 && hit_kind == 2 &&
        (tgt.code_b < 7 || tgt.code_b > 0x26)) {                           // critical kind 2 cannot kill
        const uint32_t hp_raw = (uint32_t)battle_hp_raw(tgt);
        if ((uint32_t)damage < hp_raw) damage = (int)hp_raw - 100;
    }
    if (damage < 0) {                                                      // healing is capped at max HP
        const int room = battle_max_hp_raw(tgt) - battle_hp_raw(tgt);
        if (-damage > room) damage = battle_hp_raw(tgt) - battle_max_hp_raw(tgt);
    }
    if (att.combat_class >= 0x86 && att.combat_class <= 0x8B) {            // [edi+11h] = attacker class
        damage *= 3;
        if (damage < 100) damage = 100;
    }
    if (tgt.combat_type_5d == 0x73) damage = damage / 2;                   // [esi+5Dh] = target item
    return damage;
}

// sub_1DDF0 (dx != 1 branch, single target): critical kind (sub_1D6B1) -> dodge/guard/hit roll.
//   Result in word_F0430: -1 hit, 1 guard, 2 dodge. Dodge and guard share one random value
//   (rand(100), var_10). The port keeps the original order: sub_1D6B1 -> rand(100) -> damage
//   (the rand inside sub_1D770).
BattleAttackRoll CombatII::battle_attack_roll(int attacker_index, int target_index, int shared_hit_kind) {
    BattleAttackRoll r;
    if (attacker_index < 0 || target_index < 0 || (size_t)attacker_index >= units_.size() ||
        (size_t)target_index >= units_.size()) return r;
    CombatUnitPlacement& att = units_[(size_t)attacker_index];
    const CombatUnitPlacement& tgt = units_[(size_t)target_index];

    const int wc = weapon_class(att);
    // sub_1DDF0 calls sub_1D6B1 once, before the target loop; with multiple targets the
    // caller passes the shared value in.
    const int hit_kind = shared_hit_kind >= 0 ? shared_hit_kind : battle_hit_kind(att); // word ptr dword_F0B8A+2
    r.area_mode = (wc == 5 || wc == 0x0C || wc == 0x0B) ? 0 : 1;          // var_C (ecx of sub_1D770)
    int area_kind;                                                        // var_8
    if (wc == 0x0C || wc == 0x0B || wc == 0x0D || battle_item_195ae(att.combat_type_5b) ||
        att.combat_class == 0x5C) area_kind = 1;
    else if (wc >= 6 && wc <= 0x0E) area_kind = 2;
    else area_kind = 0;

    // Target kind: sprite type >= 0x12C -> 1; else [+1E] bit 2 -> 1, bit 4 -> 2; otherwise
    // compare facings.
    int kind = 0, behavior = 0;                                           // behavior = var_4
    if (tgt.sprite_type >= 0x12C) {
        kind = 1;
    } else {
        behavior = (tgt.combat_class < kWeaponClassCount) ? kWeaponClassTable[tgt.combat_class][2] : 0;
        if (tgt.combat_flags_1e & 2)      kind = 1;
        else if (tgt.combat_flags_1e & 4) kind = 2;
    }
    if (kind == 0) {
        if (att.facing == tgt.facing) kind = 2;
        else if (((att.facing + tgt.facing) & 1) != 0) kind = 3;
    }
    const int roll = combat_rand(100);                                    // var_10

    int chance = 10;
    if (behavior == 2 && battle_lookup_184a4(tgt.combat_type_5a, 0) == 8)
        chance = (int8_t)battle_lookup_184a4(tgt.combat_type_5a, 0x32) + 10;
    if (kind == 1)      chance = -1;
    else if (kind == 2) chance >>= 1;
    else if (kind == 3) chance = chance * 75 / 100;
    if (area_kind == 1)      chance = 0;
    else if (area_kind == 2) chance = chance * 20 / 100;
    if ((int16_t)chance > roll) { r.result = 2; r.hit_kind = hit_kind; return r; }

    int guard = -1, bonus = 0;
    if (behavior == 1 && battle_lookup_184a4(tgt.combat_type_5a, 0) == 6) {
        const int item = tgt.combat_type_5a;
        guard = ((item - 0x4A) / 4 + 1) * 20 + 10;
        bonus = (int8_t)battle_lookup_184a4(item, 0x2D);
        if (tgt.combat_flags_13 & 1) { bonus += 10; guard += 20; }
        if (tgt.combat_flags_14 & 4) guard = 100;
    }
    if (kind == 1)      guard = -1;
    else if (kind == 2) guard >>= 1;
    else if (kind == 3) guard = guard * 75 / 100;
    if (area_kind == 2) guard = guard * 20 / 100;
    if ((int16_t)guard > roll) {
        r.result = 1;
        r.def_bonus = bonus;
        r.hit_kind = hit_kind != 0 ? 1 : 0;                               // on guard, ebx = (F0B8A+2 != 0)
        return r;
    }
    r.result = -1;
    r.hit_kind = hit_kind;
    return r;
}

// sub_1F738 single-target attack: map the chosen target into F0648 and run sub_1DDF0(dx=1)
// followed by sub_1E61D/sub_1EF5C/sub_1ED45. The original never writes the attacker's [+63h]
// in the attack path (sub_1DDF0/sub_1D770 only read it for the front/side/back roll and the
// range collection) and it never re-tests distance or weapon class here either: the target
// set is decided by the selection step (sub_1D124 / sub_4088C / sub_409AD). The AI weapon
// attack is sub_40BFA (battle_ai_40bfa), which uses the same list hand-off.
bool CombatII::battle_resolve_attack(int attacker_index, int target_index, bool declare,
                                     BattleAttackRoll* out_roll) {
    if (attacker_index < 0 || target_index < 0 || (size_t)attacker_index >= units_.size() ||
        (size_t)target_index >= units_.size()) return false;
    {
        const auto& attacker = units_[(size_t)attacker_index];
        const auto& target = units_[(size_t)target_index];
        // Same-cell targets are not rejected: with byte_E518D set, sub_1201D(self, self)
        // reports hostile, sub_1A1F8 adds the actor itself to F0648 and the attack rolls
        // against it at distance 0. The hostility test is the gate that admits it, so no
        // distance test may reject it again here.
        if (!attacker.active || !target.active ||
            !battle_armies_hostile(battle_effective_army(attacker), battle_effective_army(target),
                                   battle_hostility_inverted_)) return false;
    }
    // sub_1DDF0 dx=1: sub_53797(mode 0) -> per-target sub_5394D(mode 0, table 5).
    // The counterattack path (sub_1EF9A -> sub_1DDF0 edx=0) rolls without declaring.
    if (declare) {
        run_unit_hp_trigger(attacker_index, target_index, 0);
        if (should_exit_) return true;
        run_contact_trigger(attacker_index, target_index, 0);
    }
    if (should_exit_) return true;
    if (!units_[(size_t)attacker_index].active || !units_[(size_t)target_index].active) return true;

    // sub_1DDF0: critical kind (sub_1D6B1) -> dodge/guard/hit roll -> damage (sub_1D770)
    // and sub_45BFB preparation before sub_1E61D.
    battle_target_list_.assign(1, target_index);
    // 1DEA7: `call sub_1D6B1; mov word ptr dword_F0B8A+2, ax` - the raw hit kind is latched before
    // the roll, which may normalise it to 0/1 on a guard.
    const int hit_kind = battle_hit_kind(units_[(size_t)attacker_index]);
    battle_f0b8a2_ = hit_kind;
    const BattleAttackRoll roll = battle_attack_roll(attacker_index, target_index, hit_kind);
    if (out_roll) *out_roll = roll;
    const int result = roll.result;
    int damage = 0;                                              // x100 (negative = healing)
    if (result != 2) damage = battle_damage(attacker_index, target_index, roll.hit_kind, roll.area_mode, roll.def_bonus);
    battle_attack_fx_.clear();
    if (result != 2 && units_[(size_t)target_index].active) {
        // The original does [+48h] -= damage(x100). Port hp is a rounded display value, so
        // hp_deficit keeps the exact x100 remainder.
        auto& tgt = units_[(size_t)target_index];
        const int old_hp = tgt.hp;
        int new_raw = battle_hp_raw(tgt) - damage;
        if (new_raw > battle_max_hp_raw(tgt)) new_raw = battle_max_hp_raw(tgt);
        const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
        tgt.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
        tgt.hp = new_hp;
        battle_recalc_summon_attack(target_index);            // sub_17E17(target, damage)
        if (battle_trace_)
            fprintf(stderr, "COMBAT: attack unit=%d target=%d result=%d hit_kind=%d area=%d guard_bonus=%d damage_x100=%d hp %d -> %d\n",
                    units_[(size_t)attacker_index].id, tgt.id, result, roll.hit_kind, roll.area_mode, roll.def_bonus,
                    damage, old_hp, new_hp);
        battle_attack_fx_.push_back(battle_attack_fx_prepare(target_index, 0, damage)); // sub_45BFB
    } else if (battle_trace_) {
        fprintf(stderr, "COMBAT: attack unit=%d target=%d result=dodge\n",
                units_[(size_t)attacker_index].id, units_[(size_t)target_index].id);
    }
    VmEvent attack; attack.type = VmEventType::Attack; attack.attacker_unit = attacker_index;
    attack.attacker_mode = roll.hit_kind; // dword_F0B8A+2 (1D6B1, 1DEA7) -> 1E2EA s / wind-up
    attack.attack_targets.push_back({target_index, 0, result});
    std::vector<VmAttackTarget> final_targets;
    play_attack_sequence(attack, &final_targets);
    if (should_exit_) return true;
    // sub_1ED45: HP <= 0 -> sub_1DB1D (death), surviving targets -> sub_53797(mode 1).
    for (size_t k = 0; k < final_targets.size(); ++k) {
        const int ti = final_targets[k].unit_index;
        if (ti < 0 || (size_t)ti >= units_.size() || !units_[(size_t)ti].active) continue;
        if (units_[(size_t)ti].hp <= 0) {
            play_unit_death(ti, attacker_index);
            if (k < battle_target_list_.size()) battle_target_list_[k] = -1;
            if (k == 0) battle_f0648_slot0_ = -1;
        } else {
            run_unit_hp_trigger(ti, attacker_index, 1);
        }
        if (should_exit_) return true;
    }
    return true;
}

bool CombatII::battle_player_attack(int target_index) {
    return battle_resolve_attack(battle_player_unit_, target_index);
}

// sub_19FAB: derive shared dword_F0426+2 from BattleUnit [+54] (or [+52] high word),
// then apply the morale/status/weather modifiers and the original 0x37 lower bound.
void CombatII::battle_prepare_ai_gauge_baseline(CombatUnitPlacement& u) {
    const auto wrap_signed_word = [](int32_t value) -> int32_t {
        const uint16_t word = (uint16_t)value;
        return word < 0x8000 ? (int32_t)word : (int32_t)word - 0x10000;
    };
    int32_t baseline = (u.combat_flags_1e & 0x40)
        ? ((int32_t)u.combat_value_54 * 70) / 100 // signed IDIV of 70 * dword[+52].high / 100
        : (int32_t)u.combat_value_54;
    baseline = wrap_signed_word(baseline); // mov word ptr dword_F0426+2, ax
    const uint8_t flags13_before = u.combat_flags_13;
    if (flags13_before & 0x80) {
        u.combat_flags_13 = (uint8_t)(u.combat_flags_13 & 0x7F); // sub_19FAB consumes this one-shot bit
        baseline = 0xFA;
    }
    if (u.combat_flags_14 & 0x02) baseline = wrap_signed_word(baseline + 0x3C); // 16-bit ADD

    // The original signed shift sequence computes baseline/4 rounded toward zero for either sign.
    switch (weather_) { // dword_BA84A+3, changed by VM 0x71
        case 1:
            baseline = wrap_signed_word(baseline - baseline / 4);
            break;
        case 3: {
            // Original calls rand(3): 0 adds baseline/4, 1/2 subtract it.
            // combat_rand is this port's deterministic RNG, not DOS libc's exact rand sequence.
            const int32_t quarter = baseline / 4;
            baseline = wrap_signed_word(baseline + (combat_rand(3) == 0 ? quarter : -quarter));
            break;
        }
        case 4:
            baseline = wrap_signed_word(baseline - baseline / 3); // signed IDIV rounds toward zero, as in the original
            break;
        default:
            break; // weather 0 or 2 leaves the baseline unchanged
    }
    if (baseline < 0x37) baseline = 0x37; // signed CMP / JGE
    battle_ai_gauge_baseline_ = (int16_t)baseline; // original stores a 16-bit word
    battle_turn_start_tp_ = battle_ai_gauge_baseline_; // mov [F042A],ax (end of sub_19FAB)
    if (DevUtil::ai_trace())
        fprintf(stderr, "COMBAT: id=%d value54=%d flags1e=%02X flags13=%02X->%02X flags14=%02X weather=%u shared=%d\n",
                u.id, (int)u.combat_value_54, (unsigned)u.combat_flags_1e,
                (unsigned)flags13_before, (unsigned)u.combat_flags_13, (unsigned)u.combat_flags_14,
                (unsigned)weather_, (int)battle_ai_gauge_baseline_);
}

// sub_45ED2(target, dl=attacker facing): sets byte_F9C08/F9C0A[i] (knockback velocity).
// Pose and facing are left unchanged.
void CombatII::setup_knockback_hit(CombatUnitPlacement& t, int facing) {
    t.knock_dx = t.knock_dy = 0;
    switch (facing & 3) {
        case 0: t.knock_dy =  5; break;   // loc_45F01
        case 1: t.knock_dx = -6; break;   // loc_45F0B
        case 2: t.knock_dy = -5; break;   // loc_45F15
        case 3: t.knock_dx =  6; break;   // loc_45F1F
    }
}

// sub_4609A (mode 2, word_F0430=1): velocity 3 plus a facing change towards the attacker.
void CombatII::setup_knockback_guard(CombatUnitPlacement& t, int facing) {
    t.knock_dx = t.knock_dy = 0;
    switch (facing & 3) {
        case 0: t.knock_dy =  3; t.facing = 2; break;
        case 1: t.knock_dx = -3; t.facing = 3; break;
        case 2: t.knock_dy = -3; t.facing = 0; break;
        case 3: t.knock_dx =  3; t.facing = 1; break;
    }
}

// sub_461C6 (mode 3, word_F0430=2): diagonal velocity (4,8)/(-8,4)/(-4,-8)/(8,-4) plus facing.
void CombatII::setup_knockback_dodge(CombatUnitPlacement& t, int facing) {
    t.knock_dx = t.knock_dy = 0;
    switch (facing & 3) {
        case 0: t.knock_dx =  4; t.knock_dy =  8; t.facing = 2; break;
        case 1: t.knock_dx = -8; t.knock_dy =  4; t.facing = 3; break;
        case 2: t.knock_dx = -4; t.knock_dy = -8; t.facing = 0; break;
        case 3: t.knock_dx =  8; t.knock_dy = -4; t.facing = 1; break;
    }
}

static inline void knock_decay(int& v) { if (v > 0) v--; else if (v < 0) v++; }

// sub_46108: offset += velocity, decay velocity by 1, sub_1214F (pose = class 0 ? 10 : 0).
void CombatII::apply_knockback_step(CombatUnitPlacement& t) {
    t.walk_off_x += t.knock_dx; t.walk_off_y += t.knock_dy;
    knock_decay(t.knock_dx); knock_decay(t.knock_dy);
    t.anim_frame = (t.sprite_type < 0x12C) ? 10 : 0;
}

// sub_45F29(target, edx=target slot i, bx=frame):
//   frame == rand(2i) plays a hit sound (armor 0x18 plus 0x21/0x17/0x16 by type).
//   Even frame: off += 2*velocity -> hit pose (10).
//   Odd frame: off -= velocity; decay; off -= velocity. If both reach 0 the pose stays,
//   otherwise it becomes the hit pose. The result is a shake that decays in amplitude.
bool CombatII::apply_knockback_hit(CombatUnitPlacement& t, int tidx, int frame) {
    if (frame == combat_rand(2 * tidx)) {
        const int cb = t.code_b;
        if ((cb >= 7 && cb <= 0x1F) || (cb >= 0x33 && cb <= 0x41)) sfx(0x18);
        // loc_45F65: the branches read [ecx+11h] (combat class), not the sprite type.
        const int ty = t.combat_class;
        if ((ty >= 0x3F && ty <= 0x44) || ty == 0x52) sfx(0x21);
        // loc_45F81: below class 3F the hit sample is 0x17 for [0Dh]==1, else 0x16.
        else if (ty < 0x3F) sfx(t.unit_kind_0d == 1 ? 0x17 : 0x16);
    }
    if (frame & 1) {
        t.walk_off_x -= t.knock_dx; t.walk_off_y -= t.knock_dy;
        knock_decay(t.knock_dx); knock_decay(t.knock_dy);
        t.walk_off_x -= t.knock_dx; t.walk_off_y -= t.knock_dy;
        if (t.knock_dx == 0 && t.knock_dy == 0) return false;
    } else {
        t.walk_off_x += 2 * t.knock_dx; t.walk_off_y += 2 * t.knock_dy;
    }
    t.anim_frame = (t.sprite_type < 0x12C) ? 10 : 0;     // sub_1214F
    return true;
}

// sub_12124: pose = (class 0 && [56h] != -1 && not flying) ? 3 : 0, pixel offset 0.
void CombatII::reset_unit_pose(CombatUnitPlacement& u) {
    u.anim_frame = (u.sprite_type < 0x12C && u.battle_gauge != 0xFF && !u.flying) ? 3 : 0;
    u.walk_off_x = u.walk_off_y = 0;
    u.knock_dx = u.knock_dy = 0;
}

// sub_51C74 loc_51E34: with no target and mode >= 2, v = mode-0x32 (10 if negative),
// [63h] = v/11, [64h] = v%11; redraw (sub_4559F/sub_5E9E8) and wait 32 ticks (sub_1033B(0x20) + sub_499E4).
void CombatII::play_unit_pose(const VmEvent& ev) {
    if (ev.attacker_unit < 0 || ev.attacker_unit >= (int)units_.size()) return;
    auto& a = units_[(size_t)ev.attacker_unit];
    int v = ev.attacker_mode - 0x32;
    if (v < 0) v = 10;
    a.facing = (int8_t)(v / 11);
    a.anim_frame = (uint8_t)(v % 11);
            fprintf(stderr, "COMBAT: play unit pose: unit %d -> facing %d pose %d (32 ticks)\n",
                a.id, a.facing, a.anim_frame);
    // loc_51E44: `call sub_4559F; call sub_5E9E8` - sub_5046B steps the camera and draws or
    // advances a pending message window on this frame.
    camera_update_frame();
    present_cutscene_frame();
    game_timer_set(0x20);
    wait_game_tick();
}

// sub_1E61D (attacker) + sub_1EF5C: the scripted attack animation.
void CombatII::play_attack_sequence(const VmEvent& ev, std::vector<VmAttackTarget>* out_targets) {
    if (ev.attacker_unit < 0 || ev.attacker_unit >= (int)units_.size()) {
        battle_attack_fx_.clear();
        if (out_targets) out_targets->clear();
        return;
    }
    load_effect_sprites();
    auto& A = units_[(size_t)ev.attacker_unit];
    // dword_F0B8A+2 holds hit_kind (0/1/2) for tactical attacks (sub_1DDF0, 20328: sub_1D6B1 -> +2)
    // and is written to 1 by a scripted 0x07 whose attacker mode is 1 (sub_51C74, 89092/89111).
    // Other script modes do not write it, so the previous tactical hit kind can survive into
    // sub_1E61D. Its prologue (21054) runs the wind-up when +2 != 0; loc_1E989 (21328) calls
    // 19168 only when +2 == 1. sub_1E2EA normalises s to 1 when +2 != 0 (20702-20704).
    const int wclass = weapon_class(A);
    const int afacing = A.facing & 3;
    // The global is latched by the caller: sub_1DDF0 stores the raw hit kind, and the scripted
    // 0x07 path stores 1 only for attacker mode 1 (loc_51DFE/loc_51E1F).
    const int f0b8a2 = battle_f0b8a2_;
    const bool has_crit_anim = (f0b8a2 != 0); // loc_1E677 preliminary motion (non-zero)
    const bool is_crit_19168 = (f0b8a2 == 1); // loc_1E989 19168 (exactly 1)
    const int swing_s = (f0b8a2 != 0) ? 1 : 0; // sub_1E2EA normalises ebx

    // sub_51C74 loc_51D63: per-target word_F0430 result and knockback setup.
    struct Tgt { int idx; int result; };
    std::vector<Tgt> T;
    for (const auto& t : ev.attack_targets) {
        if (t.unit_index < 0 || t.unit_index >= (int)units_.size()) continue;
        auto& u = units_[(size_t)t.unit_index];
        if (t.result == 1)      { setup_knockback_guard(u, afacing); setup_knockback_hit(u, afacing); } // sub_4609A then sub_45ED2 (loc_51DC5 fallthrough)
        else if (t.result == 2) { setup_knockback_dodge(u, afacing); }                                  // sub_461C6
        else                    { setup_knockback_hit(u, afacing); }                                    // sub_45ED2
        T.push_back({t.unit_index, t.result});
    }
            fprintf(stderr, "COMBAT: play attack: unit %d (type %d, wclass %d, facing %d%s) -> %zu target(s)\n",
                A.id, A.sprite_type, wclass, afacing, has_crit_anim ? ", crit" : "", T.size());

    // ---- sub_1E61D prologue ----
    A.anim_frame = 5;                       // [64h] = 5
    A.attacking = true;                     // [6Bh] = 1
    int phases = (A.sprite_type >= 0x12C || A.code_b != 0) ? 2 : 1;   // var_C
    if (wclass == 5 && A.combat_class >= 0x15 && A.combat_class <= 0x18) {
        phases = 0; A.anim_frame = 6;  // sub_1F179 == 0; it tests BattleUnit[+0x11], not sprite type [+0x61]
    }
    // var_20: NC2 head table [0] != -1 means a weapon trail sprite exists (unk_BA8AD).
    const NC2Parser* np = nullptr;
    {
        auto it = nc2_chars_.find(A.sprite_type);
        if (it != nc2_chars_.end()) np = it->second.get();
        else { nc2_frame_for(A.sprite_type, 0, 0); it = nc2_chars_.find(A.sprite_type); if (it != nc2_chars_.end()) np = it->second.get(); }
    }
    const bool has_swing = np && np->head(0) != -1;

    if (has_crit_anim && phases == 1) {              // loc_1E677: critical wind-up (+2 != 0 && var_C == 1)
        game_timer_set(0x18);
        A.anim_frame = 7;
        present_cutscene_frame();           // sub_45559
        wait_game_tick();                   // sub_499E4
        A.anim_frame++;
    }
    game_timer_set(0x10);                   // loc_1E6C6

    // Sound effect selection (var_14 / dx). Every [11h] test below is the combat class
    // (loc_1E6E8/1E748/1E816), not the sprite type.
    int snd = 0, dx_flag = 0;
    {
        const int ty = A.combat_class;
        if (wclass == 0x0E || ty == 0x7F || ty == 0x80) snd = 0x22;
        else if (wclass == 1 || wclass == 3 || wclass == 4) { if (sce_map_kind_ == 4) snd = 9; else { snd = 1; dx_flag = 1; } }
        else if (wclass == 5) { if (sce_map_kind_ == 4) snd = 9; else { snd = 3; dx_flag = 1; } }
        else if (ty == 0x33) { snd = 4; dx_flag = 1; }
        else if (wclass == 0) { snd = 2; dx_flag = 1; }
        else if (wclass == 0x0B || wclass == 0x11 || wclass == 0x12) snd = 5;
        else if (wclass == 0x0C) snd = 6;
        else if (wclass == 0x0D) snd = 7;
        else if (wclass == 0x13) snd = 8;
        else snd = 0;
    }
    if (dx_flag == 1 && has_crit_anim) {             // loc_1E7BD: critical shout (+2 != 0, 21154: jz skips)
        const int ty = A.combat_class;           // [esi+11h]
        if ((ty >= 0x3F && ty <= 0x44) || ty == 0x52) sfx(0x21);
        else if ((ty >= 0x45 && ty <= 0x47) || (ty >= 0x53 && ty <= 0x57) || ty == 0x5F) sfx(0x20);
        // loc_1E816: `cmp al,5Bh; jnz loc_1E825` rejects everything except 5Bh (the following
        // `cmp al,5Dh` can never be taken), so 5Ch/5Dh fall through to the default.
        else if (ty == 0x5B) sfx(0x22);
        else sfx(A.unit_kind_0d == 1 ? 0x15 : 0x14); // loc_1E825: 0x15 for [0Dh]==1
    }

    // Present a frame with the trail/impact sprite layered over the unit.
    auto present_with = [&](const std::function<void()>& extra) {
        render_battle_frame();
        if (extra) extra();
        render_overlay();
        video_.present();
    };

    // ---- Four-phase loop (loc_1E856, var_10 = p, var_8 = p-1) ----
    int flash = 0;                          // var_1C: sub_1E565 argument, reset at loc_1E83C
    for (int p = 0; p < 4; p++) {
        const int f8 = p - 1;               // var_8 (ecx starts at -1)
        if (p == 1) {                       // guard/dodge reaction
            for (auto& t : T) {
                auto& tu = units_[(size_t)t.idx];
                if (t.result == 2) { tu.walk_off_x = tu.knock_dx; tu.walk_off_y = tu.knock_dy; tu.anim_frame = 2; } // sub_4627E
                else if (t.result == 1) { sfx(0x0A); apply_knockback_step(tu); }                                     // sub_46108
            }
        } else if (p == 2) {                // moment of impact
            if (snd) sfx(snd);
            // loc_1E8E5 (ASM 21251-21327): wc 5/0Fh/11h/12h all call sub_46E27.
            // Classes 0x15..0x18, 0x35..0x38, 0x8C/0x8D and 0x90..0x98 are handled;
            // they share the four direction frames and differ only in pose/timer and
            // the direction override (see play_weapon_class5_projectile_at).
            // The remaining branches (class 0A1 -> 47712, wc 0Bh -> 47372, 0Ch -> 47A96,
            // 10h -> 47E79, 13h -> 47F3C, class 5Ch -> 47FDC, 7Fh/80h -> 4798A(1),
            // wc 0Eh -> 4798A(0)) draw BATTLE.SYB frames in the else-if chain below.
            // Class comparisons always test [11h] (combat_class), never [61h] (sprite_type).
            if (phases == 0) A.anim_frame = 0;   // loc_1E8E5: reset the pose before every effect call
            if (wclass == 5 || wclass == 0x0F || wclass == 0x11 || wclass == 0x12) {
                if (!T.empty()) {
                    play_weapon_class5_projectile(A, units_[(size_t)T.front().idx], T.front().result != 2);
                }
            } else if (A.combat_class == 0xA1) {                               // loc_1E90D -> 47712
                battle_fx_47712(ev.attacker_unit);
            } else if (wclass == 0x0B) {                                       // loc_1E921 -> 47372
                battle_fx_47372(ev.attacker_unit);
            } else if (wclass == 0x0C) {                                       // loc_1E932 -> 47A96
                battle_fx_47a96(ev.attacker_unit);
            } else if (wclass == 0x10) {                                       // loc_1E940 -> 47E79
                battle_fx_47e79(ev.attacker_unit);
            } else if (wclass == 0x13) {                                       // loc_1E94C -> 47F3C
                battle_fx_47f3c(ev.attacker_unit);
            } else if (A.combat_class == 0x5C) {                                // loc_1E95A -> 47FDC
                battle_fx_47fdc(ev.attacker_unit);
            } else if (A.combat_class == 0x7F || A.combat_class == 0x80) {      // loc_1E972 -> 4798A(1)
                battle_fx_4798a(ev.attacker_unit, 1);
            } else if (wclass == 0x0E) {                                       // loc_1E97B -> 4798A(0)
                battle_fx_4798a(ev.attacker_unit, 0);
            }
            if (is_crit_19168) {
                std::vector<int> crit_targets;
                for (const auto& t : T) crit_targets.push_back(t.idx);
                battle_crit_19168(ev.attacker_unit, crit_targets);
                if (should_exit_) {
                    battle_attack_fx_.clear();
                    if (out_targets) out_targets->clear();
                    return;
                }
                for (size_t i = crit_targets.size(); i < battle_target_list_.size(); ++i) {
                    const int ti = battle_target_list_[i];
                    if (ti >= 0 && (size_t)ti < units_.size())
                        T.push_back({ti, -1});
                }
            }
            game_timer_set(0x10);
            for (size_t i = 0; i < T.size(); i++) {
                auto& tu = units_[(size_t)T[i].idx];
                if (T[i].result == 1) {
                    apply_knockback_step(tu);                                // sub_46108
                    if (f0b8a2 != 0) flash = 1;                              // loc_1E9A8: var_1C = 1
                } else if (T[i].result == -1) {
                    apply_knockback_hit(tu, (int)i, 0);                      // sub_45F29(bx=0)
                    flash = f0b8a2;                                          // var_1C = F0B8A+2
                }
            }
        }
        // loc_1EA0C: redraw, advance the attacker pose and run the target effects.
        std::function<void()> extra;
        if (phases > p) {
            A.anim_frame++;                 // 5 -> 6 (-> 7)
        } else {
            extra = [&, f8]() {
                for (size_t i = 0; i < T.size(); i++) {
                    if (T[i].result == 2) continue;
                    // Result 1: sub_1E460 draws the equipped shield (ITEM class 6) sprite.
                    if (T[i].result == 1) battle_draw_shield_icon(T[i].idx);
                    // sub_1E4E1(A, T, f8): elemental impact sprite CHR_EFFC[((A[15h]&7)>>1)*3 +
                    // 0x15 + f8], drawn for every non-dodged target (21382-21400).  [15h]'s low
                    // three bits are set by the element enchant (sub_29273, 34619-34637).
                    battle_fx_1e4e1(ev.attacker_unit, T[i].idx, f8);
                }
                // sub_1E2EA(A, edx=p, ebx=dword_F0B8A): weapon trail (WEA_EFFC).
                // The original (20701 dec edx; 20706 cmp dx,1) uses BA8B3/BA8B4 (+3/+4)
                // only when f8 == 1 (p == 2), otherwise BA8B1/BA8B2 (+1/+2).
                // idx = base + f8 (20817-20819: movsx edx,dx; sar eax,18h; add edx,eax).
                // s is ebx = dword_F0B8A sar 10h (+2, hit_kind/critical) normalised to 0/1.
                if (has_swing && p < 3 && np) {
                    const int d = afacing, s = swing_s;
                    const int base = np->head(d * 10 + s * 5 + 0);
                    const int ox = (f8 == 1) ? np->head(d * 10 + s * 5 + 3) : np->head(d * 10 + s * 5 + 1);
                    const int oy = (f8 == 1) ? np->head(d * 10 + s * 5 + 4) : np->head(d * 10 + s * 5 + 2);
                    // sub_1E2EA has no base < 0 gate (only sub_1E61D's earlier head[0] test).
                    // A per-(dir,set) base of -1 must still be used as base + f8, so f8 == 1
                    // resolves to WEA_EFFC[0]. Only the negative index (f8 == 0, the
                    // original's out-of-bounds read) is skipped.
                    const int idx = base + f8;
                    if (idx >= 0 && idx < (int)wea_effc_.size() && !wea_effc_[(size_t)idx].rle.empty()) {
                        // sub_1E2EA: sub_10971+0Ch - head[...], sub_10988+2 - head[...] ->
                        // sub_5F3FD (480 stride)
                        const int sx = (A.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + CENTER_ADD_X - ox;
                        const int sy = (A.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y + CENTER_ADD_Y - oy;
                        blit_sprite_480(sx, sy, wea_effc_[(size_t)idx].rle.data());
                    }
                }
            };
        }
        present_with(extra);
        wait_game_tick();                   // sub_499E4
        // loc_1EAA6: extra ticks selected by code_b.
        if (p == 0 && !(A.code_b >= 1 && A.code_b <= 6)) wait_game_tick();
        if (p == 1 && (A.code_b >= 1 && A.code_b <= 6)) { wait_game_tick(); wait_game_tick(); wait_game_tick(); }
        if (should_exit_ || skip_cutscene_) break;
    }
    // loc_1EAED tail: `mov eax,[esp+20h+var_20+2]; sar eax,10h` takes the high word of the
    // dword at esp+2, i.e. the var_1C word, so the red flash does run when a non-dodged target
    // was hit by a critical (sub_1E565 returns at once for 0).
    battle_fx_1e565(flash);                                        // sub_1E565
    if (A.code_b >= 0x0F && A.code_b <= 0x16) A.anim_frame = 5;

    // ---- Closing 25 frames (loc_1EB3B, period 3): target shake + 45CCB damage numbers ----
    if (!small_font_tried_) load_small_font();
    const bool damage_small_font = small_font_loaded_;
    game_timer_set(3);
    for (int f = 1; f < 0x19 && !should_exit_ && !skip_cutscene_; f++) {
        // loc_1EB3B (ASM 21471-21509): 454B3 -> per target 1E460 (result==1) / 45F29 (result==-1) -> 45CCB -> 5E9E8.
        render_battle_frame();
        for (size_t i = 0; i < T.size(); i++) {
            if (T[i].result == 2) continue;
            if (T[i].result == 1) battle_draw_shield_icon(T[i].idx);
            else if (T[i].result == -1) apply_knockback_hit(units_[(size_t)T[i].idx], (int)i, f); // sub_45F29
        }
        battle_damage_fx_step_and_draw(battle_attack_fx_, f, damage_small_font); // sub_45CCB
        render_overlay();
        video_.present();
        dump_frame_if_requested();
        wait_game_tick();
    }
    A.attacking = false;                    // [6Bh] = 0
    A.anim_frame = 0;                       // [64h] = 0
    // sub_1EF5C: sub_12124 for every target.
    for (const auto& t : T) reset_unit_pose(units_[(size_t)t.idx]);
    if (out_targets) {
        out_targets->clear();
        out_targets->reserve(T.size());
        for (const auto& t : T) {
            VmAttackTarget vt;
            vt.unit_index = t.idx;
            vt.result = t.result;
            out_targets->push_back(vt);
        }
    }
    battle_attack_fx_.clear();
    present_cutscene_frame();
}

// sub_1E2EA: draw the WEA_EFFC weapon arc at the caster's centre. f8 is edx-1 (0/1) and
// s is the normalised ebx (0/1). The sprite index is base + f8; the anchor offsets come
// from the caster's 40-byte head table (+1/+2, or +3/+4 when f8 == 1).
void CombatII::battle_draw_weapon_trail(int unit_index, int f8, int s) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& A = units_[(size_t)unit_index];
    const NC2Parser* np = nullptr;
    auto it = nc2_chars_.find(A.sprite_type);
    if (it != nc2_chars_.end()) np = it->second.get();
    if (!np) return;
    const int d = A.facing & 3;
    // sub_1E2EA normalises ebx to 0/1 (`test bx,bx; jz; mov ebx,1`); s is a flag.
    const int sn = s ? 1 : 0;
    // sub_1E2EA has no base < 0 gate (sub_2F71E calls it unconditionally after sub_1D124);
    // it uses base + f8 directly. Keep only the negative-index guard (base -1 with f8 == 0,
    // the original's out-of-bounds table read).
    const int base = np->head(d * 10 + sn * 5 + 0);
    const int kx = (f8 == 1) ? 3 : 1;
    const int ky = (f8 == 1) ? 4 : 2;
    const int idx = base + f8;
    if (idx < 0 || (size_t)idx >= wea_effc_.size() || wea_effc_[(size_t)idx].rle.empty()) return;
    const int ox = np->head(d * 10 + sn * 5 + kx);
    const int oy = np->head(d * 10 + sn * 5 + ky);
    const int ax = (A.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ +
                   TILE_ANCHOR_X + CENTER_ADD_X - ox;
    const int ay = (A.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ +
                   TILE_ANCHOR_Y + CENTER_ADD_Y - oy;
    blit_sprite_480(ax, ay, wea_effc_[(size_t)idx].rle.data());
}

// sub_19168: per-item [5Bh] gameplay effect of a critical hit (dword_F0B8A+2 == 1).
//   Each branch plays its .ssp, target FX and camera restore; instant death, status and
//   area damage behave as in the original.
//   0x19/0x46 assist-d: instant death for an enemy with [0Dh] == 2.
//   0x1B/0x22/0x28 death: 1/3 chance of instant death for sprite < 0x12C && [43h] < 0x32.
//   0x1A/0x30 thunder, 0x24 fire, 0x1D atomic/darkzone, 0x2D/0x43 f-blast, 0x3B f-wave:
//     sub_18FC6 -> sub_285E4(attacker, target, base, p1, p2) damage.
//   0x31: poison every target ([1Eh] |= 0x20, [+25h] = 0x3C).
// sub_28596(unit): append to the F0648 list when [15h]&80 == 0 and [5Ch] < 7, without duplicates.
// There is no HP/active check: the sub_11DB2 occupancy grid only ever returns live units.
void CombatII::battle_crit_collect_28596(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const auto& o = units_[(size_t)unit_index];
    if (o.combat_flags_15 & 0x80) return;                       // test byte [eax+15h],80h
    if (o.code_b >= 7) return;                                  // cmp byte [ebx+5Ch],7
    if (std::find(battle_target_list_.begin(), battle_target_list_.end(), unit_index) !=
        battle_target_list_.end())
        return;
    battle_target_list_.push_back(unit_index);
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 28596 add target unit=%d (count=%zu)\n",
                o.id, battle_target_list_.size());
}

// sub_19061(x, y, radius, army): walks the sub_1AC08/sub_1AC59 diamond and appends every
// occupant returned by sub_11DB2 whose [0Eh] is hostile to cl (sub_1201D == 1) to F0648
// through sub_28596. No repositioning or animation.
void CombatII::battle_crit_collect_19061(int attacker_index, int radius) {
    if (attacker_index < 0 || (size_t)attacker_index >= units_.size()) return;
    const auto& A = units_[(size_t)attacker_index];
    const int army = battle_effective_army(A);                  // cl = [0Eh]
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    rg.dia_init((int)(int8_t)A.x, (int)(int8_t)A.y, radius);     // sub_1AC08
    int x = 0, y = 0;
    for (int guard = 0; guard < 0x10000 && rg.dia_next(x, y); ++guard) {   // sub_1AC59
        const int oi = rg.occupant_at(x, y);                    // sub_11DB2
        if (oi < 0 || (size_t)oi >= units_.size()) continue;
        if (!units_[(size_t)oi].active || units_[(size_t)oi].hp <= 0) continue;
        if (!battle_armies_hostile(army, battle_effective_army(units_[(size_t)oi]),
                                   battle_hostility_inverted_))  // sub_1201D == 1
            continue;
        battle_crit_collect_28596(oi);
    }
}

// sub_190C3: offset the origin by the loc_1810D facing step {(-1,0),(0,-1),(1,0),(0,1)}, walk
// the sub_1A452 rectangle (count 3, facing, range 0Ah) with sub_1A552 and apply the same gate.
void CombatII::battle_crit_collect_190c3(int attacker_index) {
    if (attacker_index < 0 || (size_t)attacker_index >= units_.size()) return;
    const auto& A = units_[(size_t)attacker_index];
    static constexpr int kOffX[4] = { -1, 0, 1, 0 };            // loc_1810D
    static constexpr int kOffY[4] = { 0, -1, 0, 1 };
    const int facing = A.facing & 3;
    const int army = battle_effective_army(A);
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    rg.rect_init((int)(int8_t)A.x + kOffX[facing], (int)(int8_t)A.y + kOffY[facing],
                 3, facing, 0x0A);                            // sub_1A452
    int x = 0, y = 0;
    for (int guard = 0; guard < 0x10000 && rg.rect_next(x, y); ++guard) {  // sub_1A552
        const int oi = rg.occupant_at(x, y);
        if (oi < 0 || (size_t)oi >= units_.size()) continue;
        if (!units_[(size_t)oi].active || units_[(size_t)oi].hp <= 0) continue;
        if (!battle_armies_hostile(army, battle_effective_army(units_[(size_t)oi]),
                                   battle_hostility_inverted_))  // sub_1201D == 1
            continue;
        battle_crit_collect_28596(oi);
    }
}

// sub_18FC6(attacker, base, p1, p2, start_index = arg_0): applies sub_285E4 spell damage
// to every F0648 target, and queues sub_45BFB / sub_45ED2 / word_F0430[i]=-1 only for
// newly added area targets at index >= arg_0 (ASM 13275-13325).
void CombatII::battle_crit_18fc6(int attacker_index, int base, int p1, int p2, size_t start_index) {
    if (attacker_index < 0 || (size_t)attacker_index >= units_.size()) return;
    const auto& caster = units_[(size_t)attacker_index];
    for (size_t i = 0; i < battle_target_list_.size(); ++i) {
        const int ti = battle_target_list_[i];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& tgt = units_[(size_t)ti];
        if (!tgt.active) continue;
        const int dmg = battle_spell_damage(caster, tgt, base, p1, p2);
        const int new_raw = battle_hp_raw(tgt) - dmg;
        const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
        tgt.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
        tgt.hp = new_hp;
        if (battle_trace_)
            fprintf(stderr, "COMBAT: 18FC6 slot=%zu/%zu unit=%d target=%d base=%d dmg_x100=%d hp -> %d\n",
                    i, start_index, caster.id, tgt.id, base, dmg, new_hp);
        if (i < start_index) continue;
        battle_attack_fx_.push_back(battle_attack_fx_prepare(ti, (int)i, dmg)); // sub_45BFB
        setup_knockback_hit(tgt, tgt.facing & 3);                               // sub_45ED2
    }
}

void CombatII::battle_crit_19168(int attacker_index, const std::vector<int>& targets) {
    if (attacker_index < 0 || (size_t)attacker_index >= units_.size()) return;
    const uint8_t item = units_[(size_t)attacker_index].combat_type_5b;
    const size_t initial_count = targets.size();          // var_8 = dword_F0B9C+2 on entry
    const int saved_cam_cx = (int)cam_tile_x_ + 6;        // di = BA83C low + 6
    const int saved_cam_cy = (int)cam_tile_y_ + 6;        // var_4 = BA83C high + 6
    battle_target_list_ = targets;
    if (battle_trace_)
        fprintf(stderr, "COMBAT: sub_19168 unit=%d item=%02X targets=%zu\n",
                units_[(size_t)attacker_index].id, (unsigned)item, targets.size());
    switch (item) {
        case 0x19: case 0x46: { // loc_19224: assist-d.ssp + 59675 + 12124 + [+48h]=-1 (death deferred to 1ED45)
            battle_ssp_play("assist-d.ssp", 0x32);
            for (int t : targets) {
                if (t < 0 || (size_t)t >= units_.size()) continue;
                const auto& tgt = units_[(size_t)t];
                if (!tgt.active) continue;
                if (!battle_armies_hostile(battle_effective_army(units_[(size_t)attacker_index]),
                                           battle_effective_army(tgt), battle_hostility_inverted_))
                    continue;
                if (tgt.unit_kind_0d != 2) continue;
                battle_fx_59675(t);
                if (should_exit_) return;
                if ((size_t)t < units_.size()) {
                    reset_unit_pose(units_[(size_t)t]);              // sub_12124
                    units_[(size_t)t].hp = 0;                        // [eax+48h] = -1
                    units_[(size_t)t].hp_deficit = 1;
                }
            }
            break;
        }
        case 0x1B: case 0x22: case 0x28: { // loc_192F4: death1/2.ssp + 1/3 26C9A + [+48h]=-1
            battle_ssp_play("death1.ssp", 0x32);
            battle_ssp_play("death2.ssp", 0x33);
            for (int t : targets) {
                if (combat_rand(3) != 0) continue;                   // sub_499BD(3): 1/3 chance
                if (t < 0 || (size_t)t >= units_.size()) continue;
                const auto& tgt = units_[(size_t)t];
                if ((int16_t)tgt.sprite_type >= 0x12C || tgt.combat_value_43 >= 0x32) continue;
                battle_fx_26c9a(t, (int)(int8_t)tgt.x, (int)(int8_t)tgt.y, 0);
                if (should_exit_) return;
                if ((size_t)t < units_.size()) {
                    units_[(size_t)t].hp = 0;                        // [eax+48h] = -1
                    units_[(size_t)t].hp_deficit = 1;
                }
            }
            break;
        }
        case 0x24: { // loc_193D4: fire/m-wind/hell + 19061(5) + 56896 + 1124A + 18FC6
            battle_ssp_play("fire.ssp", 0x32);
            battle_ssp_play("m-wind.ssp", 0x33);
            battle_ssp_play("hell.ssp", 0x34);
            battle_crit_collect_19061(attacker_index, 5);
            {
                const auto& A = units_[(size_t)attacker_index];
                battle_fx_56896(attacker_index, (int)(int8_t)A.x, (int)(int8_t)A.y, 0);
            }
            if (should_exit_) return;
            camera_center_on(saved_cam_cx, saved_cam_cy);
            battle_crit_18fc6(attacker_index, 0x61A8, 0x32, 0, initial_count);
            break;
        }
        case 0x1A: { // loc_19297: thunder1 + 19061(5) + 241F7(1) + 1124A + 18FC6
            battle_ssp_play("thunder1.ssp", 0x32);
            battle_crit_collect_19061(attacker_index, 5);
            {
                const auto& A = units_[(size_t)attacker_index];
                battle_fx_241f7(attacker_index, (int)(int8_t)A.x, (int)(int8_t)A.y, 1);
            }
            if (should_exit_) return;
            camera_center_on(saved_cam_cx, saved_cam_cy);
            battle_crit_18fc6(attacker_index, 0x6590, 0x32, 2, initial_count);
            break;
        }
        case 0x30: { // loc_194A7: thunder1 + 19061(3) + 241F7(0) + 1124A + 18FC6
            battle_ssp_play("thunder1.ssp", 0x32);
            battle_crit_collect_19061(attacker_index, 3);
            {
                const auto& A = units_[(size_t)attacker_index];
                battle_fx_241f7(attacker_index, (int)(int8_t)A.x, (int)(int8_t)A.y, 0);
            }
            if (should_exit_) return;
            camera_center_on(saved_cam_cx, saved_cam_cy);
            battle_crit_18fc6(attacker_index, 0x5DC0, 0x32, 2, initial_count);
            break;
        }
        case 0x1D: { // loc_19368: atomic/darkzone + 19061(3) + 276B9 + 1124A + 18FC6
            battle_ssp_play("atomic.ssp", 0x32);
            battle_ssp_play("darkzone.ssp", 0x33);
            battle_crit_collect_19061(attacker_index, 3);
            {
                const auto& A = units_[(size_t)attacker_index];
                battle_fx_276b9(attacker_index, (int)(int8_t)A.x, (int)(int8_t)A.y, 0);
            }
            if (should_exit_) return;
            camera_center_on(saved_cam_cx, saved_cam_cy);
            battle_crit_18fc6(attacker_index, 0x7530, 0x46, 3, initial_count);
            break;
        }
        case 0x2D: case 0x43: { // loc_1944C: f-blast + per-target 203CC + 1124A + 18FC6
            battle_ssp_play("f-blast.ssp", 0x32);
            for (int t : targets) {
                if (t < 0 || (size_t)t >= units_.size()) continue;
                const auto& tgt = units_[(size_t)t];
                battle_fx_blast_203cc(t, (int)(int8_t)tgt.x, (int)(int8_t)tgt.y);
                if (should_exit_) return;
            }
            camera_center_on(saved_cam_cx, saved_cam_cy);
            battle_crit_18fc6(attacker_index, 0x1770, 0x14, 0, initial_count);
            break;
        }
        case 0x3B: { // loc_1954E: f-wave + 190C3 + 215FE(0) + 1124A + 18FC6
            battle_ssp_play("f-wave.ssp", 0x32);
            battle_crit_collect_190c3(attacker_index);
            {
                const auto& A = units_[(size_t)attacker_index];
                battle_fx_215fe(attacker_index, (int)(int8_t)A.x, (int)(int8_t)A.y, 0);
            }
            if (should_exit_) return;
            camera_center_on(saved_cam_cx, saved_cam_cy);
            battle_crit_18fc6(attacker_index, 0x3A98, 0x1E, 0, initial_count);
            break;
        }
        case 0x31: { // loc_19501: assist-d.ssp + per-target 26B1F + poison all targets
            battle_ssp_play("assist-d.ssp", 0x32);
            for (int t : targets) {
                if (t < 0 || (size_t)t >= units_.size()) continue;
                const int tx = (int)(int8_t)units_[(size_t)t].x;
                const int ty = (int)(int8_t)units_[(size_t)t].y;
                battle_fx_26b1f(attacker_index, tx, ty, 0);
                if (should_exit_) return;
                auto& tgt = units_[(size_t)t];
                tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e | 0x20);
                tgt.ail_25 = 0x3C;
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 19168 poison unit=%d poison=%u\n",
                            tgt.id, (unsigned)tgt.ail_25);
            }
            break;
        }
        default:
            break;
    }
    camera_center_on(saved_cam_cx, saved_cam_cy);              // loc_19597: sub_1124A
}

// sub_45BFB/45CCB: queue the floating damage digits. The dmg argument is the raw 285E4
// damage; 45BFB leaves the five-byte buffer empty for raw <= 0, and 45CCB then takes its
// "miss" branch. The HP update is handled by battle_apply_spell_hit; 28728 runs after the
// handler's NSP driver, so the 45BFB write, the walk_off reset and the 45ED2 knockback are
// prepared by battle_prepare_spell_hits() immediately before 287AF. Only the raw damage is
// queued here; the digits and y live in the shared per-slot buffer.
void CombatII::battle_queue_spell_hit(int target_index, int dmg) {
    if (target_index < 0 || (size_t)target_index >= units_.size()) return;
    SpellHitPending p;
    p.target = target_index;
    p.tidx = (int)battle_spell_hits_.size();   // 45BFB/45F29 slot, not the units_ index
    p.dmg = dmg;
    battle_spell_hits_.push_back(p);
}

// sub_45BFB(eax=unit, edx=raw damage x100, ebx=slot): clears [65h]/[66h], writes damage/100
// into unk_F9488[slot*5] right-aligned by the 1000/100/10 thresholds, and sets all five
// word_F9708[slot*10] cells to sub_10988(unit.y)+10. The buffer is global per slot and is
// not cleared between casts.
void CombatII::battle_dmg_45bfb(int ti, int slot, int fin) {
    if (ti < 0 || (size_t)ti >= units_.size()) return;          // test eax,eax; jz
    if (slot < 0 || (size_t)slot >= battle_dmg_slots_.size()) return;
    auto& T = units_[(size_t)ti];
    T.walk_off_x = T.walk_off_y = 0;                            // [66h] = 0 -> [65h] = al
    auto& st = battle_dmg_slots_[(size_t)slot];
    std::memset(st.digits, 0, sizeof(st.digits));
    if (fin > 0) {
        const int shown = fin / 100;                            // idiv 64h (truncates)
        // start = 0 (>999) / 1 (>99) / 2 (>9) / 3; itoa writes the digits and a NUL behind
        // them, so the 4 cells read by 45CCB always end at index 3 and the emptiness test
        // below (digits[3]) only fails for a cleared buffer.
        const int start = (shown > 999) ? 0 : (shown > 99) ? 1 : (shown > 9) ? 2 : 3;
        char buf[8] = {};
        const int len = snprintf(buf, sizeof(buf), "%d", shown);
        for (int k = 0; k < len && k < 4 - start; ++k) st.digits[start + k] = buf[k];
    }
    const int sy0 = (T.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y; // sub_10988
    for (int k = 0; k < 5; ++k) st.digit_y[k] = sy0 + 0x0A;     // word_F9708 = sub_10988+Ah
}

// sub_45CCB y animation half (the caller passes the frame and the slot, and draws separately).
// digits[3] (unk_F948B) selects the empty branch; the animation runs before the clip tests,
// so off-screen slots move too.
void CombatII::battle_dmg_45ccb_step(int slot, int frame) {
    if (slot < 0 || (size_t)slot >= battle_dmg_slots_.size()) return;
    auto& st = battle_dmg_slots_[(size_t)slot];
    if (st.digits[3] != 0) {
        if (frame < 5) st.digit_y[0] -= 2;                      // sub word_F9708,2
        else if (frame >= 0x14) st.digit_y[3] += 2;             // add unk_F970E,2
        else {
            int k = (frame - 5) / 5;                            // 0,1,2
            if (k < 0) k = 0; else if (k > 2) k = 2;
            st.digit_y[k] += 2;                                 // add dx,2
            st.digit_y[k + 1] -= 2;                             // sub cx,2
        }
    } else if (frame & 1) {
        st.digit_y[0] = st.digit_y[1];                          // loc_45E21 odd frame
    } else {
        st.digit_y[0] -= (0x14 - frame) / 2;                    // loc_45E2F even frame
    }
}

// sub_45CCB draw half: sx comes from the unit's current tile on every call, the whole slot is
// culled on sx-10h and digit_y[0]-5, then four 6px cells are drawn. An empty buffer takes the
// loc_45E21 "miss" branch. The colour is unk_70A5F[[+0Bh]] read fresh each frame.
void CombatII::battle_dmg_45ccb_draw(int ti, int slot, bool small_font) {
    if (ti < 0 || (size_t)ti >= units_.size()) return;
    if (slot < 0 || (size_t)slot >= battle_dmg_slots_.size()) return;
    const auto& U = units_[(size_t)ti];
    const int sx0 = (U.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X; // sub_10971
    if (sx0 - 16 < 0 || sx0 - 16 >= 0x120) return;
    const auto& st = battle_dmg_slots_[(size_t)slot];
    const int y0 = st.digit_y[0];
    if (y0 - 5 < 0 || y0 - 5 >= 0xB2) return;
    static constexpr uint8_t kDmgColor[8] = {0x04, 0x10, 0x31, 0x51, 0x20, 0x01, 0x00, 0x00};
    const int dmg_idx = std::min(std::max(battle_effective_army(U), 0), 7); // unk_70A5F[army]
    const uint8_t color = kDmgColor[(size_t)dmg_idx];
    uint8_t* bb = video_.get_backbuffer();
    if (st.digits[3] == 0) {
        // loc_45E21/loc_45E78: empty buffer -> "miss" with spacing 0 and the shadow at y.
        if (small_font) {
            draw_small_text(sx0 + 1, y0, "miss", 0, 0);
            draw_small_text(sx0, y0, "miss", color, 0);
        } else if (bb && font_.is_loaded()) {
            font_.set_text_mode(4, 0x0000, 0xFF);
            font_.draw_string(bb, SCREEN_W, SCREEN_H, sx0 + 1, y0, "miss");
            font_.set_text_mode(4, (uint16_t)(color << 8), 0xFF);
            font_.draw_string(bb, SCREEN_W, SCREEN_H, sx0, y0, "miss");
            // Port-only fallback (the original always uses TEXT.CHR here): put the global text
            // mode back to the sub_55B59 default so later strings keep their original colour.
            font_.set_text_mode(4, 0x1100, 0xFF);
        }
        return;
    }
    char one[2] = {0, 0};
    for (int k = 0; k < 4; ++k) {
        if (!st.digits[k]) continue;
        one[0] = st.digits[k];
        const int x = sx0 + 6 * k, y = st.digit_y[k];
        if (small_font) {
            // sub_45CCB -> sub_60944 -> sub_608E6: shadow and body both use TEXT.CHR.
            draw_small_text(x + 1, y + 1, one, 0, 1);
            draw_small_text(x, y, one, color, 1);
        } else if (bb && font_.is_loaded()) {
            // Fallback to the dialogue font only when TEXT.CHR is unavailable.
            font_.set_text_mode(4, 0x0000, 0xFF);
            font_.draw_string(bb, SCREEN_W, SCREEN_H, x + 1, y + 1, one);
            font_.set_text_mode(4, (uint16_t)(color << 8), 0xFF);
            font_.draw_string(bb, SCREEN_W, SCREEN_H, x, y, one);
        }
    }
    // Port-only fallback: restore the sub_55B59 default after the digits (see the "miss" branch).
    if (!small_font && bb && font_.is_loaded()) font_.set_text_mode(4, 0x1100, 0xFF);
}

// 45BFB/45ED2 at the 28728 timing (after the handler's NSP driver): 45BFB writes the shared
// slot buffer from the current camera, clears the target's walk offset, and 45ED2 uses the
// target's own facing. sub_287AF walks every F0648 slot; a heal/status-only member keeps the
// buffer and y left by the last 45BFB call on that slot (2ACCB never calls it for them), and
// 45CCB draws that state or its "miss" branch.
void CombatII::battle_prepare_spell_hits() {
    if (!small_font_tried_) load_small_font();
    const size_t n = battle_target_list_.size();
    std::vector<SpellHitPending> by_slot(n);
    std::vector<char> has_hit(n, 0);
    for (const auto& p : battle_spell_hits_) {
        if (p.target < 0) continue;
        size_t slot = n;
        if (p.tidx >= 0 && (size_t)p.tidx < n &&
            battle_target_list_[(size_t)p.tidx] == p.target && !has_hit[(size_t)p.tidx]) {
            slot = (size_t)p.tidx;
        } else {
            for (size_t i = 0; i < n; ++i) {
                if (battle_target_list_[i] == p.target && !has_hit[i]) { slot = i; break; }
            }
        }
        if (slot >= n) continue;                               // not a member of F0648 now
        by_slot[slot] = p;
        by_slot[slot].tidx = (int)slot;
        has_hit[slot] = 1;
    }
    for (size_t slot = 0; slot < n; ++slot) {
        const int ti = battle_target_list_[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& p = by_slot[slot];
        auto& U = units_[(size_t)ti];
        p.target = ti;
        p.tidx = (int)slot;
        if (has_hit[slot]) {
            battle_dmg_45bfb(ti, (int)slot, p.dmg);           // sub_45BFB
            setup_knockback_hit(U, U.facing);                 // sub_45ED2
        } else {
            // 45ED2 is not called for a heal/status-only member. Keep the empty velocity
            // buffer from moving the unit; 45F29 still applies the hit pose on even frames.
            U.knock_dx = U.knock_dy = 0;
        }
    }
    battle_spell_hits_ = std::move(by_slot);
}

// sub_5211D body (unit alive): HP change presentation.
void CombatII::play_hp_change(const VmEvent& ev) {
    if (ev.hp_unit < 0 || ev.hp_unit >= (int)units_.size()) return;
    auto& U = units_[(size_t)ev.hp_unit];
    const int delta = ev.hp_delta;
    if (delta == 0) {                       // `test edi,edi; jnz; jmp loc_52299` -> sub_1DB1D
        fprintf(stderr, "COMBAT: play hp: unit %d delta 0 -> death\n", U.id);
        play_unit_death(ev.hp_unit, ev.hp_killer);
        return;
    }
    if (delta == 0x7FFF) {                  // sub_462A7(U, (max-hp)*100)
        const int missing_raw = battle_max_hp_raw(U) - battle_hp_raw(U);
        battle_heal_462a7(ev.hp_unit, missing_raw);
        if (battle_trace_) fprintf(stderr, "COMBAT: play hp: unit %d -> full (%d)\n", U.id, U.hp);
        return;
    }
    if (delta > 0) {                        // sub_462A7(U, delta*100)
        battle_heal_462a7(ev.hp_unit, delta * 100);
        if (battle_trace_) fprintf(stderr, "COMBAT: play hp: unit %d +%d -> %d\n", U.id, delta, U.hp);
        return;
    }
    // Damage: sub_45BFB (prepare digits) -> subtract HP -> sub_45ED2 (facing tail) -> period 5 ->
    // frames 1..24 (24 iterations; the original initialises the frame word to 1).
    const int dmg = -delta;
    // sub_45BFB(slot 0) with the raw damage: delta is the display HP change, so raw = dmg*100.
    battle_dmg_45bfb(ev.hp_unit, 0, dmg * 100);
    U.hp -= dmg; if (U.hp < 0) U.hp = 0;
    setup_knockback_hit(U, ev.hp_dir);                     // sub_45ED2
            fprintf(stderr, "COMBAT: play hp: unit %d -%d -> %d (knock dir %d)\n", U.id, dmg, U.hp, ev.hp_dir);
    if (!small_font_tried_) load_small_font();
    const bool damage_small_font = small_font_loaded_;     // sub_5211D/sub_45CCB -> sub_608E6 -> TEXT.CHR
    game_timer_set(5);
    for (int f = 1; f < 0x19 && !should_exit_ && !skip_cutscene_; f++) {
        apply_knockback_hit(U, 0, f);                      // sub_45F29(U, 0, f)
        battle_dmg_45ccb_step(0, f);                       // sub_45CCB y animation
        render_battle_frame();
        battle_dmg_45ccb_draw(ev.hp_unit, 0, damage_small_font); // sub_45CCB digits
        render_overlay();
        video_.present();
        wait_game_tick();
    }
    reset_unit_pose(U);                                    // sub_12124
    if (!ev.hp_defer_death && U.hp <= 0) play_unit_death(ev.hp_unit, ev.hp_killer);            // `cmp [esi+48h],0; jg; call sub_1DB1D`
}

// sub_197AD(unit) -> sub_19718: remove from the ready queue (dword_F041C) and zero the gauge.
void CombatII::battle_remove_from_ready_queue(int unit_index) {
    battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(), battle_ready_queue_.end(), unit_index),
                              battle_ready_queue_.end());
    if (unit_index >= 0 && (size_t)unit_index < units_.size()) units_[(size_t)unit_index].battle_gauge = 0;
    if (battle_player_unit_ == unit_index) {            // port only: the unit awaiting input disappeared
        battle_player_unit_ = -1;
        battle_attack_cancel();
        battle_move_cancel();
        if (battle_state_ == 1) { battle_state_ = 0; battle_overlay_mode_ = 0; }
    }
}

// sub_1DB1D passes effective BattleUnit [+0x0E]-1 to sub_53F94.
// Use the modeled effective field; remapped group-0/raw-zero spawn/VM Faction still fall back to
// raw army.
// `group` is the SCE outer placement group (dynamic spawns use synthetic group 3), not this trigger
// argument.
int CombatII::battle_unit_group(const CombatUnitPlacement& u) const {
    return battle_effective_army(u) - 1;
}

// Active-unit count fallback for the wiped trigger; the original checks whether the CC968
// descriptor of effective army-1 is empty.
int CombatII::battle_group_alive_count(int group) const {
    int n = 0;
    for (const CombatUnitPlacement& u : units_)
        if (u.active && battle_unit_group(u) == group) ++n;
    return n;
}

// sub_1DB1D loc_1DC0D-loc_1DCF7: uses the real BattleUnit [+0x0E] to pick the dead unit's side
// and shift the grade-based morale (dword_F0BA0).
//   memory army 1/2: ally gauge (lo) -= w (floor 0x32), enemy gauge (hi) += w (cap 0x96)
//   memory army 3  : enemy gauge (hi) -= w (floor 0x32), ally gauge (lo) += w (cap 0x96);
//                    anything else is left unchanged.
// w = word_74234[grade] (extracted from object 2). The helper is modelled for the standard
// outer groups 1..3 and nonzero Spawns; group-0 remaps, raw-zero Spawns and VM Faction use
// the raw+1 fallback and can therefore differ from the original.
void CombatII::battle_apply_death_morale(const CombatUnitPlacement& dead) {
    const int level = dead.combat_value_43;
    const int grade = level > 0x50 ? 3 : level > 0x32 ? 2 : level > 0x1E ? 1 : 0;
    const int w = (int)kBattleDeathMorale[grade];
    const int mem_army = battle_effective_army(dead);
    if (mem_army == 1 || mem_army == 2) {
        morale_lo_ = (int16_t)(morale_lo_ - w);
        if (morale_lo_ < 0x32) morale_lo_ = 0x32;
        morale_hi_ = (int16_t)(morale_hi_ + w);
        if (morale_hi_ > 0x96) morale_hi_ = 0x96;
    } else if (mem_army == 3) {
        morale_hi_ = (int16_t)(morale_hi_ - w);
        if (morale_hi_ < 0x32) morale_hi_ = 0x32;
        morale_lo_ = (int16_t)(morale_lo_ + w);
        if (morale_lo_ > 0x96) morale_lo_ = 0x96;
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: morale after death unit=%d raw_army=%d effective_army=%d grade=%d w=%d -> lo=%d hi=%d\n",
                dead.id, dead.army, mem_army, grade, w, (int)morale_lo_, (int)morale_hi_);
}

// sub_5401B (post-move check): area trigger (sub_5361C) -> front-unit contact trigger
// (sub_5394D, table 6) -> region unit-count trigger (sub_53C12).
// An event can remove the unit, so every step re-checks list membership (sub_11FF7 == active).
bool CombatII::battle_after_move(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    const int saved_target = script_forced_target_;
    VmResult area;
    const bool area_fired = run_area_trigger(units_[(size_t)unit_index], area);
    if (area_fired && !area.events.empty()) {
        fprintf(stderr, "COMBAT: move unit %d -> area trigger (%zu event(s))\n",
                units_[(size_t)unit_index].id, area.events.size());
        // The original runs the VM inline while handling the trigger, so a forced sel>=10
        // target is kept until playback finishes.
        play_vm_result(area);
    }
    script_forced_target_ = saved_target;
    if (should_exit_ || !units_[(size_t)unit_index].active) return false;
    // sub_5401B: one tile ahead via sub_49ABC -> sub_11DB2 occupant -> sub_5394D(mode 1) if any.
    {
        const auto& u = units_[(size_t)unit_index];
        int fx = (int)(int8_t)u.x, fy = (int)(int8_t)u.y;
        switch (u.facing & 3) {
            case 0: fy += 1; break;
            case 1: fx -= 1; break;
            case 2: fy -= 1; break;
            default: fx += 1; break;
        }
        const int occ = battle_unit_index_at(fx, fy);
        if (occ >= 0) {
            run_contact_trigger(unit_index, occ, 1);            // sub_5394D(mode 1, table 6)
            if (should_exit_) return false;
            if (!units_[(size_t)unit_index].active) return false; // sub_11FF7 == 0 -> return 0
        }
    }
    run_region_count_trigger();
    if (should_exit_) return false;
    // sub_5401B's final sub_11FF7 check: `test ax,ax; jz loc_54013` returns 0.
    if ((size_t)unit_index >= units_.size() || !units_[(size_t)unit_index].active) return false;
    return true;
}

// sub_46359(unit, edx=raw damage): the terrain-damage presentation. HP was already subtracted
// by sub_17310. sub_45BFB prepares the slot-0 digit buffer from dmg/100 (truncated) and clears
// the walk offset, sub_45ED2 sets the knockback from the unit's own facing ([+60h]>>24), then
// 25 frames draw the digits (sub_45CCB) and shake (sub_45F29), each presenting (sub_5E9E8) and
// waiting one timer tick (sub_499E4). sub_499DA(0x20) sets the next timer period and then falls
// through to sub_499E4 (one more wait) before sub_12124 resets the pose.
void CombatII::battle_terrain_damage_46359(int unit_index, int dmg) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
    battle_dmg_45bfb(unit_index, 0, dmg);                       // sub_45BFB(slot 0)
    setup_knockback_hit(u, u.facing & 3);                       // sub_45ED2([+60h]>>24)
    if (!small_font_tried_) load_small_font();
    const bool damage_small_font = small_font_loaded_;
    game_timer_set(3);                                          // mov eax,3; sub_1033B
    for (int f = 0; f < 0x19 && !should_exit_ && !skip_cutscene_; f++) {
        if ((size_t)unit_index >= units_.size()) break;
        // sub_45F29(edx=slot 0): shake and hit pose. Apply it before the world pass so this
        // frame's offsets are visible; the original redraws the unit after sub_45CCB.
        apply_knockback_hit(units_[(size_t)unit_index], 0, f);
        battle_dmg_45ccb_step(0, f);                            // sub_45CCB y animation
        render_battle_frame();
        battle_dmg_45ccb_draw(unit_index, 0, damage_small_font); // sub_45CCB digits
        render_overlay();
        video_.present();                                       // sub_5E9E8
        wait_game_tick();                                       // sub_499E4
    }
    game_timer_set(0x20);                                       // sub_499DA(20h) sets the period
    wait_game_tick();                                           // 499DA falls through to 499E4
    if ((size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);            // sub_12124
}

// sub_17310 (terrain damage/healing): called after a move by sub_16834+188, sub_40295 and
// friends, right after sub_5401B.
//   Returns 1 (no effect) for [15h]&80h, [14h]&1 and classes 4C/5C/5D. bx is derived from the
//   sub_1093D raw attribute: raw<0x64 -> bx=(raw&0x0F)-9, else bx=((raw-0x64)&0x0F)-5; only
//   bx 0..5 is valid.
//   div = 0x14 for bx 0/3/4 and 0x0A otherwise; esi = [4Ch]/div. For bx>1, sub_1762C(bx-2)
//   scales esi by adjust/10.
//   [48h] -= esi, then sub_53797 (mode 1); sub_46359 (damage digits/knockback) or sub_462A7
//   (healing steps) plays only inside the 12x12 viewport. [48h] <= 0 runs sub_1DB1D with no
//   killer and returns 0, else 1. sub_462A7 clamps the healing amount at max HP (loc_462BE),
//   but [48h] itself may stay above [4Ch]; the viewport is approximated by the 12x12 camera
//   window.
int CombatII::battle_terrain_17310(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 1;
    CombatUnitPlacement& u = units_[(size_t)unit_index];
    if (!u.active) return 1;
    if (u.combat_flags_15 & 0x80) return 1;                       // test byte ptr [eax+15h],80h
    if (u.combat_flags_14 & 1) return 1;                          // test byte ptr [ecx+14h],1
    if (u.combat_class == 0x4C || u.combat_class == 0x5C ||       // cmp dh,4Ch/5Ch/5Dh
        u.combat_class == 0x5D) return 1;
    if (map_w_ == 0 || map_h_ == 0 || tile_attr_.empty()) return 1;
    if (u.x < 0 || u.y < 0 || u.x >= (int)map_w_ || u.y >= (int)map_h_) return 1;
    const size_t ti = (size_t)u.y * map_w_ + (size_t)u.x;
    if (ti >= tile_attr_.size()) return 1;
    const int raw = (int)tile_attr_[ti];                           // sub_1093D (unk_88BD4)
    int bx;
    if (raw < 0x64) bx = (raw & 0x0F) - 9;
    else bx = ((raw - 0x64) & 0x0F) - 5;
    if (bx < 0 || bx > 5) return 1;
    const int div = (bx == 0 || bx == 3 || bx == 4) ? 0x14 : 0x0A;
    const int max_raw = battle_max_hp_raw(u);
    if (max_raw <= 0) return 1;
    // Sar edx,1Fh; idiv esi - equivalent to C++ / for positive values. max 0 already returned.
    int esi = max_raw / div;
    if (bx > 1) {
        const int adjust = battle_damage_adjustment(u, bx - 2);   // sub_1762C
        esi = (esi * adjust) / 10;                                // imul+idiv 0Ah (same signed truncation)
    }
    const int old_raw = battle_hp_raw(u);
    int new_raw = old_raw - esi;                                  // [48h] -= esi; may exceed [4Ch]
    if (new_raw <= 0) {
        // sub_17310 keeps the negative [48h] (`mov [ecx+48h],edx` then `cmp [ecx+48h],0; jg`),
        // so the deficit must preserve it: raw = 0*100 - (-new_raw).
        u.hp = 0; u.hp_deficit = -new_raw;
    } else {
        const int new_hp = (new_raw + 99) / 100;
        u.hp = new_hp; u.hp_deficit = new_hp * 100 - new_raw;
        // sub_462A7 clamps only the amount it adds, so [48h] can stay above [4Ch]. Keep that
        // raw value in the negative deficit while the display HP stays at max.
        if (u.hp > u.max_hp) { u.hp = u.max_hp; u.hp_deficit = u.max_hp * 100 - new_raw; }
    }
    run_unit_hp_trigger(unit_index, -1, 1);                       // sub_53797(ebx=1)
    if (should_exit_ || (size_t)unit_index >= units_.size() ||
        !units_[(size_t)unit_index].active) return 0;
    // The HP trigger can run a script and resize units_, so re-index instead of reusing u.
    const CombatUnitPlacement& cur = units_[(size_t)unit_index];
    // Viewport (dword_BA83C/BA838, 12 cells) approximated by a 12x12 camera window; the
    // animation is skipped outside it.
    const bool inside = (cur.x >= cam_tile_x_ && cur.x < cam_tile_x_ + 12 &&
                         cur.y >= cam_tile_y_ && cur.y < cam_tile_y_ + 12);
    if (battle_trace_) {
        if (esi > 0) {
            fprintf(stderr, "COMBAT: terrain unit=%d (%d,%d) attr=%02X bx=%d div=%d dmg=%d hp_raw %d->%d%s\n",
                    cur.id, cur.x, cur.y, (unsigned)(raw & 0xFF), bx, div, esi,
                    old_raw, battle_hp_raw(units_[(size_t)unit_index]),
                    inside ? " (sub_46359)" : " (outside viewport, sub_46359 skipped)");
        } else if (esi < 0) {
            fprintf(stderr, "COMBAT: terrain unit=%d (%d,%d) attr=%02X bx=%d div=%d heal=%d hp_raw %d->%d%s\n",
                    cur.id, cur.x, cur.y, (unsigned)(raw & 0xFF), bx, div, -esi,
                    old_raw, battle_hp_raw(units_[(size_t)unit_index]),
                    inside ? " (sub_462A7)" : " (outside viewport, sub_462A7 skipped)");
        }
    }
    // loc_1743F/loc_17467: the viewport-gated presentation runs after the HP trigger and
    // before the death check (damage), or after the HP update (healing, which tops up to max).
    // `test esi,esi; jle loc_17467` sends esi == 0 through sub_462A7 too, and only the damage
    // path reaches the death check.
    if (inside) {
        if (esi > 0) {
            battle_terrain_damage_46359(unit_index, esi);          // sub_46359
            if (should_exit_ || !units_[(size_t)unit_index].active) return 0;
        } else {
            battle_heal_462a7(unit_index, -esi);                   // sub_462A7 (esi == 0 included)
            if (should_exit_) return 0;
        }
    }
    if (esi > 0 && battle_hp_raw(units_[(size_t)unit_index]) <= 0) {
        play_unit_death(unit_index, -1);                           // sub_1DB1D(eax=0)
        return 0;
    }
    return 1;
}

// ---- Tile events (sub_187B1/sub_18B2E, 12-byte F037E records) ----
// Each record from sce_raw_ n12: f0=x, f1=y, f2=item (F0382), f3-4=exp (F0383, word LE),
// f5-8=money (F0385, dword LE), f9=type (F0388+1, 0..3), f10-11=FE04F index (word LE).
// After sub_18539 (clear 10 slots) the sub_4ED18 tail reads n12 records into F037E+2 and sets
// F0382=0xFF when FE04F == 1. The port keeps them in battle_tile_events_ plus
// battle_search_slots_ (the F0382 mirror) and battle_fe04f_.
// sub_4E4DD: reads the whole BLACKBOX.DAT state block.
//   @0x190 FDF87 (0xC8), @0x49D4 FE04F (0x1F4), @0x4BC8 word_FDF85,
//   @0x4158 100 variable records {u32 gold, u16 count, u8 items[count]} -> dword_FE36F[100].
//   byte_FE4FF (new items) is BSS in the original, so it is not read here.
//   A missing or short file leaves the remainder zeroed (the BSS initial state).
void CombatII::battle_load_fe04f() {
    for (size_t i = 0; i < sizeof(battle_fe04f_); ++i) battle_fe04f_[i] = 0;
    for (size_t i = 0; i < sizeof(battle_stash_); ++i) battle_stash_[i] = 0;   // byte_FE4FF is BSS (zero at process start)
    for (size_t i = 0; i < sizeof(battle_fdf87_); ++i) battle_fdf87_[i] = 0;
    for (uint32_t& m : battle_stash_money_) m = 0;
    std::string path = game_path("BLACKBOX.DAT");
    if (!file_exists(path.c_str())) path = game_path("blackbox.dat");
    if (!file_exists(path.c_str())) {
        std::string alt = file_find_case_insensitive(std::string(GAME_DATA_DIR) + "/", "BLACKBOX.DAT");
        if (!alt.empty() && file_exists(alt.c_str())) path = alt;
    }
    if (!file_exists(path.c_str())) {
        if (battle_trace_) fprintf(stderr, "COMBAT: BLACKBOX load: no BLACKBOX.DAT, all zero\n");
        return;
    }
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: BLACKBOX load: open failed (%s)\n", path.c_str());
        return;
    }
    size_t got = 0;
    if (fseek(fp, 0x190, SEEK_SET) == 0)
        fread(battle_fdf87_, 1, sizeof(battle_fdf87_), fp);           // sub_4E4DD @0x190 0xC8
    if (fseek(fp, 0x49D4, SEEK_SET) == 0)
        got = fread(battle_fe04f_, 1, sizeof(battle_fe04f_), fp);     // @0x49D4 0x1F4
    // @0x4158: 100 entries of {u32 money, u16 count, u8 item[count]}
    if (fseek(fp, 0x4158, SEEK_SET) == 0) {
        for (int i = 0; i < 100; ++i) {
            uint8_t hdr[6];
            if (fread(hdr, 1, 6, fp) != 6) break;
            battle_stash_money_[(size_t)i] =
                (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
            const uint16_t cnt = (uint16_t)(hdr[4] | (hdr[5] << 8));
            if (cnt > 0 && fseek(fp, cnt, SEEK_CUR) != 0) break;
        }
    }
    fclose(fp);
    if (battle_trace_)
        fprintf(stderr, "COMBAT: BLACKBOX load: FE04F %zu/500 bytes, FDF87 0xC8, money[%u]=%u (%s)\n",
                got, (unsigned)fdf85_word_,
                (unsigned)battle_stash_money_[fdf85_word_ < 100 ? fdf85_word_ : 0], path.c_str());
}

void CombatII::battle_tile_load_events() {
    battle_tile_events_.clear();
    for (int i = 0; i < 10; ++i) battle_search_slots_[i] = 0; // sub_18539
    // battle_search_cursor_ (F040E) is only cleared in battle_reset; the original's sub_4ED18
    // leaves it alone too.
    if (sce_raw_.size() < 0x19C) return;
    auto rd16 = [&](size_t p) -> uint16_t {
        if (p + 2 > sce_raw_.size()) return 0;
        return (uint16_t)(sce_raw_[p] | (sce_raw_[p + 1] << 8));
    };
    const uint16_t w = rd16(0x196), h = rd16(0x198);
    if (!w || !h) return;
    size_t pos = 0x19A + (size_t)w * h * 2;
    if (pos + 2 > sce_raw_.size()) return;
    for (int g = 0; g < 4; ++g) {
        if (pos + 2 > sce_raw_.size()) return;
        const uint32_t cnt = rd16(pos);
        pos += 2;
        for (uint32_t i = 0; i < cnt; ++i) {
            const size_t span = sce_unit_record_span(sce_raw_.data() + pos, sce_raw_.size() - pos);
            if (span == 0) return;
            pos += span;
        }
    }
    if (pos + 2 > sce_raw_.size()) return;
    const uint32_t n12 = rd16(pos);
    pos += 2;
    if (pos + (size_t)n12 * 12 > sce_raw_.size()) return;
    for (uint32_t i = 0; i < n12 && i < 10; ++i) {
        const uint8_t* r = sce_raw_.data() + pos + (size_t)i * 12;
        BattleTileEvent e;
        e.x = r[0]; e.y = r[1]; e.item = r[2];
        e.exp = (uint16_t)((uint16_t)r[3] | ((uint16_t)r[4] << 8));
        e.money = (uint32_t)r[5] | ((uint32_t)r[6] << 8) | ((uint32_t)r[7] << 16) | ((uint32_t)r[8] << 24);
        e.type = r[9];
        e.fe_index = (uint16_t)((uint16_t)r[10] | ((uint16_t)r[11] << 8));
        e.state = e.item; // byte_F0382 initial value (0=empty, 0xFF=consumed, 0xFE=hidden)
        // sub_4ED18 tail: FE04F[fe] == 1 marks the event consumed (F0382 = 0xFF).
        if (e.fe_index < sizeof(battle_fe04f_) && battle_fe04f_[e.fe_index] == 1)
            e.state = 0xFF;
        battle_tile_events_.push_back(e);
    }
    for (size_t i = 0; i < battle_tile_events_.size() && i < 10; ++i)
        battle_search_slots_[i] = battle_tile_events_[i].state;
    if (battle_trace_)
        for (size_t i = 0; i < battle_tile_events_.size(); ++i) {
            const auto& e = battle_tile_events_[i];
            fprintf(stderr, "COMBAT: tile event[%zu] (%u,%u) item=%u exp=%u money=%u type=%u fe=%u state=%02X\n",
                    i, (unsigned)e.x, (unsigned)e.y, (unsigned)e.item,
                    (unsigned)e.exp, (unsigned)e.money, (unsigned)e.type,
                    (unsigned)e.fe_index, (unsigned)e.state);
        }
}

// sub_187B1: post-move tile-event check. Returns the event index when either the unit's tile
// or the tile one step ahead matches an event tile.
// Gates: skip when F0382 is 0 or 0xFF; for type 2/3 also skip when unk_73B57[class*9+0] == 0
// (only classes 11/12 are 1; 76/9 are 0). Facing deltas are 0=(0,+1) south, 1=(-1,0) west,
// 2=(0,-1) north, 3=(+1,0) east (the off_187A1 inc/dec steps).
// Scans all 10 slots and returns -1 when none match. The chapter 1-7 start areas near (12,53)
// have (5,6)/(59,51), so the trigger does not fire there.
int CombatII::battle_tile_187b1(int unit_index) const {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const auto& u = units_[(size_t)unit_index];
    if (!u.active) return -1;
    const int ux = u.x, uy = u.y;
    const int facing = u.facing & 3;
    int dx = 0, dy = 0;
    if (facing == 0) { dx = 0; dy = 1; }
    else if (facing == 1) { dx = -1; dy = 0; }
    else if (facing == 2) { dx = 0; dy = -1; }
    else { dx = 1; dy = 0; }
    for (int idx = 0; idx < 10; ++idx) {
        uint8_t state = 0, type = 0, ex = 0, ey = 0;
        if ((size_t)idx < battle_tile_events_.size()) {
            const auto& e = battle_tile_events_[(size_t)idx];
            state = e.state; type = e.type; ex = e.x; ey = e.y;
        } else {
            state = 0; // empty: outside the range sub_18539 clears
        }
        if (state == 0 || state == 0xFF) continue; // jz/loc_18872 (0xFE still fires)
        if (type == 2 || type == 3) {
            // Lea ebx,[ebx+ebx*8]; cmp byte ptr unk_73B57[ebx],0; jz skip
            if (battle_class_73b57((int)u.combat_class, 0) == 0) continue;
        }
        // Ecx=0: (x,y); ecx=1: (x+dx,y+dy) - the off_187A1 facing step.
        if ((ux == (int)ex && uy == (int)ey) ||
            (ux + dx == (int)ex && uy + dy == (int)ey))
            return idx;
    }
    return -1;
}

// sub_4ECE4(item): increments the count of stash record word_FDF85 and stores (item-1) in that
// slot: inc byte_FE4FF[idx*30]; byte_FE4FF[idx*30 + count] = item-1. Both the count and the
// index are bytes and there is no range check (ASM 84916-84933), so the 30th item overwrites the
// next record's count byte, and count wraps from 0FFh to 0. The port models the flat 100-record
// block (3000 bytes, written to BLACKBOX.DAT at file offset 0x4158) and keeps writes inside it:
// a write past its end only corrupts memory that sub_4E622 never saves.
void CombatII::battle_stash_add(int item) {
    const size_t rec = (size_t)fdf85_word_ * 30u;
    const size_t block = sizeof(battle_stash_);               // 100 records * 30 bytes
    if (rec >= block) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: stash add item=%d: word_FDF85=%u outside the 100-record stash block - not modelled\n", item, (unsigned)fdf85_word_);
        return;
    }
    uint8_t& cnt = battle_stash_[rec];
    ++cnt;                                                    // inc byte ptr: wraps at 100h
    const size_t off = rec + (size_t)cnt;
    if (off >= block) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: stash add item=%d: record %u count=%u writes past the 100-record stash block - not modelled\n", item, (unsigned)fdf85_word_, (unsigned)cnt);
        return;
    }
    battle_stash_[off] = (uint8_t)(item - 1);
    if (battle_trace_) {
        if (cnt >= 30)
            fprintf(stderr, "COMBAT: stash add item=%d -> record %u count=%u item[%u] runs into record +%u (sub_4ECE4 overrun)\n",
                    item, (unsigned)fdf85_word_, (unsigned)cnt, (unsigned)cnt, (unsigned)(cnt / 30u));
        else
            fprintf(stderr, "COMBAT: stash add item=%d -> record %u count=%u (sub_4ECE4)\n", item, (unsigned)fdf85_word_, (unsigned)cnt);
    }
}

// sub_4E622: writes the whole BLACKBOX.DAT block.
//   @1 word_FDF82 (day), @3 byte_FDF84 (phase), @0x190 unk_FDF87 (0xC8),
//   @0x49D4 unk_FE04F (0x1F4), @0x4158 100 records {u32 dword_FE36F, u16 count, u8 items[count]}.
//   When `sub_19D47() % 900 != 0` the phase advances one step, is folded in half (odd rounded up)
//   and stored; above 7 the day advances and the phase wraps to 0 (the next sub_4E4DD doubles
//   it again). The stash appends the byte_FE4FF new items after the existing file items.
void CombatII::battle_blackbox_save(int open_mode) {
    (void)open_mode;                                          // sub_4E4C4(ax): file open mode
    std::string path = game_path("BLACKBOX.DAT");
    if (!file_exists(path.c_str())) path = game_path("blackbox.dat");
    if (!file_exists(path.c_str())) {
        std::string alt = file_find_case_insensitive(std::string(GAME_DATA_DIR) + "/", "BLACKBOX.DAT");
        if (!alt.empty() && file_exists(alt.c_str())) path = alt;
    }
    FILE* fp = file_exists(path.c_str()) ? fopen(path.c_str(), "r+b") : fopen(path.c_str(), "w+b");
    if (!fp) { fprintf(stderr, "COMBAT: warning: BLACKBOX save: cannot open file (%s)\n", path.c_str()); return; }

    // ---- Phase/day (sub_4E622 +0x0D..+0x75) ----
    if (battle_time_ % 900u != 0)
        tod_phase_ = (uint8_t)((tod_phase_ + 1) & 15);
    uint8_t stored_phase = (tod_phase_ & 1) ? (uint8_t)(tod_phase_ / 2 + 1)
                                            : (uint8_t)(tod_phase_ / 2);
    if (stored_phase > 7) {
        tod_day_ = (uint16_t)(tod_day_ + 1);
        stored_phase = 0;
    }
    tod_phase_ = stored_phase;                                 // the original also keeps the folded value in FDF84
    const uint8_t day_b[2] = { (uint8_t)(tod_day_ & 0xFF), (uint8_t)(tod_day_ >> 8) };
    bool ok = true;
    if (fseek(fp, 1, SEEK_SET) != 0 || fwrite(day_b, 1, 2, fp) != 2) ok = false;   // word_FDF82 @1
    if (ok && (fseek(fp, 3, SEEK_SET) != 0 || fwrite(&tod_phase_, 1, 1, fp) != 1)) ok = false; // byte_FDF84 @3
    if (ok && (fseek(fp, 0x190, SEEK_SET) != 0 ||
               fwrite(battle_fdf87_, 1, sizeof(battle_fdf87_), fp) != sizeof(battle_fdf87_))) ok = false;
    if (ok && (fseek(fp, 0x49D4, SEEK_SET) != 0 ||
               fwrite(battle_fe04f_, 1, sizeof(battle_fe04f_), fp) != sizeof(battle_fe04f_))) ok = false;

    // ---- Read the existing 0x4158 records ----
    constexpr long kStashBase = 0x4158;
    std::vector<uint8_t> old;
    if (fseek(fp, 0, SEEK_END) == 0) {
        const long sz = ftell(fp);
        if (sz > kStashBase && fseek(fp, kStashBase, SEEK_SET) == 0) {
            old.resize((size_t)(sz - kStashBase));
            if (fread(old.data(), 1, old.size(), fp) != old.size()) old.clear();
        }
    }
    size_t pos = 0;
    bool parsed = true;
    for (int i = 0; i < 100; ++i) {
        if (pos + 6 > old.size()) { parsed = false; break; }
        const uint16_t cnt = (uint16_t)(old[pos + 4] | (old[pos + 5] << 8));
        if (pos + 6u + cnt > old.size()) { parsed = false; break; }
        pos += 6u + cnt;
    }
    if (!parsed) {
        // If the existing records are corrupt, keep no items and write only gold and new items.
        old.clear();
        pos = 0;
    }
    if (ok && fseek(fp, kStashBase, SEEK_SET) == 0) {
        size_t op = 0;
        for (int i = 0; i < 100 && ok; ++i) {
            uint16_t old_cnt = 0;
            const uint8_t* old_items = nullptr;
            if (op + 6 <= old.size()) {
                old_cnt = (uint16_t)(old[op + 4] | (old[op + 5] << 8));
                if (op + 6u + old_cnt <= old.size()) old_items = old.data() + op + 6;
                else old_cnt = 0;
            }
            const uint8_t add = battle_stash_[(size_t)i * 30u];
            const uint16_t new_cnt = (uint16_t)(old_cnt + add);
            const uint32_t money = battle_stash_money_[(size_t)i];
            uint8_t hdr[6] = {
                (uint8_t)(money & 0xFF), (uint8_t)((money >> 8) & 0xFF),
                (uint8_t)((money >> 16) & 0xFF), (uint8_t)((money >> 24) & 0xFF),
                (uint8_t)(new_cnt & 0xFF), (uint8_t)(new_cnt >> 8)
            };
            if (fwrite(hdr, 1, 6, fp) != 6) { ok = false; break; }
            if (old_cnt && fwrite(old_items, 1, old_cnt, fp) != old_cnt) { ok = false; break; }
            if (add) {
                // sub_4E622 (ASM 84479-84498) writes `add` bytes from byte_FE4FF + i*30 + 1, not
                // just the 29 slots of the record: an overrun count reads into the following
                // records of the flat 100-record block. Clip only at the end of the array.
                const size_t src_off = (size_t)i * 30u + 1u;
                const uint8_t* src = battle_stash_ + src_off;
                const size_t n = std::min<size_t>(add, sizeof(battle_stash_) - src_off);
                if (fwrite(src, 1, n, fp) != n) { ok = false; break; }
            }
            if (old_items && op + 6u + old_cnt <= old.size()) op += 6u + old_cnt;
        }
        if (ok && op < old.size())                             // preserve the tail after 100 records
            fwrite(old.data() + op, 1, old.size() - op, fp);
    } else {
        ok = false;
    }
    if (ok)
        fprintf(stderr, "COMBAT: BLACKBOX save: day=%u phase=%u fdf87=%zu fe04f=%zu stash=%zu (sub_4E622)\n",
                tod_day_, (unsigned)tod_phase_, sizeof(battle_fdf87_), sizeof(battle_fe04f_), old.size());
    else
        fprintf(stderr, "COMBAT: warning: BLACKBOX save: write failed (%s)\n", path.c_str());
    fclose(fp);
}

// sub_4ECD7: close the BLACKBOX handle. The port closes the file per call, so this is a no-op.
void CombatII::battle_blackbox_close() {}

// ==== sub_4F4EF / sub_4FD25: genesis.qsv quick save/load ====
// The original dumps everything from FDF68 (scenario name) onward: global tables, the unit
// list and the script state. The port stores the battle state needed to resume (0x88 unit
// records, queues, camera, clock, tile events, BLACKBOX memory blocks) in the same file.
namespace {
// The 0x88 record pack/unpack helpers are defined further down (blackbox write).
void battle_pack_unit_record(const CombatUnitPlacement& u, uint8_t rec[0x88], bool include_owner = false);
CombatUnitPlacement battle_unpack_unit_record(const uint8_t* rec);
std::string battle_qsv_path() {
    std::string p = std::string(GAME_DATA_DIR) + "/genesis.qsv";
    if (!file_exists(p.c_str()))
        p = file_find_case_insensitive(std::string(GAME_DATA_DIR) + "/", "genesis.qsv");
    return p;
}
bool qsv_write_u32(FILE* f, uint32_t v) { return fwrite(&v, sizeof(v), 1, f) == 1; }
bool qsv_write_i32(FILE* f, int32_t v) { return qsv_write_u32(f, (uint32_t)v); }
bool qsv_read_u32(FILE* f, uint32_t& v) { return fread(&v, sizeof(v), 1, f) == 1; }
bool qsv_read_i32(FILE* f, int32_t& v) { return qsv_read_u32(f, (uint32_t&)v); }
} // namespace

bool CombatII::battle_quick_save_4f4ef() {
    // Remove any existing file with different case and create a new one.
    std::string path = battle_qsv_path();
    if (path.empty()) path = std::string(GAME_DATA_DIR) + "/genesis.qsv";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "COMBAT: warning: quick save open failed (%s)\n", path.c_str());
        return false;
    }
    char magic[8] = {'G','2','Q','S','V','2',0,0};
    bool ok = fwrite(magic, 1, sizeof(magic), f) == sizeof(magic);
    // V4 appends the two morale words (dword_F0BA0 / +2): sub_4F4EF writes them right after
    // F0420/422/424 and sub_4F85C reads them back. V5 appends the eight 100-byte trigger fire
    // flag arrays in the exact sub_4F4EF order (they live in genesis.qsv, not BLACKBOX.DAT).
    // V6 appends byte_BA84D (weather_), byte_FF0B7 (battle_bgm_id_), byte_FF0B8 (battle_sfx_id_).
    // V7 widens scenario_flags_ from 256 bytes to 65536 bytes (R3-048).
    // V8 stores the [+77h] linked (pre-transform) record inside the unit loop and the three
    // word_FD8BC bytes after the media block (sub_4F4EF 85688-85712, 85871-85877). V9 stores
    // each unit's scheduler group: sub_4F85C restores the original's six army lists in order and
    // uses that list index for its recolor branch (cmp bx,4), while the port's unit vector is flat.
    ok = ok && qsv_write_u32(f, 9);
    const std::string& scen = current_scenario_name_;
    ok = ok && qsv_write_u32(f, (uint32_t)scen.size());
    if (ok && !scen.empty()) ok = fwrite(scen.data(), 1, scen.size(), f) == scen.size();
    ok = ok && qsv_write_u32(f, map_w_) && qsv_write_u32(f, map_h_);
    ok = ok && qsv_write_u32(f, battle_time_);
    ok = ok && qsv_write_u32(f, tod_day_) && qsv_write_u32(f, tod_phase_);
    ok = ok && qsv_write_i32(f, cam_tile_x_) && qsv_write_i32(f, cam_fine_x_);
    ok = ok && qsv_write_i32(f, cam_tile_y_) && qsv_write_i32(f, cam_fine_y_);
    ok = ok && qsv_write_u32(f, battle_state_) && qsv_write_i32(f, battle_player_unit_);
    ok = ok && qsv_write_i32(f, battle_ai_gauge_baseline_);
    ok = ok && qsv_write_u32(f, battle_ai_var4_);
    ok = ok && qsv_write_u32(f, battle_move_var18_);
    ok = ok && qsv_write_u32(f, battle_used_bits_);
    ok = ok && qsv_write_u32(f, battle_var24_action_end_ ? 1 : 0);
    ok = ok && qsv_write_u32(f, battle_free_wait_ ? 1 : 0);
    ok = ok && qsv_write_u32(f, battle_hostility_inverted_ ? 1 : 0);
    ok = ok && qsv_write_u32(f, battle_simple_ring_ ? 1 : 0);
    ok = ok && qsv_write_u32(f, fdf85_word_);
    // V3 stores every slot, including inactive ones, so queue/target/player indices stay valid
    // (v2 stored only active units and therefore compressed the indices).
    ok = ok && qsv_write_u32(f, (uint32_t)units_.size());
    for (const auto& u : units_) {
        if (!ok) break;
        uint8_t rec[0x88] = {};
        battle_pack_unit_record(u, rec, true);
        ok = fwrite(rec, 1, sizeof(rec), f) == sizeof(rec);
        // sub_4F4EF loc_4F592: `mov edx,[ecx+77h]; test edx,edx; jz loc_4F5B7` -> the linked
        // record is written right after the unit record. The original uses the pointer value
        // itself as the existence flag; the port writes an explicit flag first.
        const bool has_link = u.stored_77 != nullptr;
        ok = ok && qsv_write_u32(f, has_link ? 1u : 0u);
        if (ok && has_link) {
            uint8_t link[0x88] = {};
            battle_pack_unit_record(*u.stored_77, link, true);
            ok = fwrite(link, 1, sizeof(link), f) == sizeof(link);
        }
        ok = ok && qsv_write_u32(f, u.list_seq);
        ok = ok && qsv_write_u32(f, u.active ? 1u : 0u);
        ok = ok && qsv_write_u32(f, (uint32_t)u.group);          // V9: per-group loop index
    }
    auto write_list = [&](const std::vector<int>& v) {
        ok = ok && qsv_write_u32(f, (uint32_t)v.size());
        for (int x : v) ok = ok && qsv_write_i32(f, x);
    };
    write_list(battle_ready_queue_);
    write_list(battle_target_list_);
    for (uint8_t b : battle_search_slots_) ok = ok && qsv_write_u32(f, b);
    ok = ok && qsv_write_u32(f, (uint32_t)battle_tile_events_.size());
    for (const auto& e : battle_tile_events_) {
        ok = ok && qsv_write_u32(f, e.x) && qsv_write_u32(f, e.y) && qsv_write_u32(f, e.item);
        ok = ok && qsv_write_u32(f, e.exp) && qsv_write_u32(f, e.money);
        ok = ok && qsv_write_u32(f, e.type) && qsv_write_u32(f, e.fe_index) && qsv_write_u32(f, e.state);
    }
    if (ok) ok = fwrite(scenario_flags_, 1, sizeof(scenario_flags_), f) == sizeof(scenario_flags_);
    if (ok) ok = fwrite(battle_fe04f_, 1, sizeof(battle_fe04f_), f) == sizeof(battle_fe04f_);
    if (ok) ok = fwrite(battle_fdf87_, 1, sizeof(battle_fdf87_), f) == sizeof(battle_fdf87_);
    if (ok) ok = fwrite(battle_stash_, 1, sizeof(battle_stash_), f) == sizeof(battle_stash_);
    if (ok) ok = fwrite(battle_stash_money_, 1, sizeof(battle_stash_money_), f) == sizeof(battle_stash_money_);
    // V3 appends the battle script/turn/option state after the blocks (v2 files have no tail).
    ok = ok && qsv_write_i32(f, script_seq_);
    ok = ok && qsv_write_i32(f, battle_turn_start_tp_);
    ok = ok && qsv_write_u32(f, battle_scan_group_);
    ok = ok && qsv_write_i32(f, battle_scan_unit_);
    ok = ok && qsv_write_u32(f, battle_scan_active_);
    ok = ok && qsv_write_u32(f, battle_ai_acted_);
    ok = ok && qsv_write_u32(f, battle_search_cursor_);
    ok = ok && qsv_write_u32(f, (uint32_t)hud_time_divisor_);
    ok = ok && qsv_write_u32(f, battle_music_on_ ? 1u : 0u);
    ok = ok && qsv_write_u32(f, battle_sfx_on_ ? 1u : 0u);
    ok = ok && qsv_write_i32(f, battle_scroll_speed_);
    ok = ok && qsv_write_u32(f, battle_overlay_mode_);
    ok = ok && qsv_write_u32(f, (uint32_t)(battle_scan_next_key_ & 0xFFFFFFFFu));
    ok = ok && qsv_write_u32(f, (uint32_t)(battle_scan_next_key_ >> 32));
    ok = ok && qsv_write_u32(f, battle_instant_camera_ ? 1u : 0u);
    ok = ok && qsv_write_u32(f, (uint32_t)(uint16_t)morale_lo_);   // dword_F0BA0
    ok = ok && qsv_write_u32(f, (uint32_t)(uint16_t)morale_hi_);   // dword_F0BA0+2
    // sub_4F4EF: 64h bytes each for unk_11044C, unk_1102BC, unk_110384, unk_110514,
    // unk_110320, unk_1103E8, unk_110254 and byte_1104B0. The hp/region arrays in the
    // original are 100 bytes wide, so only that prefix is serialized.
    if (ok) ok = fwrite(script_fired_, 1, 100, f) == 100;        // unk_11044C
    if (ok) ok = fwrite(area_trigger_fired_, 1, 100, f) == 100;  // unk_1102BC
    if (ok) ok = fwrite(contact_trigger_fired_[0], 1, 100, f) == 100; // unk_110384
    if (ok) ok = fwrite(hp_trigger_fired_[0], 1, 100, f) == 100;     // unk_110514
    if (ok) ok = fwrite(hp_trigger_fired_[1], 1, 100, f) == 100;     // unk_110320
    if (ok) ok = fwrite(contact_trigger_fired_[1], 1, 100, f) == 100; // unk_1103E8
    if (ok) ok = fwrite(region_trigger_fired_, 1, 100, f) == 100;    // unk_110254
    {
        uint8_t morale_flags[100] = {};                           // byte_1104B0
        morale_flags[0] = morale_trigger_fired_;
        if (ok) ok = fwrite(morale_flags, 1, sizeof(morale_flags), f) == sizeof(morale_flags);
    }
    {
        const uint8_t media[3] = {
            weather_,
            (uint8_t)(int8_t)battle_bgm_id_,
            (uint8_t)(int8_t)battle_sfx_id_,
        };
        if (ok) ok = fwrite(media, 1, sizeof(media), f) == sizeof(media);
    }
    {
        // sub_4F4EF (ASM 85871-85877): `mov ebx,3; mov edx,offset word_FD8BC; call write_`.
        // The three bytes are word_FD8BC (2 bytes) plus the low byte of word_FD8BE; word_FD8C0
        // is not written, so sub_4F85C leaves it at its current value.
        const uint8_t one_shot[3] = {
            (uint8_t)(battle_fd8bc_ & 0xFF), (uint8_t)(battle_fd8bc_ >> 8),
            (uint8_t)(battle_fd8be_ & 0xFF),
        };
        if (ok) ok = fwrite(one_shot, 1, sizeof(one_shot), f) == sizeof(one_shot);
    }
    fclose(f);
    if (!ok) {
        fprintf(stderr, "COMBAT: warning: quick save write failed (%s)\n", path.c_str());
        return false;
    }
    fprintf(stderr, "COMBAT: quick save complete %s units=%zu scen=%s (sub_4F4EF)\n",
            path.c_str(), units_.size(), scen.c_str());
    return true;
}

// sub_4FCD9 (main_+DB): open genesis.qsv read-only, read 16 bytes and strcmp them against
// unk_FDF68 (the current scenario name). Equal -> leave the file alone; missing/different ->
// sub_4F4EF rewrites it. The port's qsv starts with "G2QSV2" + version + name length + name, so
// the comparison reads that header instead of a fixed 16-byte field.
bool CombatII::battle_verify_qsv_4fcd9() {
    std::string path = battle_qsv_path();
    if (path.empty()) path = std::string(GAME_DATA_DIR) + "/genesis.qsv";
    bool match = false;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char magic[8] = {};
        uint32_t version = 0, len = 0;
        if (fread(magic, 1, sizeof(magic), f) == sizeof(magic) &&
            memcmp(magic, "G2QSV2", 6) == 0 &&
            qsv_read_u32(f, version) &&
            qsv_read_u32(f, len) && len < 256) {
            std::string name(len, '\0');
            if (len == 0 || fread(&name[0], 1, len, f) == len)
                match = (name == current_scenario_name_);           // strcmp_(unk_FDF68, buffer)
        }
        fclose(f);
    }
    if (match) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: sub_4FCD9 genesis.qsv matches '%s', keep\n",
                    current_scenario_name_.c_str());
        return true;
    }
    fprintf(stderr, "COMBAT: sub_4FCD9 genesis.qsv %s -> sub_4F4EF (%s)\n",
            file_exists(path.c_str()) ? "differs" : "missing", path.c_str());
    battle_quick_save_4f4ef();                                   // sub_4F4EF
    return false;
}

bool CombatII::battle_quick_load_4fd25() {
    // sub_4FD25: sub_5AF1B -> sub_5CD0D(0) -> sub_44C05 ... sub_44C05 clears the screen to index 0
    // and draws the banner, so the frame that was on screen when quick load was chosen is not
    // kept underneath it. Stopping channel 0 first ensures any looping ambient sample stops even
    // if the loaded save has battle_sfx_id_ <= 0 (when sub_4F3BD skips sub_5CD0D).
    // The original has no failure path, so this port-only one restarts the track that was
    // interrupted; the successful path restarts it through sub_4F369 at the end below.
    const bool resume_bgm = battle_bgm_active_;
    const int resume_track = battle_bgm_current_track_;
    Cdda::stop();                     // sub_5AF1B: unconditional CD stop before the restore
    battle_bgm_active_ = false;
    Audio::stop_channel0();
    battle_g2msg_scenario_banner();
    std::string path = battle_qsv_path();
    // Port-only failure path (the original has no missing/corrupt-qsv handling): redraw a real
    // battle frame so the banner does not stay on screen until the next frame. The system menu
    // closes on cx == 2 regardless, so the caller returns to the live battle.
    auto fail = [&](const std::string& why) {
        fprintf(stderr, "COMBAT: warning: %s\n", why.c_str());
        if (resume_bgm) battle_bgm_active_ = Cdda::play_track(resume_track, true);
        if (map_w_ > 0 && map_h_ > 0) render_battle_frame();
        else video_.clear();
        video_.present();
        return false;
    };
    FILE* f = path.empty() ? nullptr : fopen(path.c_str(), "rb");
    if (!f)
        return fail("quick load file missing (" + path + ")");
    // Read the header into locals first: reloading the scenario makes load_scenario() reset map
    // size, camera, clock and unit state, so the values must be applied after that load.
    struct QsvHeader {
        uint32_t version = 0;
        std::string scen;
        uint32_t map_w = 0, map_h = 0, time = 0;
        uint16_t day = 0;
        uint8_t phase = 0;
        int32_t cam_tx = 0, cam_fx = 0, cam_ty = 0, cam_fy = 0;
        uint8_t state = 0;
        int32_t player_unit = -1;
        int16_t ai_gauge = 0;
        int ai_var4 = 10, move_var18 = 10;
        uint16_t used_bits = 0;
        bool var24 = false, free_wait = false, hostility = false, simple_ring = false;
        uint16_t fdf85 = 0;
    } h;
    char magic[8] = {};
    bool ok = fread(magic, 1, sizeof(magic), f) == sizeof(magic) &&
              memcmp(magic, "G2QSV2", 6) == 0;
    uint32_t scen_len = 0, uw = 0;
    int32_t i32 = 0;
    ok = ok && qsv_read_u32(f, h.version) &&
         (h.version >= 2 && h.version <= 9) &&
         qsv_read_u32(f, scen_len) && scen_len < 256;
    if (ok && scen_len) {
        h.scen.resize(scen_len);
        ok = fread(h.scen.data(), 1, scen_len, f) == scen_len;
    }
    ok = ok && qsv_read_u32(f, h.map_w) && qsv_read_u32(f, h.map_h);
    ok = ok && qsv_read_u32(f, h.time);
    ok = ok && qsv_read_u32(f, uw); h.day = (uint16_t)uw;
    ok = ok && qsv_read_u32(f, uw); h.phase = (uint8_t)uw;
    ok = ok && qsv_read_i32(f, h.cam_tx) && qsv_read_i32(f, h.cam_fx);
    ok = ok && qsv_read_i32(f, h.cam_ty) && qsv_read_i32(f, h.cam_fy);
    ok = ok && qsv_read_u32(f, uw); h.state = (uint8_t)uw;
    ok = ok && qsv_read_i32(f, h.player_unit);
    ok = ok && qsv_read_i32(f, i32); h.ai_gauge = (int16_t)i32;
    ok = ok && qsv_read_u32(f, uw); h.ai_var4 = (int)uw;
    ok = ok && qsv_read_u32(f, uw); h.move_var18 = (int)uw;
    ok = ok && qsv_read_u32(f, uw); h.used_bits = (uint16_t)uw;
    ok = ok && qsv_read_u32(f, uw); h.var24 = uw != 0;
    ok = ok && qsv_read_u32(f, uw); h.free_wait = uw != 0;
    ok = ok && qsv_read_u32(f, uw); h.hostility = uw != 0;
    ok = ok && qsv_read_u32(f, uw); h.simple_ring = uw != 0;
    ok = ok && qsv_read_u32(f, uw); h.fdf85 = (uint16_t)uw;
    if (!ok) { fclose(f); return fail("quick load header corrupt (" + path + ")"); }

    // A different scenario reloads map and script; the same scenario keeps the current map.
    const bool same_scen = h.scen.empty() || h.scen == current_scenario_name_;
    if (!same_scen) {
        fclose(f);
        // sub_4FD25 already drew sub_44C05; the original's sub_4F85C restores the save data
        // directly and never runs sub_4ED18's start banner a second time.
        // This reload is port-only (sub_4F85C never reloads a map), so the previous map's DAC
        // slots must not carry over into the freshly loaded one. load_battle_map appends (as
        // sub_105AD does), so remember the old prefix and drop it only after a successful load.
        const size_t old_cycle_slots = pal_cycle_slots_.size();
        const size_t old_scroll_slots = pal_scroll_slots_.size();
        suppress_start_banner_ = true;
        const bool scen_ok = load_scenario(h.scen);
        suppress_start_banner_ = false;
        if (!scen_ok)
            return fail("quick load scenario load failed (" + h.scen + ")");
        pal_cycle_slots_.erase(pal_cycle_slots_.begin(),
                               pal_cycle_slots_.begin() + (std::ptrdiff_t)old_cycle_slots);
        pal_scroll_slots_.erase(pal_scroll_slots_.begin(),
                                pal_scroll_slots_.begin() + (std::ptrdiff_t)old_scroll_slots);
        f = fopen(path.c_str(), "rb");
        if (!f)
            return fail("quick load file missing (" + path + ")");
        // Skip the header again (load_scenario replaced units_/map). The skipped length must
        // match the writer exactly: scenario name + w/h (2) + the 18 u32 fields below.
        char m2[8] = {};
        auto skip_u32 = [&](uint32_t& v) { return qsv_read_u32(f, v); };
        if (fread(m2, 1, 8, f) != 8 || memcmp(m2, "G2QSV2", 6) != 0 ||
            !skip_u32(uw) || (uw < 2 || uw > 9) ||
            !skip_u32(uw) || uw >= 256) {
            fclose(f); return fail("quick load header corrupt (" + path + ")");
        }
        if (uw && fseek(f, (long)uw, SEEK_CUR) != 0) { fclose(f); return fail("quick load header corrupt (" + path + ")"); }
        for (int i = 0; i < 20; ++i)
            if (!skip_u32(uw)) { fclose(f); return fail("quick load header corrupt (" + path + ")"); } // w/h + time..fdf85
    }

    uint32_t unit_count = 0;
    ok = qsv_read_u32(f, unit_count) && unit_count <= 512;
    std::vector<CombatUnitPlacement> loaded;
    loaded.reserve(unit_count);
    if (ok) {
        for (uint32_t i = 0; i < unit_count; ++i) {
            uint8_t rec[0x88]; uint32_t seq = 0, active = 1, has_link = 0, group = 2;
            uint8_t link_rec[0x88] = {};
            if (fread(rec, 1, sizeof(rec), f) != sizeof(rec)) { ok = false; break; }
            // V8: sub_4F4EF wrote the [+77h] linked record directly after the unit record.
            if (h.version >= 8 && (!qsv_read_u32(f, has_link) || has_link > 1)) { ok = false; break; }
            if (has_link && fread(link_rec, 1, sizeof(link_rec), f) != sizeof(link_rec)) { ok = false; break; }
            if (!qsv_read_u32(f, seq) || (h.version >= 3 && !qsv_read_u32(f, active))) { ok = false; break; }
            if (h.version >= 9 && !qsv_read_u32(f, group)) { ok = false; break; }
            CombatUnitPlacement u = battle_unpack_unit_record(rec);
            u.list_seq = seq;
            u.active = active != 0;
            u.group = (int)group;    // V9: restore the scheduler group (v8 and older: 2, unpack default)
            // sub_4F85C: when the loaded record has [+12h] != 0 (summon/revive) and its group
            // is below 4, the type tag is set to FFh, a fresh slot is assigned and the same
            // LUT page 2 recolor runs. Every other record takes the type's normal slot
            // (`[60h] = sub_1198D([61h])`).
            if (u.item_use_12 != 0 && u.group < 4) {
                const int qsv_slot = battle_image_slot_force_new();
                u.slot_hint = qsv_slot;
                battle_slot_recolor(qsv_slot);
            } else {
                u.slot_hint = battle_image_slot(u.sprite_type);
            }
            // sub_4F85C loc_4FA33 (ASM 86016-86036): `cmp dword ptr [ecx+77h],0` -> allocate a
            // record, read the second 0x88 into it, link it and set `[stored+60h] =
            // sub_11B77(unit)` (the pre-transform form's image slot via sub_1198D).
            if (ok && has_link) {
                u.stored_77 = std::make_shared<CombatUnitPlacement>(battle_unpack_unit_record(link_rec));
                // sub_4F85C reads the second 0x88 into the new node; sub_174CF then reads
                // [[77h]+11h], i.e. the linked record's class.
                u.linked_class = (int)link_rec[0x11];
                const int rider = battle_rider_image_type(u);
                u.stored_77->slot_hint = (rider >= 0) ? battle_image_slot(rider) : 0;
                u.stored_77->slot_owned = rider >= 0;
            }
            loaded.push_back(u);
        }
    }
    auto read_list = [&](std::vector<int>& v) {
        uint32_t n = 0;
        if (!ok || !qsv_read_u32(f, n) || n > 512) { ok = false; return; }
        v.clear(); v.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
            int32_t x = 0;
            if (!qsv_read_i32(f, x)) { ok = false; return; }
            v.push_back(x);
        }
    };
    std::vector<int> ready, targets;
    read_list(ready); read_list(targets);
    if (ok) for (uint8_t& b : battle_search_slots_) { if (!qsv_read_u32(f, uw)) { ok = false; break; } b = (uint8_t)uw; }
    uint32_t tile_count = 0;
    ok = ok && qsv_read_u32(f, tile_count) && tile_count <= 64;
    std::vector<BattleTileEvent> tiles;
    if (ok) {
        for (uint32_t i = 0; i < tile_count; ++i) {
            BattleTileEvent e; uint32_t v = 0;
            ok = ok && qsv_read_u32(f, v); e.x = (uint8_t)v;
            ok = ok && qsv_read_u32(f, v); e.y = (uint8_t)v;
            ok = ok && qsv_read_u32(f, v); e.item = (uint8_t)v;
            ok = ok && qsv_read_u32(f, v); e.exp = (uint16_t)v;
            ok = ok && qsv_read_u32(f, v); e.money = v;
            ok = ok && qsv_read_u32(f, v); e.type = (uint8_t)v;
            ok = ok && qsv_read_u32(f, v); e.fe_index = (uint16_t)v;
            ok = ok && qsv_read_u32(f, v); e.state = (uint8_t)v;
            if (ok) tiles.push_back(e);
        }
    }
    if (ok) {
        // V2..V6 stored the original 256-byte flag block; V7 stores the full 64 KiB index space.
        const size_t flag_bytes = (h.version >= 7) ? sizeof(scenario_flags_) : 256u;
        ok = fread(scenario_flags_, 1, flag_bytes, f) == flag_bytes;
        if (ok && flag_bytes < sizeof(scenario_flags_))
            std::memset(scenario_flags_ + flag_bytes, 0, sizeof(scenario_flags_) - flag_bytes);
    }
    if (ok) ok = fread(battle_fe04f_, 1, sizeof(battle_fe04f_), f) == sizeof(battle_fe04f_);
    if (ok) ok = fread(battle_fdf87_, 1, sizeof(battle_fdf87_), f) == sizeof(battle_fdf87_);
    if (ok) ok = fread(battle_stash_, 1, sizeof(battle_stash_), f) == sizeof(battle_stash_);
    if (ok) ok = fread(battle_stash_money_, 1, sizeof(battle_stash_money_), f) == sizeof(battle_stash_money_);
    uint32_t tail[17] = {};
    bool tail_ok = true;
    if (ok && h.version >= 3) {
        const int tail_n = (h.version >= 4) ? 17 : 15;   // v4 adds the two morale words
        for (int i = 0; i < tail_n; ++i)
            if (!qsv_read_u32(f, tail[i])) { tail_ok = false; break; }
    }
    if (ok && tail_ok && h.version >= 5) {
        // V5 trigger fire flags (sub_4F85C reads the same eight 100-byte blocks).
        auto read_flags = [&](uint8_t* dst, size_t n) {
            if (!ok) return;
            ok = fread(dst, 1, n, f) == n;
        };
        read_flags(script_fired_, 100);        // unk_11044C
        read_flags(area_trigger_fired_, 100);  // unk_1102BC
        read_flags(contact_trigger_fired_[0], 100); // unk_110384
        read_flags(hp_trigger_fired_[0], 100);      // unk_110514
        read_flags(hp_trigger_fired_[1], 100);      // unk_110320
        read_flags(contact_trigger_fired_[1], 100); // unk_1103E8
        read_flags(region_trigger_fired_, 100);     // unk_110254
        uint8_t morale_flags[100] = {};             // byte_1104B0
        read_flags(morale_flags, sizeof(morale_flags));
        if (ok) morale_trigger_fired_ = morale_flags[0];
    }
    uint8_t qsv_weather = weather_;
    int8_t qsv_bgm_id = (int8_t)battle_bgm_id_;
    int8_t qsv_sfx_id = (int8_t)battle_sfx_id_;
    uint16_t qsv_fd8bc = battle_fd8bc_;
    uint16_t qsv_fd8be = battle_fd8be_;
    if (ok && tail_ok && h.version >= 6) {
        uint8_t media[3] = {};
        ok = fread(media, 1, sizeof(media), f) == sizeof(media);
        if (ok) {
            qsv_weather = media[0];
            qsv_bgm_id = (int8_t)media[1];
            qsv_sfx_id = (int8_t)media[2];
        }
    }
    if (ok && tail_ok && h.version >= 8) {
        // sub_4F85C (ASM 86193-86199): the same three bytes are read into word_FD8BC. Only the
        // low byte of word_FD8BE is restored; word_FD8C0 is not saved and keeps its value.
        uint8_t one_shot[3] = {};
        ok = fread(one_shot, 1, sizeof(one_shot), f) == sizeof(one_shot);
        if (ok) {
            qsv_fd8bc = (uint16_t)(one_shot[0] | (one_shot[1] << 8));
            qsv_fd8be = (uint16_t)((battle_fd8be_ & 0xFF00u) | one_shot[2]);
        }
    }
    fclose(f);
    if (!ok || !tail_ok)
        return fail("quick load body corrupt (" + path + ")");

    // Apply the saved header values only when the body parsed cleanly, so a corrupt file
    // cannot break the running battle.
    map_w_ = h.map_w; map_h_ = h.map_h;
    battle_time_ = h.time;
    battle_tick_tail_pending_ = false; // the saved tick is complete; do not run a tail for it
    battle_hud_time_ = battle_time_;   // the HUD clock follows immediately (first 44EB0 after sub_4F85C)
    tod_day_ = h.day; tod_phase_ = h.phase;
    cam_tile_x_ = h.cam_tx; cam_fine_x_ = h.cam_fx;
    cam_tile_y_ = h.cam_ty; cam_fine_y_ = h.cam_fy;
    battle_state_ = h.state;
    battle_player_unit_ = h.player_unit;
    battle_ai_gauge_baseline_ = h.ai_gauge;
    battle_ai_var4_ = h.ai_var4;
    battle_move_var18_ = h.move_var18;
    battle_used_bits_ = h.used_bits;
    battle_var24_action_end_ = h.var24;
    battle_free_wait_ = h.free_wait;
    battle_free_cycle_ = 0; // the original cannot save inside the blocking 5580F loop
    battle_ai_config_direct_ = false; // no 4D06E call survives the load
    battle_hostility_inverted_ = h.hostility;
    battle_simple_ring_ = h.simple_ring;
    fdf85_word_ = h.fdf85;
    battle_tick_next_us_ = 0.0;

    units_ = std::move(loaded);
    battle_ready_queue_ = std::move(ready);
    battle_target_list_ = std::move(targets);
    battle_tile_events_ = std::move(tiles);
    uint32_t max_seq = 0;
    for (const auto& u : units_) if (u.list_seq > max_seq) max_seq = u.list_seq;
    battle_list_seq_counter_ = max_seq;
    battle_attack_cancel();
    battle_move_cancel();
    battle_magic_select_ = false;
    battle_item_select_ = false;
    battle_weapon_select_ = false;
    battle_magic_pending_r_ = -1;
    battle_magic_aim_ = MagicAimMode::None;
    battle_magic_confirm_ = false;
    battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
    battle_item_pending_dx_ = -1;
    if (battle_state_ == 1) battle_free_wait_ = true;
    if (h.version >= 3) {
        script_seq_ = (int32_t)tail[0];
        battle_turn_start_tp_ = (int16_t)(int32_t)tail[1];
        battle_scan_group_ = (uint16_t)tail[2];
        battle_scan_unit_ = (int32_t)tail[3];
        battle_scan_active_ = (uint16_t)tail[4];
        battle_ai_acted_ = (uint16_t)tail[5];
        battle_search_cursor_ = (int)tail[6];
        hud_time_divisor_ = (int)tail[7];
        if (hud_time_divisor_ < 2 || hud_time_divisor_ > 30) hud_time_divisor_ = 10;
        battle_turn_interval_ = hud_time_divisor_;
        battle_music_on_ = tail[8] != 0;
        battle_sfx_on_ = tail[9] != 0;
        battle_scroll_speed_ = ((int32_t)tail[10] == 8) ? 8 : 4;
        battle_overlay_mode_ = (uint16_t)tail[11];
        battle_scan_next_key_ = ((uint64_t)tail[12]) | ((uint64_t)tail[13] << 32);
        battle_instant_camera_ = tail[14] != 0;
        battle_scroll_speed_ = battle_instant_camera_ ? 8 : 4;
    }
    if (h.version >= 4) {
        // sub_4F85C reads F0BA0 / F0BA0+2 directly (the morale gauges and the damage modifier
        // input).
        morale_lo_ = (int16_t)(uint16_t)tail[15];
        morale_hi_ = (int16_t)(uint16_t)tail[16];
    }
    if (h.version >= 6) {
        weather_ = qsv_weather;
        battle_bgm_id_ = (int)qsv_bgm_id;
        battle_sfx_id_ = (int)qsv_sfx_id;
    }
    if (h.version >= 8) {
        battle_fd8bc_ = qsv_fd8bc;
        battle_fd8be_ = qsv_fd8be;   // word_FD8C0 untouched (not serialized by sub_4F4EF)
    }
    // sub_4F85C calls sub_4F3BD; sub_4FD25 then calls sub_44F30, sub_11FC4, sub_4F369, sub_4F427.
    battle_sfx_start_4f3bd();
    apply_weather_palette(false);
    battle_music_start_4f369();
    battle_sfx_preview_4f427();
    present_cutscene_frame();
    video_.present();                       // screen refresh after sub_4A321
    fprintf(stderr, "COMBAT: quick load complete %s units=%zu scen=%s (sub_4FD25)\n",
            path.c_str(), units_.size(), current_scenario_name_.c_str());
    return true;
}

// sub_4E0EE (the system menu) lives in combatii_sysmenu.cpp (MENUSTAT sprite mouse menu).

// Kept for existing callers: forwards to the full sub_4E622 save.
void CombatII::battle_stash_save() {
    battle_blackbox_save(2);
}

// sub_1888D(unit, new_item): two-choice dialog shown when both bag slots are full.
//   (1) "Send the item to the stash" (y=0x92): stash the new item (sub_4ECE4(new item)).
//   (2) "Send the bag item to the stash and take this one" (y=0xA2): stash [5Fh] and put the
//       new item in that slot.
//   Input: Up/Down toggles the selection (redraw), Enter confirms, Esc/right click cancels (0),
//   left click confirms when it hits the already-selected row, otherwise it only moves the
//   selection (and does not redraw, because the original clears var_10).
//   Any other key or mouse motion changes neither the selection nor the screen.
bool CombatII::battle_item_full_select(int unit_index, int new_item) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    const std::string kMsgFull(kItemFullMsgFull), kChoiceNew(kItemFullChoiceNew), kChoiceOld(kItemFullChoiceOld);
    int sel = 0;                       // edi (selected row)
    bool redraw = true;                // var_10 (needs redraw)
    int last_mx = input_.get_mouse_x(), last_my = input_.get_mouse_y();

    auto draw = [&]() {
        const auto& base_u = units_[(size_t)unit_index];
        const auto& u = base_u.stored_77 ? *base_u.stored_77 : base_u;
        render_battle_frame();                                      // sub_454B3
        render_dialog_dimming(0x10, 0x78, 0x130 - 0x10, 0xBD - 0x78);   // sub_6104A(0) + sub_5EDDE(0x10,0x78,0x130,0xBD)
        render_dialog_dimming(0x10, 0x7D, 0x130 - 0x10, 0xB8 - 0x7D);   // sub_5EDDE(0x10,0x7D,0x130,0xB8)
        if (uint8_t* bb = video_.get_backbuffer()) {                // sub_6104A(1) + sub_5EDDE(0x18,y,0x12A,y+0x10): highlight the selected row
            const uint8_t* lut = battle_move_shade_lut();
            const int y0 = 0x92 + sel * 16;
            for (int y = y0; y < y0 + 0x10; ++y) {
                if (y < 0 || y >= SCREEN_H) continue;
                for (int x = 0x18; x < 0x12A; ++x) {
                    if (x < 0 || x >= SCREEN_W) continue;
                    uint8_t& p = bb[(size_t)y * SCREEN_W + (size_t)x];
                    p = lut[p];
                }
            }
        }
        if (u.face >= 0) show_portrait(u.face, 0x48, 0x78);        // sub_48132(0x48, 0x78, [unit+10h], 0)
        int nx = 0x48 - 4 * (int)u.name.size();                    // sub_5E048(0x48-4*strlen, 0x5D, "%s", [+2])
        draw_text_wrapped(nx, 0x5D, u.name);
        draw_text_wrapped(0x20, 0x82, kMsgFull);
        draw_text_wrapped(0x20, 0x92, kChoiceNew);
        draw_text_wrapped(0x20, 0xA2, kChoiceOld);
    };

    int result = -1;                   // 1 = Enter (confirm), 0 = cancel
    while (result < 0) {
        if (redraw) draw();
        video_.present();                                          // sub_5D41E + sub_5E9E8
        dump_frame_if_requested();
        // loc_18A24: wait for a getch_ key or a mouse event; keys take priority over mouse events.
        bool got = false;
        while (!got) {
            input_.update();
            if (input_.quit_requested()) { should_exit_ = true; return false; }
            const MouseState& m = input_.get_mouse();
            if (input_.any_getch_key_pressed()) {
                got = true;
                if (input_.is_key_pressed(SDLK_UP) || input_.is_key_pressed(SDLK_DOWN)) {   // 4800h / 5000h scan codes
                    sel = (sel == 0) ? 1 : 0;                      // test di,di; setz
                    redraw = true;
                } else {
                    redraw = false;                                // loc_18ACA
                    if (input_.is_key_pressed(SDLK_RETURN) || input_.is_key_pressed(SDLK_KP_ENTER)) result = 1;
                    else if (input_.is_key_pressed(SDLK_ESCAPE)) result = 0;
                }
            } else if (m.right_clicked) {                          // event 3: right press -> cancel
                got = true; redraw = false; result = 0;
            } else if (m.left_clicked) {                           // event 2: left press
                got = true;
                const int y = m.y;
                if (y > 0x92 && y < 0xB2) {                        // cmp 92h/0B2h: both choice rows only
                    const int row = (y - 0x92) >> 4;
                    if (row == sel) result = 1;                    // same row = Enter (var_28 = 0Dh)
                    else sel = row;                                // mov edi, eax (var_10 unchanged)
                }
            } else if (m.x != last_mx || m.y != last_my) {         // event 1: mouse motion -> var_10 = 0
                got = true; redraw = false;
            }
            last_mx = m.x; last_my = m.y;
            if (!got) SDL_Delay(1);
        }
    }
    present_cutscene_frame();                                      // loc_18AEA: sub_45559
    if (result != 1) return false;
    auto& base_u = units_[(size_t)unit_index];
    auto& target_u = base_u.stored_77 ? *base_u.stored_77 : base_u;
    const int slot_item = (int)target_u.inv_5f;
    if (sel == 0) {
        battle_stash_add(new_item);                                // sub_4ECE4(new item)
    } else {
        battle_stash_add(slot_item);                               // sub_4ECE4([unit+5Fh])
        target_u.inv_5f = (uint8_t)new_item;                       // [unit+5Fh] = new item
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: item full unit=%d new=%d choice=%d (sub_1888D)\n", target_u.id, new_item, sel);
    return true;
}

// sub_18B2E: execute a tile event. The index from sub_187B1 grants the item/exp/money and
// marks the event consumed.
//   [0x77] link x/y copy (ASM 12870-12878): stored_77->x = u.x, stored_77->y = u.y, and var_8
//   switches to stored_77 for item slots/messages.
//   Item (state<0x96): fill [0x5E] then [0x5F]; when both are full sub_1888D asks the player and
//   a cancel leaves the event unconsumed.
//     Shows EDD88[(item-1)*66+1] name + "] ..." through sub_482A5 (the port logs and draws UI text).
//   exp (F0383): [0x3D] += exp; at 100 or more sub_17A20 levels up and resets it to 0.
//     Applied to the linked unit as well (skipped when there is no link).
//   money (F0385): display only ("ELD ..."); the original changes no state either.
//   Consume: F0382 = 0xFF and FE04F[fe] = 1. The sub_482A5 presentation (camera/dim/wait) is
//   replaced by logging.
void CombatII::battle_tile_18b2e(int unit_index, int event_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (event_index < 0 || (size_t)event_index >= battle_tile_events_.size()) return;
    auto& u = units_[(size_t)unit_index];
    if (!u.active) return;
    BattleTileEvent& e = battle_tile_events_[(size_t)event_index];
    const uint8_t item = e.state; // byte_F0382 (sub_187B1 filters 0/FF)
    // [0x77] link copy (ASM 12870-12878): [edx] = u.x, [edx+1] = u.y, var_8 = edx.
    if (u.stored_77) {
        u.stored_77->x = u.x;
        u.stored_77->y = u.y;
    } else if (u.linked_class >= 0 && battle_trace_) {
        fprintf(stderr, "COMBAT: tile event[%d] unit=%d linked copy (sub_18B2E [77h] Tripwire, no stored_77)\n",
                event_index, u.id);
    }
    CombatUnitPlacement& target_u = u.stored_77 ? *u.stored_77 : u; // var_8
    // ---- Item (dl < 0x96) ----
    if (item < 0x96) {
        if (target_u.inv_5e == 0) {
            target_u.inv_5e = item; // mov [edx+5Eh],al
        } else if (target_u.inv_5f == 0) {
            target_u.inv_5f = item; // mov [edx+5Fh],al
        } else {
            // sub_1888D: full-bag two-choice dialog. A cancel (0) leaves the event unconsumed (jz
            // loc_18D2E).
            if (!battle_item_full_select(unit_index, (int)item)) {
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: tile event[%d] unit=%d item=%u slots full - cancelled, not consumed (sub_1888D)\n",
                            event_index, target_u.id, (unsigned)item);
                return;
            }
        }
        // sub_18B2E+0x86: buffer = unk_7707F ("\n[") + EDD88[(item-1)*66+1] (Johab name) + aBcb_1
        //   ("] acquired!") -> sub_482A5(unit, buffer). The name is passed as the NUL-terminated
        //   Johab byte string unchanged (strcat_).
        std::string iname_raw;
        if (!battle_lookup_table_.empty() && item >= 1) {
            const size_t off = ((size_t)item - 1) * 66 + 1;
            for (size_t k = off; k < battle_lookup_table_.size() && battle_lookup_table_[k] != 0; ++k)
                iname_raw.push_back((char)battle_lookup_table_[k]);
        }
        if (battle_trace_)
            fprintf(stderr, "COMBAT: tile event[%d] unit=%d got item=%u (%s) inv=(%u,%u) (sub_18B2E item)\n",
                    event_index, target_u.id, (unsigned)item, Font::johab_to_utf8(iname_raw).c_str(),
                    (unsigned)target_u.inv_5e, (unsigned)target_u.inv_5f);
        std::string msg = "\n[";                                  // unk_7707F
        msg += iname_raw;
        msg += "] ";                                              // aBcb_1 (0x77082)
        msg += "\xD2\x42\x97\x62";
        msg += "!\n";
        battle_unit_message(target_u, msg);                       // sub_482A5(var_8, msg)
    }
    // ---- exp/money display and exp gain (F0383/F0385) ----
    {
        if (battle_trace_ && (e.exp != 0 || e.money != 0))
            fprintf(stderr, "COMBAT: tile event[%d] unit=%d exp=%u money=%u (sub_18B2E)\n",
                    event_index, u.id, (unsigned)e.exp, (unsigned)e.money);
        // The buffer [FA784] starts empty; when exp (word F0383) != 0 it appends unk_7708B +
        // itoa(exp) + unk_77093, and when money (dword F0385) != 0 it appends ltoa(money) +
        // aEldBcb_0 (money is display only, no state change).
        std::string msg;
        if (e.exp != 0) {
            msg += "\x89\x77\xD0\xF1\xC3\xA1 ";                    // unk_7708B
            msg += std::to_string((unsigned)e.exp);
            msg += " \xB8\xF1 \xD2\x42\x97\x62!\n";                // unk_77093
        }
        if (e.money != 0) {
            msg += std::to_string((unsigned)e.money);
            msg += "ELD \xD2\x42\x97\x62!\n";                      // aEldBcb_0 (0x7709E)
        }
        if (!msg.empty()) battle_unit_message(target_u, msg);     // sub_482A5(var_8, msg)
    }
    if (e.exp != 0) {
        // Mov al, byte ptr [var_4]: only the LOW byte of the F0383 word is added.
        const uint8_t gain = (uint8_t)e.exp;
        const uint8_t sum = (uint8_t)(u.exp_3d + gain);       // add [ecx+3Dh],al
        u.exp_3d = sum;
        if (u.stored_77) u.stored_77->exp_3d = sum;           // [ecx+77h] -> [+3Dh]
        if (battle_trace_)
            fprintf(stderr, "COMBAT: tile event[%d] unit=%d exp %u+%u -> %u\n",
                    event_index, u.id, (unsigned)(uint8_t)(sum - gain), (unsigned)gain, (unsigned)sum);
        if (u.exp_3d >= 0x64) {
            // sub_18B2E: [3Dh]=100 -> sub_17A20(unit, 0) -> [3Dh]=0. At most one level-up per
            // event.
            u.exp_3d = 0x64;
            battle_gain_exp(unit_index, -1);                  // sub_17A20
            if (should_exit_) return;
            if ((size_t)unit_index >= units_.size()) return;
            units_[(size_t)unit_index].exp_3d = 0;
        }
        if ((size_t)unit_index < units_.size()) {
            auto& nu = units_[(size_t)unit_index];
            if (nu.stored_77) nu.stored_77->exp_3d = nu.exp_3d; // [ecx+77h][3Dh] = [ecx+3Dh]
        }
    }
    // ---- Consume (F0382 = 0xFF, FE04F[fe] = 1) ----
    e.state = 0xFF; // mov byte_F0382[eax*4],0FFh
    if ((size_t)event_index < 10) battle_search_slots_[event_index] = 0xFF;
    if (e.fe_index < sizeof(battle_fe04f_))
        battle_fe04f_[e.fe_index] = 1; // mov FE04F[eax],1 (written to file by the sub_4E622 block at battle end)
    if (battle_trace_)
        fprintf(stderr, "COMBAT: tile event[%d] consumed unit=%d fe=%u (F0382=FF)\n",
                event_index, u.id, (unsigned)e.fe_index);
}

// sub_1DB1D(killer, victim): the full unit-death sequence.
//   sub_197AD -> HP=0 -> sub_53797(mode 1, the death event; the script may revive or remove the
//   unit right here) -> if it is still in the army list with HP<=0, the real death runs
//   (camera -> animation -> exp/gold -> morale -> list removal) -> sub_53E0F (morale trigger)
//   -> sub_53C12 (region trigger) -> sub_53F94 (army-wiped trigger) when the army list empties.
//   [+12h] >= 0Ah (summons) leaves the list after the animation/exp only and skips morale,
//   summon removal and the wiped trigger.
//   Ordinary units also run sub_1DAEE (clear [+73h] references) and sub_29EE4 (remove summons
//   whose [+12h] == id+10).
void CombatII::play_unit_death(int unit_index, int killer_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (!units_[(size_t)unit_index].active) {
        units_[(size_t)unit_index].hp = 0;
        units_[(size_t)unit_index].hp_deficit = 0;
        return;
    }
    const int group = battle_unit_group(units_[(size_t)unit_index]);
    const bool is_summon = units_[(size_t)unit_index].item_use_12 >= 0x0A; // cmp byte [ecx+12h],0Ah

    battle_remove_from_ready_queue(unit_index);                 // sub_197AD
    units_[(size_t)unit_index].hp = 0;                          // mov dword ptr [edx+48h], 0
    units_[(size_t)unit_index].hp_deficit = 0;                  // [48h]=0 -> raw HP 0
    run_unit_hp_trigger(unit_index, killer_index, 1);           // sub_53797(victim, killer, 1)
    if (should_exit_) return;

    const CombatUnitPlacement& v = units_[(size_t)unit_index];
    if (v.active && v.hp <= 0) {                                // sub_11FF7 != 0 && hp <= 0
        camera_center_on(v.x, v.y);                             // sub_1124A
        play_unit_death_anim(unit_index);                       // sub_463FB / sub_46B2C / sub_46A11
        if (should_exit_) return;
        // sub_1DB1D loc_1DBC5: exp/gold when a killer exists (summon deaths included).
        if (killer_index >= 0 && (size_t)killer_index < units_.size() && killer_index != unit_index)
            battle_gain_exp(killer_index, unit_index);          // sub_17A20(killer, victim)
        if (should_exit_) return;
        // loc_1DBD2: `test byte [ecx+1Eh],40h` skips units under the barrier/DNA flag; otherwise
        // sub_119B6([+60h]). Runs before the [+12h]>=0Ah summon test and before loc_1DD35 clears
        // [1Eh].
        if (!(units_[(size_t)unit_index].combat_flags_1e & 0x40))
            battle_image_slot_release(units_[(size_t)unit_index].slot_hint);
        if (is_summon) {
            // sub_1DB1D loc_1DBE3 -> loc_1DDE8: summons are removed from the army list only.
            // sub_1DAEE: clear [+73h] references before sub_113CC.
            for (auto& o : units_)
                if (o.ai_target_unit == unit_index) o.ai_target_unit = -1;
        } else {
            battle_apply_death_morale(units_[(size_t)unit_index]);
            // sub_1DB1D loc_1DCF7: a [77h] stored record (transform/mount) is restored with
            // sub_1808A first, regardless of the map kind.
            //   map kind < 4: sub_11F74 re-occupies the current tile, only [60h] = 1198D([61h])
            //     is refreshed and the code jumps to loc_1DDAD. The unit survives in its base
            //     form and is never copied into the army/death lists.
            //   map kind >= 4: loc_1DD35 clears [1E]/[15], sub_113E4 copies the restored base
            //     form into CC990 and sub_113CC/1137A removes the battle unit.
            // Units without [77h] go straight to loc_1DD65 and are copied with the current
            // (dead) record before removal.
            const bool has_stored_77 = units_[(size_t)unit_index].stored_77 != nullptr;
            const bool revived_from_stored_77 = has_stored_77 && sce_map_kind_ < 4;
            if (revived_from_stored_77) {
                // sub_1DB1D has not removed the unit from the army list at this point. The port's
                // death animation already cleared `active`, so re-enter the list before 1808A
                // (whose restore preserves the current membership).
                units_[(size_t)unit_index].active = true;            // sub_11F74 (re-occupy)
                units_[(size_t)unit_index].death_dissolve = 0;
            }
            if (has_stored_77)
                battle_restore_stored_1808a(unit_index, false, false);   // sub_1808A
            if ((size_t)unit_index < units_.size()) {
                if (revived_from_stored_77) {
                    units_[(size_t)unit_index].slot_hint =
                        battle_image_slot(units_[(size_t)unit_index].sprite_type); // [60h] = 1198D([61h])
                    reset_unit_pose(units_[(size_t)unit_index]);
                    battle_wc1_occupancy_preserve_or_close("death revive (sub_11F74)");
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: death revive unit=%d -> class=%u type=%d hp=%d (sub_1DB1D loc_1DCF7)\n",
                                units_[(size_t)unit_index].id, (unsigned)units_[(size_t)unit_index].combat_class,
                                units_[(size_t)unit_index].sprite_type, units_[(size_t)unit_index].hp);
                } else {
                    // sub_1DB1D loc_1DD35 / loc_1DD65: clear the status flags, then sub_113E4
                    // copies the record into its CC990 entry before sub_113CC/1137A removes the
                    // unit from the army list.
                    units_[(size_t)unit_index].combat_flags_1e = 0; // mov byte [ecx+1Eh],0
                    units_[(size_t)unit_index].combat_flags_15 = 0; // mov [ecx+15h],al
                    // sub_1DAEE: clear [+73h] on every unit that targets this one. The revive
                    // branch above jumps straight to loc_1DDAD and skips this.
                    for (auto& o : units_)
                        if (o.ai_target_unit == unit_index) o.ai_target_unit = -1;
                    battle_roster_copy_113e4(units_[(size_t)unit_index]); // sub_113E4
                }
            }
            // sub_1DB1D loc_1DDAD: morale/region triggers run after the copy/removal above.
            run_morale_trigger();                               // sub_53E0F
            if (should_exit_) return;
            run_region_count_trigger();                         // sub_53C12
            if (should_exit_) return;
            // sub_29EE4: remove the dead unit's summons ([+12h] == id+0Ah) from the same army list
            // (1124A camera -> 197AD queue -> 463FB death anim -> 119B6 slot -> 1DAEE refs ->
            // 113CC list removal). The original runs it after the morale/region triggers and
            // before the army-wiped check.
            battle_remove_old_summons(unit_index);
            if (should_exit_) return;
        }
    }
    if (!is_summon && group >= 0 && battle_group_alive_count(group) == 0) // cmp dword_CC968[(army-1)*8],0
        run_army_wiped_trigger(group);                       // sub_53F94
}

// sub_46B2C(unit): death animation for large classes 0x86..0x91, following dasm 85171-85366.
//   (1) Copy the inline 12-entry table at 0x44A1C {particle count, BATTLE.SYB back-bank index}
//       to the stack and pick the row for [class-0x86].
//   (2) The anchor is sub_135EB (unit centre) plus the x_off/y_off of the dir0/pose0 frame
//       (byte_D66AC/D66AD). Per particle: vx=rand(4)+2, vy=rand(4)+8, rand(4)==0 adds 4 to vx,
//       rand(4)==2 adds 4 to vy, rand(2)==0 negates vx, gravity 1, and
//       x=anchor+rand(0x18)+record[+4], y=anchor+rand(0x10)+record[+6].
//   (3) sub_1033B(5) -> sub_12124 (pose reset) -> sub_44D89 (highlight list) -> 16 frames of
//       facing rotation (sub_45559 + sub_499E4) -> sub_44D81 -> sub_11EE4 (release occupancy)
//       -> sub_45559 -> sub_1033B(5).
//   (4) 30 frames: sub_454B3 (map/units/weather), then draw only the live particles with
//       sub_5F3FD (screen x-10h < 120h, y-5 < B2h) and advance through sub_5E9E8 + sub_499E4
//       with x+=vx, y-=vy, vy-=gravity.
//   The particle sprite is the RLE of the unk_FA400 record (BATTLE.SYB 0x4C+idx); the record's
//   [+4]/[+6] are added once at creation and never again while drawing.
void CombatII::play_unit_death_46b2c(int unit_index) {
    if (unit_index < 0 || unit_index >= (int)units_.size()) return;
    auto& U = units_[(size_t)unit_index];
    load_effect_sprites();                                  // sub_44AB6 BATTLE.SYB table (loaded lazily in the port)
    // Inline 48 bytes at 0x44A1C (IDA renders the first dword as a link-time symbol).
    static constexpr int kLargeDeath[12][2] = {
        {14, 17}, {14, 18}, {10, 17}, {10, 18}, {16, 17}, {16, 18},
        {12, 17}, {12, 18}, {10, 19}, {10, 20}, {10, 17}, {10, 18},
    };
    const int cls = (int)U.combat_class;
    if (cls < 0x86 || cls > 0x91) return;                 // the caller (sub_1DB1D) already filters this
    const int count = kLargeDeath[cls - 0x86][0];
    const int bank_idx = 0x4C + kLargeDeath[cls - 0x86][1]; // unk_FA400 = BATTLE.SYB 0x4C+
    const TerrainOverlayFrame* spr =
        (bank_idx >= 0 && (size_t)bank_idx < battle_effects_.size() && !battle_effects_[(size_t)bank_idx].rle.empty())
            ? &battle_effects_[(size_t)bank_idx] : nullptr;
    const int rec_xo = spr ? spr->x : 0;                   // unk_FA404 (record +4)
    const int rec_yo = spr ? spr->y : 0;                   // unk_FA406 (record +6)

    int base_x = 0, base_y = 0;
    unit_screen_center(U, base_x, base_y);                 // sub_135EB
    if (const NC2Frame* f0 = nc2_frame_for(U.sprite_type, 0, 0)) { // byte_D66AC/AD[slot*572]
        base_x += f0->x_off;
        base_y += f0->y_off;
    }

    // word_F8D88/F8B88/F8F88/F8328/F8528 are all 16-bit, so every update wraps at 16 bits.
    struct LargeParticle { uint16_t x = 0, y = 0, vx = 0, vy = 0, g = 1; };
    std::vector<LargeParticle> ps((size_t)count);
    for (LargeParticle& p : ps) {
        p.vx = (uint16_t)(combat_rand(4) + 2);
        p.vy = (uint16_t)(combat_rand(4) + 8);
        const int r = combat_rand(4);
        if (r == 0) p.vx = (uint16_t)(p.vx + 4);
        else if (r == 2) p.vy = (uint16_t)(p.vy + 4);
        if (combat_rand(2) == 0) p.vx = (uint16_t)(-(int)(int16_t)p.vx);
        p.g = 1;                                            // word_F8F88 = 1
        p.x = (uint16_t)(base_x + combat_rand(0x18) + rec_xo);
        p.y = (uint16_t)(base_y + combat_rand(0x10) + rec_yo);
    }

    game_timer_set(5);                                      // sub_1033B(5)
    reset_unit_pose(U);                                     // sub_12124 (ecx=4 is unused)
    battle_highlight_add(unit_index);                       // sub_44D89
    for (int b = 0; b < 0x10 && !should_exit_ && !skip_cutscene_; ++b) {
        U.facing = (int8_t)((U.facing + 1) & 3);            // 16-frame rotation
        present_cutscene_frame();                           // sub_45559
        wait_game_tick();                                   // sub_499E4
    }
    battle_highlight_pop();                                 // sub_44D81
    U.active = false;                                       // sub_11EE4
    battle_wc1_occupancy_preserve_or_close("unit death/removal");
    present_cutscene_frame();                               // sub_45559
    game_timer_set(5);                                      // sub_1033B(5)
    for (int step = 0; step < 0x1E && !should_exit_ && !skip_cutscene_; ++step) {
        battle_fx_world();                                  // sub_454B3
        if (spr) {
            for (const LargeParticle& p : ps) {
                if ((uint16_t)(p.x - 0x10) >= 0x120) continue;   // cmp dx,120h / jnb
                if ((uint16_t)(p.y - 5) >= 0xB2) continue;       // cmp dx,0B2h / jnb
                blit_sprite_480((int16_t)p.x, (int16_t)p.y, spr->rle.data()); // sub_5F3FD
            }
        }
        battle_fx_commit();                                 // sub_5E9E8 (+454D5 overlay)
        wait_game_tick();                                   // sub_499E4
        for (LargeParticle& p : ps) {
            p.x = (uint16_t)(p.x + p.vx);
            p.y = (uint16_t)(p.y - p.vy);
            p.vy = (uint16_t)(p.vy - p.g);
        }
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 46B2C large death unit=%d class=%02X particles=%d frames=%d\n",
                U.id, (unsigned)cls, count, 0x1E);
}

// ==== sub_46710 / sub_468BC / sub_46A11: removal effects ====
// All three build a W x H strip from the (facing, pose 0) D66A8 entry with sub_10083. The port
// uses the decoded NC2 pixels; 0xFF is the transparent value the original strip carries.

// sub_46A11 (dasm 35195..35390): 16-frame pixel dissolve used by large-unit deaths and by
// sub_50AA7 mode 4. The caller has already released the occupancy (sub_11EE4), so the unit is
// drawn only through this strip. Per frame it erases (int16)(W*H-2)/12 pixels at
// rand(|(int16)(W*H-2)|) (sub_499BD) and redraws through sub_5EE51.
void CombatII::battle_fx_46a11(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& U = units_[(size_t)unit_index];
    // D66A8 entry uses the unit's image slot (recoloured copy) and its facing, pose 0.
    const NC2Frame* f0 = nc2_frame_for_slot(U.sprite_type, U.facing & 3, 0, U.slot_hint);
    if (!f0 || f0->pixels.empty()) return;
    const int strip_w = f0->w, strip_h = f0->h;
    const long total = (long)strip_w * (long)strip_h;
    const int span = (int)(int16_t)(total - 2);          // 10083 returns bytes+2, caller -4
    const int per_frame = span / 12;                     // idiv 0Ch
    const int erase_range = span < 0 ? -span : span;     // sub_499BD |(int16)|
    U.death_dissolve = 1;
    U.death_w = strip_w;
    U.death_h = strip_h;
    U.death_mask.assign((size_t)total, 0);
    game_timer_set(9);                                   // sub_1033B(9)
    for (int i = 0; i < 16 && !should_exit_; ++i) {
        for (int k = 0; k < per_frame; ++k) {
            if (erase_range <= 0) break;
            const size_t idx = (size_t)combat_rand(erase_range); // sub_499BD
            if (idx < U.death_mask.size()) U.death_mask[idx] = 1; // unk_F1BAC[idx] = 0FFh
        }
        battle_fx_world();                               // sub_454B3 (5EE51 draws the strip)
        video_.present();                                // sub_5E9E8
        wait_game_tick();                                // sub_499E4
    }
    U.death_dissolve = 0;
    U.death_mask.clear();
    U.death_w = U.death_h = 0;
    present_cutscene_frame();                            // sub_45559
}

// sub_46710 (dasm 34672..34895): 8-pass wipe. sub_10083 builds the strip (W = entry[2],
// H = entry[3]); the unit leaves the occupancy grid; then, for each of eight bands of
// edi = (int16)(bytes+2)/8 pixels, it erases `divisor + edi` random pixels (divisor =
// max(edi/2, 2)), blanks the band, and redraws the strip through sub_5EE51. Drawing happens
// every `divisor`-th erasure as well. The strip is drawn at sub_10971+0Ch+entry[4] /
// sub_10988-2+entry[5], which is exactly the renderer's UNIT_ANCHOR position plus the NC2
// x_off/y_off, so the port reuses death_dissolve's draw path.
void CombatII::battle_fx_46710(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& U = units_[(size_t)unit_index];
    // D66A8 entry uses the unit's image slot (recoloured copy) and its facing, pose 0.
    const NC2Frame* f0 = nc2_frame_for_slot(U.sprite_type, U.facing & 3, 0, U.slot_hint);
    if (!f0 || f0->pixels.empty()) return;
    const int w = f0->w, h = f0->h;
    const long total = (long)w * (long)h;
    const int ret = (int)(int16_t)(total + 2);           // sub_10083 return value
    const int band = ret / 8;                            // movsx/sar 3 (truncates toward 0)
    int divisor = band / 2;                              // movsx/sar 1
    if (divisor < 2) divisor = 2;                        // cmp ax,2; jge
    const int erasures = divisor + band;                 // var_C
    U.active = false;                                    // sub_11EE4
    U.death_dissolve = 1;
    U.death_w = w;
    U.death_h = h;
    U.death_mask.assign((size_t)total, 0);
    game_timer_set(5);                                   // sub_1033B(5)
    int si = 0;
    for (int pass = 0; pass < 8 && !should_exit_; ++pass) {
        for (int ecx = erasures; ecx >= 0 && !should_exit_; --ecx) {
            const int idx = si + (band > 0 ? combat_rand(band) : 0); // sub_499BD(edi)
            if (idx >= 0 && (size_t)idx < U.death_mask.size()) U.death_mask[idx] = 1;
            // mov ebx,[esp+2] >> 16 -> divisor; idiv + test edx -> draw every divisor-th step
            if (divisor > 0 && (ecx % divisor) == 0) {
                battle_fx_world();                       // sub_454B3
                video_.present();                        // sub_5E9E8
                wait_game_tick();                        // sub_499E4
            }
        }
        for (int k = 0; k < band; ++k) {                 // blank the band
            const int idx = si + k;
            if (idx >= 0 && (size_t)idx < U.death_mask.size()) U.death_mask[idx] = 1;
        }
        // loc_46876: only sub_5EE51 (the strip with the blanked 0xFF band, drawn over the
        // current backbuffer), sub_5E9E8 and sub_499E4. sub_454B3 is *not* called here, so the
        // band stays on screen until the next world pass of the inner loop (about 5 ticks).
        if (const NC2Frame* df = nc2_frame_for_slot(U.sprite_type, U.facing & 3, 0, U.slot_hint)) {
            if (df->w == w && df->h == h && U.death_mask.size() == (size_t)total) {
                NC2Frame copy = *df;
                for (size_t k = 0; k < copy.pixels.size(); ++k)
                    if (U.death_mask[k]) copy.pixels[k] = 0xFF;
                // Same anchor as the render pass's dissolve entry (de.x/de.y): UNIT_ANCHOR
                // without the walk offsets, plus the NC2 x_off/y_off.
                const int bx = (U.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + UNIT_ANCHOR_X;
                const int by = (U.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + UNIT_ANCHOR_Y;
                blit_nc2_frame(bx + copy.x_off, by + copy.y_off, copy);
            }
        }
        video_.present();
        wait_game_tick();
        si += band;
    }
    U.death_dissolve = 0;
    U.death_mask.clear();
    U.death_w = U.death_h = 0;
    present_cutscene_frame();                            // sub_45559
}

// sub_468BC (dasm 35058..35217): horizontal shrink wipe (sub_50AA7 mode 3).
//   x = 10971+0Ch+entry[4], y = 10988-2+entry[5]; 11EE4 releases the occupancy.
//   W1 = W - W%2 + 1; for si = 1,3,5,... < W1+4, with di = 1,2,4,... after si > 4:
//     scale += 2 while si < W1; y -= di; then 5F611(x + scale/2, y, strip, scale, 1).
//   dst_h is 1, so 5F611 performs no vertical shrink and draws the full strip height.
void CombatII::battle_fx_468BC(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& U = units_[(size_t)unit_index];
    // D66A8 entry uses the unit's image slot (recoloured copy) and its facing, pose 0.
    const NC2Frame* f0 = nc2_frame_for_slot(U.sprite_type, U.facing & 3, 0, U.slot_hint);
    if (!f0 || f0->pixels.empty()) return;
    const int W = f0->w, H = f0->h;
    if (W <= 0 || H <= 0) return;
    const int sx = ((int)(int8_t)U.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + UNIT_ANCHOR_X + f0->x_off;
    const int sy = ((int)(int8_t)U.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + UNIT_ANCHOR_Y + f0->y_off;
    // Build the sub_10083 strip layout ([w][h] + pixels) for sub_5F611.
    std::vector<uint8_t> strip((size_t)4 + (size_t)W * (size_t)H);
    strip[0] = (uint8_t)(W & 0xFF); strip[1] = (uint8_t)(W >> 8);
    strip[2] = (uint8_t)(H & 0xFF); strip[3] = (uint8_t)(H >> 8);
    std::memcpy(strip.data() + 4, f0->pixels.data(), (size_t)W * (size_t)H);
    U.active = false;                                    // sub_11EE4
    const int W1 = W - (W & 1) + 1;                      // idiv 2; sub remainder; inc
    game_timer_set(9);                                   // sub_1033B(9)
    int scale = 1;                                       // [esp+10h] word
    int si = 1;
    uint32_t di = 1;                                     // edi; only di (low 16 bits) is subtracted
    int16_t y16 = (int16_t)sy;                           // [esp+8] is a word (var_C), 16-bit wrap
    const int limit = W1 + 4;                            // [esp]
    while (si < limit && !should_exit_) {
        battle_fx_world();                               // sub_454B3
        if (si < W1) scale += 2;
        if (si > 4) {                                    // sub [esp+8], di / add edi, edi
            y16 = (int16_t)((uint16_t)y16 - (uint16_t)di);
            di += di;
        }
        if (y16 > -0x64)                                 // cmp ebp,-64h; jle skip (signed word)
            blit_scale_shrink(sx + scale / 2, y16, strip.data(), scale, 1); // sub_5F611
        video_.present();                                // sub_5E9E8
        wait_game_tick();                                // sub_499E4
        si += 2;
    }
    present_cutscene_frame();                            // sub_45559
}

// Presentation only: inside sub_1DB1D(0, U), class 0 uses sub_463FB (16-frame rotation plus
// 30 frames of sprite-pixel debris), classes 0x86..0x91 use sub_46B2C and other large units
// use sub_46A11. Tile occupancy release (sub_11EE4), army-list removal and the morale
// (dword_F0BA0) adjustment are covered by removing the unit. sub_29EE4 always calls
// sub_463FB directly, even for large sprites (play_unit_death_463fb).
void CombatII::play_unit_death_anim(int unit_index) {
    if (unit_index < 0 || unit_index >= (int)units_.size()) return;
    auto& U = units_[(size_t)unit_index];
    U.hp = 0;
    U.hp_deficit = 0;
    if (!U.active) return;
    if (U.sprite_type >= 0x12C) {
        // sub_1DB1D loc_1DBA8: among large units, classes 0x86..0x91 use sub_46B2C.
        if (U.combat_class >= 0x86 && U.combat_class <= 0x91) {
            play_unit_death_46b2c(unit_index);
            return;
        }
        // sub_46A11 (large units outside 0x86..0x91), using the D66A8 entry (facing, POSE 0):
        //   (1) sub_10083 builds a W x H strip in unk_F1BA8 (0xFF transparent),
        //   (2) sub_11EE4 clears the occupancy, then
        //   (3) for 16 frames it erases `(int16)(W*H-2)/12` pixels per frame at
        //       `rand % (int16)(W*H-2)` by writing 0xFF and redraws with sub_454B3 + sub_5EE51.
        // sub_10083 is not palette work but a "span list -> row-major strip" expander (header
        // [0]=W, [2]=H, then W*H pixels, 0xFF=transparent). sub_11575 already patched each span's
        // x_delta through sub_10031 at load time (+0xA0 past 0x140), so combined with the 0x1E0
        // wrap in sub_10083 it matches the nc2_parser.h decode (0x140 wrap, fill=cursor). The port
        // therefore uses the NC2 pixels directly as the strip and keeps only a per-pixel erase
        // mask.
        const NC2Frame* f0 = nc2_frame_for(U.sprite_type, U.facing & 3, 0);
        // The original builds the strip with sub_10083 before calling sub_11EE4, so the strip
        // size is fixed here first. f0 is read only at this point because the occupancy-release
        // path may touch the NC2 cache.
        const int strip_w = f0 ? f0->w : 0;
        const int strip_h = f0 ? f0->h : 0;
        const bool have_strip = f0 && !f0->pixels.empty();
        U.active = false;                                   // sub_11EE4
        battle_wc1_occupancy_preserve_or_close("unit death/removal");
        if (!have_strip) {
            present_cutscene_frame();
            return;
        }
        const long total = (long)strip_w * (long)strip_h;
        // sub_10083 returns (bytes written + 2) and the caller subtracts 4, so (int16)(W*H-2)
        // is both the erase count and the index range; both truncate to 16 bits as in the original.
        const int span = (int)(int16_t)(total - 2);
        const int per_frame = span / 12;                    // idiv 0Ch (truncates toward 0)
        const int erase_range = span < 0 ? -span : span;    // sub_499BD: |(int16)| range
        U.death_dissolve = 1;
        U.death_w = strip_w;
        U.death_h = strip_h;
        U.death_mask.assign((size_t)total, 0);
        game_timer_set(9);                                  // sub_1033B(9)
        for (int i = 0; i < 16 && !should_exit_; ++i) {
            for (int k = 0; k < per_frame; ++k) {
                combat_rng_ = combat_rng_ * 1103515245u + 12345u;   // sub_499BD
                const size_t idx =
                    (size_t)((combat_rng_ >> 16) % (uint32_t)erase_range); // movsx eax,cx
                if (idx < U.death_mask.size()) U.death_mask[idx] = 1;       // unk_F1BAC[idx] = 0FFh
            }
            present_cutscene_frame();                       // sub_454B3 + sub_5EE51 + sub_5E9E8
            wait_game_tick();                               // sub_499E4
        }
        U.death_dissolve = 0;
        U.death_mask.clear();
        U.death_w = U.death_h = 0;
        if (script_trace_)
            fprintf(stderr, "COMBAT: 46A11 dissolve done unit=%d strip=%dx%d per_frame=%d\n",
                    U.id, strip_w, strip_h, per_frame);
        present_cutscene_frame();                           // sub_45559
        return;
    }
    play_unit_death_463fb(unit_index);
}

// sub_463FB only: sub_1DB1D uses it when the sprite type is below 0x12C, and sub_29EE4 calls
// it unconditionally for each old summon. It does not touch HP; the removal caller does.
void CombatII::play_unit_death_463fb(int unit_index) {
    if (unit_index < 0 || unit_index >= (int)units_.size()) return;
    auto& U = units_[(size_t)unit_index];
    if (!U.active) return;
    // sub_10194 decodes dword_D66B1[slot*572], the unit slot's facing-0/pose-0 sprite, so a
    // recoloured slot feeds LUT page 2 colours into unk_F8A88 as well.
    const NC2Frame* f0 = nc2_frame_for_slot(U.sprite_type, 0, 0, U.slot_hint);
    // sub_10194(unk_F8A88, dword_D66B1[slot*572] = the facing-0/pose-0 sprite) walks the span
    // headers and copies the span payload bytes into unk_F8A88 in stream order. The running count
    // dx (word) is checked after each run (4*n_dword via repe movsd, then n_tail via repe movsb):
    // when a run would reach 0x100 it is dropped and the copy ends, so the count stops at a span
    // boundary (<= 255) instead of always filling 255 pixels. The returned di is the particle
    // count, and particle i's colour is unk_F8A88[i] (loc_465CD: `mov al, unk_F8A88[ecx]`).
    // The `cmp ax,100h / jg loc_46708` particle-skip branch is unreachable because of that clamp.
    std::vector<uint8_t> colors;
    if (f0) {
        uint16_t dx = 0;                               // xor dx, dx
        for (const NC2Span& sp : f0->spans) {
            const uint16_t dw = (uint16_t)((uint16_t)sp.dwords * 4u);
            if ((uint16_t)(dx + dw) >= 0x100) break;   // add dx,cx; cmp dx,100h; jl ok
            dx = (uint16_t)(dx + dw);                  // dword run copied (repe movsd)
            const uint16_t tl = sp.tail;
            if ((uint16_t)(dx + tl) >= 0x100) break;   // add dx,cx; cmp dx,100h; jl ok
            dx = (uint16_t)(dx + tl);                  // tail run copied (repe movsb)
        }
        const size_t n = std::min<size_t>(dx, f0->payload.size());
        colors.assign(f0->payload.begin(), f0->payload.begin() + (std::ptrdiff_t)n);
    }
    const bool particles = !colors.empty();
    if (battle_trace_)
        fprintf(stderr, "COMBAT: play death: unit %d (type %d) particles=%zu\n",
                U.id, U.sprite_type, colors.size());
    // word_F8D88/F8B88/F8F88/F8328/F8528 are 16-bit in the original.
    struct P { uint16_t x = 0, y = 0, vx = 0, vy = 0, g = 0; uint8_t bg = 0; };
    std::vector<P> ps;
    if (particles) {
        int cx, cy; unit_screen_center(U, cx, cy);        // sub_135EB
        const uint16_t base_x = (uint16_t)(cx + f0->x_off); // byte_D66AC[slot*572]
        const uint16_t base_y = (uint16_t)(cy + f0->y_off); // byte_D66AD[slot*572]
        ps.resize(colors.size());
        for (size_t i = 0; i < ps.size(); i++) {
            P& p = ps[i];
            p.vx = (uint16_t)combat_rand(6);              // word_F8D88 = rand(6)
            p.vy = (uint16_t)combat_rand(12);             // word_F8B88 = rand(0Ch)
            const int r = combat_rand(4);
            if (r == 0) p.vx = (uint16_t)(p.vx + 4);      // add word_F8D88, 4
            else if (r == 2) p.vy = (uint16_t)(p.vy + 8); // add word_F8B88, 8
            if (combat_rand(2) == 0)                      // loc_464DE: conditional sign flip only
                p.vx = (uint16_t)(0u - (uint32_t)p.vx);
            p.g = 1;                                      // loc_46502: word_F8F88 = 1 (both paths)
            p.x = (uint16_t)(base_x + combat_rand(0x18));
            p.y = (uint16_t)(base_y + combat_rand(0x18));
        }
    }
    game_timer_set(5);
    reset_unit_pose(U);                                    // sub_12124
    // G2_DUMP_DEATH=<path>: dump the first rotation frame, the first debris frame and the final
    // debris frame as PGM for verification.
    const char* dump_death = getenv("G2_DUMP_DEATH");
    auto dump_death_frame = [&](const char* tag) {
        if (!dump_death || !*dump_death) return;
        uint8_t* buf = video_.get_backbuffer();
        if (!buf) return;
        char name[512];
        snprintf(name, sizeof(name), "%s.%s.pgm", dump_death, tag);
        if (!DevUtil::dump_pgm_gray(name, buf, SCREEN_W, SCREEN_H)) return;
        fprintf(stderr, "COMBAT: death dump %s -> %s\n", tag, name);
    };
    // sub_44D89(U) registers the unit in the dword_F9F08 highlight list, so sub_44DCC in sub_454D5
    // redraws the rotating unit every frame (above spell effects and dimming, below the HUD).
    // sub_44D81 removes it after the loop.
    battle_highlight_add(unit_index);
    for (int b = 0; b < 0x10 && !should_exit_ && !skip_cutscene_; b++) {
        U.facing = (int8_t)((U.facing + 1) & 3);           // rotation
        present_cutscene_frame();                          // sub_45559
        wait_game_tick();
        if (b == 0x0C) sfx(0x1B);
        if (b == 0) dump_death_frame("rot");
    }
    // sub_44D81 + sub_11EE4(x,y,U): leave the highlight list and release the tile occupancy, so
    // the unit is no longer drawn.
    battle_highlight_pop();
    U.active = false;
    battle_wc1_occupancy_preserve_or_close("unit death/removal");
    present_cutscene_frame();                               // sub_45559 (static background)
    game_timer_set(3);                                      // sub_1033B(3)
    uint8_t* bb = video_.get_backbuffer();
    for (int step = 0; step < 0x1E && !should_exit_ && !skip_cutscene_; step++) {
        // 30-frame debris loop: the original does not redraw the world here. It saves each
        // covered background pixel (sub_5EB27), writes the particle colour (sub_5EB1F), presents
        // (sub_5E9E8), waits (sub_499E4), restores the saved pixels in reverse, then advances
        // the 16-bit particle state.
        int drawn = 0;
        for (size_t i = 0; i < ps.size(); i++) {
            P& p = ps[i];
            // mov ax,[x]; sub eax,10h; cmp ax,120h; jnb / same for y-5 < 0B2h
            if ((uint16_t)(p.x - 0x10) >= 0x120) continue;
            if ((uint16_t)(p.y - 5) >= 0xB2) continue;
            if (bb) {
                const size_t off = (size_t)p.y * SCREEN_W + p.x;
                p.bg = bb[off];                             // sub_5EB27(x, y) -> unk_F81E0[i]
                bb[off] = colors[i];                        // sub_5EB1F(x, y, unk_F8A88[i])
            }
            drawn++;
        }
        if (step == 0) {
            if (battle_trace_)
                fprintf(stderr, "COMBAT: death particles on screen: %d/%zu\n", drawn, ps.size());
            dump_death_frame("parts");
        }
        video_.present();                                   // sub_5E9E8
        if (step == 0x1D) dump_death_frame("after");        // last displayed debris frame
        wait_game_tick();                                   // sub_499E4
        for (int i = (int)ps.size() - 1; i >= 0; --i) {     // restore saved pixels in reverse order
            P& p = ps[(size_t)i];
            if ((uint16_t)(p.x - 0x10) >= 0x120) continue;
            if ((uint16_t)(p.y - 5) >= 0xB2) continue;
            if (bb) bb[(size_t)p.y * SCREEN_W + p.x] = p.bg; // sub_5EB1F(x, y, saved bg)
        }
        for (P& p : ps) {                                   // x+=vx; y-=vy(old); vy-=g (16-bit)
            p.x = (uint16_t)(p.x + p.vx);
            p.y = (uint16_t)(p.y - p.vy);
            p.vy = (uint16_t)(p.vy - p.g);
        }
    }
}

// ==== Battle tick engine: sub_19652 / sub_19D53 / sub_19F5D / sub_197CA ====

// sub_19652: reset the battle state. sub_4FD25 calls it BEFORE loading the scenario
// (sub_4F85C).
//   loc_19658 empties the dword_F041C list through _nfree_ (the player wait queue).
//   dword_F0414 = 0 (queue tail)   dword_F0418 = 0 (battle time)   dword_74134 = -1 (sequence trigger off)
//   byte_74138 = 0x0A (turn length) word_F0424 = 0                 dword_F0410 = 0
//   word_F0420 = 0                  word ptr dword_F0426 = 0        word_F0422 = 0
//   byte_F042E = 0
// dword_75008 (overlay), word_789A4 (pause cooldown) and byte_FDF84/word_FDF82 (clock) are
// left untouched.
void CombatII::battle_reset() {
    battle_load_item_table();   // sub_18115 (once before battle entry)
    battle_ready_queue_.clear();
    // sub_19652 leaves dword_F0648 and dword_F0B8A+2 untouched; the port therefore keeps the
    // last battle's values too (F0648[0] survives a zero count, loc_1F9B7).
    battle_attack_cancel();
    battle_move_cancel();
    battle_magic_select_ = false;
    battle_item_select_ = false;
    battle_weapon_select_ = false;
    battle_magic_pending_r_ = -1;
    battle_magic_aim_ = MagicAimMode::None;
    battle_magic_confirm_ = false;
    battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
    battle_item_pending_dx_ = -1;
    // sub_18539 (F0382 clear) runs when the scenario loads (sub_4ED18), so battle_reset
    // (sub_19652) leaves it alone; battle_tile_load_events() fills tile events from
    // sce_raw_. Only the cursor (F040E) is reset - slots/events stay with the loader.
    battle_search_cursor_ = 0;
    battle_player_diffusion_.clear();
    battle_player_diffusion_valid_ = false;
    battle_range_e8_.clear();
    // sub_19652 clears only `word ptr dword_F0426` (the ready-queue count). The queue clear
    // above is that store; `dword_F0426+2` (the TP baseline) is deliberately left untouched
    // by the original reset, so battle_ai_gauge_baseline_ is not zeroed here.
    battle_hostility_inverted_ = false;
    for (CombatUnitPlacement& u : units_) u.battle_gauge = 0;
    battle_time_ = 0;
    battle_tick_tail_pending_ = false;   // no cutscene tick is outstanding after sub_19652
    battle_hud_time_ = 0;      // bottom time gauge value (sub_44EB0)
    script_seq_ = -1;
    hud_time_divisor_ = 0x0A;
    battle_scan_group_ = 0;
    battle_scan_unit_ = -1;
    battle_scan_next_key_ = ~0ull;
    battle_list_seq_counter_ = 0;
    for (CombatUnitPlacement& lu : units_) lu.list_seq = 0;
    battle_ai_acted_ = 0;
    battle_scan_active_ = 0;
    battle_state_ = 0;
    battle_free_wait_ = false;
    battle_free_hover_ = -1;
    battle_free_cycle_ = 0;
    battle_ai_config_direct_ = false;
    battle_simple_ring_ = false;
    battle_move_var18_ = 10;
    battle_player_unit_ = -1;
    battle_used_bits_ = 0;
    battle_var24_action_end_ = false;
    // sub_4FE74 (55B59+3A, battle init): reads the four game.cfg bytes in order:
    //   read(1) -> word_FDAEA (instant camera) -> sub_10D9A(FDAEA != 0 ? 8 : 4)
    //   read(1) -> word_FDAE8 (music), read(1) -> word_FDAE6 (sound effects)
    //   read(1) -> speed (low byte of dword var_10), clamped to 2..0x1E by
    //   `cmp bx,2 jl -> 2` / `cmp bx,1Eh jle keep`, then sub_1A116 -> byte_74138.
    // byte_74138 is both the turn period ((time+1) % byte_74138) and the divisor of the
    // bottom time gauge (sub_44EB0). The shipped game.cfg is all zero, so the original
    // clamps to 2: the gauge moves between 0 and 1 pip and a turn comes every 2 ticks.
    {
        battle_instant_camera_ = false;
        int cfg_speed = 0;
        std::string cfg = game_path("game.cfg");
        if (!file_exists(cfg.c_str())) cfg = game_path("GAME.CFG");
        if (FILE* fp = cfg.empty() ? nullptr : fopen(cfg.c_str(), "rb")) {
            uint8_t b[4] = {};
            const size_t got = fread(b, 1, sizeof(b), fp);
            // Each field is a 1-byte read (a word read of the first two bytes misreads FDAEA).
            if (got >= 1) battle_instant_camera_ = b[0] != 0;                 // word_FDAEA
            // sub_4FE74 reads music/sfx here too. sub_4FF8E now writes game.cfg on module
            // exit, so apply them to keep the system-menu toggles across battles.
            if (got >= 2) battle_music_on_ = b[1] != 0;                      // word_FDAE8
            if (got >= 3) battle_sfx_on_ = b[2] != 0;                        // word_FDAE6
            if (got >= 4) cfg_speed = b[3];                                  // speed
            fclose(fp);
        }
        if (std::getenv("G2_INSTANT_CAMERA") != nullptr) battle_instant_camera_ = true;
        battle_scroll_speed_ = battle_instant_camera_ ? 8 : 4; // sub_10D9A(ax)
        if (cfg_speed < 2 || cfg_speed > 0x1E) cfg_speed = 2;   // sub_4FE74 loc_4FEF9 clamp
        hud_time_divisor_ = cfg_speed;                          // sub_1A116 -> byte_74138
        battle_turn_interval_ = cfg_speed;
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: reset (sub_19652) time=0 seq=-1 divisor=%d state=0 instant_cam=%d music=%d sfx=%d\n",
                (int)hud_time_divisor_, battle_instant_camera_ ? 1 : 0,
                battle_music_on_ ? 1 : 0, battle_sfx_on_ ? 1 : 0);
}

// sub_4FF8E (sub_55EBC+93): open game.cfg with Watcom mode 0x202 (O_RDWR|O_BINARY, no
// O_CREAT) and write four bytes from the file start: word_FDAEA (instant camera), word_FDAE8
// (music), word_FDAE6 (sfx), then sub_1A11C -> byte_74138 (turn interval / time-gauge divisor).
// The original's open_ fails when game.cfg is absent (sub_4976F prints "Missed!").
void CombatII::battle_write_game_cfg_4ff8e() {
    std::string path = game_path("game.cfg");
    if (path.empty()) path = std::string(GAME_DATA_DIR) + "/game.cfg";
    FILE* f = fopen(path.c_str(), "r+b");                 // 0x202 keeps the remaining 6 bytes
    if (!f) {
        fprintf(stderr, "COMBAT: warning: cannot write game.cfg (%s)\n", path.c_str());
        return;
    }
    const uint8_t b[4] = {
        (uint8_t)(battle_instant_camera_ ? 1 : 0),           // word_FDAEA low byte
        (uint8_t)(battle_music_on_ ? 1 : 0),                 // word_FDAE8
        (uint8_t)(battle_sfx_on_ ? 1 : 0),                   // word_FDAE6
        (uint8_t)hud_time_divisor_                           // sub_1A11C (byte_74138)
    };
    const bool ok = fwrite(b, 1, sizeof(b), f) == sizeof(b);
    fclose(f);
    if (!ok) fprintf(stderr, "COMBAT: warning: game.cfg write failed (%s)\n", path.c_str());
    else if (battle_trace_)
        fprintf(stderr, "COMBAT: game.cfg write (sub_4FF8E) instant=%d music=%d sfx=%d turn=%d\n",
                (int)b[0], (int)b[1], (int)b[2], (int)b[3]);
}

// sub_18115: reads the first 0x1FF8 bytes of ITEM.DAT into unk_EDD88 (124 records of
// 66 bytes = the 0x7C entries of item.spr). The table is not stored in COMBATII.EXE
// (object 2 BSS), so it is read at runtime. Without the file the table stays empty and
// battle_lookup_184a4 returns 0 (no equipment bonus).
void CombatII::battle_load_item_table() {
    if (battle_item_table_tried_) return;
    battle_item_table_tried_ = true;
    constexpr size_t kBytes = 0x1FF8;
    std::string path = game_path("ITEM.DAT");
    if (!file_exists(path.c_str())) path = game_path("item.dat");
    if (!file_exists(path.c_str())) path = file_find_case_insensitive(GAME_DATA_DIR, "ITEM.DAT");
    FILE* fp = path.empty() ? nullptr : fopen(path.c_str(), "rb");
    if (!fp) {
        fprintf(stderr, "COMBAT: warning: ITEM.DAT not found - continuing without equipment bonuses (unk_EDD88)\n");
        return;
    }
    battle_lookup_table_.assign(kBytes, 0);
    const size_t got = fread(battle_lookup_table_.data(), 1, kBytes, fp);
    fclose(fp);
    fprintf(stderr, "COMBAT: ITEM.DAT loaded (%zu bytes, %zu records)\n", got, got / 66);
}

// SCE/VM classification needs the original's effective [+0x0E]. Outer groups 1..3 and
// non-zero Spawn values are kept in memory_army; group-0/raw-zero remaps and the VM
// Faction path fall back to raw+1, so equality with the original is not guaranteed there.
bool CombatII::battle_unit_is_player(const CombatUnitPlacement& u) const {
    return battle_effective_army(u) == 1 && u.auto_battle == 0 && (u.combat_flags_1e & 0x10) == 0;
}

bool CombatII::battle_unit_is_ai_controlled(const CombatUnitPlacement& u) const {
    // ASM uses effective memory army>1, auto byte!=current scheduler BL, or [+0x1E]&0x10.
    // The port uses modeled effective army and retains its coarse auto-byte test; unknown remaps
    // fall back to raw+1.
    return battle_effective_army(u) > 1 || u.auto_battle != 0 || (u.combat_flags_1e & 0x10) != 0;
}

// sub_19892: buff/ailment duration timer. When [+15h] != 0 it walks the +16h/+18h/+1Ah/
// +1Ch words, and when [+1Eh] != 0 the five words +1Fh..+27h. A word that reaches 0
// clears the matching bit (unk_74139 for +15h, unk_7413D for +1Eh) and becomes 0xFFFF;
// a positive value is decremented. When the barrier ([+1Eh]&40h) expires, the original
// restores the [+60h] image slot from the [+5Fh] high word (character type); the port
// keys its NC2 cache by type, so it only restores slot_hint.
void CombatII::battle_status_timer_19892(CombatUnitPlacement& u) {
    if (u.combat_flags_15 != 0) {
        uint16_t* words[4] = { &u.buff_16, &u.buff_18, &u.buff_1a, &u.buff_1c };
        for (int i = 0; i < 4; ++i) {
            uint16_t v = *words[i];
            if (v == 0) {
                u.combat_flags_15 = (uint8_t)(u.combat_flags_15 & kStatusBuffClearMask[i]);
                *words[i] = 0xFFFF;
            } else if ((int16_t)v > 0) {
                *words[i] = (uint16_t)(v - 1);
            }
        }
    }
    if (u.combat_flags_1e != 0) {
        uint16_t* words[5] = { &u.ail_1f, &u.ail_21, &u.ail_23, &u.ail_25, &u.ail_27 };
        for (int i = 0; i < 5; ++i) {
            uint16_t v = *words[i];
            if (v == 0) {
                if (u.combat_flags_1e & 0x40) {
                    // sub_1198D([+5Fh]>>16): restore the original image slot. The port keys
                    // its NC2 cache by type, so only the slot number returns to that type.
                    u.slot_hint = battle_image_slot(u.sprite_type);
                }
                u.combat_flags_1e = (uint8_t)(u.combat_flags_1e & kStatusAilClearMask[i]);
                *words[i] = 0xFFFF;
            } else if ((int16_t)v > 0) {
                *words[i] = (uint16_t)(v - 1);
            }
        }
    }
}

// sub_1992D: ATB/damage handling for poison and slow. Returns 1 to add the hit to the
// on-screen damage list (F0648).
//   [+25h] % 10 == 0 with [+1Eh]&20h (poison) re-rolls the status with sub_499BD(6).
//   [+1Eh]&2 (sleep/paralysis) forces [+56h]=0 every tick; otherwise &4 with [+1Fh]&1
//   and 0<[+56h]<FFh decrements it by 1. [+56h] != FFh (not ready) returns -1.
//   When ready, &1/&4 damage is (100-[+59h])*1500/100 times the sub_1762C adjustment,
//   and &80h adds 800. Damage is subtracted from [+48h] at once and, if inside the
//   viewport, queued for the damage numbers (deaths go through sub_1ED90).
int CombatII::battle_status_ailment_1992d(int unit_index, int slot, int* out_damage) {
    if (out_damage) *out_damage = 0;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    CombatUnitPlacement& u = units_[(size_t)unit_index];
    // [+23h]>>16 = [+25h] (high word of the dword at +23h)
    if ((u.ail_25 % 10) == 0 && (u.combat_flags_1e & 0x20)) {
        const int r = combat_rand(6);
        if (r < 3) {
            u.ail_1f = 0x32;
            u.combat_flags_1e = (uint8_t)(u.combat_flags_1e & 0xF8);
        } else if (r == 5) {
            u.ail_27 = 0x32;
        } else {
            // [+1Bh + ax*2]: ax=3 -> +21h, ax=4 -> +23h
            if (r == 3) u.ail_21 = 0x32; else u.ail_23 = 0x32;
        }
        u.combat_flags_1e = (uint8_t)(u.combat_flags_1e | kStatusAilReapplyMask[r & 7]);
    }
    if (u.combat_flags_1e & 0x02) {
        u.battle_gauge = 0;                              // sleep/paralysis: gauge 0 every tick
    } else if ((u.combat_flags_1e & 0x04) && (u.ail_1f & 0x01) &&
               u.battle_gauge > 0 && u.battle_gauge < 0xFF) {
        --u.battle_gauge;                                // slow: gauge decremented by 1
    }
    if (u.battle_gauge != 0xFF) return -1;               // not ready to act

    int damage_class = -1;
    int damage = 0;
    if (u.combat_flags_1e & 0x01) {
        damage_class = 0;
        damage = (100 - (int)u.combat_def59) * 0x5DC / 100;
    } else if (u.combat_flags_1e & 0x04) {
        damage_class = 2;
        damage = (100 - (int)u.combat_def59) * 0x5DC / 100;
    }
    if (damage_class != -1) {
        const int adjust = battle_damage_adjustment(u, damage_class); // sub_1762C
        damage = damage * adjust / 10;
    }
    if (u.combat_flags_1e & 0x80) damage += 0x320;       // curse: extra damage
    if (damage == 0) return -1;

    const int old_raw = battle_hp_raw(u);
    const int new_raw = old_raw - damage;
    // sub_1992D does `sub [ecx+48h],esi` and leaves the negative value in place (no clamp).
    if (new_raw <= 0) { u.hp = 0; u.hp_deficit = -new_raw; }
    else {
        const int new_hp = (new_raw + 99) / 100;
        u.hp = new_hp;
        u.hp_deficit = new_hp * 100 - new_raw;
    }
    if (out_damage) *out_damage = damage;
    // ASM 14282..14296: `add eax,0Dh; cmp edx,eax; jg` -> x,y <= cam+13 (14 tiles, both ends
    // included).
    const bool inside = (u.x >= cam_tile_x_ && u.x <= cam_tile_x_ + 13 &&
                         u.y >= cam_tile_y_ && u.y <= cam_tile_y_ + 13);
    if (battle_trace_) {
        fprintf(stderr, "COMBAT: status damage unit=%d id=%d class=%d raw %d->%d dmg=%d slot=%d%s\n",
                unit_index, u.id, damage_class, old_raw, new_raw, damage, slot,
                inside ? "" : " (outside viewport)");
    }
    if (!inside) return -1;
    // ASM 14293..14303: 45BFB (digits, y, and the [65h]/[66h] clear) runs here, in the ATB
    // pass, before 45ED2. It must not be deferred: a later terrain 46359 (slot 0) overwrites
    // the same global slot buffer before sub_19AEF animates the status numbers.
    battle_dmg_45bfb(unit_index, slot, damage);
    setup_knockback_hit(u, u.facing & 3);        // sub_45ED2 (direction [+63h])
    return 1;
}

// sub_19AEF second half: when the F0648 damage list is non-empty, plays the 25-frame
// damage number/shake animation and then lets sub_1ED90 kill units with HP <= 0.
// The damage itself was already applied by sub_1992D.
void CombatII::battle_status_damage_anim(const std::vector<std::pair<int,int>>& targets) {
    if (targets.empty()) return;
    if (!small_font_tried_) load_small_font();
    struct Popup {
        int idx;
        int slot;                       // F0648 index passed to sub_45F29
    };
    std::vector<Popup> pops;
    int slot = 0;
    for (const auto& t : targets) {
        const int ti = t.first;
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        // sub_45BFB already ran in sub_1992D, when the slot number was assigned. Keeping the
        // write there preserves the global-slot overwrite order (a later terrain 46359 uses
        // slot 0) before this animation draws the slots.
        pops.push_back({ti, slot++});
    }
    const bool damage_small_font = small_font_loaded_;
    game_timer_set(3);
    for (int f = 0; f < 0x19 && !should_exit_ && !skip_cutscene_; ++f) {
        // sub_45F29(unit, edx = F0648 slot, bx = frame): shake and hit pose before the digits.
        for (auto& p : pops) {
            if ((size_t)p.idx >= units_.size()) continue;
            apply_knockback_hit(units_[(size_t)p.idx], p.slot, f);
            battle_dmg_45ccb_step(p.slot, f);        // sub_45CCB y animation
        }
        render_battle_frame();
        for (auto& p : pops)
            battle_dmg_45ccb_draw(p.idx, p.slot, damage_small_font); // sub_45CCB digits
        render_overlay();
        video_.present();
        wait_game_tick();
    }
    for (const auto& t : targets) {
        if (t.first < 0 || (size_t)t.first >= units_.size()) continue;
        reset_unit_pose(units_[(size_t)t.first]);            // sub_12124
    }
    // sub_1ED90 (ASM 14507 calls it with eax=0): all four army chains, killer null.
    battle_spell_1ed90_settle(-1);
}

// ---- sub_1767E / 176F1 / 1796B / 184F9 / 17A20: level-up and kill rewards ----
// sub_1767E(unit, stat): growth test. For stat 0..3 it returns 1 when the level is a
// multiple of the table value; stat 4/5 returns 15-3*(value-1); stat >= 6 returns 0.
int CombatII::battle_growth_1767e(const CombatUnitPlacement& u, int stat) const {
    if (u.combat_class >= 0x3F) return 1;                    // cmp [eax+11h],3Fh; jb
    if (stat < 0 || stat > 9) return 0;
    const int cls = (int)u.combat_class;
    if (cls >= (int)(sizeof(kLevelGrowthTable) / sizeof(kLevelGrowthTable[0]))) return 0;
    const int val = (int)kLevelGrowthTable[cls][stat];
    if (val == 0) return 0;                                  // test ax,ax; jz loc_176DA
    if (stat > 3) return 15 - 3 * (val - 1);                 // dec eax; imul 3; 0Fh-
    const int level = (int)u.combat_level_2b;
    return (level % val) == 0 ? 1 : 0;                       // idiv; test edx,edx; jz 1
}

// sub_184F9(unit, column): signed-byte ITEM.DAT column sum over the three equipment
// slots ([5Bh]/[5Ah]/[5Dh]).
int CombatII::battle_item_col_sum(const CombatUnitPlacement& u, int column) const {
    const int b = (int)(int8_t)battle_lookup_184a4((int)u.combat_type_5b, column);
    const int a = (int)(int8_t)battle_lookup_184a4((int)u.combat_type_5a, column);
    const int d = (int)(int8_t)battle_lookup_184a4((int)u.combat_type_5d, column);
    return d + b + a;                                        // ASM: [5Bh]+[5Ah]+[5Dh]
}

// sub_176F1(unit, stat): weapon/magic growth counter. Returning false stops the
// 6..0x11 loop in sub_17A20.
//   stat 0..9     : [+3F] += 10 when unk_72090[class*10+stat] != 0.
//   stat 0x0A     : [+3F] += 10 for class 0x2F/0x30 only; otherwise the magic-charge
//                   path below with a table index of -1.
//   stat 0xB..0x11: [+3E] += 10 when unk_72310[class*7+slot]-1 > [+2E+slot].
//   [+3F] >= 100  : stat 6..0x0A raises one weapon count (+38/+3A/+39/+3B/+3C), resets
//                   [+3F] and returns true. Otherwise, when [+3E] >= 100, raises one
//                   magic charge (+2E+slot), resets [+3E] and returns false.
bool CombatII::battle_growth_176f1(CombatUnitPlacement& u, int stat) {
    if (u.combat_class >= 0x3F) return false;                // loc_17723
    const int cls = (int)u.combat_class;
    if (stat <= 9) {
        if (cls >= (int)(sizeof(kLevelGrowthTable) / sizeof(kLevelGrowthTable[0]))) return true;
        if (kLevelGrowthTable[cls][stat] == 0) return true;  // loc_178A2
        u.growth_3f = (uint8_t)(u.growth_3f + 10);           // loc_17751
    } else if (stat == 0x0A && (cls == 0x2F || cls == 0x30)) {
        u.growth_3f = (uint8_t)(u.growth_3f + 10);           // loc_17751
    } else if (stat >= 0x0A) {
        const int slot = stat - 0x0B;                        // -1..6
        int cap = 0;
        if (cls < (int)(sizeof(kSpellGrowthTable) / sizeof(kSpellGrowthTable[0]))) {
            cap = (slot >= 0) ? (int)kSpellGrowthTable[cls][slot]
                              : (cls > 0 ? (int)kSpellGrowthTable[cls - 1][6] : 0);
        }
        const int have = (slot >= 0)
                             ? (int)u.spell_charge_2e[slot]
                             : (int)u.hit_seq_2d;            // [+2Dh] (-1 index of stat 0x0A)
        if (cap - 1 > have) {                                // dec ebx; cmp ebx,eax; jle
            u.combat_stat_3e = (uint8_t)(u.combat_stat_3e + 10);
            // ASM 11057..11065: `add cl,0Ah; mov [ebp+3Eh],cl; cmp cl,64h; jb loc_17723`
            // -> below 100 it returns eax=0 here (breaks the 6..0x11 loop in sub_17A20).
            if (u.combat_stat_3e < 100) return false;
        }
    }
    // loc_177AD
    if (u.growth_3f >= 100) {
        bool raised = false;
        switch (stat - 6) {                                  // off_176DD (stat 6..0Ah)
            case 0: if (u.weap_cnt_38 < 7) { u.weap_cnt_38++; raised = true; } break;
            case 1: if (u.weap_cnt_3a < 4) { u.weap_cnt_3a++; raised = true; } break;
            case 2: if (u.weap_cnt_39 < 4) { u.weap_cnt_39++; raised = true; } break;
            case 3: if (u.weap_cnt_3b < 4) { u.weap_cnt_3b++; raised = true; } break;
            case 4: if (u.weap_cnt_3c < 6) { u.weap_cnt_3c++; raised = true; } break;
            default: break;
        }
        if (raised && battle_trace_)
            fprintf(stderr, "COMBAT: weapon level up unit=%d stat=%d wc=(%u,%u,%u,%u,%u)\n",
                    u.id, stat, (unsigned)u.weap_cnt_38, (unsigned)u.weap_cnt_39,
                    (unsigned)u.weap_cnt_3a, (unsigned)u.weap_cnt_3b, (unsigned)u.weap_cnt_3c);
        u.growth_3f = 0;                                     // loc_1789E
        return true;                                         // loc_178A2
    }
    // loc_178B0
    if (u.combat_stat_3e < 100) return true;
    const int slot = stat - 0x0B;
    if (slot >= 0 && slot < 7)
        u.spell_charge_2e[slot] = (uint8_t)(u.spell_charge_2e[slot] + 1);
    else
        u.hit_seq_2d = (uint8_t)(u.hit_seq_2d + 1);
    const int charged = (slot >= 0 && slot < 7) ? (int)u.spell_charge_2e[slot]
                                                : (int)u.hit_seq_2d;
    u.combat_stat_3e = 0;                                    // mov byte ptr [ebp+3Eh],0
    if (battle_trace_)
        fprintf(stderr, "COMBAT: magic charge up unit=%d stat=%d slots=%u,%u,%u,%u,%u,%u,%u\n",
                u.id, stat, (unsigned)u.spell_charge_2e[0], (unsigned)u.spell_charge_2e[1],
                (unsigned)u.spell_charge_2e[2], (unsigned)u.spell_charge_2e[3],
                (unsigned)u.spell_charge_2e[4], (unsigned)u.spell_charge_2e[5],
                (unsigned)u.spell_charge_2e[6]);
    // loc_178B0 message: word_FA784 = 0Ah + <name[stat-0Bh]> + aIbIVeW + itoa(charge) + aPscb,
    // then sub_482A5(ebp, word_FA784). The 5-byte names are the local copy of dword_17493
    // (COMBATII.EXE 0x17493). stat 0Ah gives slot -1, which indexes one entry before that
    // copy in the original (a stack overread); no name is reproduced for it.
    static const char* const kSpellNames[7] = {
        "\xD1\xC1\xB5\x71", "\xA7\xB7\xD0\x65", "\xB8\xE5\x89\x62", "\xD2\x41\xA5\xA2",
        "\xA5\xA1\xB9\xA1", "\xAD\xA1\xD1\xC5", "\xB4\x71\xD3\x62",
    };
    std::string msg = "\n";                                 // word_76E60
    if (slot >= 0 && slot < 7) msg += kSpellNames[slot];
    msg += "\x89\x81\xB5\x69 \xA2\x85\xB8\x77 ";            // aIbIVeW ("magic level ")
    msg += std::to_string(charged);                          // itoa_(al, 10)
    msg += " \xAF\x73\x97\x62!";                             // aPscb
    battle_unit_message(u, msg);                             // sub_482A5(ebp, word_FA784)
    if (should_exit_) return false;
    return false;                                            // loc_17723
}

// sub_1796B(unit): recompute attack/defence/TP/def59 after a level-up. Does nothing when
// [77h] is set.
void CombatII::battle_recalc_stats_1796b(CombatUnitPlacement& u) {
    if (u.stored_77) return;                                 // cmp dword ptr [eax+77h],0
    const int cls = (int)u.combat_class;
    u.combat_value_44 = (int16_t)(uint16_t)u.combat_str_40;  // mov [44h],[40h]
    const int wc = weapon_class(u);
    if (wc == 0 || wc == 6) {
        u.combat_value_44 = (int16_t)(u.combat_value_44 * 2); // add eax,eax
    } else {
        u.combat_value_44 = (int16_t)(u.combat_value_44 +
            (int8_t)battle_lookup_184a4((int)u.combat_type_5b, 0x2C));
    }
    const int def_base = (cls >= 0 && cls < (int)(sizeof(kLevelDefBase) / sizeof(kLevelDefBase[0])))
                             ? (int)kLevelDefBase[cls] : 0;
    u.combat_value_46 = (int16_t)(def_base + battle_item_col_sum(u, 0x2D));
    const int speed_base = (cls >= 0 && cls < 192)
                               ? (int)(kClass71B68[cls][4] | (kClass71B68[cls][5] << 8)) : 0;
    int v54 = (int)(uint8_t)(u.combat_value_42 & 0xFF) + speed_base;
    if ((int16_t)v54 < 0x3C) v54 = 0x3C;
    u.combat_value_54 = (int16_t)v54;
    int def59 = ((cls >= 0 && cls < (int)(sizeof(kLevelDef59Base) / sizeof(kLevelDef59Base[0])))
                     ? (int)kLevelDef59Base[cls] : 0) + battle_item_col_sum(u, 0x2F);
    u.combat_def59 = (uint8_t)def59;                         // add al,dl (byte wrap)
    if (battle_trace_)
        fprintf(stderr, "COMBAT: recalc unit=%d class=%d atk=%d def=%d speed54=%d def59=%u (sub_1796B)\n",
                u.id, cls, (int)u.combat_value_44, (int)u.combat_value_46,
                (int)u.combat_value_54, (unsigned)u.combat_def59);
}

// sub_17A20(unit, victim): kill EXP/money and level-up. victim == -1 only runs the
// level-up check.
//   EXP = (victim[+2B]-killer[+2B]+1)*10, or 5 for a negative difference, capped by the
//   remaining EXP (100-[+3D]). Level 99 gains neither EXP nor money. The message and the
//   money are granted only when [+0E] == 1 (player army). Reaching [+3D] == 100 raises
//   the level and runs sub_1767E(0..5) / sub_176F1(6..0x11) / sub_1796B.
void CombatII::battle_gain_exp(int unit_index, int victim_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    CombatUnitPlacement& u = units_[(size_t)unit_index];
    if (u.combat_class == 0xA1) return;                      // cmp byte [eax+11h],0A1h
    // With a stored [77h] record the progress accumulates there and only EXP/level are
    // copied back to the real unit.
    CombatUnitPlacement* prog = u.stored_77 ? u.stored_77.get() : &u;
    if (u.stored_77) {                                       // 17A30..17A4C: [77h][0]=[0], [77h][1]=[1]
        prog->x = u.x;                                       // mov al,[eax]; mov [edx],al
        prog->y = u.y;                                       // mov al,[eax+1]; mov [edx+1],al
    }
    const CombatUnitPlacement* victim = nullptr;
    if (victim_index >= 0 && (size_t)victim_index < units_.size() &&
        victim_index != unit_index)
        victim = &units_[(size_t)victim_index];

    int gained = 0;
    if (victim) {
        int diff = (int)victim->combat_level_2b - (int)prog->combat_level_2b; // [2Bh] difference
        gained = diff < 0 ? 5 : (diff + 1) * 10;
        const int room = 100 - (int)prog->exp_3d;            // 100-[+3D]
        if (gained > room) gained = room;                    // cmp eax,64h; jle
        if (prog->combat_level_2b == 99) {                   // cmp [2Bh],63h
            prog->exp_3d = 0;
            gained = 0;
        }
        if (battle_effective_army(*prog) == 1) {             // cmp byte [ebp+0Eh],1 - ebp already points at [77h]
            const unsigned money = (unsigned)victim->reward_money_85;
            // word_FA784 = unk_76E94 + itoa(exp) + aBcb + ltoa(money) + aEldBcb
            // (dasm 17AB7..17B32):
            //   unk_76E94 = 0A 89 77 D0 F1 C3 A1 20 00           "\n<EXP label> "
            //   aBcb      = 20 D2 42 97 62 21 0A 00               " <gained>!\n"
            //   aEldBcb   = 20 45 4C 44 20 D2 42 97 62 21 00       " ELD <gained>!"
            std::string msg = "\n\x89\x77\xD0\xF1\xC3\xA1 ";
            msg += std::to_string((unsigned)gained);         // itoa_(gained, 10)
            msg += " \xD2\x42\x97\x62!\n";
            msg += std::to_string(money);                    // ltoa_(victim[85h], 10)
            msg += " ELD \xD2\x42\x97\x62!";
            battle_unit_message(*prog, msg);                 // sub_482A5(ebp, word_FA784)
            if (should_exit_) return;
            if (fdf85_word_ < 100)                           // dword_FE36F[word_FDF85] += ax
                battle_stash_money_[fdf85_word_] += money;
            if (battle_trace_)
                fprintf(stderr, "COMBAT: kill reward unit=%d victim=%d exp=%d money=%u stash=%u total=%u msg='%s'\n",
                        u.id, victim->id, gained, money, (unsigned)fdf85_word_,
                        (unsigned)battle_stash_money_[fdf85_word_ < 100 ? fdf85_word_ : 0],
                        Font::johab_to_utf8(msg).c_str());
        }
    }
    prog->exp_3d = (uint8_t)(prog->exp_3d + gained);         // add [ebp+3Dh],al
    if (prog->exp_3d != 100) {
        if (prog && prog != &u) u.exp_3d = prog->exp_3d;     // [77h] -> copy back to the unit
        return;
    }

    // ---- level up ----
    prog->combat_level_2b = (uint8_t)(prog->combat_level_2b + 1); // inc byte [2Bh]
    prog->exp_3d = 0;                                        // mov byte [3Dh],0
    if (battle_trace_)
        fprintf(stderr, "COMBAT: LEVEL UP unit=%d victim=%d -> level=%u\n",
                u.id, victim ? victim->id : -1, (unsigned)prog->combat_level_2b);
    // ASM 11404..11425: "\n LEVEL " + tens digit (a space below 10) + ones digit +
    // " rose." in JOHAB - the original writes the digits into bytes 8/9 of the 27-byte
    // template (word_FA784).
    {
        const int lv = (int)prog->combat_level_2b;
        std::string lvmsg = "\n LEVEL ";
        lvmsg += (lv >= 10) ? (char)('0' + (lv / 10) % 10) : ' ';
        lvmsg += (char)('0' + lv % 10);
        lvmsg += "\x9D\xA1 \xACw\xAFw\xD0\x96\xAFs\x93\xA1\x94" "a.";   // " rose."
        battle_unit_message(*prog, lvmsg);                               // sub_482A5(ebp, word_FA784)
        if (should_exit_) return;
    }
    // sub_1793D: collects the stat-up strings and opens the dialogue box every 3rd one
    // (cx==2 -> sub_482A5, then clear the buffer).
    std::string grow_buf;
    int grow_n = 0;
    auto grow_msg = [&](const char* what) {
        if (battle_trace_) fprintf(stderr, "COMBAT: growth unit=%d %s\n", u.id, what);
        grow_buf += what;
        if (grow_n == 2) {
            battle_unit_message(*prog, grow_buf);
            grow_buf.clear();
            grow_n = 0;
        } else {
            ++grow_n;
        }
    };
    {   // stat 0..3: +1 point - strings at COMBATII.EXE 0x76ECB/0x76ED7/0x76EE4/0x76EF0
        static const char* const kStatNames[4] = {
            "\xB5\xC5\x9D\x62 \xACw\xAFw!\n",                          // strength rose
            "\xA3\xA5\xC0\xF3\x95\xA1 \xACw\xAFw!\n",                // agility rose
            "\xBB\xA1\x9D\x62 \xACw\xAFw!\n",                          // wisdom rose
            "\x8A\xA5\xB6\xE1 \xACw\xAFw!\n",                          // health rose
        };
        for (int s = 0; s < 4; ++s) {
            if (battle_growth_1767e(*prog, s) != 1) continue;
            switch (s) {
                case 0:
                    if (prog->combat_str_40 < 0xFF) { prog->combat_str_40++; grow_msg(kStatNames[s]); }
                    break;
                case 1: {   // [+42h] low byte
                    if ((uint8_t)(prog->combat_value_42 & 0xFF) < 0xFF) {
                        const uint8_t lo = (uint8_t)((uint8_t)(prog->combat_value_42 & 0xFF) + 1);
                        prog->combat_value_42 = (int16_t)(uint16_t)(lo | (prog->combat_value_43 << 8));
                        grow_msg(kStatNames[s]);
                    }
                    break;
                }
                case 2:
                    if (prog->combat_mag41 < 0xFF) { prog->combat_mag41++; grow_msg(kStatNames[s]); }
                    break;
                case 3:
                    if (prog->combat_value_43 < 0xFF) {
                        prog->combat_value_43++;
                        const uint8_t lo = (uint8_t)(prog->combat_value_42 & 0xFF);
                        prog->combat_value_42 = (int16_t)(uint16_t)(lo | (prog->combat_value_43 << 8));
                        grow_msg(kStatNames[s]);
                    }
                    break;
            }
        }
    }
    {   // stat 4: max HP += growth*100 (raw); stat 5: max MP += growth
        // loc_17CAF runs the add and sub_1793D unconditionally, so a 0 growth still counts
        // toward the 3-message dialogue grouping.
        const int hp_gain = battle_growth_1767e(*prog, 4);
        prog->max_hp += hp_gain;                             // [+4Ch] += 100*growth
        grow_msg("\xC1\x41\x9D\x62 \xACw\xAFw!\n");                   // "max HP rose"
        const int mp_gain = battle_growth_1767e(*prog, 5);
        prog->combat_mp_max_52 = (uint16_t)(prog->combat_mp_max_52 + mp_gain); // [+52h] += ax
        grow_msg("\xA0\x61\xA4\xF3\x9D\x62 \xACw\xAFw!\n");         // "max MP rose"
    }
    // A non-zero sub_1793D return (fewer than 3 collected) flushes the remaining buffer once.
    if (grow_n != 0 && !grow_buf.empty()) {
        battle_unit_message(*prog, grow_buf);
        if (should_exit_) return;
    }
    for (int s = 6; s < 0x12; ++s) {
        if (!battle_growth_176f1(*prog, s)) break;
        if (should_exit_) return;
    }
    battle_recalc_stats_1796b(*prog);
    if (prog != &u) {                                        // [77h] unit: copy back EXP only
        // loc_17D4C: `mov al,[ebp+3Dh]; mov [edx+3Dh],al` then `cmp si,1; jnz loc_17D7A`.
        // si is the low word of the aLevelAbMwpwCps pointer advanced by the 27-byte template
        // copy, so the level copy (and its sub_17E6D call) is never taken by the original.
        u.exp_3d = prog->exp_3d;
    }
}

// sub_17E17: recompute a summon's (code_b 0x27..0x32) [+44h] attack from the summoner's
// HP ratio: base = dword_73108[(code_b-0x27)*5*2] >> 17,
// [+44h] = base + base*(hp/100)/1000.
void CombatII::battle_recalc_summon_attack(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
    if (u.code_b < 0x27 || u.code_b > 0x32) return;
    const int idx = u.code_b - 0x27;
    const int base = kSummonAttackBase[idx];
    const int hp_display = battle_hp_raw(u) / 100;
    u.combat_value_44 = (int16_t)(base + base * hp_display / 1000);
    if (battle_trace_)
        fprintf(stderr, "COMBAT: sub_17E17 unit=%d code_b=%d hp=%d attack=%d\n",
                u.id, u.code_b, hp_display, (int)u.combat_value_44);
}

void CombatII::battle_atb_step() {
    // sub_19AEF (ASM 14313..): walks the CC968 lists 1..4 in list order (each list is
    // linked through [7Bh]). The port keeps the per-unit order (gauge -> rage -> status
    // -> timer -> terrain) but rebuilds the walk in ascending (effective army 1..4,
    // list_seq) so random draws and ready-queue insertion match the original list order.
    // Units outside 1..4 (group 0 / unmapped remap) have no list in the original; they
    // are appended at the end because the port still has to run them.
    std::vector<int> order;
    order.reserve(units_.size());
    for (int army = 1; army <= 4; ++army) {
        std::vector<int> bucket;
        for (size_t i = 0; i < units_.size(); ++i)
            if (battle_effective_army(units_[i]) == army) bucket.push_back((int)i);
        std::stable_sort(bucket.begin(), bucket.end(), [&](int a, int b) {
            return units_[(size_t)a].list_seq < units_[(size_t)b].list_seq;
        });
        order.insert(order.end(), bucket.begin(), bucket.end());
    }
    for (size_t i = 0; i < units_.size(); ++i) {
        const int a = battle_effective_army(units_[i]);
        if (a < 1 || a > 4) order.push_back((int)i);
    }
    std::vector<std::pair<int,int>> damage_list; // (unit index, raw damage)
    int damage_slot = 0;
    for (int oi2 : order) {
        const size_t i = (size_t)oi2;
        if (i >= units_.size()) continue;
        CombatUnitPlacement& u = units_[i];
        if (!u.active || u.combat_class == 0xA2) continue;   // cmp [ebx+11h],0A2h

        if (u.battle_gauge != 0xFF) {
            u.battle_gauge = (uint8_t)(u.battle_gauge + 1); // `inc byte ptr [ebx+56h]`
            int threshold = (int)kBattleSpeedTable[u.combat_class];
            if (u.combat_flags_15 & 0x10) threshold = threshold * 2 / 3 + 1;
            else if (u.combat_flags_14 & 0x02) threshold >>= 1;
            if ((int)u.battle_gauge >= threshold) {
                u.combat_flags_14 = (uint8_t)(u.combat_flags_14 & 0xFB); // and [14h],0FBh
                u.battle_gauge = 0xFF;
                u.combat_flags_13 = 0;                       // [+13h] = 0
                u.anim_frame = 0;                            // [+64h] = 0
                // ---- rage: class table [7] == 1 and HP < max/2 ----
                // ASM 14396..14410: `call sub_499BD(3); test ax,ax; jz loc_19BEB`. With
                // rand == 0, [15h] |= 0xE0 only when sprite < 0x12C; otherwise [15h] |= 0x40.
                if (kBattleClassData[u.combat_class][7] == 1 &&
                    (battle_max_hp_raw(u) / 2) > battle_hp_raw(u)) {
                    u.buff_18 = 0x1E;
                    u.buff_1a = 0x1E;
                    u.combat_flags_15 = (uint8_t)(u.combat_flags_15 | 0x18);
                    if (combat_rand(3) == 0) {
                        if (u.sprite_type < 0x12C) {             // loc_19BEB
                            u.buff_1c = 0x1E;
                            u.combat_flags_15 = (uint8_t)(u.combat_flags_15 | 0xE0);
                        }
                    } else {
                        u.buff_1c = 0x1E;
                        u.combat_flags_15 = (uint8_t)(u.combat_flags_15 | 0x40);
                    }
                }
                const bool manual_player = battle_unit_is_player(u); // [+0Eh]==1 && [+83h]==0 && !([+1E]&10h)
                if (manual_player) {
                    battle_ready_queue_.push_back((int)i);       // sub_196D0: FIFO tail append
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: ATB ready player unit=%zu id=%d class=%u threshold=%d queue=%zu\n",
                                i, u.id, (unsigned)u.combat_class, threshold, battle_ready_queue_.size());
                } else if (battle_trace_) {
                    fprintf(stderr, "COMBAT: ATB ready AI unit=%zu id=%d class=%u army=%d auto=%u flags1e=%02X threshold=%d\n",
                            i, u.id, (unsigned)u.combat_class, u.army, (unsigned)u.auto_battle,
                            (unsigned)u.combat_flags_1e, threshold);
                }
            }
        }
        // loc_19C1D: during a barrier, force the sleep/paralysis bits off.
        if (u.combat_flags_15 & 0x40) u.combat_flags_1e = (uint8_t)(u.combat_flags_1e & 0xF8);
        // loc_19C27: ailment handling.
        if (u.combat_flags_1e != 0) {
            int status_damage = 0;
            if (battle_status_ailment_1992d((int)i, damage_slot, &status_damage) == 1) {
                damage_list.push_back({(int)i, status_damage});
                ++damage_slot;
            }
        }
        battle_status_timer_19892(u);
        // loc_19C5C: ready units take terrain damage or healing (sub_17310).
        if (u.battle_gauge == 0xFF) {
            battle_terrain_17310((int)i);
            if (should_exit_) return;
        }
    }
    if (!damage_list.empty()) battle_status_damage_anim(damage_list);
}

// sub_4E4DD + sub_4ED18: initial time of day.
//   sub_4E4DD reads word_FDF82 (day) and byte_FDF84 (phase) from BLACKBOX.DAT offset 1
//   and doubles the phase. If SCE header +5 (var_4) is non-negative, byte_FDF84 is then
//   overwritten with that value.
void CombatII::battle_load_time_of_day() {
    tod_day_ = 0;
    tod_phase_ = 0;
    std::string path = game_path("BLACKBOX.DAT");
    if (!file_exists(path.c_str())) path = game_path("blackbox.dat");
    if (file_exists(path.c_str())) {
        if (FILE* fp = fopen(path.c_str(), "rb")) {
            uint8_t b[3] = {};
            if (fseek(fp, 1, SEEK_SET) == 0 && fread(b, 1, 3, fp) == 3) {
                tod_day_ = (uint16_t)(b[0] | (b[1] << 8));
                tod_phase_ = (uint8_t)(b[2] * 2);            // `add ah, ah`
            }
            fclose(fp);
        }
    }
    if (sce_time_byte_ >= 0) tod_phase_ = (uint8_t)sce_time_byte_;
    fprintf(stderr, "COMBAT: time of day day=%u phase=%u (SCE byte=%d)\n",
            tod_day_, tod_phase_, (int)sce_time_byte_);
}

// sub_197CA: advance the time-of-day phase by one and dim the palette.
//   byte_FDF84 = (byte_FDF84 + 1) % 16; on reaching 8, word_FDF82++ (a new day)
//   byte_BA84E == 3 stops here (loc_196CA - the palette is untouched)
//   phase < 8 : brightness % = 100 - phase*6      (100 .. 58)
//   phase >= 8: brightness % = 0x34 + (phase-8)*6 (52 .. 94) -> word ptr dword_F042A+2
//   sub_5FA2C(0, 0x100, ..., brightness %) writes unk_12824C <- unk_F9188 (the palette
//   before dimming) to the DAC as c' = c * brightness% / 100 (idiv, still 6-bit), and
//   sub_5F945 reads the DAC back to settle unk_12824C. sub_6004E re-reads the ramp ranges;
//   sub_60275 re-reads every active DAC scroll slot (byte_128564) from the DAC, so a rotation
//   running during the dim continues from the dimmed colours instead of the pre-dim snapshot.
//   The port has no ramp ranges but keeps the scroll slots, so it calls pal_scroll_resync().
void CombatII::battle_time_of_day_step() {
    tod_phase_ = (uint8_t)((tod_phase_ + 1) % 16);
    if (tod_phase_ == 8) tod_day_ = (uint16_t)(tod_day_ + 1);
    if (sce_map_kind_ == 3) {
        if (battle_trace_) fprintf(stderr, "COMBAT: sub_197CA phase=%u day=%u (map kind 3: palette kept)\n", tod_phase_, tod_day_);
        return;
    }
    tod_factor_ = (tod_phase_ < 8) ? (uint16_t)(100 - tod_phase_ * 6)
                                   : (uint16_t)(0x34 + (tod_phase_ - 8) * 6);
    wait_retrace(1);                                       // sub_5FA2C -> sub_5E943
    for (int i = 0; i < 256; i++)
        for (int ch = 0; ch < 3; ch++)
            g_palette[i][ch] = (uint8_t)((int)weather_cur_palette_[i][ch] * (int)tod_factor_ / 100);
    // sub_197CA then reads the dimmed DAC back into unk_12824C (sub_5F945), then refreshes
    // the ramp/cycle slots (sub_6004E) and scroll slots (sub_60275).
    wait_retrace(1);                                       // sub_5F945 -> sub_5E943
    memcpy(battle_master_palette_, g_palette, sizeof(battle_master_palette_));
    pal_cycle_resync();                                    // sub_6004E
    pal_scroll_resync();                                   // sub_60275
    if (battle_trace_)
        fprintf(stderr, "COMBAT: sub_197CA phase=%u day=%u brightness=%u%%\n", tod_phase_, tod_day_, tod_factor_);
}

// sub_19F5D (called every tick by the INT8 handler):
//   `call sub_10392` (word_789A4 == 0?) -> `cmp byte_F042E,0` -> `sub_5D827(0x39)`
//   (Space pressed table). When all three hold: byte_F042E = 2, sub_1038B(0x32) (50-tick
//   cooldown), sub_44DEC(1) (overlay on).
// Port: during cutscenes Space advances dialogue (port-only input), so the ISR hook runs
// only from the battle viewer loop.
void CombatII::battle_pause_isr_hook() {
    if (!battle_loop_active_) return;
    if (battle_pause_cooldown_ != 0) return;
    if (battle_state_ != 0) return;
    const uint8_t* keys = SDL_GetKeyboardState(nullptr);
    if (!keys || !keys[SDL_SCANCODE_SPACE]) return;
    battle_state_ = 2;
    battle_pause_cooldown_ = 0x32;
    battle_overlay_mode_ = 1;
    if (battle_trace_) fprintf(stderr, "COMBAT: pause requested (sub_19F5D) time=%u\n", battle_time_);
}

// sub_5580F loc_55B19 (Space key): when F042E != 0 and the cooldown expired, back to 0.
//   sub_19F9D(0); sub_1038B(0x32); sub_44DEC(0)
void CombatII::battle_resume_key() {
    if (battle_state_ == 0) return;
    if (battle_pause_cooldown_ != 0) return;
    battle_state_ = 0;
    battle_pause_cooldown_ = 0x32;
    battle_overlay_mode_ = 0;
    if (battle_trace_) fprintf(stderr, "COMBAT: resume (Space) time=%u\n", battle_time_);
}

// ---- pacing (port only) ----
// The original sub_5580F calls sub_19D53 on every loop iteration with no gating
// (byte_789A8/byte_789A6 belong to drawing and the UI), so how fast dword_F0418 rises
// depends on CPU speed. The port needs a fixed period between idle windows; the window
// itself is drained by battle_update_window(), so one ATB fill takes the same number of
// sub_19D53 calls as the original instead of one call per battle_tick_period_.
// Default is a half tick (30 game ticks = 171 ms = 5.85 Hz); G2_BATTLE_TICK = free |
// frame | half overrides it.
bool CombatII::battle_tick_due() {
    if (battle_tick_period_ <= 0) return true;                 // no gating (as the original)
    const double now = timer_now_us();
    const double period_us = (double)battle_tick_period_ * 1e6 / kTimerHz;
    if (battle_tick_next_us_ == 0.0) {                         // first call / just resumed: set baseline only
        battle_tick_next_us_ = now + period_us;
        return false;
    }
    if (now < battle_tick_next_us_) return false;
    battle_tick_next_us_ += period_us;
    if (now - battle_tick_next_us_ > 4.0 * period_us) battle_tick_next_us_ = now + period_us;  // avoid runaway catch-up
    return true;
}

// sub_19D53 loc_19E02..loc_19F56: walks slots 0..3 of word_F0424 (the CC968 linked lists
// of effective army 1..4) in list order (sub_1134F tail insert = load, reinforcement,
// faction change order) and saves the next node (edx = [+7Bh]) before acting, so the walk
// continues even if the unit leaves the list. Returning 2 preserves F0424/F0410 for the
// next call to resume (word_F0422).
int CombatII::battle_turn_scheduler() {
    constexpr uint64_t kNull = ~0ull;          // slot start (F0410 == 0, read the head)
    constexpr uint64_t kEnd = ~0ull - 1;       // saved next is null: slot end
    if (!battle_scan_active_) {
        battle_scan_group_ = 0;
        battle_scan_next_key_ = kNull;
        battle_ai_acted_ = 0;
    }
    battle_scan_active_ = 1;
    auto key_of = [&](size_t i) -> uint64_t {
        return ((uint64_t)units_[i].list_seq << 32) | (uint64_t)i;
    };
    // Smallest active node of the slot list with key >= from (strict: > from), or -1.
    auto find_node = [&](int army, uint64_t from, bool strict) -> int {
        int best = -1;
        uint64_t best_key = kNull;
        for (size_t i = 0; i < units_.size(); ++i) {
            const CombatUnitPlacement& c = units_[i];
            if (!c.active || battle_effective_army(c) != army) continue;
            const uint64_t k = key_of(i);
            if (from != kNull && (strict ? k <= from : k < from)) continue;
            if (k < best_key) { best_key = k; best = (int)i; }
        }
        return best;
    };
    while (battle_scan_group_ < 4) {
        const int army = (int)battle_scan_group_ + 1;
        const int idx = (battle_scan_next_key_ == kEnd) ? -1
            : (battle_scan_next_key_ == kNull)
                ? find_node(army, kNull, false)                   // sub_113DD(CC968[slot]) = list head
                : find_node(army, battle_scan_next_key_, false);
        if (idx < 0) {                                             // loc_19EA2: end of slot
            ++battle_scan_group_;
            battle_scan_next_key_ = kNull;
            continue;
        }
        const size_t i = (size_t)idx;
        battle_scan_unit_ = idx;
        const uint64_t cur_key = key_of(i);
        const int next = find_node(army, cur_key, true);           // edx = [+7Bh]
        // Last node: a node appended during the action is not visited in this slot
        // (saved next = null).
        battle_scan_next_key_ = (next < 0) ? kEnd : key_of((size_t)next);
        CombatUnitPlacement& u = units_[i];

        // loc_19E43: AI when effective army > 1, the auto byte != BL (0), or status bit 0x10.
        const bool ai_candidate = battle_unit_is_ai_controlled(u);
        if (ai_candidate && u.battle_gauge == 0xFF) {
            battle_ai_acted_ = 1;
            // battle_ai_step may run the event VM (reinforcements reallocate units_), so u
            // is stale afterwards.
            const int unit_id = u.id;
            const unsigned unit_class = (unsigned)u.combat_class;
            const int unit_weapon_class = weapon_class(u);
            if (!battle_ai_step((int)i) && battle_trace_)
                fprintf(stderr, "COMBAT: AI ready unit=%zu id=%d class=%u weapon_class=%d (AI action unavailable)\n",
                        i, unit_id, unit_class, unit_weapon_class);
            if (should_exit_) return 1;
        }
        if (battle_state_ == 2) {
            battle_state_ = 3;
            return 2;
        }
    }

    const int ret = battle_ai_acted_ ? 3 : 1;
    battle_scan_active_ = 0;
    battle_scan_group_ = 0;
    battle_ai_acted_ = 0;
    battle_scan_unit_ = -1;

    // `inc eax; div byte_74138`: every 9, 19, ... a time the last queued unit starts.
    if (((battle_time_ + 1) % (uint32_t)hud_time_divisor_) != 0 || battle_ready_queue_.empty()) return ret;
    const int unit_index = battle_ready_queue_.back(); // sub_1979F(F0426 - 1)
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return ret;

    // End of sub_19D53 (14655..14675): sfx 0x1D + sub_1124A + F042E=1 + sub_44DEC(1) +
    // sub_1A0F0(1), then return 2. No ring opens; play enters free wait (5580F). The
    // gauge/TP/diffusion work starts on entering sub_4D674 (click).
    CombatUnitPlacement& u = units_[(size_t)unit_index];
    battle_player_unit_ = -1; // free wait: sub_4D674 not entered yet (set once a unit is clicked)
    battle_free_wait_ = true;
    battle_free_hover_ = -1;
    battle_free_cycle_ = 0; // loc_558E2: sub_19D53 returning 2 does `xor ecx,ecx`
    battle_attack_cancel();
    battle_move_cancel();
    sfx(0x1D); // mov eax,1Dh; call sub_4F4CD
    camera_center_on(u.x, u.y); // sub_1124A (selection box + HP drawn as free hover)
    battle_state_ = 1; // mov byte_F042E,1
    // This tick's sub_44EB0 redraws the bottom gauge with this value (the original does it
    // every tick).
    battle_hud_time_ = battle_time_;
    battle_overlay_mode_ = 1; // call sub_44DEC(1): banner on
    battle_set_420f(1); // mov eax,1; call sub_1A0F0 (14673-14674)
    ring_opened_this_turn_ = false;
    if (battle_trace_)
        fprintf(stderr, "COMBAT: player wait unit=%d id=%d queue=%zu (free, click to enter 4D674)\n",
                unit_index, u.id, battle_ready_queue_.size());
    return 2;
    return 2;
}

// sub_4D674 + sub_4D442: player turn state machine. Instead of the original ring
// (4B767/4BA7F) the port drives the same dispatch with hotkeys and clicks:
// click = move (13/4D98E), A = attack (0), M = magic (6), I = item (7), W = wait (8),
// G = guard (10), D = defend 40 (9), F = defend 60 (12), N = info (11), V = weapon
// (1..5), Esc = cancel. Returning true means Esc was consumed, so the module does not exit.
// sub_4A483 is the target cursor of the magic (28982/28B24/28C8A/2B031), weapon-special
// (2E25B/2EB61/308EE/356DB/39A49) and item (3B614/3B7CE/3BFAC/3C7D1) handlers. Magic,
// 2EB61/356DB/39A49 and 3B614/3B7CE use ecx = 0 (marker always follows the cursor);
// 2E25B/308EE/3BFAC/3C7D1 use ecx = 1 (marker only on a valid free cell, sub_13CBD and
// sub_11DB2). Arm it only after the handler fixed its R / si / dx: the ring menus that run
// before that (4C72A, 4CAA3, 4CDBD) keep the same select flags with pending values of -1.
bool CombatII::battle_target_cursor_4a483() const {
    if (battle_magic_confirm_) return false;   // sub_4A815: no scroll, marker or 455BD
    // 2FD03 (idx 18) uses sub_1F19C(edx=1), not sub_4A483.
    if (battle_weapon_pending_si_ >= 0) return battle_weapon_pending_kind_ != 6;
    if (battle_magic_select_ && battle_magic_pending_r_ >= 0) return true;
    if (battle_item_select_ && battle_item_pending_dx_ >= 0) return true;
    return false;
}

bool CombatII::battle_player_input() {
    // sub_5580F runs every battle-viewer iteration and calls 19D53 itself; its left-click
    // branch checks no state (only the right-click cycle tests 19FA3()==1). A ring opened
    // by such a click freezes time because 4D674 blocks inside 5580F, so the port keeps
    // handling ring/action input whenever battle_player_unit_ is set, state 0 or 1.
    if (battle_free_wait_) return battle_free_input();
    // sub_5580F's hover/left-click pass runs in every state; only a blocking 4D674
    // (battle_player_unit_ >= 0) skips it. State 2/3 must reach the same branch so a click
    // can open 4D674 with 19FA3 == 3 (the compact-ring test); right-click and Space keep
    // their 19FA3 tests inside battle_free_input/run.
    if (battle_state_ != 1 && battle_player_unit_ < 0) return battle_free_input();
    if (battle_player_unit_ < 0 ||
        (size_t)battle_player_unit_ >= units_.size()) return false;
    CombatUnitPlacement& u = units_[(size_t)battle_player_unit_];
    if (!u.active) { battle_player_end_turn(false); return true; }
    const int ui = battle_player_unit_;
    if (battle_weapon_pending_si_ >= 0 && battle_weapon_pending_kind_ == 6)
        battle_1f19c_poll_move(ui);

    auto has_menu = [&](int id) {
        return std::find(battle_menu_ids_.begin(), battle_menu_ids_.end(), id) != battle_menu_ids_.end();
    };
    // Back to the ring (si==0/-2): end the turn when TP < var18 (4DA7B), else redraw the
    // menu (4D7EA). No move diffusion is laid down here; E8 is the sub_1CC09 range.
    auto back_to_ring = [&](bool refresh_4d582 = false) {
        if (should_exit_) return; // do not reopen the ring after a battle-ending cast
        battle_attack_cancel();
        battle_move_cancel();
        battle_magic_confirm_ = false;
        battle_magic_aim_ = MagicAimMode::None;
        battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
        battle_magic_pending_r_ = -1;
        battle_magic_select_ = false;
        battle_item_select_ = false;
        battle_weapon_select_ = false;
        battle_item_pending_dx_ = -1;
        battle_weapon_pending_si_ = -1;
        battle_weapon_pending_kind_ = 0;
        battle_weapon_pending_2ca40_ = -1;
        battle_pick_tx_ = battle_pick_ty_ = -1;
        ring_sub_close();
        // loc_4D902: loc_4D490 (the weapon dispatcher) returns -2 after sub_4C98A, and 4D674
        // recomputes 4D582 into var_4/var_1C before the 4D93E gate and 4D7EA recentre. The
        // other dispatcher returns (0/1/2) skip this refresh and keep the stored tile.
        if (refresh_4d582 && ui >= 0 && (size_t)ui < units_.size()) {
            const auto t = battle_4d582_tile(ui);
            battle_ring_center_tx_ = t.first;
            battle_ring_center_ty_ = t.second;
        }
        if (battle_tp() < battle_move_var18_) {
            if (battle_trace_) fprintf(stderr, "COMBAT: ring TP=%d <var18=%d, turn ends (4DA7B)\n", battle_tp(), battle_move_var18_);
            battle_player_end_turn(false);
            return;
        }
        if (battle_var24_action_end_) {
            battle_player_end_turn(true);
            return;
        }
        battle_player_show_menu(ui); // 1CC09 + redraw the ring (4D7EA)
    };
    // Enter the exact targeting state of the selected F13B0 handler. The ring is
    // hidden first (4C72A's 4B9D7); 4A815-only spells then show the confirm cursor at
    // the caster, single/area spells wait for the 4A483 click, and Revible runs now.
    auto begin_magic_aim = [&](int r, int cx, int cy) {
        const MagicAimMode aim = battle_magic_aim_mode(r);
        battle_magic_pending_r_ = r;
        battle_magic_aim_ = aim;
        battle_magic_confirm_ = false;
        battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
        battle_magic_select_ = false;
        ring_sub_close();
        if (aim == MagicAimMode::Immediate) {
            battle_cast_magic(ui, r, cx, cy);
            if (battle_tp_changed() && (size_t)ui < units_.size())
                units_[(size_t)ui].combat_acc57 = 0;
            back_to_ring();
            return;
        }
        battle_magic_select_ = true;
        battle_cursor_mouse_x_ = input_.get_mouse_x();   // cursor opens: 4A483 starts from the pointer
        battle_cursor_mouse_y_ = input_.get_mouse_y();
        // Wave wrappers 2B79C/2B86C/2B95B and the Heal Wind/Sun Light wrappers 2BC05/2BDF9
        // call 4F460 before sub_29722 / sub_2A75A, i.e. before the target scan or the 12x12
        // paint and 4A815 confirm. Load here so a cancel has already stopped the SFX
        // channels and loaded the sample before the paint.
        const int rq1 = (r >= 0) ? (r / 3) : -1;
        if (rq1 == 3 || rq1 == 10 || rq1 == 17 || rq1 == 25 || rq1 == 27)
            battle_spell_load_ssps(r);
        battle_magic_aim_paint(ui, r);   // 4C605 -> 28540 reach / 2A75A block / 2A1C6 area
        if (aim == MagicAimMode::ConfirmOnly) {
            // sub_2C36A checks sub_113DD before opening its 4A815 confirm (ASM 39022-3904C):
            // with an empty corpse list the original returns -1 without a cursor, so Soul
            // Recall must not show the confirm either.
            if (r >= 0 && r / 3 == 45 && !battle_has_corpse_record(units_)) {
                battle_magic_pending_r_ = -1;
                battle_magic_aim_ = MagicAimMode::None;
                back_to_ring();
                return;
            }
            battle_magic_confirm_ = true;
            battle_magic_confirm_tx_ = cx;
            battle_magic_confirm_ty_ = cy;
        }
    };
    // sub_4BA7F calls sub_4AC8A only when sub_102FF fires (30 ticks, 171 ms); a click
    // still runs it immediately. Gate the per-frame hover scan with the same cadence.
    auto hover_scan_due = [&](double& last_us) {
        const double now = timer_now_us();
        if (auto_advance_) { last_us = now; return true; }
        static constexpr double kStepUs = 30.0 * 1e6 / (1193182.0 / 1700.0 / 4.0);
        if (last_us == 0.0) { last_us = now; return false; }
        if (now - last_us < kStepUs) return false;
        last_us = now;
        return true;
    };

    // Attack target phase (cursor loop of sub_1F738): Esc, right click and left click are
    // all handled here.
    if (battle_atk_phase_ != 0) {
        const bool esc_pressed = input_.is_key_pressed(SDLK_ESCAPE);
        battle_attack_input(ui);
        return esc_pressed;
    }

    // Move phase (sub_4A483 destination loop -> sub_16357 facing loop).
    if (battle_move_phase_ != 0) return battle_move_input(ui);

    // ---- sub-ring input (sub_4C72A/4CDBD/4CAA3 + sub_4D06E/4CE1F) ----
    // The original blocks in a loop; the port is a per-frame state machine. An open
    // sub-ring is handled before the main ring (hit -> select, miss -> back/move,
    // right click/Esc -> back).
    if (ring_subkind_ != SubRingKind::None && ring_sub_open_) {
        // 4CE1F target selection goes through the map click path.
        if (ring_subkind_ == SubRingKind::AITarget) {
            const bool esc_now = input_.is_key_pressed(SDLK_ESCAPE);
            battle_ai_target_input(ui);
            return esc_now;
        }
        // Hover update (the [ecx+5] of sub_4AC8A).
        ring_sub_compute_layout(ui);
        {
            const int hx = input_.get_mouse_x(), hy = input_.get_mouse_y();
            if (hover_scan_due(ring_sub_hover_scan_us_) && hx >= 0 && hy >= 0)
                ring_sub_set_hover(ring_sub_hit_test(hx, hy));
        }
        // sub_4D06E loc_4D3A6 (AI stage-1 cancel: -1 from right click/Esc, or -2 from an
        // in-box miss): sub_19718 removes the unit from the ready queue and 4D06E returns
        // -1. [83h] stays 1, so clicking the unit again re-enters the AI screen.
        auto cancel_ai1 = [&]() {
            if (battle_trace_)
                fprintf(stderr, "COMBAT: AI1 cancel (equivalent to sub_4D06E loc_4D3A6)\n");
            const bool direct = battle_ai_config_direct_;
            battle_ai_config_direct_ = false;
            ring_sub_close();
            // loc_4D3A6: every -1 runs sub_19718 here, before sub_4D06E returns.
            // On the dispatcher path 4DAAF only runs afterwards, and its TP test
            // decides whether [56h] is restored, not whether the queue is edited.
            battle_ready_queue_.erase(
                std::remove(battle_ready_queue_.begin(), battle_ready_queue_.end(), ui),
                battle_ready_queue_.end());
            if (direct) {
                // 4D674 prologue path: the -1 return exits at loc_4DB76 with no
                // 4B842/197AD/1A0F0 settlement; back to the 5580F loop.
                battle_player_unit_ = -1;
                battle_free_wait_ = (battle_state_ == 1);
                battle_free_hover_ = -1;
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 4D674 prologue AI cancel -> 19718 exit (no settlement)\n");
            } else {
                // Dispatcher path (4D442 case 13): -1 goes through 4D96F -> 4DAAF,
                // where the TP test decides queue removal vs gauge restore.
                battle_ring_cancel_to_free(ui);
            }
        };
        // sub_4C72A runs sub_4B9D7 (hide) after every pick, then either steps the
        // stage back and runs sub_4B8EB (show) again, or returns -2 at stage 0.
        // loc_4D337 sends that -2 to loc_4D0D0, so the AI level-1 ring is shown.
        auto aimagic_cancel = [&]() {
            const bool level3 = ring_sub_magic_g_ >= 0 && ring_sub_magic_d_ >= 0;
            const bool level2 = ring_sub_magic_g_ >= 0;
            ring_sub_close(); // 4C72A: 4B9D7 before the next stage
            if (level3) {
                ring_sub_magic_d_ = -2;
            } else {
                ring_sub_magic_g_ = -1;
                ring_sub_magic_d_ = -1;
            }
            ring_sub_open(level2 ? SubRingKind::AIMagic : SubRingKind::AI1, ui);
        };
        const MouseState& mst0 = input_.get_mouse();
        const bool esc0 = input_.is_key_pressed(SDLK_ESCAPE);
        // Right click/Esc: back (sub_4BA7F -1; per-level meaning below).
        if (mst0.right_clicked || esc0) {
            if (battle_trace_)
                fprintf(stderr, "COMBAT: cancel kind=%d unit=%d (equivalent to sub_4BA7F -1)\n",
                        (int)ring_subkind_, u.id);
            // Per-level cancel (4C72A: level 1 -> main (-2), later -> back / AI: level 2 -> 1,
            // level 1 -> manual).
            switch (ring_subkind_) {
                case SubRingKind::MagicG: {
                    // loc_4C886 (var_8==0, <0) -> eax=-2 -> 4D442 returns 0 (back to the ring).
                    battle_magic_select_ = false;
                    back_to_ring();
                    return true;
                }
                case SubRingKind::MagicD:
                    ring_sub_close(); // 4C72A step-back runs 4B9D7 first
                    ring_sub_open(SubRingKind::MagicG, ui);
                    return true;
                case SubRingKind::MagicK:
                    ring_sub_close(); // 4C72A step-back runs 4B9D7 first
                    ring_sub_open(SubRingKind::MagicD, ui);
                    return true;
                case SubRingKind::Item:
                case SubRingKind::Weapon: {
                    // 4CDBD/4CAA3 <0 -> -1 -> 4D442 returns 0 (back to the ring).
                    battle_item_select_ = false;
                    battle_weapon_select_ = false;
                    back_to_ring();
                    return true;
                }
                case SubRingKind::AI1: {
                    cancel_ai1();
                    return true;
                }
                case SubRingKind::AI2: {
                    // Level-2 miss (>0x0C) -> loc_4D0D0 (back to level 1).
                    ring_subkind_ = SubRingKind::AI1;
                    ring_sub_open_ = true;
                    ring_sub_compute_layout(ui);
                    return true;
                }
                case SubRingKind::AIMagic:
                    // k -> d -> g, and the g stage returns to loc_4D0D0 (AI1).
                    aimagic_cancel();
                    return true;
                case SubRingKind::AIWeapon:
                    ring_subkind_ = SubRingKind::AI2;
                    ring_sub_open_ = true;
                    ring_sub_compute_layout(ui);
                    return true;
                default: break;
            }
        }
        if (input_.was_left_clicked()) {
            const int mx = input_.get_mouse_x(), my = input_.get_mouse_y();
            ring_sub_compute_layout(ui);
            int opt = -1;
            const bool hit = ring_sub_handle_click(ui, mx, my, opt);
            if (!hit) {
                // sub_4BA7F (80698..80725): a missed left click only returns -2 (back /
                // one stage back) when it is inside the +/-12 px box around the ring centre
                // and word_FDAF2 == 0. Every other miss is ignored and the input loop keeps
                // running, so a far click must not close or step back the sub ring.
                if (battle_simple_ring_ ||
                    mx < ring_sub_center_x_ - 12 || mx > ring_sub_center_x_ + 12 ||
                    my < ring_sub_center_y_ - 12 || my > ring_sub_center_y_ + 12) {
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: sub-ring miss outside +/-12px ignored (4BA7F, kind=%d)\n",
                                (int)ring_subkind_);
                    return false;
                }
                // Inside the box: MagicG level-1 miss -> main (-2), later levels -> back,
                // AI2 -> level 1, AI1 -> the same loc_4D3A6 cancel as a right click.
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: miss click kind=%d (equivalent to a sub_4BA7F miss)\n",
                            (int)ring_subkind_);
                switch (ring_subkind_) {
                    case SubRingKind::AI1:
                        cancel_ai1();
                        return true;
                    case SubRingKind::MagicG:
                        battle_magic_select_ = false;
                        back_to_ring();
                        return false;
                    case SubRingKind::MagicD:
                        ring_sub_close(); // 4C72A step-back runs 4B9D7 first
                        ring_sub_open(SubRingKind::MagicG, ui);
                        return false;
                    case SubRingKind::MagicK:
                        ring_sub_close(); // 4C72A step-back runs 4B9D7 first
                        ring_sub_open(SubRingKind::MagicD, ui);
                        return false;
                    case SubRingKind::Item:
                    case SubRingKind::Weapon:
                        battle_item_select_ = false;
                        battle_weapon_select_ = false;
                        back_to_ring();
                        return false;
                    case SubRingKind::AI2:
                        ring_subkind_ = SubRingKind::AI1;
                        ring_sub_open_ = true;
                        ring_sub_compute_layout(ui);
                        return false;
                    case SubRingKind::AIMagic:
                        aimagic_cancel();
                        return false;
                    case SubRingKind::AIWeapon:
                        ring_subkind_ = SubRingKind::AI2;
                        ring_sub_open_ = true;
                        ring_sub_compute_layout(ui);
                        return false;
                    default: break;
                }
            }
            // Hit: confirm per level.
            switch (ring_subkind_) {
                case SubRingKind::MagicG: {
                    // sub_4BFCA stage 0 returns id 1..7; g = id-1.
                    ring_sub_magic_g_ = opt - 1;
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: magic a=%d g=%d (4C72A level 1)\n", opt, ring_sub_magic_g_);
                    ring_sub_close(); // 4C72A: 4B9D7 before the next 4B8EB
                    ring_sub_open(SubRingKind::MagicD, ui);
                    return false;
                }
                case SubRingKind::MagicD: {
                    // sub_4C72A: id 0 -> b=7, ids 8..14 -> b=0..6.
                    ring_sub_magic_d_ = (opt == 0) ? 7 : opt - 8;
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: magic g=%d id=%d b=%d (4C72A level 2)\n",
                                ring_sub_magic_g_, opt, ring_sub_magic_d_);
                    ring_sub_close(); // 4C72A: 4B9D7 before the next 4B8EB
                    ring_sub_open(SubRingKind::MagicK, ui);
                    return false;
                }
                case SubRingKind::MagicK: {
                    // 4C72A runs 4B9D7 right after 4BA7F, before 4C605's Wrong Spell /
                    // No TP! / No MP! returns. Hide the level-3 ring first so those
                    // labels appear over the map, not over the ring.
                    ring_sub_close();
                    // sub_4C72A: id 0 -> c=7, ids 15..21 -> c=0..6; then unk_74FA8.
                    const int g = ring_sub_magic_g_, b = ring_sub_magic_d_;
                    const int c = (opt == 0) ? 7 : opt - 15;
                    const int v = battle_magic_ring_value(g, b, c);
                    // 4C926..4C968: check (v-1) % 3 first; v == 0 makes (v-1) == -1, which
                    // also fails. R is then (v-1) + sub_28429(unit, (v-1)/21). The old
                    // post-check kind(R/21) != R%3 changed the group at boundaries.
                    const int vm1 = v - 1;
                    const int kind = (vm1 % 3 == 0) ? battle_spell_kind(u, vm1 / 21) : -1;
                    const int r = (vm1 % 3 == 0) ? vm1 + kind : -1;
                    // sub_4C605, before the target cursor opens: Wrong Spell when
                    // R == -1 or sub_28429(unit, R/21) != R%3. An unlearned group
                    // (kind == -1) still yields R >= 0 from 4C72A, so this second
                    // check is what rejects it.
                    const bool wrong_spell = (r < 0) || (battle_spell_kind(u, r / 21) != r % 3);
                    // 4C72A already hid the level-3 sub-ring (4B9D7) before returning R;
                    // 4C605's failures return through 4D442 (0) to 4D674, which reopens
                    // the main ring. So every failure here goes back to the main ring.
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: magic g=%d b=%d c=%d v=%d kind=%d R=%d wrong=%d (4C72A level 3 / 4C605)\n",
                                g, b, c, v, kind, r, wrong_spell ? 1 : 0);
                    if (wrong_spell) {
                        battle_cast_magic(ui, -1, -1, -1);
                        back_to_ring();
                        return false;
                    }
                    // sub_4C605 continues with the cost gates before the spell handler
                    // (sub_28883 / F13B0) opens the target cursor: d = (R/3)%7 for the
                    // sub_28480 threshold and word_753B6, then No TP! / No MP!.
                    const int d = (r / 3) % 7;
                    const int thr = battle_spell_thr(u, d);
                    if ((int)u.combat_acc57 + battle_tp() < thr) {
                        battle_unit_label(ui, "No TP!");
                        if (battle_trace_)
                            fprintf(stderr, "COMBAT: magic No TP! unit=%d R=%d d=%d thr=%d tp=%d acc=%d (4C605 before cursor)\n",
                                    u.id, r, d, thr, battle_tp(), (int)u.combat_acc57);
                        back_to_ring();
                        return false;
                    }
                    if ((int)u.combat_mp_50 < (int)kSpellCost[d]) {
                        battle_unit_label(ui, "No MP!");
                        if (battle_trace_)
                            fprintf(stderr, "COMBAT: magic No MP! unit=%d R=%d d=%d mp=%d cost=%d (4C605 before cursor)\n",
                                    u.id, r, d, (int)u.combat_mp_50, (int)kSpellCost[d]);
                        back_to_ring();
                        return false;
                    }
                    // The selected handler decides whether it needs 4A483, 4A815,
                    // both, or neither. Enter that aim state before hiding the ring.
                    begin_magic_aim(r, (int)(int8_t)u.x, (int)(int8_t)u.y);
                    return false;
                }
                case SubRingKind::Item: {
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: item dx=%d (4CDBD)\n", opt);
                    // Warp (dx 0), mount/dismount (dx 5) and teleport (dx 9) open the
                    // sub_4A483 destination cursor. sub_3BFAC paints the E8F46 diamond before
                    // entering that loop, so the teleport marks happen here as well. The
                    // pending dx is stored after the close animation: 44D67(1) only comes on
                    // once the marking is done, so the collapsing ring must not shade the
                    // previous battle_e8_grid_.
                    if (opt == 0 || opt == 5 || opt == 9) {
                        ring_sub_close();
                        battle_item_pending_dx_ = opt;
                        battle_cursor_mouse_x_ = input_.get_mouse_x();   // cursor opens
                        battle_cursor_mouse_y_ = input_.get_mouse_y();
                        if (opt == 0) battle_warp_prepare(ui);
                        if (opt == 5) battle_item_mount_prepare(ui, units_[(size_t)ui].code_b != 0);
                        if (opt == 9) battle_teleport_prepare(ui);
                        return false;
                    }
                    // Immediate items run right away, as on the number-key path.
                    battle_item_pending_dx_ = opt;
                    ring_sub_close();
                    battle_item_select_ = false;
                    battle_item_pending_dx_ = -1;
                    {
                        const int si = battle_use_item(ui, opt, -1, -1);
                        if (si == -4 || si == -3 || si == -1) {
                            battle_var24_action_end_ = (si == -4);
                            battle_player_end_turn(si == -4);
                        } else {
                            if (si > 0)
                                battle_used_bits_ = (uint16_t)(battle_used_bits_ | (1u << (si - 1)));
                            if (battle_tp_changed() && si != -3)
                                units_[(size_t)ui].combat_acc57 = 0;
                            back_to_ring(si == -2); // 4CB5E -2 -> 4D902 refresh
                        }
                    }
                    return false;
                }
                case SubRingKind::Weapon: {
                    if (battle_trace_) fprintf(stderr, "COMBAT: weapon si=%d (4CAA3)\n", opt);
                    ring_sub_close();
                    battle_weapon_select_ = false;
                    battle_use_weapon(ui, opt);
                    if (battle_tp_changed()) units_[(size_t)ui].combat_acc57 = 0;
                    // 4A483 target cursor pending: do not reopen the ring.
                    if (battle_weapon_pending_si_ >= 0) return false;
                    back_to_ring(true); // 4D490 returns -2 -> 4D902 refresh
                    return false;
                }
                case SubRingKind::AI1: {
                    if (battle_trace_) fprintf(stderr, "COMBAT: AI1 pick id=%d\n", opt);
                    if (opt == 13) {
                        // loc_4D20F (var_8==0x0D): [83h]=0; on [56h]==FF call 196D0;
                        // return 1 -> manual.
                        u.auto_battle = 0;
                        // sub_196D0 appends the unit to the ready queue when [56h]==FF and
                        // [0Eh]==1 (ally). [56h] is the live gauge here: the 4D674 prologue
                        // path has not saved/cleared it yet.
                        if (u.battle_gauge == 0xFF && battle_effective_army(u) == 1 &&
                            std::find(battle_ready_queue_.begin(), battle_ready_queue_.end(), ui) ==
                                battle_ready_queue_.end())
                            battle_ready_queue_.push_back(ui);
                        const bool direct = battle_ai_config_direct_;
                        battle_ai_config_direct_ = false;
                        if (battle_trace_)
                            fprintf(stderr, "COMBAT: first=13 [83h]=0 -> manual (%s)\n",
                                    direct ? "4D674 prologue: full entry restarts"
                                           : "4D442 returns 1: var_28 |= 1");
                        ring_sub_close();
                        if (direct) {
                            // 4D06E returns 1 -> 4D674 continues at loc_4D6B8 and runs the
                            // FDAF2/[56h]/19FAB/4B767 entry again from the top. var_28 is
                            // re-initialised there, so bit 0 must not be set here.
                            battle_player_enter_ring(ui);
                            return false;
                        }
                        battle_used_bits_ = (uint16_t)(battle_used_bits_ | 0x01); // var_28 |= 1
                        back_to_ring();
                        return false;
                    }
                    ring_sub_ai_first_ = opt;
                    ring_subkind_ = SubRingKind::AI2;
                    ring_sub_open_ = true;
                    ring_sub_compute_layout(ui);
                    return false;
                }
                case SubRingKind::AI2: {
                    if (battle_trace_) fprintf(stderr, "COMBAT: AI2 pick id=%d\n", opt);
                    if (opt == 2) {
                        battle_ai_enter_target(ui);
                        return false;
                    }
                    if (opt == 10) {
                        // loc_4D337: the AI level-2 ring is already hidden; sub_4C72A
                        // then shows its stage 0 through sub_4B8EB.
                        ring_sub_close();
                        ring_sub_magic_g_ = -1;
                        ring_sub_magic_d_ = -1;
                        ring_sub_open(SubRingKind::AIMagic, ui);
                        return false;
                    }
                    if (opt == 12) {
                        // loc_4D37B: 4CAA3 -> [82h] = si.
                        battle_weapon_options_.clear();
                        battle_weapon_list_4c03e(u, battle_weapon_options_);
                        if (battle_weapon_options_.empty()) {
                            sfx(0x02);
                            if (battle_trace_)
                                fprintf(stderr, "COMBAT: AI weapon empty (4CAA3 buzz)\n");
                            return false;
                        }
                        ring_subkind_ = SubRingKind::AIWeapon;
                        ring_sub_open_ = true;
                        ring_sub_compute_layout(ui);
                        return false;
                    }
                    battle_ai_apply_second(ui, opt);
                    // Back to level 1 after confirming (the original jumps to loc_4D0D0).
                    ring_subkind_ = SubRingKind::AI1;
                    ring_sub_open_ = true;
                    ring_sub_compute_layout(ui);
                    return false;
                }
                case SubRingKind::AIMagic: {
                    // AIMagic level 3 (group -> b -> c): sub_4BFCA ids and unk_74FA8.
                    // Every pick hides the current stage (4B9D7) before the next stage
                    // is shown (4B8EB); the final pick returns to AI level 1.
                    if (ring_sub_magic_g_ < 0) {
                        const int g = opt - 1; // stage-0 id 1..7
                        ring_sub_close();
                        ring_sub_magic_g_ = g;
                        ring_sub_magic_d_ = -2;
                        if (battle_trace_)
                            fprintf(stderr, "COMBAT: AI magic a=%d g=%d\n", opt, g);
                        ring_sub_open(SubRingKind::AIMagic, ui);
                    } else if (ring_sub_magic_d_ == -2) {
                        const int d = (opt == 0) ? 7 : opt - 8;
                        ring_sub_close();
                        ring_sub_magic_d_ = d;
                        if (battle_trace_)
                            fprintf(stderr, "COMBAT: AI magic g=%d id=%d b=%d\n",
                                    ring_sub_magic_g_, opt, d);
                        ring_sub_open(SubRingKind::AIMagic, ui);
                    } else {
                        const int g = ring_sub_magic_g_, b = ring_sub_magic_d_;
                        const int c = (opt == 0) ? 7 : opt - 15;
                        const int v = battle_magic_ring_value(g, b, c);
                        // loc_4C94E: `dec ecx; idiv 3; test edx,edx` -> (v-1)%3 != 0 is the
                        // invalid slot and returns -1 (loc_4D337 keeps [80h]).
                        const int r = ((v - 1) % 3 != 0) ? -1
                            : (v - 1) + battle_spell_kind(u, (v - 1) / 21);
                        // 4C72A hides the level-3 ring before it returns R. loc_4D337
                        // then applies [80h] (R >= 0) and jumps to loc_4D0D0.
                        ring_sub_close();
                        if (r >= 0) u.ai_field_80 = (uint8_t)(r / 3);
                        if (battle_trace_) {
                            if (r >= 0)
                                fprintf(stderr, "COMBAT: AI magic g=%d b=%d c=%d v=%d R=%d -> [80h]=%d\n",
                                        g, b, c, v, r, r / 3);
                            else
                                fprintf(stderr, "COMBAT: AI magic g=%d b=%d c=%d v=%d R=%d -> [80h] unchanged\n",
                                        g, b, c, v, r);
                        }
                        ring_sub_magic_g_ = -1;
                        ring_sub_magic_d_ = -1;
                        ring_sub_open(SubRingKind::AI1, ui);
                    }
                    return false;
                }
                case SubRingKind::AIWeapon: {
                    if (battle_trace_) fprintf(stderr, "COMBAT: AI weapon si=%d -> [82h]\n", opt);
                    u.ai_mode = (int8_t)(opt & 0xFF);
                    ring_subkind_ = SubRingKind::AI1;
                    ring_sub_open_ = true;
                    ring_sub_compute_layout(ui);
                    return false;
                }
                default: break;
            }
        }
        // Without a click this falls through to the hotkey path (M/I/V/digits). The text
        // path and shortcuts stay available even with a sub-ring open, for verification.
        // (A handled left click has already returned above.)
    }

    // Ring hover update (the [ecx+5] of sub_4AC8A): relayout every frame so camera moves track.
    if (ring_open_ && !battle_magic_select_ && !battle_item_select_ && !battle_weapon_select_) {
        // sub_455BD (83277..83284): loc_4D7EA recentres on the stored 4D582 tile, then
        // rebuilds var_14/var_10 from the stored var_C/var_20 and 10971/10988 of the plain
        // unit tile and passes those to 455BD before 4B8EB - the mouse is not used here; it
        // only reaches 4AC8A through 4BA7F.
        int ring_sx = 0, ring_sy = 0;
        ring_unit_center(u, ring_sx, ring_sy);
        battle_hud_panel_relocate(ring_sx, ring_sy);
        ring_compute_layout(ui);
        const int hx = input_.get_mouse_x(), hy = input_.get_mouse_y();
        if (hover_scan_due(ring_hover_scan_us_) && hx >= 0 && hy >= 0)
            ring_set_hover(ring_hit_test(hx, hy));
    }

    // Right click is also a ring cancel (-1) (sub_4BA7F: 3/0x1B -> 0xFFFFFFFF) -> free wait,
    // with time still stopped. The 4A483 target cursor is cancelled the same way
    // (right click/Esc); the original also closes the cursor and returns to the ring.
    // sub_4A483 cancels only on Esc (1Bh) or event type 3 (`loc_4A7EB cmp dx,3`); a right
    // press inside the 7-tick window is type 5 and keeps the cursor running.
    if (battle_weapon_pending_si_ >= 0 &&
        ((input_.get_mouse().right_clicked && mouse_press_type(true) == 3) ||
         input_.is_key_pressed(SDLK_ESCAPE))) {
        if (battle_trace_) fprintf(stderr, "COMBAT: weapon cursor cancelled unit=%d\n", u.id);
        const bool was_1f19c = (battle_weapon_pending_kind_ == 6);
        if (was_1f19c) {
            battle_range_e8_.clear();                    // sub_44D67(0) (1F19C cancel)
            weather_tick_enabled_ = true;                // sub_103A0 (1F19C cancel)
            reset_unit_pose(u);                          // sub_12124 (1F19C cancel)
            battle_1f19c_clear();
        }
        battle_weapon_pending_si_ = -1;
        battle_weapon_pending_kind_ = 0;
        battle_weapon_pending_2ca40_ = -1;
        battle_pick_tx_ = battle_pick_ty_ = -1;
        back_to_ring(true); // 4C98A cancelled -> 4D490 still returns -2 -> 4D902 refresh
        return true;
    }
    // 4A483 target cancellation (right click/1Bh/3 -> -1): a single-target or area
    // centre selection returns to the ring without spending MP/TP. The 4A815 confirm
    // state above handles its own cancel path.
    if (battle_magic_select_ && !battle_magic_confirm_ &&
        battle_magic_pending_r_ >= 0 && input_.get_mouse().right_clicked &&
        mouse_press_type(true) == 3) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 4A483 right-cancel unit=%d R=%d\n",
                                    u.id, battle_magic_pending_r_);
        battle_magic_select_ = false;
        battle_magic_pending_r_ = -1;
        battle_magic_aim_ = MagicAimMode::None;
        back_to_ring();
        return true;
    }
    // Item cursor cancellation (sub_3B614/3B7CE/3BFAC/3C7D1 all test 4A483's -1 from a right
    // press type 3 or Esc and return to the ring without spending TP).
    if (battle_item_select_ && battle_item_pending_dx_ >= 0 &&
        input_.get_mouse().right_clicked && mouse_press_type(true) == 3) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 4A483 item right-cancel unit=%d dx=%d\n",
                                    u.id, battle_item_pending_dx_);
        battle_item_select_ = false;
        battle_item_pending_dx_ = -1;
        back_to_ring();
        return true;
    }
    // sub_4A483 loop tail (loc_4A6E7): sub_455BD runs only in the move-event branch
    // (loc_4A5CA, event type 1 or 6) with the live mouse position, so the HUD panel hops away
    // from the target cursor. Arrow keys (loc_4A73B -> loc_4A765), the v/V display and a right
    // drag (type 7 -> loc_4A765) skip it. No event queue exists here, so a pointer move is the
    // trigger and mouse_move_type() gives the type.
    if (battle_target_cursor_4a483()) {
        const int mt = mouse_move_type();
        const int hmx = input_.get_mouse_x(), hmy = input_.get_mouse_y();
        if ((mt == 1 || mt == 6) &&
            (hmx != battle_cursor_mouse_x_ || hmy != battle_cursor_mouse_y_)) {
            battle_cursor_mouse_x_ = hmx; battle_cursor_mouse_y_ = hmy;
            battle_hud_panel_relocate(hmx, hmy);
        }
    }
    {
        const MouseState& mst = input_.get_mouse();
        // A weapon-special 4A483 cursor has no select flag; a right press that is not type 3
        // (double click 5, or 0Bh with the other button held) is ignored by 4A483 (loc_4A7EB)
        // and must not fall through to the ring cancel path.
        if (mst.right_clicked && !battle_magic_select_ && !battle_item_select_ &&
            !battle_weapon_select_ && battle_weapon_pending_si_ < 0) {
            if (battle_trace_) fprintf(stderr, "COMBAT: ring right-cancel unit=%d (si=-1, free)\n", u.id);
            battle_ring_cancel_to_free(ui);
            return true;
        }
    }

    // sub_4A815 confirm: Enter/left click continues; Esc/right click cancels. For a
    // 28B24/28C8A/2B031 area centre the cancel returns to the 4A483 centre cursor,
    // while a caster-only confirm returns to the ring.
    if (battle_magic_confirm_) {
        const MouseState& cm = input_.get_mouse();
        // sub_4A815 (loc_4A890): confirm on 0Dh (Enter) or event type 2, cancel on 1Bh or
        // type 3. A double click (type 4/5) is neither and keeps the confirm loop.
        const bool ok = (input_.was_left_clicked() && mouse_press_type(false) == 2) ||
                        input_.is_key_pressed(SDLK_RETURN) || input_.is_key_pressed(SDLK_KP_ENTER);
        const bool cancel = input_.is_key_pressed(SDLK_ESCAPE) ||
                            (cm.right_clicked && mouse_press_type(true) == 3);
        if (!ok && !cancel) return true;
        const int r = battle_magic_pending_r_;
        const MagicAimMode aim = battle_magic_aim_;
        const int ctx = battle_magic_confirm_tx_;
        const int cty = battle_magic_confirm_ty_;
        battle_magic_confirm_ = false;
        battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
        if (cancel) {
            if (battle_trace_)
                fprintf(stderr, "COMBAT: 4A815 cancelled R=%d unit=%d area=%d\n",
                        r, u.id, aim == MagicAimMode::AreaCenter ? 1 : 0);
            if (aim == MagicAimMode::AreaCenter) {
                // 28B24/28C8A/2B031 jump back to 4A483, keeping R and the area mode; the
                // cursor loop re-runs 44D67(1) and the handler's 28540 reach.
                battle_magic_select_ = true;
                battle_magic_aim_ = MagicAimMode::AreaCenter;
                battle_cursor_mouse_x_ = input_.get_mouse_x();
                battle_cursor_mouse_y_ = input_.get_mouse_y();
                battle_magic_aim_paint(ui, r);
                return true;
            }
            battle_magic_select_ = false;
            battle_magic_pending_r_ = -1;
            battle_magic_aim_ = MagicAimMode::None;
            back_to_ring();
            return true;
        }
        const int si = battle_cast_magic(ui, r, ctx, cty);
        if (si == 0) {
            battle_magic_select_ = false;
            battle_magic_pending_r_ = -1;
            battle_magic_aim_ = MagicAimMode::None;
            if (battle_tp_changed() && (size_t)ui < units_.size())
                units_[(size_t)ui].combat_acc57 = 0; // 83317
            back_to_ring();
        } else if (si == 3 && aim == MagicAimMode::AreaCenter) {
            // The area listing was empty: 28B24 loops back to its centre cursor.
            if (battle_trace_) fprintf(stderr, "COMBAT: area centre R=%d has no targets, reselect\n", r);
            battle_magic_select_ = true;
            battle_magic_pending_r_ = r;
            battle_magic_aim_ = MagicAimMode::AreaCenter;
            battle_cursor_mouse_x_ = input_.get_mouse_x();
            battle_cursor_mouse_y_ = input_.get_mouse_y();
            battle_magic_aim_paint(ui, r);
        } else {
            battle_magic_select_ = false;
            battle_magic_pending_r_ = -1;
            battle_magic_aim_ = MagicAimMode::None;
            back_to_ring();
        }
        return true;
    }
    // Esc: cancels a selection back to the ring, or cancels the menu (-1) to free wait.
    if (input_.is_key_pressed(SDLK_ESCAPE)) {
        if (battle_attack_select_ || battle_magic_select_ || battle_item_select_ ||
            battle_weapon_select_) {
            if (battle_trace_) fprintf(stderr, "COMBAT: select cancelled unit=%d\n", u.id);
            back_to_ring();
            return true;
        }
        if (battle_trace_) fprintf(stderr, "COMBAT: ring cancelled unit=%d (si=-1, free)\n", u.id);
        battle_ring_cancel_to_free(ui); // 4B842 + free wait (queue kept, gauge restored, state stays 1)
        return true;
    }

    // sub_5580F converts click coordinates to tiles via sub_109A3/sub_109CE after the camera shift.
    if (input_.was_left_clicked()) {
        const int mx = input_.get_mouse_x();
        const int my = input_.get_mouse_y();
        // Ring icon click first (sub_4BA7F: hit -> id, miss -> move (-2, only when
        // FDAF2 == 0 and within +-12 px)).
        // Skip the icon test while a submenu (magic/item/weapon) selection is open.
        if (!battle_magic_select_ && !battle_item_select_ && !battle_weapon_select_ &&
            battle_weapon_pending_si_ < 0) {
            int menu_id = -1;
            // The layout was already computed by the hover update above, but the camera
            // may have moved on the click frame, so recompute once.
            ring_compute_layout(ui);
            if (ring_handle_click(ui, mx, my, menu_id)) {
                if (std::find(battle_menu_ids_.begin(), battle_menu_ids_.end(), menu_id) ==
                    battle_menu_ids_.end()) {
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: click id %d not offered, ignored (4BA7F)\n", menu_id);
                    return false;
                } else {
                    // sub_4D674 (83305): after sub_4BA7F returns a valid id, sub_4B9D7 hides the
                    // ring before sub_44DEC and the sub_4D442 dispatch, for every menu id.
                    ring_close_anim();
                    // Banner off/on around the sub_4D674 dispatch (83309/83316, sub_44DEC).
                    battle_overlay_mode_ = 0; // sub_44DEC(0)
                    battle_ring_dispatch(ui, menu_id);
                    // Turn the banner back on when the dispatch returned to the ring
                    // (4D7EA/4DA7B). On turn end, move or attack targeting, that state
                    // manages the banner.
                    if (battle_player_unit_ == ui && !battle_free_wait_ &&
                        battle_move_phase_ == 0 && battle_atk_phase_ == 0 &&
                        ring_subkind_ == SubRingKind::None)
                        battle_overlay_mode_ = 1; // sub_44DEC(1)
                    return false;
                }
            }
            // Miss: -2 (move) only within +-12 px of the unit centre and when FDAF2 == 0
            // (80698..80725). Other clicks outside the ring are ignored.
            if (battle_simple_ring_) {
                if (battle_trace_) fprintf(stderr, "COMBAT: miss click ignored (FDAF2=1)\n");
                return false;
            }
            // sub_4BA7F receives the same 4D582 centre as the ring layout (var_14/var_10),
            // not sub_135EB's +2 centre.
            const int ucx = ring_center_x_, ucy = ring_center_y_;
            if (mx < ucx - 12 || mx > ucx + 12 || my < ucy - 12 || my > ucy + 12) {
                if (battle_trace_) fprintf(stderr, "COMBAT: miss click outside +/-12px ignored (4BA7F)\n");
                return false;
            }
            // Within +-12 px -> enter move (the 5CF3E mouse warp is skipped in SDL).
        }
        const int tx = cam_tile_x_ + (mx - cam_fine_x_ - TILE_ANCHOR_X) / TOWN_TILE_W;
        const int ty = cam_tile_y_ + (my - cam_fine_y_ - TILE_ANCHOR_Y) / TOWN_TILE_H;
        if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return false;
        // 4A483 target cursor of a weapon special: when the picked tile is valid, that unit
        // becomes the target and the attack runs. loc_4A599 confirms only on event type 2.
        if (battle_weapon_pending_si_ >= 0) {
            if (mouse_press_type(false) != 2) return false;   // double click (4/5): keep cursor
            const int si = battle_weapon_pending_si_;
            const int kind = battle_weapon_pending_kind_;
            battle_pick_tx_ = tx;
            battle_pick_ty_ = ty;
            if (kind == 6) {
                // sub_1F19C(edx=1) accept (loc_1F3FA): mode 1 needs the last hovered unit
                // (F0648[0] = edi, count 1); the click tile only goes to 46E19 (FA8B0/FA8B4).
                if (!battle_weapon_pick_valid(ui, kind, si)) {
                    battle_pick_tx_ = battle_pick_ty_ = -1;
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: 1F19C kind=6 click ignored (no hovered hostile) unit=%d\n", u.id);
                    return false;   // keep the 1F19C cursor
                }
                battle_target_list_.assign(1, battle_1f19c_hover_); // F0B9C+2 = 1 ; F0648[0] = edi
                battle_atk_tx_ = tx;                               // sub_46E19 (click tile)
                battle_atk_ty_ = ty;
                battle_range_e8_.clear();                         // sub_44D67(0)
                weather_tick_enabled_ = true;                     // sub_103A0
                battle_1f19c_clear();
            } else if (!battle_weapon_pick_valid(ui, kind, si)) {
                battle_pick_tx_ = battle_pick_ty_ = -1;
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: warning: weapon si=%d kind=%d cursor tile=(%d,%d) invalid, wait\n",
                            si, kind, tx, ty);
                return false;   // keep the 4A483 cursor
            }
            battle_weapon_pending_si_ = -1;
            battle_weapon_pending_kind_ = 0;
            battle_use_weapon(ui, si);
            battle_pick_tx_ = battle_pick_ty_ = -1;
            if (battle_tp_changed() && (size_t)ui < units_.size())
                units_[(size_t)ui].combat_acc57 = 0; // 83317
            back_to_ring(true); // 4D490 returns -2 -> 4D902 refresh
            return false;
        }
        // Magic target selection: 4A483 unit click for 28982, or the centre click
        // that opens 4A815 for 28B24/28C8A/2B031.
        if (battle_magic_select_) {
            if (battle_magic_pending_r_ < 0) return false; // ignore a click before R is fixed
            if (mouse_press_type(false) != 2) return false;   // loc_4A599: type 2 only
            const int rc = battle_magic_pending_r_;
            const MagicAimMode aim = battle_magic_aim_mode(rc);
            if (aim == MagicAimMode::AreaCenter) {
                // 4A483's own gate: only a tile the handler's 28540 grid painted (13CBD).
                // Re-painting is idempotent and also covers the hotkey entry path.
                battle_magic_aim_paint(ui, rc);
                if (!battle_spell_range_ok(tx, ty)) {
                    if (battle_trace_)
                        fprintf(stderr, "COMBAT: 4A483 centre R=%d tile=(%d,%d) outside reach, ignored\n",
                                rc, tx, ty);
                    return false;
                }
                // 28A97/28C8A/2AF53 paint the affected area into E8F46 before 4A815.
                battle_spell_paint_area(ui, rc, tx, ty);
                battle_magic_aim_ = aim;
                battle_magic_confirm_ = true;
                battle_magic_confirm_tx_ = tx;
                battle_magic_confirm_ty_ = ty;
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 4A483 area centre R=%d tile=(%d,%d) -> 4A815\n",
                            rc, tx, ty);
                return false;
            }
            battle_magic_aim_paint(ui, rc);   // 28540 reach for the single-target cursor
            if (!battle_spell_range_ok(tx, ty)) {
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 4A483 target R=%d tile=(%d,%d) outside reach, ignored\n",
                            rc, tx, ty);
                return false;   // the cursor loop keeps running
            }
            const int si = battle_cast_magic(ui, rc, tx, ty);
            if (si == 0) {
                battle_magic_select_ = false;
                battle_magic_pending_r_ = -1;
                battle_magic_aim_ = MagicAimMode::None;
                if (battle_tp_changed() && (size_t)ui < units_.size()) units_[(size_t)ui].combat_acc57 = 0; // 83317
                back_to_ring();
            } else if (si == 3) {
                // 28982 keeps its 4A483 cursor after an invalid target.
            } else {
                // Any other handler result skips the 4C605 cost and returns to 4D674.
                battle_magic_select_ = false;
                battle_magic_pending_r_ = -1;
                battle_magic_aim_ = MagicAimMode::None;
                back_to_ring();
            }
            return false;
        }
        // Item target selection (only warp dx=0 uses a target).
        if (battle_item_select_) {
            if (battle_item_pending_dx_ < 0) return false; // waiting for an item number
            if (mouse_press_type(false) != 2) return false;   // loc_4A599: type 2 only
            const int dx = battle_item_pending_dx_;
            battle_item_select_ = false;
            battle_item_pending_dx_ = -1;
            const int si = battle_use_item(ui, dx, tx, ty);
            if (si == 3) {
                // 4A483 cursor loop: keep the cursor when the tile is not a destination
                // (warp / mount / dismount).
                battle_item_select_ = true;
                battle_item_pending_dx_ = dx;
                return false;
            }
            if (si == -4 || si == -3 || si == -1) { battle_var24_action_end_ = (si == -4); battle_player_end_turn(si == -4); }
            else {
                if (si > 0) battle_used_bits_ = (uint16_t)(battle_used_bits_ | (1u << (si - 1)));
                if (battle_tp_changed() && si != -3 && (size_t)ui < units_.size()) units_[(size_t)ui].combat_acc57 = 0; // 83317
                back_to_ring(si == -2); // 4CB5E -2 -> 4D902 refresh
            }
            return false;
        }
        // Map click on the ring = move (sub_4BA7F -2 -> loc_4D98E): destination (sub_4A483)
        // then facing (sub_16357).
        battle_move_begin(ui);
        return false;
    }

    // ---- sub-ring digit fallback (the original is mouse-only; kept for verification) ----
    // With a sub-ring open, digits and M/I/V are ignored (select with click or Esc).
    // The M/I/V paging and digit paths apply only while the sub-ring is closed (hotkey
    // entry). Click entry and hotkey entry are separate paths; both converge on R/dx/si
    // and then a target click.
    if (ring_subkind_ != SubRingKind::None && ring_sub_open_) {
        for (int k = 0; k < 9; ++k) {
            if (!input_.is_test_key_pressed((SDL_Keycode)(SDLK_1 + k))) continue;
            if (battle_trace_)
                fprintf(stderr, "COMBAT: number %d ignored (kind=%d, click used)\n",
                        k + 1, (int)ring_subkind_);
            return false;
        }
        // With a sub-ring open, M/I/V page changes are ignored (select with click or
        // digits). The original sub-ring is mouse-only too.
        if (input_.is_test_key_pressed(SDLK_m) || input_.is_test_key_pressed(SDLK_i) ||
            input_.is_test_key_pressed(SDLK_v))
            return false;
        // The main ring hotkeys (A/W/G/D/F/N/C) are ignored too; confirming or cancelling
        // the sub-ring comes first.
        if (input_.is_test_key_pressed(SDLK_a) || input_.is_test_key_pressed(SDLK_w) ||
            input_.is_test_key_pressed(SDLK_g) || input_.is_test_key_pressed(SDLK_d) ||
            input_.is_test_key_pressed(SDLK_f) || input_.is_test_key_pressed(SDLK_n) ||
            input_.is_test_key_pressed(SDLK_c) || input_.is_test_key_pressed(SDLK_RETURN))
            return false;
    }
    // ---- ring hotkeys (sub_4D442 dispatch; menu drawing in battle_player_show_menu) ----
    // A = attack (0): requires sub_1D124 and TP >= 40.
    if (input_.is_test_key_pressed(SDLK_a)) {
        if (!has_menu(0)) { if (battle_trace_) fprintf(stderr, "COMBAT: attack not offered unit=%d\n", u.id); return false; }
        battle_attack_begin(ui);                 // sub_4D442 id 0 -> sub_1F738
        return false;
    }
    // M = magic (6): group paging plus number selection, replacing the 4C72A 3-level
    // ring. The first M opens the first learned group; M while selecting advances a group
    // (a single group stays on the same page).
    if (input_.is_test_key_pressed(SDLK_m)) {
        if (!has_menu(6)) { if (battle_trace_) fprintf(stderr, "COMBAT: magic not offered unit=%d\n", u.id); return false; }
        if (!battle_magic_select_) {
            battle_magic_groups_.clear();
            for (int g = 0; g < 7; ++g)
                if (battle_spell_kind(u, g) >= 0) battle_magic_groups_.push_back(g);
            if (battle_magic_groups_.empty()) return false;
            battle_magic_page_ = 0;
            battle_magic_select_ = true;
            battle_magic_pending_r_ = -1;
            battle_attack_cancel();
            battle_item_select_ = false;
            battle_weapon_select_ = false;
        } else if (!battle_magic_groups_.empty()) {
            battle_magic_page_ = (battle_magic_page_ + 1) % (int)battle_magic_groups_.size();
            battle_magic_pending_r_ = -1;
        }
        battle_magic_show_page(ui);
        return false;
    }
    // I = item (7): pages of 7 plus number selection; I while selecting advances a page.
    if (input_.is_test_key_pressed(SDLK_i)) {
        if (!has_menu(7)) { if (battle_trace_) fprintf(stderr, "COMBAT: item not offered unit=%d\n", u.id); return false; }
        if (!battle_item_select_) {
            battle_item_full_options_ = battle_item_menu_ids(ui);
            if (battle_item_full_options_.empty()) return false;
            battle_item_page_ = 0;
            battle_item_select_ = true;
            battle_item_pending_dx_ = -1;
            battle_attack_cancel();
            battle_magic_select_ = false;
            battle_weapon_select_ = false;
        } else {
            const int npages = ((int)battle_item_full_options_.size() + 6) / 7;
            if (npages > 0) battle_item_page_ = (battle_item_page_ + 1) % npages;
            battle_item_pending_dx_ = -1;
        }
        battle_item_options_.clear();
        for (size_t s = (size_t)battle_item_page_ * 7;
             s < battle_item_full_options_.size() && s < (size_t)battle_item_page_ * 7 + 7; ++s)
            battle_item_options_.push_back(battle_item_full_options_[s]);
        return false;
    }
    // V = weapon submenu (1..5): 4C03E list plus 4C98A execution; 4CAA3 buzzes on an
    // empty list.
    if (input_.is_test_key_pressed(SDLK_v)) {
        bool offered = false;
        for (int id = 1; id <= 5; ++id) if (has_menu(id)) offered = true;
        if (!offered) { if (battle_trace_) fprintf(stderr, "COMBAT: weapon submenu not offered unit=%d\n", u.id); return false; }
        battle_weapon_options_.clear();
        battle_weapon_list_4c03e(u, battle_weapon_options_);
        if (battle_weapon_options_.empty()) {
            sfx(0x02); // sub_4CAA3 empty-list buzz
            if (battle_trace_) fprintf(stderr, "COMBAT: weapon submenu empty unit=%d (sub_4CAA3 buzz)\n", u.id);
            back_to_ring(); // si=0
            return false;
        }
        battle_weapon_select_ = true;
        battle_attack_cancel();
        battle_magic_select_ = false;
        battle_item_select_ = false;
        return false;
    }
    // W/Return = wait (8): heal via 4D3BA, then spend all TP.
    if (input_.is_test_key_pressed(SDLK_w) || input_.is_test_key_pressed(SDLK_RETURN)) {
        if (!has_menu(8)) { if (battle_trace_) fprintf(stderr, "COMBAT: wait not offered unit=%d\n", u.id); return false; }
        battle_wait_heal(ui); // sub_4D3BA (loc_4D4EB)
        battle_consume_tp(ui, battle_tp()); // 45B4E (all TP)
        if (battle_trace_) fprintf(stderr, "COMBAT: wait unit=%d\n", u.id);
        back_to_ring(); // si=0 -> TP < 10 -> end turn
        return false;
    }
    // G = guard (10): if (s16)[57h] < 500, [57h] += 20 (no clamp), TP = 0, end turn (-3).
    if (input_.is_test_key_pressed(SDLK_g)) {
        if (!has_menu(10)) { if (battle_trace_) fprintf(stderr, "COMBAT: guard not offered unit=%d\n", u.id); return false; }
        if ((int16_t)u.combat_acc57 < 500)
            u.combat_acc57 = (uint16_t)(u.combat_acc57 + 20);
        battle_tp_set(0); // sub_1A0BF(0)
        if (battle_trace_) fprintf(stderr, "COMBAT: guard unit=%d acc57=%u (si=-3)\n", u.id, (unsigned)u.combat_acc57);
        battle_player_end_turn(false); // TP < 10 -> 4D95A end (keeps [57h])
        return false;
    }
    // D = defend 40 (9): 45B4E(40), returns 1 (bit 0).
    if (input_.is_test_key_pressed(SDLK_d)) {
        if (!has_menu(9)) { if (battle_trace_) fprintf(stderr, "COMBAT: defend40 not offered unit=%d\n", u.id); return false; }
        battle_consume_tp(ui, 0x28);
        battle_used_bits_ = (uint16_t)(battle_used_bits_ | 0x01); // si=1
        if (battle_tp_changed()) u.combat_acc57 = 0;
        if (battle_trace_) fprintf(stderr, "COMBAT: defend40 unit=%d\n", u.id);
        back_to_ring();
        return false;
    }
    // F = defend 60 (12): 45B4E(60), returns 2 (bit 1 = counter stance).
    if (input_.is_test_key_pressed(SDLK_f)) {
        if (!has_menu(12)) { if (battle_trace_) fprintf(stderr, "COMBAT: defend60 not offered unit=%d\n", u.id); return false; }
        battle_consume_tp(ui, 0x3C);
        battle_used_bits_ = (uint16_t)(battle_used_bits_ | 0x02); // si=2
        if (battle_tp_changed()) u.combat_acc57 = 0;
        if (battle_trace_) fprintf(stderr, "COMBAT: defend60 unit=%d\n", u.id);
        back_to_ring();
        return false;
    }
    // N = info (11).
    if (input_.is_test_key_pressed(SDLK_n)) {
        battle_show_info(ui); // sub_493A3 text version (si=0)
        return false;
    }
    // C = AI setting (13): switches [83h] to 1 (auto) - minimal sub_4D06E, for verification.
    if (input_.is_test_key_pressed(SDLK_c)) {
        if (!has_menu(13)) { if (battle_trace_) fprintf(stderr, "COMBAT: ai-config not offered unit=%d\n", u.id); return false; }
        ring_handle_ai_config(ui);
        return false;
    }
    // Digits 1..7: magic/item/weapon sub-selection.
    for (int k = 0; k < 7; ++k) {
        if (!input_.is_test_key_pressed((SDL_Keycode)(SDLK_1 + k))) continue;
        if (battle_magic_select_ && (size_t)k < battle_magic_options_.size()) {
            const int r = battle_magic_options_[(size_t)k];
            if (battle_trace_) fprintf(stderr, "COMBAT: magic pick unit=%d R=%d %s\n", u.id, r, kSpellNames[r]);
            begin_magic_aim(r, (int)(int8_t)u.x, (int)(int8_t)u.y);
            return false;
        }
        if (battle_item_select_ && (size_t)k < battle_item_options_.size()) {
            const int dx = battle_item_options_[(size_t)k];
            battle_item_pending_dx_ = dx;
            if (dx == 0 || dx == 5 || dx == 9) {
                // Warp (3C7D1), mount/dismount (3B7CE/3B614) and teleport (3BFAC) open the
                // target click cursor.
                battle_cursor_mouse_x_ = input_.get_mouse_x();   // cursor opens
                battle_cursor_mouse_y_ = input_.get_mouse_y();
                if (dx == 0) battle_warp_prepare(ui);
                if (dx == 5) battle_item_mount_prepare(ui, units_[(size_t)ui].code_b != 0);
                if (dx == 9) battle_teleport_prepare(ui);
                return false;
            }
            battle_item_select_ = false;
            battle_item_pending_dx_ = -1;
            const int si = battle_use_item(ui, dx, -1, -1);
            if (si == -4 || si == -3 || si == -1) { battle_var24_action_end_ = (si == -4); battle_player_end_turn(si == -4); }
            else {
                if (si > 0) battle_used_bits_ = (uint16_t)(battle_used_bits_ | (1u << (si - 1)));
                if (battle_tp_changed() && si != -3 && (size_t)ui < units_.size())
                    units_[(size_t)ui].combat_acc57 = 0;
                back_to_ring(si == -2); // 4CB5E -2 -> 4D902 refresh
            }
            return false;
        }
        if (battle_weapon_select_ && (size_t)k < battle_weapon_options_.size()) {
            // 4C98A(si = 4C03E menu id): gate, execute, back to the ring (TP charged only on
            // success). The digit selects the list position, the id is what 4C98A expects.
            battle_weapon_select_ = false;
            battle_use_weapon(ui, battle_weapon_options_[(size_t)k]);
            if (battle_tp_changed() && (size_t)ui < units_.size())
                units_[(size_t)ui].combat_acc57 = 0; // 83317
            // 4A483 target cursor pending: do not reopen the ring.
            if (battle_weapon_pending_si_ >= 0) return false;
            back_to_ring(true); // 4D490 returns -2 -> 4D902 refresh
            return false;
        }
    }
    return false;
}

void CombatII::render_player_move_overlay() {
    if (battle_state_ != 1) return;
    // Free wait: hover box + HP only (49FE1 + 4A106); no ring or range.
    if (battle_free_wait_) {
        battle_render_free_hover();
        return;
    }
    if (battle_player_unit_ < 0 ||
        (size_t)battle_player_unit_ >= units_.size()) return;
    const CombatUnitPlacement& u = units_[(size_t)battle_player_unit_];
    uint8_t* bb = video_.get_backbuffer();
    if (!bb) return;
    if (battle_move_phase_ != 0) { render_move_overlay(); return; }
    // sub_4D674 loc_4D88F: 4B9D7 (hide) then 4D442 -> 1F738, so the attack target phase
    // (1F19C/1F466/4A815) has no ring - only the range shading remains. battle_attack_begin
    // already ran ring_close_anim, so no ring is drawn here either.
    if (battle_atk_phase_ != 0) {
        // Return with just the attack cursor/hover marker (no ring or unit/panel over the dim).
    } else if (ring_subkind_ != SubRingKind::None && ring_sub_open_) {
        render_sub_ring();
    } else if (!battle_magic_select_ && !battle_item_select_ && !battle_weapon_select_) {
        render_ring();
    } else if (ring_subkind_ == SubRingKind::None) {
        // During a text selection without a sub-ring (G2_NO_RING fallback), hide only the main
        // ring.
    } else {
        render_sub_ring();
    }
    // Active unit (12F2A) + HP (13498) over the dim layer, drawn only while the ring dim is
    // active; draw_speaker_frame covers both the box and the HP.
    if (battle_ring_dim_active()) {
        draw_speaker_frame(battle_player_unit_);
        battle_render_ring_panels(battle_player_unit_);
        // sub_4C72A draws "MP %d" at y=60h on every magic-ring stage; x is C2h or 1Eh
        // depending on whether the ring centre x (the eax argument; sub_4B0FB uses it as
        // x) is below/above A0h. The AI-config magic ring enters sub_4C72A too, so its
        // stages (AIMagic) show the same line.
        // The line goes through sub_5E048 (vsprintf) -> sub_5DD5B, i.e. the dialogue font
        // (NEWASCII/NEWHAN 8x16/16x16), not the TEXT.CHR small HUD font. sub_4C72A sets
        // sub_5DB66(4, 0x1106, 0xFF) before the line and restores mode 4 with 0x1100 after.
        if ((ring_subkind_ == SubRingKind::MagicG || ring_subkind_ == SubRingKind::MagicD ||
             ring_subkind_ == SubRingKind::MagicK || ring_subkind_ == SubRingKind::AIMagic) &&
            ring_sub_open_) {
            char mp[16];
            snprintf(mp, sizeof(mp), "MP %d", (int)(int16_t)u.combat_mp_50);
            const int mp_x = ring_sub_center_x_ < 0xA0 ? 0xC2 : 0x1E;
            font_.set_text_mode(4, 0x1106, 0xFF);
            font_.draw_string(bb, SCREEN_W, SCREEN_H, mp_x, 0x60, mp);
            font_.set_text_mode(4, 0x1100, 0xFF);
        }
    }
    // sub_1F19C marker/hover pass (also sub_2FD03 idx 18 via sub_1F19C(edx=1)):
    //   49E4E(caster, 5) sets the 24x16 tile marker; on a mouse update 4A321 clears the
    //   owner, 13CBD < 0 leaves it cleared (49EEE draws nothing), a valid tile takes 11DB2
    //   and 1201D: hostile occupant -> 49FE1 + 4A106 (unit frame + HP), otherwise
    //   49E4E(caster, 5) -> 49EEE draws the 24x16 marker on the mouse tile.
    // sub_1F19C loop render (loc_1F225): edi != 0 draws the 49FE1 hovered-unit frame +
    // 4A106/13498; otherwise 49EEE draws the 49E4E(caster,5) 24x16 tile marker at var_8/var_4.
    // Both the hover and the tile come from the event-driven cursor state, not live input.
    auto draw_1f19c_hover = [&]() {
        if (battle_1f19c_marker_ == 2 && battle_1f19c_hover_ >= 0 &&
            (size_t)battle_1f19c_hover_ < units_.size()) {
            draw_speaker_frame(battle_1f19c_hover_);            // sub_4A106 (owner = 49FE1 unit)
        } else if (battle_1f19c_marker_ == 1) {
            battle_draw_tile_marker(battle_1f19c_tx_, battle_1f19c_ty_); // sub_49EEE 24x16
        }
    };
    if (battle_atk_phase_ != 0) {
        // render_attack_range() draws the range shading behind the tiles; only the pointer
        // marker is added here.
        if (battle_atk_phase_ == 3) {
            // sub_1F466: 49E4E(unit, dl=4, 30h, 20h) -> 48x32 marker at var_10/var_C.
            if (battle_line_marker_on_)
                battle_draw_tile_marker(battle_line_cx_, battle_line_cy_, 0x30, 0x20);
        } else if (battle_atk_phase_ == 4) {
            // sub_4A815: 49E4E(unit, dl=5) -> one 24x16 marker at the selected tile.
            battle_draw_tile_marker(battle_atk_tx_, battle_atk_ty_);
        } else if (battle_atk_phase_ == 1 || battle_atk_phase_ == 2) {
            // sub_1F19C(edx=1) and sub_1F19C(edx=0) share the same marker/hover branch.
            draw_1f19c_hover();
        }
        return;
    }
    // sub_2FD03 idx 18 uses sub_1F19C(edx=1), not sub_4A483.
    if (battle_weapon_pending_si_ >= 0 && battle_weapon_pending_kind_ == 6) {
        draw_1f19c_hover();
        return;
    }
    // sub_4A483 target cursor: the loop paints the 24x16 tile marker (sub_49E4E dl=5 -> sub_49EEE)
    // on the clamped mouse tile (loc_4A765: 2..W-3 / 2..H-3). ecx = 0 (magic, 2EB61/356DB/
    // 39A49, 3B614/3B7CE) keeps the marker on unconditionally. ecx = 1 (2E25B kind 5, 308EE
    // kind 2, 3BFAC dx 9, 3C7D1 dx 0) clears it with sub_4A321 and re-enables it only when
    // sub_13CBD(x,y) >= 0 and the occupant is none or the caster (loc_4A620..loc_4A6D7).
    // sub_4A815 below draws the same 24x16 marker, fixed at its stored tile.
    if (battle_target_cursor_4a483()) {
        const int mmx = input_.get_mouse_x(), mmy = input_.get_mouse_y();
        if (mmx >= 0 && mmy >= 0) {
            int tx = cam_tile_x_ + (mmx - cam_fine_x_ - TILE_ANCHOR_X) / TOWN_TILE_W;              // sub_109A3
            const int dy = mmy - cam_fine_y_ - TILE_ANCHOR_Y;                                      // sub_109CE: sar 4
            int ty = cam_tile_y_ + (dy >= 0 ? dy / TOWN_TILE_H : -((-dy + TOWN_TILE_H - 1) / TOWN_TILE_H));
            if (tx < 2) tx = 2; else if (tx > (int)map_w_ - 3) tx = (int)map_w_ - 3;
            if (ty < 2) ty = 2; else if (ty > (int)map_h_ - 3) ty = (int)map_h_ - 3;
            bool marker_on = true;
            if (battle_weapon_pending_si_ >= 0 &&
                (battle_weapon_pending_kind_ == 2 || battle_weapon_pending_kind_ == 5)) {
                const bool grid_ok = battle_e8_grid_.size() == (size_t)map_w_ * (size_t)map_h_ &&
                    battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) >= 0;                 // sub_13CBD
                const int occ = battle_unit_index_at(tx, ty);                          // sub_11DB2
                marker_on = grid_ok && (occ < 0 || occ == battle_player_unit_);
            } else if (battle_item_select_ && battle_item_pending_dx_ >= 0 &&
                       (battle_item_pending_dx_ == 0 || battle_item_pending_dx_ == 9)) {
                const bool grid_ok = battle_e8_grid_.size() == (size_t)map_w_ * (size_t)map_h_ &&
                    battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) >= 0;                 // sub_13CBD
                const int occ = battle_unit_index_at(tx, ty);                          // sub_11DB2
                marker_on = grid_ok && (occ < 0 || occ == battle_player_unit_);
            }
            if (marker_on && tx >= 0 && ty >= 0 && tx < (int)map_w_ && ty < (int)map_h_)
                battle_draw_tile_marker(tx, ty);
        }
    }
    if (battle_magic_confirm_) {
        // sub_4A815 cursor: the selected area centre, or the caster for a
        // confirmation-only handler. The routine draws one frame with 44D67(1) + 45559,
        // clears the shading with 44D67(0), runs 4A321 (marker off) and 49E4E, then each
        // loop iteration draws that marker with 49EEE at the stored tile. edx survives
        // 44D67, 45559 and 4A321, so 49E4E still sees dl = 5 and the size is the fixed
        // 24x16 tile, not the unit footprint.
        const int tx = battle_magic_confirm_tx_ >= 0 ? battle_magic_confirm_tx_ : (int)(int8_t)u.x;
        const int ty = battle_magic_confirm_ty_ >= 0 ? battle_magic_confirm_ty_ : (int)(int8_t)u.y;
        battle_draw_tile_marker(tx, ty);
    }
    // render_player_move_range() draws the move range behind the base tiles and in front
    // of the units (sub_454B3 order). The original has no radius-3 dot fallback: the ring
    // phase (4D674) paints the 1CC09 range, and the move phase shows only the cursor when
    // the diffusion gate was not met.
    return;
}

// Diffusion step of sub_4D674 -> sub_16834: sub_14032 (blocker marks) plus sub_143F3
// (budget propagation). The budget is the AI's var_18*4 (var_18 = trunc((shared-10)/10),
// sub_40295 ECX); battle_ai_build_diffusion() reproduces the sub_14032 + sub_143F3
// decision step, so it is reused here.
void CombatII::battle_player_begin_overlay(int unit_index) {
    battle_player_diffusion_.clear();
    battle_player_diffusion_valid_ = false;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (map_w_ == 0 || map_h_ == 0) return;
    // loc_4D98E: budget = ((TP-var18)/10)*4 (83478..83489); var18 is refreshed by 167C9
    // during the turn.
    const int tp = (int)battle_ai_gauge_baseline_; // sub_1A0E9
    int budget = ((tp - battle_move_var18_) / 10) * 4;
    if (budget < 0) budget = 0;
    std::vector<int> grid = battle_ai_build_diffusion(unit_index, budget);
    if (grid.empty()) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: player overlay unit=%d no diffusion (mobility gate), radius-3 fallback\n",
                    units_[(size_t)unit_index].id);
        return;
    }
    // sub_16834 player diffusion (14032+143F3) leaves actor at budget (1430E).
    // battle_ai_build_diffusion bakes the 3CA3C-head refresh (+1) for AI scoring,
    // so restore the base value here; otherwise sub_15523 (E8==EDD72 arrival)
    // never hits and every destination is rejected.
    {
        const auto& au = units_[(size_t)unit_index];
        const int ax = (int)(int8_t)au.x, ay = (int)(int8_t)au.y;
        if (ax >= 0 && ay >= 0 && ax < (int)map_w_ && ay < (int)map_h_ &&
            (size_t)ay * (size_t)map_w_ + (size_t)ax < grid.size())
            grid[(size_t)ay * (size_t)map_w_ + (size_t)ax] = budget;
    }
    battle_player_diffusion_ = std::move(grid);
    battle_player_diffusion_valid_ = true; // sub_44D67(1) = word_FA8BC
    if (battle_trace_) {
        int nreach = 0;
        for (int v : battle_player_diffusion_) if (v >= 0) nreach++;
        fprintf(stderr, "COMBAT: player overlay unit=%d diffusion budget=%d (TP=%d var18=%d) reachable=%d\n",
                units_[(size_t)unit_index].id, budget, tp, battle_move_var18_, nreach);
    }
}

// sub_1547F: called by sub_454B3 (-> render_battle_map) behind the base tiles when
// word_FA8BC != 0. For every reached tile of the 13x13 viewport (E8 >= 0,
// `cmp word,0; jge`) it runs the whole 24x16 tile through LUT row 1 (sub_6104A(1)) via
// sub_10130.
// ---- TP (turn points) gauge arithmetic (sub_1A0E9/1A0BF/1A0C6/45B4E/1A0AD) ----
//   shared word (F0426+2) = battle_ai_gauge_baseline_, snapshot (F042A) =
//   battle_turn_start_tp_. sub_45B4E(unit, amount) clears [unit+57h] and then subtracts
//   amount in 5-point animation steps; only the net result matters for drawing, so the
//   port applies TP -= amount (floored at 0) with [57h] = 0.
void CombatII::battle_tp_consume(int n) {
    int v = (int)battle_ai_gauge_baseline_ - n;
    if (v < 0) v = 0;
    battle_ai_gauge_baseline_ = (int16_t)v; // sub_1A0C6 (0 clamp)
}

// sub_1A0F0 (14840..14854): edx = eax (new value). When F042F is 1 it plays sub_45ACF,
// otherwise sub_45A41, then stores the new value with `mov F042F, dl`. The transition is
// chosen from the previous value only (setting 1 while already 1 still runs 45ACF, as in
// the original):
//   previous 1 (clock) -> 45ACF: TIME_GRA #3 -> #2 -> #1 (the clock folds away)
//   anything else (TP gauge 0/2) -> 45A41: TIME_GRA #1 -> #2 -> #3 (unfolds)
// Original call sites: end of 19D53 (line 1914, entering the next unit's wait), just
// before the 4D674 ring display (2), and the 4DB4E exit (1).
void CombatII::battle_set_420f(int v) {
    battle_gauge_transition(battle_flag_420f_ != 1);
    battle_flag_420f_ = (uint8_t)(v & 0xFF);
}

// Body of sub_45A41 (ascending: cx=1..3) / sub_45ACF (descending: cx=3..1)
// (72234..72314):
//   word_7500E = 0 (hide the gauge/clock body) -> sub_1033B(0Ah)
//   do { sub_499E4 (wait 10 ticks); sub_454B3 (camera BA83C/BA838: map + units + full
//        sub_454D5 HUD/banner); sub_5EE51 (flat transparent blit of TIME_GRA #cx at
//        (75008>>16 + xo[cx], 7500C + yo[cx])); sub_5E9E8 (present) } while cx advances
//   word_7500E = 1; sub_45559 (redraw the map and present - F042F is still the old value).
// Deviation: the final sub_45559 frame still shows the old state, which the original
// immediately overwrites by the next draw; with vsync present that flickers for one frame,
// so the port skips the present and only restores word_7500E.
void CombatII::battle_gauge_transition(bool ascending) {
    if (!time_gra_tried_) load_time_gra();
    battle_gauge_visible_ = false; // mov word_7500E, 0
    game_timer_set(10);            // mov eax,0Ah; call sub_1033B
    for (int cx = ascending ? 1 : 3; ascending ? (cx < 4) : (cx > 0); cx += ascending ? 1 : -1) {
        wait_game_tick();          // call sub_499E4
        render_battle_frame();     // call sub_454B3 (falls into sub_454D5; gauge/clock skipped while 7500E=0)
        render_overlay();          // port-only text hint (not in the original) to avoid inter-frame flicker
        if (time_gra_loaded_) {
            // Movsx eax,cx; imul eax,0Ch -> FA6EA/FA6EC/FA6F0[cx*12] = xo/yo/ptr of TIME_GRA entry
            // cx
            if (const SpriteEntry* sp = time_gra_.get(cx)) {
                blit_flat_transparent(battle_gauge_x_ + (int)sp->x_offset,
                                      battle_gauge_y_ + (int)sp->y_offset, sp->pixel_data);
            } else if (battle_trace_) {
                fprintf(stderr, "COMBAT: warning: sub_45%s TIME_GRA entry %d missing (count=%d)\n",
                        ascending ? "A41" : "ACF", cx, time_gra_.count());
            }
        }
        video_.present();          // call sub_5E9E8
    }
    battle_gauge_visible_ = true;  // mov word_7500E, 1
    if (battle_trace_)
        fprintf(stderr, "COMBAT: sub_1A0F0 transition %s (F042F=%d)\n",
                ascending ? "45A41 #1->#3" : "45ACF #3->#1", (int)battle_flag_420f_);
}

void CombatII::battle_consume_tp(int unit_index, int amount) {
    if (unit_index >= 0 && (size_t)unit_index < units_.size())
        units_[(size_t)unit_index].combat_acc57 = 0; // mov [eax+57h],0
    battle_tp_consume(amount);
    if (battle_trace_)
        fprintf(stderr, "COMBAT: consume TP unit=%d amount=%d remain=%d\n",
                unit_index >= 0 && (size_t)unit_index < units_.size() ?
                    units_[(size_t)unit_index].id : -1,
                amount, (int)battle_ai_gauge_baseline_);
}

// sub_167C9: 10 + 30 x (hostile units in the self+four-neighbour cross).
// (Walk of sub_1AC08/1AC59 + sub_11DB2 validity + sub_1201D hostility.)
// sub_167C9 calls sub_1AC08 with ebx=1, so only the radius-1 cross of 1AC08 is walked:
// (0,-1), (-1,0), (0,0), (1,0), (0,1) in oracle.diamond order. Emulator runs confirmed
// that south d2, diagonal d3 and east d8/d9 are not counted - only d1 adds 30.
int CombatII::battle_move_again_threshold(int unit_index) const {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 10;
    const auto& actor = units_[(size_t)unit_index];
    const int ax = (int)(int8_t)actor.x, ay = (int)(int8_t)actor.y;
    static constexpr int kDx[5] = { 0, -1, 0, 1, 0 };
    static constexpr int kDy[5] = { -1, 0, 0, 0, 1 };
    int n = 0;
    for (int i = 0; i < 5; ++i) {
        const int x = ax + kDx[i], y = ay + kDy[i];
        if (x < 2 || y < 4 || x >= (int)map_w_ - 2 || y >= (int)map_h_ - 4) continue; // 11DB2 guard
        const int oi = battle_unit_index_at(x, y);
        if (oi < 0 || (size_t)oi >= units_.size()) continue;
        const auto& other = units_[(size_t)oi];
        if (!other.active || other.hp <= 0) continue;
        if (battle_armies_hostile(battle_effective_army(actor),
                                  battle_effective_army(other))) n++;
    }
    return 10 + 30 * n; // esi = 0Ah + 1Eh per hostile unit
}

// loc_4D98E cost: consume = var_18 + ((budget - E8[dest]) / 4) * 10.
// (16834 returns the remaining E8[dest] in eax; ebx = var_18 and ecx = 10 both survive the
// calls. `sar eax,2` rounds down. var_18 is the 167C9 refresh (10 + 30 per adjacent hostile),
// not the initial 10, so a re-move next to enemies costs more.)
int CombatII::battle_move_tp_cost(int budget, int e8dest) const {
    const int diff = budget - e8dest;
    return battle_move_var18_ + (diff >> 2) * 10;
}

// The sub_1D124 gate lives in combatii_player.cpp (battle_player_can_attack -> g2range).

// sub_4BD26: enumerate the main ring options in code order: 0, 1..5 by weapon class,
// 6, 7, 9, 12, 10, 11, 8, 13. The compact ring (word_FDAF2 == 1) has only {0x0D, 0x0B}
// (80868..80876): 0x0D = 13 (AI setting), 0x0B = 11 (info).
std::vector<int> CombatII::battle_player_menu_ids(int unit_index) {
    if (battle_simple_ring_) return std::vector<int>{13, 11};
    std::vector<int> ids;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return ids;
    const auto& u = units_[(size_t)unit_index];
    const int tp = battle_tp();
    const int cls = (int)u.combat_class;
    const int wc = weapon_class(u);
    const int kind = (int)sce_map_kind_;
    const int hp_raw = battle_hp_raw(u);
    const int max_raw = battle_max_hp_raw(u);
    // Id 0 (attack): 1D124 and TP >= 40 (0x28).
    if (battle_player_can_attack(unit_index) && tp >= 0x28) ids.push_back(0);
    // Ids 1..5 by weapon class: TP >= 70, code_b == 0, type < 0x12C, HP > 500, kind < 4.
    if (tp >= 0x46 && u.code_b == 0 && u.sprite_type < 0x12C && hp_raw > 500 && kind < 4) {
        // off_4BD0E jump table (80858..80870): index 0 -> class 2Fh/30h adds 5,
        // 1 -> [38h] adds 1, 2 -> nothing, 3 -> [39h] adds 2, 4 -> [3Ah] adds 3,
        // 5 -> [3Bh] adds 4. The counts sit one weapon class higher than the id.
        int sub = -1;
        if (wc == 0 && (u.combat_class == 0x2F || u.combat_class == 0x30)) sub = 5;
        else if (wc == 1 && u.weap_cnt_38 > 0) sub = 1;
        else if (wc == 3 && u.weap_cnt_39 > 0) sub = 2;
        else if (wc == 4 && u.weap_cnt_3a > 0) sub = 3;
        else if (wc == 5 && u.weap_cnt_3b > 0) sub = 4;
        if (sub >= 0) ids.push_back(sub);
    }
    // Id 6 (magic): MP > 0, TP >= 50, [1Eh]&8 == 0, kind < 4 and some g with kind >= 0.
    if (u.combat_mp_50 > 0 && tp >= 0x32 && !(u.combat_flags_1e & 8) && kind < 4) {
        for (int g = 0; g < 7; ++g)
            if (battle_spell_kind(u, g) >= 0) { ids.push_back(6); break; }
    }
    // Id 7 (item): TP >= 60, [12h] == 0, kind < 4, max/10 < cur, and type < 0x12C or code_b.
    if (tp >= 0x3C && u.item_use_12 == 0 && kind < 4 && max_raw / 10 < hp_raw &&
        (u.sprite_type < 0x12C || (u.code_b >= 1 && u.code_b <= 4) ||
         (u.code_b >= 0x0F && u.code_b <= 0x16))) ids.push_back(7);
    // Id 9 (defend 40): TP >= 40 and kind < 4.
    if (tp >= 0x28 && kind < 4) ids.push_back(9);
    // Id 12 (defend 60): TP >= 60, kind < 4, WC < 5 and 73B59[class] == 0.
    if (tp >= 0x3C && kind < 4 && wc < 5 && battle_class_73b59(cls, 0) == 0) ids.push_back(12);
    // Id 10 (guard): TP == [54h], type < 0x12C and kind < 4.
    if (tp == (int)u.combat_value_54 && u.sprite_type < 0x12C && kind < 4) ids.push_back(10);
    // Id 11 (info): always.
    ids.push_back(11);
    // Id 8 (wait/heal): TP > 20.
    if (tp > 0x14) ids.push_back(8);
    // Id 13 (move setting): always.
    ids.push_back(13);
   (void)cls;
    return ids;
}

// sub_28429: tier + charge -> kind (-1 excluded; 0..2).
int CombatII::battle_spell_kind(const CombatUnitPlacement& u, int group) const {
    if (group < 0 || group > 6) return -1;
    const int cls = (int)u.combat_class;
    const int tier = (cls >= 0 && cls < 165) ? (int)kSpellLearn[cls][group] : 0;
    int v = (tier ? 1 : 0) + (int)u.spell_charge_2e[group];
    if (v > 3) v = 3;
    return v - 1;
}

// sub_28480: TP threshold (T[d] for WC 2, otherwise 2*T[d]).
int CombatII::battle_spell_thr(const CombatUnitPlacement& u, int d) const {
    if (d < 0 || d > 6) return 0x7FFF;
    const int t = (int)kSpellTP[d];
    return weapon_class(u) == 2 ? t : t * 2;
}

// Ring display: the sub_4B767/4B8EB graphic ring plus the overlay text (fallback and
// verification). With the ring loaded it draws the icon circle (final layout of
// sub_4B0FB); the text stays as a hotkey hint, since the original is mouse-only.
void CombatII::battle_player_show_menu(int unit_index, bool first_entry) {
    battle_menu_ids_ = battle_player_menu_ids(unit_index);
    if (battle_trace_) {
        fprintf(stderr, "COMBAT: ring unit=%d ids=",
                unit_index >= 0 && (size_t)unit_index < units_.size() ?
                    units_[(size_t)unit_index].id : -1);
        for (int id : battle_menu_ids_) fprintf(stderr, "%d ", id);
        fprintf(stderr, "(TP=%d simple=%d)\n", battle_tp(), battle_simple_ring_ ? 1 : 0);
    }
    // The 4D674 ring-phase shading is the attack range (1CC09); the move range appears
    // only after 16834.
    battle_range_mark(unit_index); // the sub_1CC09 range (shared E8 grid, per facing/weapon)
    // First entry into sub_4D674: after 1CC09 -> 4B0F5 -> 4BD26 -> 4AD69 and before
    // 44D67(1)/4B767 (ring open), sub_1A0F0(2) plays the clock -> TP gauge transition
    // (45ACF/45A41) and sets F042F = 2. The 4D7EA redraw loop (ring returns after a move
    // or attack) does not call 1A0F0.
    if (first_entry) battle_set_420f(2);
    // loc_4D7EA runs this block only while the ring is hidden (word_FDAEE == 0): it draws the
    // ring range/markers, then recentres with the tile saved by sub_4D582 and finally runs the
    // 4B8EB open. The first 4D674 entry has already centred in its prologue (FDAEE == 1 there),
    // so first_entry skips the duplicate.
    if (!first_entry && !ring_open_) {
        camera_center_on(battle_ring_center_tx_, battle_ring_center_ty_); // sub_1124A
        if (should_exit_) return;
    }
    ring_open_anim(unit_index); // the sub_4B767/4B8EB ring open (sfx 0x1F + FDAEE=1 + layout)
}

// sub_4D582 (83023..83124): converts the sprite centre plus the wc5/0x0B facing offset
// back to a tile. Original order: D66A8 pose-0 entry (entry[4]/[5] + w/h/2 + 12/-2) -> store
// in [ecx]/[arg] -> 174CF (ecx=3 when wc is 5/0x0B, else 0) -> facing [63h] (0 south y+,
// 1 west x-, 2 north y-, 3 east x+) added to the *unit tile* -> 10971/10988 (current cam)
// -> compose the centre -> 109A3/109CE (current cam) -> tile -> 1124A. The +-3 is in tiles.
// 1-7 are all wc1 1x1, so off = 0 and the result is the unit tile or one tile north of it
// (the visual centre sits 3 px above the tile top and crosses the boundary). Y follows the
// visual centre (sy-2, draw+half); the +2 of unit_screen_center is relative to the trail
// (1E2EA) and 4 px lower.
// sub_109A3 uses `idiv` (truncate toward zero); sub_109CE uses `sar` (floor).
static int trunc_div_4d582(int a, int b) { return a / b; }
static int floor_div_4d582(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
std::pair<int,int> CombatII::battle_4d582_tile(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return {cam_tile_x_ + 6, cam_tile_y_ + 6};
    const CombatUnitPlacement& u = units_[(size_t)unit_index];
    // sub_4D582 writes var_C/var_20 first (83054..83070): the pose-0 D66A8 entry's
    // 12 + x_off + w/2 and -2 + y_off + h/2. 4D674 keeps them for the 4D7EA/4D98E 455BD
    // tests, which do not call 4D582 again, so the offsets outlive a facing change (a move
    // or an attack) until the next 4D582 (entry, 4DA7B, 4D902).
    // sub_4D582 indexes D66A8 + 572*slot + 143*facing: the pose-0 entry, not [64h].
    const NC2Frame* fr = nc2_frame_for(u.sprite_type, u.facing & 3, 0);
    if (fr) {
        battle_4d582_px_x_ = 12 + (int)fr->x_off + fr->w / 2;
        battle_4d582_px_y_ = -2 + (int)fr->y_off + fr->h / 2;
    } else {
        battle_4d582_px_x_ = 12; // no NC2: the CITIZEN convention is unknown
        battle_4d582_px_y_ = 4;
    }
    if (u.x < 0 || u.y < 0 || u.x >= (int)map_w_ || u.y >= (int)map_h_) return {u.x, u.y};
    // Tile top-left for the current cam (sub_10971/10988, TILE_ANCHOR 4/4).
    const int sx = (u.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X;
    const int sy = (u.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y;
    if (!fr) return {u.x, u.y}; // no NC2: use the unit tile
    // D66A8 raw footprint; large sprites use the same formula (the +-3 branch is only a wc gate).
    if (battle_trace_) {
        uint8_t raw[13];
        // battle_d66a8_raw shares the nc2_frame_for cache, so large sprites report measured w/h.
        int foot_w = fr->tile_w, foot_h = fr->tile_h;
        if (foot_w != 1 || foot_h != 1)
            fprintf(stderr, "COMBAT: 4D582 large footprint type=%d %dx%d (D66A8 raw table, tile derived from the visual centre)\n",
                    u.sprite_type, foot_w, foot_h);
        (void)raw;
    }
    // Visual centre: X = sx+var_C, Y = sy+var_20 (draw(sx+12,sy-2) + half).
    const int cx = sx + battle_4d582_px_x_;
    const int cy = sy + battle_4d582_px_y_;
    // Screen -> tile: sub_109A3 (x) uses `idiv` (truncate toward zero), sub_109CE (y)
    // uses `sar` (floor). Only x differs for negative off-screen pixels.
    int tx = cam_tile_x_ + trunc_div_4d582(cx - cam_fine_x_ - TILE_ANCHOR_X, TOWN_TILE_W);
    int ty = cam_tile_y_ + floor_div_4d582(cy - cam_fine_y_ - TILE_ANCHOR_Y, TOWN_TILE_H);
    // 4D611..4D633: the wc 5/0Bh offset is added to the unit tile (bx/dx) and then fed through
    // sub_10971/10988 (tile -> screen) before 109A3/109CE, so it is 3 *tiles*, not 3 pixels.
    const int wc = weapon_class(u);
    const int off = (wc == 5 || wc == 0x0B) ? 3 : 0;
    switch (u.facing & 3) {
        case 0: ty += off; break; // south: y+
        case 1: tx -= off; break; // west: x-
        case 2: ty -= off; break; // north: y-
        default: tx += off; break; // east: x+
    }
    if (battle_trace_) {
        // Log only wc5/0x0B, large sprites and tile changes (1-7 are wc1 1x1 and match
        // the unit tile).
        if (off != 0 || tx != u.x || ty != u.y)
            fprintf(stderr, "COMBAT: 4D582 unit=%d tile=(%d,%d) center=(%d,%d) wc=%d off=%d(tiles)->tile=(%d,%d)\n",
                    u.id, u.x, u.y, cx, cy, wc, off, tx, ty);
    }
    return {tx, ty};
}

void CombatII::battle_4d582_center(int unit_index) {
    auto t = battle_4d582_tile(unit_index);
    camera_center_on(t.first, t.second); // sub_1124A (the later 49FE1 + 4A106 is drawn as hover/ring)
}

// Entering sub_4D674 (83125..83226): 4D582 + 1124A + 455BD + 1CC09 + ring + 44D67(1) +
// 4B767. The FDAF2 branch (83160..83167) takes the compact ring when [56h] != FF, or
// [56h] == FF and 19FA3 == 3. Called from free wait by clicking an ally or cycling with
// the right button; false rejects entry (info paths and so on).
bool CombatII::battle_player_enter_ring(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    CombatUnitPlacement& u = units_[(size_t)unit_index];
    if (!u.active || u.hp <= 0) return false;
    // sub_4D674 prologue (83130..83155):
    //   test byte [ebx+1Eh],10h -> loc_4DB76 (exit, no ring)
    //   test byte [eax+14h],2   -> loc_4DB76
    //   cmp byte [eax+83h],1 / jb -> 4D6B8; otherwise sub_4D06E(x,y) runs first and only a
    //   return 1 continues into the ring.
    if (u.combat_flags_1e & 0x10) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 4D674 reject unit=%d id=%d [1Eh]&10\n", unit_index, u.id);
        return false;
    }
    if (u.combat_flags_14 & 2) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 4D674 reject unit=%d id=%d [14h]&2\n", unit_index, u.id);
        return false;
    }
    // sub_4D674 prologue (83151..83157): [83h] >= 1 runs sub_4D06E *before* the FDAF2
    // branch and before 19FAB initialises the TP baseline. sub_4D06E returns 1 only for
    // the id 13 (AI off) pick, which clears [83h] and restarts this whole entry
    // (loc_4D6B8); a -1 cancel exits 4D674 at loc_4DB76 without any settlement.
    if (u.auto_battle >= 1) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: 4D674 [83h]=%u -> sub_4D06E first\n", (unsigned)u.auto_battle);
        // sub_4D06E blocks in its own input loop before 4D674 publishes any ring state. The
        // port's loop is the shared sub-ring state machine, so the current unit must be
        // published before ring_handle_ai_config opens the sub-ring. None of the later
        // 4D674 state (FDAF2, [56h], 19FAB, var_28) is touched here.
        battle_player_unit_ = unit_index;
        battle_free_wait_ = false;
        battle_free_hover_ = -1;
        battle_ai_config_direct_ = true;
        ring_handle_ai_config(unit_index);
        return true;
    }
    // [56h] FDAF2 branch: ([56h] != FF) or ([56h] == FF and F042E == 3).
    const bool simple = (u.battle_gauge != 0xFF) || (u.battle_gauge == 0xFF && battle_state_ == 3);
    battle_simple_ring_ = simple;
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 4D674 enter unit=%d id=%d gauge=%u state=%u FDAF2=%d\n",
                unit_index, u.id, (unsigned)u.battle_gauge, (unsigned)battle_state_, simple ? 1 : 0);
    battle_player_unit_ = unit_index;
    battle_free_wait_ = false;
    battle_free_hover_ = -1;
    battle_attack_cancel();
    battle_move_cancel();
    // sub_19FAB shared gauge - the TP baseline.
    battle_prepare_ai_gauge_baseline(u);
    if (!simple) {
        // FDAF2 == 0: save [56h] then clear it (4D6D7); the compact ring leaves the gauge alone.
        battle_saved_gauge_ = u.battle_gauge;
        u.battle_gauge = 0;
    } else {
        battle_saved_gauge_ = u.battle_gauge;
    }
    // var_28 (83198..83238): 2 when 73B59[class*9+0] == 1, else 0. It is ORed into [13h] on
    // the 197AD exit and picks the pose branch ([64h]=0 vs sub_12124).
    battle_used_bits_ = (battle_class_73b59((int)u.combat_class, 0) == 1) ? 2 : 0;
    battle_var24_action_end_ = false; // var_24=0
    battle_move_var18_ = 10; // var_18=0Ah (83243)
    battle_magic_select_ = false;
    battle_item_select_ = false;
    battle_weapon_select_ = false;
    battle_magic_pending_r_ = -1;
    battle_magic_aim_ = MagicAimMode::None;
    battle_magic_confirm_ = false;
    battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
    battle_item_pending_dx_ = -1;
    // sub_4D582 + 1124A: D66A8 visual centre + wc5/0x0B facing offset -> tile; large
    // sprites use the raw footprint. 4D674 keeps the result in var_4/var_1C for the 4D7EA
    // redisplay loop (which does not recompute 4D582).
    const auto ring_tile = battle_4d582_tile(unit_index);
    battle_ring_center_tx_ = ring_tile.first;
    battle_ring_center_ty_ = ring_tile.second;
    camera_center_on(ring_tile.first, ring_tile.second); // sub_1124A (the later 49FE1 + 4A106 is drawn as hover/ring)
    // sub_455BD (83186..83210): the point tested is this unit's sprite centre on screen,
    // rebuilt after 1124A as 10971(unit.x)+var_C / 10988(unit.y)+var_20 - not the mouse.
    // 4D582's pixel offsets carry no wc 5/0Bh facing step (that only moves the tile it
    // returns for 1124A), so the test point is the same as ring_unit_center's. Call sites:
    //   78827 sub_4A483+272  -> mouse (5D22E event poll)  - battle_move_input
    //   83210 4D674 entry    -> var_14/var_10             - here
    //   83284 loc_4D7EA loop -> var_14/var_10             - ring hover block
    //   83407 loc_4D98E loop -> var_14/var_10             - battle_move_begin
    int ring_sx = 0, ring_sy = 0;
    ring_unit_center(u, ring_sx, ring_sy);
    battle_hud_panel_relocate(ring_sx, ring_sy);
    if (should_exit_) return true;
    // No diffusion in the ring phase; E8 is the 1CC09 range.
    battle_player_diffusion_.clear();
    battle_player_diffusion_valid_ = false;
    battle_player_show_menu(unit_index, true); // 1CC09+4B0F5+4BD26+4AD69+1A0F0(2)+44D67(1)+4B767
    // sub_44D67(1): range shading on while the ring is shown - battle_range_mark lays it
    // down and the renderer draws it. sub_44DEC is turned off in the dispatch and back on
    // on return (handled in battle_ring_dispatch).
    return true;
}

// Ring cancel -1 goes loc_4D96F -> loc_4DAAF (the same settlement as 4DA7B), not to a
// separate free-wait path:
//   TP changed (1A0AD == 1) -> 4D3BA heal when TP >= 40, 197AD (queue removed, [56h]=0),
//   [13h] |= var_28 (plus class 30h -> bit 2) and the var_28 pose branch.
//   TP unchanged -> loc_4DB44 restores [56h] and keeps the queue; only the 4DB4E tail runs
//   (ring close, 1A0F0(1), free wait).
// word_FDAF2 != 0 short-cuts to loc_4DB4E, which battle_player_end_turn already models.
void CombatII::battle_ring_cancel_to_free(int unit_index) {
    // Any 4A483 weapon-special cursor state is dropped with the ring cancel (4A321 closes the
    // marker too); none of it may survive into the next ring.
    battle_weapon_pending_si_ = -1;
    battle_weapon_pending_kind_ = 0;
    battle_weapon_pending_2ca40_ = -1;
    battle_pick_tx_ = battle_pick_ty_ = -1;
    if (unit_index >= 0 && (size_t)unit_index < units_.size()) {
        if (battle_tp_changed()) {
            battle_player_unit_ = unit_index;
            battle_player_end_turn(false);
            return;
        }
        units_[(size_t)unit_index].battle_gauge = battle_saved_gauge_;
    }
    // loc_4D96F -> loc_4DAAF: a cancel runs the same 4B842 fly-out (36 -> 276, 15 frames)
    // as a turn end. The 9-frame 4B9D7 hide is only the between-selection close.
    ring_close_anim_full();
    ring_sub_close();
    battle_attack_cancel();
    battle_move_cancel();
    battle_magic_select_ = false;
    battle_item_select_ = false;
    battle_weapon_select_ = false;
    battle_magic_pending_r_ = -1;
    battle_magic_aim_ = MagicAimMode::None;
    battle_magic_confirm_ = false;
    battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
    battle_item_pending_dx_ = -1;
    battle_used_bits_ = 0;
    battle_var24_action_end_ = false;
    battle_menu_ids_.clear();
    battle_player_diffusion_.clear();
    battle_player_diffusion_valid_ = false;
    battle_range_e8_.clear();
    // loc_4DB4E: every exit from 4D674 (cancel included) closes the ring (4B842), settles
    // the gauge and then runs the TP gauge -> clock transition (45A41) once via
    // sub_1A0F0(1).
    battle_set_420f(1);
    battle_player_unit_ = -1;
    battle_ai_config_direct_ = false;
    // loc_4DB4E: 19792()==0 and 19FA3==1 -> 19F9D(0); otherwise the state is untouched.
    // A ring opened by a click while time ran (19FA3==0) therefore resumes time on cancel.
    if (battle_state_ == 1 && !battle_ready_queue_.empty()) {
        battle_free_wait_ = true; // enter free wait (F042E stays 1, time frozen)
        battle_overlay_mode_ = 1; // keep the banner on (44DEC(1))
    } else {
        battle_free_wait_ = false;
        if (battle_state_ == 1) {
            // loc_4DB4E: 19FA3==1 and 19792()==0 (queue empty) -> 19F9D(0) resumes time.
            battle_state_ = 0;
            battle_overlay_mode_ = 0;
        }
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: ring cancel -> %s (4B842+5580F)\n",
                battle_state_ == 1 ? "free wait" : "time resumes");
}

// MENUSTAT.SYB (sub_4E448: loads 0x37 sprites from `.\\menustat.syb` with sub_4F25F, then
// sub_10031). The file is 320-stride RLE, so the port blits it with blit_sprite_rle
// unchanged; the original sub_10031 converts it for the 480-wide canvas.
bool CombatII::load_menustat() {
    menustat_tried_ = true;
    menustat_loaded_ = false;
    std::string cand = game_path("MENUSTAT.SYB");
    if (!file_exists(cand.c_str())) cand = file_find_case_insensitive(GAME_DATA_DIR, "MENUSTAT.SYB");
    if (cand.empty() || !file_exists(cand.c_str())) {
        fprintf(stderr, "COMBAT: warning: MENUSTAT.SYB not found (info panel skipped)\n");
        return false;
    }
    if (!menustat_.load(cand) || menustat_.count() <= 36) {
        fprintf(stderr, "COMBAT: warning: MENUSTAT.SYB load failed or too few sprites (%d)\n", menustat_.count());
        return false;
    }
    menustat_loaded_ = true;
    return true;
}

// sub_4868A (dasm 75758..): draws a vsprintf'd string in the TEXT.CHR small font
// (sub_608E6, spacing 1) at (x-1,y) (x+1,y) (x,y-1) (x,y+1) in colour 6, then (x,y) in
// the requested colour.
void CombatII::draw_small_text_outlined(int x, int y, const char* s, uint8_t color) {
    draw_small_text(x - 1, y, s, 6, 1);
    draw_small_text(x + 1, y, s, 6, 1);
    draw_small_text(x, y - 1, s, 6, 1);
    draw_small_text(x, y + 1, s, 6, 1);
    draw_small_text(x, y, s, color, 1);
}

// sub_48734 (dasm 75990..76110): non-ally info window. There is no frame of its own; the
// items below are drawn in order over the dimmed background:
//   1) sub_48132(0x4C, 0x78, [unit+10h], 0)      portrait (x centred, y = bottom)
//   2) sub_5E048(0x4C - 4*len, 0x5D, "%s", [+2]) name - the only line in the Johab
//                                                dialogue font
//   3) sub_5F3FD(FD7AC+0x4C, FD7AE+0xA4, FD7B0)  MENUSTAT.SYB #36 (xo/yo from +4/+6)
//   4) sub_4868A outlined TEXT.CHR small-font text in colour 0x11:
//        class name (0x4C - 3*len, 0x7E)  aKnight + [+11h]*16
//        level      (0x60, 0x92) "%3d"      [+2Bh]
//        HP         (0x3C, 0x9D) "%4d/%4d"  current = ceil([+48h]/100) (sub_13853),
//                                           max = [+4Ch]/100 (floor)
//        MP         (0x3C, 0xA7) "%4d/%4d"  current = word[+50h], max = word[+52h]
//        experience (0x60, 0xB1) "%3d"      [+3Dh]
void CombatII::battle_draw_unit_info_panel(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const auto& u = units_[(size_t)unit_index];
    if (!small_font_tried_) load_small_font();
    if (!menustat_tried_) load_menustat();

    // 1) portrait
    if (u.face >= 0) show_portrait(u.face, 0x4C, 0x78);
    // 2) name
    if (!u.name.empty()) {
        int nx = 0x4C - 4 * (int)u.name.size();
        if (nx < 0) nx = 0;
        draw_text_wrapped(nx, 0x5D, u.name);
    }
    // 3) MENUSTAT #36
    if (menustat_loaded_) {
        const SpriteEntry* sp = menustat_.get(36);
        if (sp && sp->pixel_data) blit_sprite_rle(0x4C + sp->x_offset, 0xA4 + sp->y_offset, sp->pixel_data);
    }
    // 4) small-font numbers
    const char* cls_name = combat_class_name(u.combat_class);
    draw_small_text_outlined(0x4C - 3 * (int)strlen(cls_name), 0x7E, cls_name, 0x11);

    char buf[64];
    snprintf(buf, sizeof(buf), "%3d", (int)u.combat_level_2b);
    draw_small_text_outlined(0x60, 0x92, buf, 0x11);

    // sub_13853: ceil([+48h]/100), without clamping to [+4Ch] (over-max raw shows above max).
    const int hp_raw_now = battle_hp_raw(u);
    const int hp_cur = hp_raw_now > 0 ? (hp_raw_now + 99) / 100 : u.hp;
    const int hp_max = (u.max_hp * 100 - u.max_hp_deficit) / 100;     // [+4Ch]/100 floored
    snprintf(buf, sizeof(buf), "%4d/%4d", hp_cur, hp_max);
    draw_small_text_outlined(0x3C, 0x9D, buf, 0x11);

    snprintf(buf, sizeof(buf), "%4d/%4d", (int)(int16_t)u.combat_mp_50, (int)(int16_t)u.combat_mp_max_52);
    draw_small_text_outlined(0x3C, 0xA7, buf, 0x11);

    snprintf(buf, sizeof(buf), "%3d", (int)u.exp_3d);
    draw_small_text_outlined(0x60, 0xB1, buf, 0x11);
}

// sub_48083(fmt): centred text band. Dims (0,0x50)-(0x140,0x78) twice and prints the text
// at (0xA0 - 4*len, 0x5C). The original draws straight onto the backbuffer and presents
// with sub_5E9E8; the caller does the subsequent 499EF wait.
void CombatII::battle_text_band(const std::string& text, bool redraw_frame) {
    if (redraw_frame) render_battle_frame();         // previous frame (the original reuses the backbuffer)
    render_dialog_dimming(0, 0x50, 0x13F, 0x78 - 0x50);   // first pass: sub_5EDDE(0,0x50,0x13F,0x78), width = x2-x1 = 0x13F
    render_dialog_dimming(0, 0x50, 0x13F, 0x78 - 0x50);   // second pass (same arguments again)
    int x = 0xA0 - 4 * (int)text.size();             // mov ebx,0A0h; sub ebx,len*4; movsx ebx,bx
    draw_text_wrapped(x, 0x5C, text);                // sub_5E048(x, 0x5C, "%s")
    video_.present();                                // sub_5E9E8
    dump_frame_if_requested();
    // sub_48083 (75442): `mov eax,5Ah; call sub_499EF` is inside the helper. Callers rely on
    // it (e.g. sub_18D36 adds 0x1F4 after the band, sub_1832D relies on the 0x5A hold).
    wait_info_dismiss(0x5A);
}

// sub_482A5(unit, Johab string): dialogue window with the unit's portrait and name. At the
// end sub_499EF(0x2BC) -> sub_1033B(2) -> sub_4A321.
void CombatII::battle_unit_message(int unit_index, const std::string& johab_text) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const auto& u = units_[(size_t)unit_index];
    show_dialogue_line(johab_text, u.face, u.name, u.x, u.y, unit_index);
    video_.present();
    dump_frame_if_requested();
    wait_info_dismiss(0x2BC);                        // mov eax,2BCh; call sub_499EF
    game_timer_set(2);                               // sub_1033B(2)
}

// sub_482A5(eax = unit record, edx = Johab string): takes the portrait [10h], name [2..]
// and tile [0],[1] from the record (sub_49FE1 finds the on-screen actor from the tile
// again). sub_17A20 switches ebp to the stored [77h] record when one exists, so a
// transformed or mounted unit shows its original portrait and name in kill/level-up
// messages.
void CombatII::battle_unit_message(const CombatUnitPlacement& rec, const std::string& johab_text) {
    show_dialogue_line(johab_text, rec.face, rec.name, rec.x, rec.y, -1);
    video_.present();
    dump_frame_if_requested();
    wait_info_dismiss(0x2BC);                        // mov eax,2BCh; call sub_499EF
    game_timer_set(2);                               // sub_1033B(2)
}

// sub_18D36 success path: move the camera to the event tile, draw only a marker there and
// wait 0x1F4 ticks.
void CombatII::battle_search_marker(int unit_index, int tx, int ty) {
    (void)unit_index;
    camera_center_on(tx, ty);                        // sub_1124A
    battle_dim_row0_ = true;                         // sub_44D6E(1)
    render_battle_frame();                           // sub_454B3
    battle_dim_row0_ = false;
    battle_draw_tile_marker(tx, ty);                 // sub_49EEE (49E4E dl=5: 24x16)
    video_.present();                                // sub_5E9E8
    dump_frame_if_requested();
    wait_info_dismiss(0x1F4);                        // sub_44D6E(0) then sub_499EF(0x1F4)
}

// The sub_499EF wait: returns on any key (getch_, modifiers excluded), a left click, or the
// tick timeout. Unlike wait_key_or_ticks, Esc does not set skip_cutscene_, so battle input
// cannot leak into a cutscene skip.
bool CombatII::wait_info_dismiss(int ticks) {
    game_timer_set(ticks);
    while (true) {
        input_.update();
        if (input_.quit_requested()) { should_exit_ = true; return true; }
        // sub_499EF: polls mouse events and keys (getch_) through sub_5D22E/sub_5D839 and
        // returns on any key or a left click.
        if (input_.was_left_clicked() || input_.any_getch_key_pressed()) {
            // The original pops the event (getch_/5D22E) before returning, so this click or
            // key is not seen again by the caller in the same frame (free wait, ring,
            // system menu).
            input_.consume_event();
            return false;
        }
        if (game_timer_poll()) return false;
        SDL_Delay(auto_advance_ ? 0 : 1);
    }
}

// sub_493A3 (dasm 77001..77035): click info for a non-ally.
//   sub_103A8 (weather tick off) -> 44DEC(0) (banner off) -> 44D6E(1) (dim on)
//   -> (48E90 interactive equipment when [0Eh]==1; not used for enemies)
//   454B3 (frame with the dim) -> 48734 -> 5E9E8 -> 499EF(0x4B0)
//   -> 44D6E(0) -> 44DEC(1) -> sub_103A0 (weather tick on)
// The original blocks in 499EF, so the dim and the info window stay up for the whole wait.
void CombatII::battle_show_info_modal(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    weather_tick_enabled_ = false;                // sub_103A8
    battle_overlay_mode_ = 0;                     // sub_44DEC(0)
    battle_dim_row0_ = true;                      // sub_44D6E(1)
    const int saved_hover = battle_free_hover_;   // the 454B3 frame has no hover box
    battle_free_hover_ = -1;
    render_battle_frame();                        // sub_454B3 (including dim)
    battle_dim_row0_ = false;                     // the dim is baked into the frame (same as show_scenario_condition)
    battle_draw_unit_info_panel(unit_index);      // sub_48734
    video_.present();                             // sub_5E9E8
    dump_frame_if_requested();
    if (battle_trace_) fprintf(stderr, "COMBAT: info modal unit=%d (493A3/48734)\n", units_[(size_t)unit_index].id);
    wait_info_dismiss(0x4B0);                     // sub_499EF(4B0h)
    battle_free_hover_ = saved_hover;
    battle_overlay_mode_ = 1;                     // sub_44DEC(1)
    weather_tick_enabled_ = true;                 // sub_103A0
}

// sub_4B744(eax = unit, ebx = kind): 1 -> sub_4B18F (magic list panel), 2 -> sub_4B4CA
// (AI setting summary band), 0 -> nothing. The base, item and special rings (ebx=0) have
// none; only magic level 1 uses kind 1 and AI levels 1/2 use kind 2. The active unit
// (12F2A) + HP (13498) over the dim layer are drawn by the renderer before this call.
void CombatII::battle_render_ring_panels(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    // AIMagic reuses sub_4C72A, which passes kind 1 to sub_4B8EB only on its first stage
    // (kind 0 afterwards), so the magic list appears on the level-1 stage of both the
    // player menu and the AI-config menu.
    if (ring_sub_open_ && (ring_subkind_ == SubRingKind::MagicG ||
                           (ring_subkind_ == SubRingKind::AIMagic && ring_sub_magic_g_ < 0))) {
        battle_panel_magic_4b18f(unit_index);
        return;
    }
    if ((ring_subkind_ == SubRingKind::AI1 || ring_subkind_ == SubRingKind::AI2) && ring_sub_open_) {
        battle_panel_ai_4b4ca(unit_index);
        return;
    }
}

// One label line drawn by calling sub_484F9 directly with frame = 0x24 (36); shared by
// sub_4B18F and sub_4B4CA.
//   For frame >= 8 sub_484F9 starts from the leftover in stack slot var_4
//   ([esp+14h+var_4]); only frame < 8 initialises it to 8-frame. When the leftover di as a
//   signed word is > 0x11-6 the argument colour is used; when it is <= 7 the low byte of
//   the leftover becomes the colour.
//   The residue is whatever last touched that stack depth; each caller derives it below.
//   Returns the slot value after the call, which the next sub_484F9 call at the same depth
//   inherits.
int16_t CombatII::battle_panel_label(int x, int y, const char* text, int color_arg, int16_t residue) {
    int16_t var4 = residue;
    battle_label_draw_frame(x, y, text, 0x24, color_arg, var4);
    return var4;
}

// sub_4B18F: magic list panel (dasm 79873..80145).
//   Colour by kind (sub_28429): 0 -> 0x11, 1 -> 0x31, 2 -> 0x50. Insufficient MP
//   (word[+50h] < word_753B6[d]) or TP (sub_28480(d) > word[+57h] + sub_1A0E9()) makes the
//   line grey 0x24.
//   A line is the name (off_7423C[(g*7+d)*3+kind], centred) plus the MP cost
//   (word_753B6[d] = kSpellCost[d], decimal, centred at x+0x2D). The number is 0x24 when the
//   name is grey, else 1. Line spacing 8 px.
//   - Normal: 2 levels x 3 columns. Level 1 g=0,1,2 at y 9; level 2 g=3,4 and the last
//     column g=6 at y 0x8C. Columns start at x 0x3C and step +0x5C (an unlearned column,
//     kind < 0, draws nothing and steps +0x5A).
//   - Special (class [+11h] 0x29..0x2B): one column for group 5, name x 0x98, number
//     x 0xC5, y 9 + 8*d.
//   sub_484F9 residue: between calls itoa_/sub_28429/sub_28480 (-> sub_174CF) overwrite the
//   same stack depth, so the original value cannot be pinned down statically. It is set to
//   a large positive value, matching the intent that the argument colour is used. For the
//   special path the original derives the number's y from edx after itoa_ with
//   `sar edx,10h`; itoa_ is not in this listing, so the port reuses the name's y.
void CombatII::battle_panel_magic_4b18f(int unit_index) {
    const auto& u = units_[(size_t)unit_index];
    if (!small_font_tried_) load_small_font();
    constexpr int16_t kResidue = 0x100;

    auto entry = [&](int xname, int xnum, int y, int g, int d, int kind) {
        const bool gray_mp = (int16_t)u.combat_mp_50 < (int)kSpellCost[d];
        const bool gray_tp = !gray_mp &&
            battle_spell_thr(u, d) > (int)(int16_t)u.combat_acc57 + (int)(int16_t)battle_tp();
        int color = 0x24;
        if (!gray_mp && !gray_tp) color = (kind == 0) ? 0x11 : (kind == 1) ? 0x31 : 0x50;
        const int r = (g * 7 + d) * 3 + kind;
        const char* name = (r >= 0 && r < 147) ? kSpellNames[r] : "";
        battle_panel_label(xname, y, name, color, kResidue);
        char num[16];
        snprintf(num, sizeof(num), "%d", (int)kSpellCost[d]);
        battle_panel_label(xnum, y, num, color == 0x24 ? 0x24 : 1, kResidue);
    };

    if (u.combat_class == 0x29 || u.combat_class == 0x2A || u.combat_class == 0x2B) {
        const int kind = battle_spell_kind(u, 5);
        if (kind < 0) return;
        for (int d = 0; d < 7; ++d) entry(0x98, 0xC5, 9 + 8 * d, 5, d, kind);
        if (battle_trace_) fprintf(stderr, "COMBAT: magic panel special unit=%d kind=%d (4B18F)\n", u.id, kind);
        return;
    }
    int g = 0;
    for (int tier = 0; tier < 2; ++tier) {
        const int y0 = tier == 0 ? 9 : 0x8C;
        int x = 0x3C;
        for (int c = 0; c < 3; ++c) {
            if (tier == 1 && c == 2) g = 6;
            const int kind = battle_spell_kind(u, g);
            if (kind < 0) { x += 0x5A; ++g; continue; }
            for (int d = 0; d < 7; ++d) entry(x, x + 0x2D, y0 + 8 * d, g, d, kind);
            x += 0x5C;
            ++g;
        }
    }
    if (battle_trace_) fprintf(stderr, "COMBAT: magic panel unit=%d (4B18F)\n", u.id);
}

// sub_4B4CA: AI setting summary band (dasm 80146..80369), in the original draw order.
//   y = unit.y > cam.y+6 ? 8 : 0xA8. sub_5EDDE(0, y-2, 0x13F, y+0x1A) dims row 0
//   (width 0x13F = 319, 28 rows).
//   Left ([73h] target pointer, else [6Fh] != FF, else the [71h]/[72h] watch target, else
//   "No Target."):
//     target unit : sub_5F3FD(0x18, y, D66A8[slot*572 + 9] = facing 0, pose 0 frame) +
//                   sub_5E048(0x38, y+4, "%s", name)
//     [6Fh] != FF : sub_5E048(0x18, y+4, "<3 Johab chars> [%d %d]", [6Fh], [70h])
//     otherwise   : sub_5E048(0x38, y+4, "No Target.")
//   Centre: [80h]=a != FF -> sub_484F9(0xC0, y+6, "[AI Magic]", 0x24, 0x11) +
//            sub_484F9(0xC0, y+0xE, off_7423C[3a+kind], 0x24, dword_4AE4A[kind])
//            (kind = sub_28429(unit, a/7))
//           otherwise -> sub_484F9(0xC0, y+0xC, "[Normal Sequence]", 0x24, 0x11)
//   Right: [82h]=v != FF -> sub_4AC28(MAINRING #category, 0x104, y+0xC) +
//          sub_4AC28(SPECIAL #v, 0x118, y+0xC), where category = v<7 -> 1, <0xB -> 2,
//          <0xF -> 3, <0x13 -> 4, else 5.
//   dword_4AE4A = {0x11, 0x31, 0x50}, read straight from the EXE.
//   sub_484F9 residue (var_4 slot = this function's esp-24) is left by sub_5E048, which last
//   touched that depth:
//     - 4-argument call (name, slot = first pushed ebx): low word of ebx. On the target-unit
//       path sub_5F3FD just ran `dec bx; jnz` down to 0, so it is 0.
//     - 3-argument call ("No Target.", slot = second pushed edx): low word of edx. edx is 0
//       on the [73h]==0 path and [72h] on the sub_1379A failure path (dl untouched).
//     - 5-argument call ("[%d %d]", slot = return address): low word of 0x4B581, the address
//       after `call sub_5E048`. This assumes the load base matches the IDA VA; the DOS/4G
//       load address cannot be pinned down from the EXE.
//   A residue of 0 draws with body colour 0 (black) and outline 6, as the original does.
void CombatII::battle_panel_ai_4b4ca(int unit_index) {
    const auto& u = units_[(size_t)unit_index];
    if (!small_font_tried_) load_small_font();
    const int y = ((int)(int8_t)u.y > cam_tile_y_ + 6) ? 8 : 0xA8;
    render_dialog_dimming(0, y - 2, 0x13F, 0x1C);           // sub_5EDDE(0, y-2, 0x13F, y+0x1A)

    constexpr int16_t kRetAddrLow4B581 = (int16_t)0xB581;
    static const int kKindColor[3] = {0x11, 0x31, 0x50};     // dword_4AE4A
    int16_t residue = 0;

    auto unit_portrait_and_name = [&](const CombatUnitPlacement& t) {
        // sub_5F3FD draws D66A8[slot*572 + 9] (facing 0, pose 0) of the unit's image slot, so a
        // recoloured slot (soul recall) shows the recoloured portrait here as well.
        if (const NC2Frame* fr = nc2_frame_for_slot(t.sprite_type, 0, 0, t.slot_hint))
            blit_nc2_frame(0x18, y, *fr);                                                         // sub_5F3FD
        draw_text_wrapped(0x38, y + 4, t.name);                                                       // sub_5E048(0x38, y+4, "%s")
        residue = 0;                                          // sub_5F3FD leaves bx at 0
    };

    if (u.ai_target_unit >= 0 && (size_t)u.ai_target_unit < units_.size()) {
        unit_portrait_and_name(units_[(size_t)u.ai_target_unit]);
    } else if (u.ai_home_x != 0xFF) {
        char buf[64];
        snprintf(buf, sizeof(buf), "\xA1\xA2\xB8\xE2\xBB\xA1 [%d %d]", (int)u.ai_home_x, (int)u.ai_home_y);
        draw_text_wrapped(0x18, y + 4, buf);                  // format string at EXE 0x77EA4 (3 Johab chars + " [%d %d]")
        residue = kRetAddrLow4B581;
    } else {
        int found = -1;
        if (u.ai_watch_sel != 0xFF)   // sub_1379A(sel, id): CC960[sel] linked list
            found = battle_ai_cc960_member((int)u.ai_watch_sel, (int)u.ai_watch_id);
        if (found >= 0) {
            unit_portrait_and_name(units_[(size_t)found]);
        } else {
            draw_text_wrapped(0x38, y + 4, "No Target.");
            residue = (u.ai_watch_sel == 0xFF) ? (int16_t)0 : (int16_t)u.ai_watch_id;
        }
    }

    if (u.ai_field_80 != 0xFF) {
        const int a = u.ai_field_80;
        const int kind = battle_spell_kind(u, a / 7);           // sub_28429(unit, a/7)
        const int r = 3 * a + kind;
        const int color = (r >= 0) ? kKindColor[r % 3] : kKindColor[0];
        const char* name = (r >= 0 && r < 147) ? kSpellNames[r] : "";
        residue = battle_panel_label(0xC0, y + 6, "[AI Magic]", 0x11, residue);
        battle_panel_label(0xC0, y + 0xE, name, color, residue);
    } else {
        battle_panel_label(0xC0, y + 0xC, "[Normal Sequence]", 0x11, residue);
    }

    const uint8_t v = (uint8_t)u.ai_mode;
    if (v != 0xFF && ring_load_icons()) {
        const int cat = v < 7 ? 1 : v < 0xB ? 2 : v < 0xF ? 3 : v < 0x13 ? 4 : 5;
        ring_draw_icon_4ac28(ring_main_, cat, 0x104, y + 0xC);      // unk_FD9A8 (mainring.ico)
        ring_draw_icon_4ac28(ring_special_, v, 0x118, y + 0xC);     // unk_FDA12 (special.ico)
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: AI band y=%d unit=%d target=%d home=(%d,%d) watch=%d/%d a=%d mode=%d (4B4CA)\n",
                y, u.id, u.ai_target_unit, (int)u.ai_home_x, (int)u.ai_home_y,
                (int)u.ai_watch_sel, (int)u.ai_watch_id, (int)u.ai_field_80, (int)v);
}

// Free-wait hover box + HP (49FE1 + 4A106; 5580F 94296..94310, 94333..94340). Draws the
// box and HP for the unit on the mouse tile (y+8), ally or enemy.
void CombatII::battle_render_free_hover() {
    // The 5580F hover pass is not state dependent; it only stops while 4D674 blocks
    // (battle_player_unit_ >= 0). battle_free_hover_ is computed by battle_free_input and
    // reset to -1 when a ring opens, so no stale box is drawn during a ring or a turn end.
    if (battle_player_unit_ >= 0) return;
    if (battle_free_hover_ < 0 || (size_t)battle_free_hover_ >= units_.size()) return;
    draw_speaker_frame(battle_free_hover_); // the 49FE1 + 4A106 + 13498 box and HP
}

// sub_5580F free wait (94275..94538): hover, left click, right click, Space.
// Hover runs 49FE1 + 4A106 on every new tile (tile y+8); a left click with [0Eh]==1 enters
// 4D674, otherwise 493A3; a right click with 19FA3==1 does 1979F + 4D674; Space with
// 19FA3 != 0 and 10392 == 1 does 19F9D(0) + 1038B + 44DEC(0). Returns true when the input
// was consumed.
bool CombatII::battle_free_input() {
    // 5580F's hover/left-click pass checks no state at all (0 running, 1 free wait, 2/3
    // paused); only the right-click cycle and Space test 19FA3. 4D674's compact-ring test
    // ([56h] == FF and 19FA3 == 3) relies on clicks reaching it while paused.
    const int mx = input_.get_mouse_x(), my = input_.get_mouse_y();
    // Esc in free wait is not consumed; the caller (the 5580F loop) opens the system menu
    // (4E0EE).
    if (input_.is_key_pressed(SDLK_ESCAPE)) return false;
    // Screen -> tile: sub_109A3(mouse x) uses `idiv 24` (truncate toward zero), while
    // sub_109CE(mouse y + 8) uses `sar 4` (floor). Free wait maps y+8 (the sprite body);
    // 1F19C does not add 8.
    auto free_tile = [&](int px, int py, int& tx, int& ty) {
        const int divx = px - cam_fine_x_ - TILE_ANCHOR_X;
        const int divy = (py + 8) - cam_fine_y_ - TILE_ANCHOR_Y;
        tx = cam_tile_x_ + divx / TOWN_TILE_W;
        ty = cam_tile_y_ + (divy >= 0 ? divy / TOWN_TILE_H : -((-divy + TOWN_TILE_H - 1) / TOWN_TILE_H));
    };
    int htx = -1, hty = -1;
    if (mx >= 0 && my >= 0) free_tile(mx, my, htx, hty);
    // Hover: 49FE1 + 4A106 on every new tile (ally or enemy, inside the 11DB2 guard).
    int hover = -1;
    if (htx >= 2 && hty >= 4 && htx < (int)map_w_ - 2 && hty < (int)map_h_ - 4) {
        hover = battle_unit_index_at(htx, hty);
    } else if (htx >= 0 && hty >= 0 && htx < (int)map_w_ && hty < (int)map_h_) {
        // Outside the guard 11DB2 = 0, so no hover (the original returns 0 off-grid too).
        hover = -1;
    }
    battle_free_hover_ = hover;
    // Right click: 19FA3()==1 -> sub_1979F(cx) + 4D674 (loc_55AC7). cx is the loop-local
    // index into the ready list: pick entry cx, advance cx, and when cx runs past the end
    // fall back to entry 0 and set cx=1 (sub_19779 walks dword_F041C and returns 0 at the
    // end). The list order itself never changes; resetting to 0 belongs to the 19D53==2 path.
    const MouseState& mst = input_.get_mouse();
    if (mst.right_clicked) {
        // 19FA3()==1 gate (only this branch tests the state).
        if (battle_state_ != 1) return false;
        const int n = (int)battle_ready_queue_.size();
        if (n > 0) {
            auto entry = [&](int idx) -> int {
                if (idx < 0 || idx >= n) return -1;
                const int v = battle_ready_queue_[(size_t)idx];
                return (v >= 0 && (size_t)v < units_.size()) ? v : -1;
            };
            const int cx = battle_free_cycle_;
            int nxt = entry(cx);
            ++battle_free_cycle_;
            if (nxt < 0) {
                nxt = entry(0);
                battle_free_cycle_ = 1;
            }
            if (battle_trace_)
                fprintf(stderr, "COMBAT: free right-click cx=%d -> unit=%d (1979F+4D674)\n", cx, nxt);
            if (nxt >= 0) battle_player_enter_ring(nxt);
            return false;
        }
        return false;
    }
    // Left click (loc_55A6F): sub_109A3(mouse x) + sub_109CE(mouse y + 8) is the only
    // candidate tile, the same one the hover pass uses. sub_11DB2 returns 0 outside its guard
    // or on an empty tile, so those clicks are ignored; otherwise [0Eh]==1 -> 4D674, else
    // 493A3.
    if (input_.was_left_clicked()) {
        if (mx < 0 || my < 0) return false;
        const int occ = hover;
        if (occ < 0) return false;
        const auto& u = units_[(size_t)occ];
        const int eff = battle_effective_army(u);
        if (eff == 1) {
            if (battle_trace_) fprintf(stderr, "COMBAT: free left-click ally unit=%d id=%d -> 4D674\n", occ, u.id);
            battle_player_enter_ring(occ);
            return false;
        } else {
            if (battle_trace_) fprintf(stderr, "COMBAT: free left-click non-ally unit=%d id=%d -> 493A3\n", occ, u.id);
            battle_show_info_modal(occ);
            return false;
        }
    }
    return false;
}

// sub_4D3BA + sub_462A7: wait healing. With HP < 80% and TP > 10 it heals
// (TP-10)*30 raw (x100 units) capped at 80%. kind == 3 (YOU01 lava map) or weather == 3
// halves it.
bool CombatII::battle_wait_heal(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    auto& u = units_[(size_t)unit_index];
    const int cur = battle_hp_raw(u), maxv = battle_max_hp_raw(u);
    if (cur >= maxv * 80 / 100) return false;      // cmp cap,[48h]; jle skip
    const int tp = battle_tp();
    if (tp <= 10) return false;                    // sub ecx,0Ah; jle skip
    int heal = (tp - 10) * 30;
    const int cap = maxv * 80 / 100;
    if (cur + heal > cap) heal = cap - cur;        // clamp
    if (heal <= 0) return false;
    if (sce_map_kind_ == 3 || weather_ == 3) heal /= 2; // sub_462A7 halving
    if (heal < 100) return false;                   // cmp ecx,64h; jl loc_46356 (no HP change)
    const int new_raw = cur + heal;
    const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
    u.hp_deficit = new_hp * 100 - new_raw;
    u.hp = new_hp;
    if (battle_trace_)
        fprintf(stderr, "COMBAT: wait-heal unit=%d +%d_raw hp=%d (sub_4D3BA)\n", u.id, heal, new_hp);
    return true;
}

// sub_493A3 (ring id 11 -> sub_4D442 loc_4D53B, dasm 77001..77035):
//   sub_103A8 (weather tick off) -> 44DEC(0) (banner off) -> 44D6E(1) (dim on)
//   -> for [0Eh]==1 (ally) sub_48E90 (equipment drag-and-drop screen,
//      battle_equipment_screen); otherwise 454B3 -> 48734 info window -> 5E9E8 ->
//      499EF(0x4B0)
//   -> 44D6E(0) -> 44DEC(1) -> sub_103A0 (weather tick on)
void CombatII::battle_show_info(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const auto& u = units_[(size_t)unit_index];
    // sub_493A3: `cmp byte ptr [ebx+0Eh],1` tests the original's effective army ([0Eh]).
    // Confusing it with the raw SCE army (0) sends 1-7 allies to the info panel and loses
    // the equipment/weapon slots.
    if (battle_effective_army(u) == 1) {
        weather_tick_enabled_ = false;                // sub_103A8
        battle_overlay_mode_ = 0;                     // sub_44DEC(0)
        battle_equipment_screen(unit_index);          // sub_48E90
        battle_overlay_mode_ = 1;                     // sub_44DEC(1)
        weather_tick_enabled_ = true;                 // sub_103A0
        return;
    }
    battle_show_info_modal(unit_index);
}

// sub_4D674 loc_4DAAF: turn end (4B842 36 -> 276 fly-out over 15 frames + 4AD69 +
// 197AD/restore + 1A0F0(1) + 19FA3/19792/19F9D).
// action_end (var_24 != 0) jumps straight to loc_4DB4E: the action routine already removed
// the unit and zeroed the gauge, so 197AD, [13h], the pose branch and the heal are skipped.
// word_FDAF2 != 0 (compact ring) takes the same short exit.
// Otherwise 1A0AD decides: unchanged TP restores [56h] and keeps the unit queued (loc_4DB44);
// changed TP heals (4D3BA when TP >= 40) and settles through 197AD, [13h] |= var_28 and the
// var_28 pose branch.
// When the queue empties afterwards time resumes (state 0, 19F9D); otherwise the port stays
// in free wait (state 1, 4DB71).
void CombatII::battle_player_end_turn(bool action_end) {
    const int ui = battle_player_unit_;
    if (ui >= 0 && (size_t)ui < units_.size() && units_[(size_t)ui].active) {
        auto& u = units_[(size_t)ui];
        if (action_end || battle_simple_ring_) {
            // loc_4DAAF: var_24 != 0 or word_FDAF2 != 0 -> loc_4DB4E without the settlement.
            if (battle_trace_)
                fprintf(stderr, "COMBAT: end-turn short exit unit=%d (var24=%d FDAF2=%d)\n",
                        u.id, action_end ? 1 : 0, battle_simple_ring_ ? 1 : 0);
        } else if (!battle_tp_changed()) {
            // loc_4DB44: unchanged TP restores [56h] and skips 197AD (queue kept).
            u.battle_gauge = battle_saved_gauge_;
            // sub_1A0F0(1) runs exactly once on every exit, because loc_4DB44 falls through to
            // loc_4DB4E; the common call after the ring close (4DB4E) handles it, so it is not
            // called here.
            if (battle_trace_)
                fprintf(stderr, "COMBAT: end-turn pass unit=%d (gauge restored %u, stays queued)\n",
                        u.id, (unsigned)u.battle_gauge);
        } else {
            // 4DAAF -> 1A0AD == 1: sub_4D3BA(unit, TP) when TP >= 40 (before 197AD).
            if (battle_tp() >= 0x28) battle_wait_heal(ui);
            // sub_197AD: remove from the queue and clear [56h].
            battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                                  battle_ready_queue_.end(), ui),
                                      battle_ready_queue_.end());
            u.battle_gauge = 0;
            // [13h] |= var_28, then the class 30h bit (4DB0A..4DB29).
            u.combat_flags_13 = (uint8_t)(u.combat_flags_13 | (battle_used_bits_ & 0xFF));
            if (u.combat_class == 0x30) u.combat_flags_13 = (uint8_t)(u.combat_flags_13 | 4);
            if (battle_used_bits_ != 0) {
                u.anim_frame = 0; // var_28 != 0 -> [64h] = 0
            } else {
                reset_unit_pose(u); // var_28 == 0 -> sub_12124
            }
            if (battle_trace_)
                fprintf(stderr, "COMBAT: end-turn unit=%d (queue removed, gauge 0, bits=%02X)\n",
                        u.id, (unsigned)battle_used_bits_);
        }
    } else {
        battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                              battle_ready_queue_.end(), ui),
                                  battle_ready_queue_.end());
    }
    battle_player_unit_ = -1;
    // loc_4DAAF: 4B842 (close 36 -> 276); turn end is a fly-out, not a hide.
    ring_close_anim_full(); // the sub_4B842 close (sfx + 36 -> 276 over 15 frames)
    ring_sub_close(); // close the sub-ring too (4B9D7)
    ring_sub_magic_g_ = -1;
    ring_sub_magic_d_ = -1;
    ring_sub_ai_first_ = -1;
    battle_attack_cancel();
    battle_move_cancel();
    battle_magic_select_ = false;
    battle_item_select_ = false;
    battle_magic_pending_r_ = -1;
    battle_magic_aim_ = MagicAimMode::None;
    battle_magic_confirm_ = false;
    battle_magic_confirm_tx_ = battle_magic_confirm_ty_ = -1;
    battle_item_pending_dx_ = -1;
    battle_used_bits_ = 0;
    battle_var24_action_end_ = false;
    battle_menu_ids_.clear();
    battle_magic_options_.clear();
    battle_magic_groups_.clear();
    battle_magic_page_ = 0;
    battle_item_options_.clear();
    battle_item_full_options_.clear();
    battle_item_page_ = 0;
    battle_weapon_options_.clear();
    battle_weapon_select_ = false;
    battle_player_diffusion_.clear();
    battle_player_diffusion_valid_ = false;
    battle_range_e8_.clear();
    battle_simple_ring_ = false;
    battle_set_420f(1); // mov eax,1; call sub_1A0F0 (4DB4E)
    battle_ai_config_direct_ = false;
    // loc_4DB71: 19FA3==1 and 19792()==0 (empty queue) -> 19F9D(0) resumes time; a
    // non-empty queue stays in free wait. 19792 returns 1 when dword_F041C != 0 (the ready
    // queue is non-empty). With 19FA3 != 1 (a ring opened while time ran) the tail does
    // nothing, so the running state is preserved.
    if (battle_state_ != 1) {
        battle_free_wait_ = false;
        if (battle_trace_) fprintf(stderr, "COMBAT: end-turn (19FA3=0) -> time resumes\n");
    } else if (battle_ready_queue_.empty()) {
        battle_state_ = 0; // call sub_19F9D(0)
        battle_overlay_mode_ = 0; // time resumes: the original only calls 19F9D; the next tick runs 44DEC(0)
        battle_free_wait_ = false;
        if (battle_trace_) fprintf(stderr, "COMBAT: end-turn queue empty -> resume (19F9D)\n");
    } else {
        battle_state_ = 1;
        battle_overlay_mode_ = 1;
        battle_free_wait_ = true; // wait for the next unit click
        battle_free_hover_ = -1;
        if (battle_trace_) fprintf(stderr, "COMBAT: end-turn queue=%zu -> free wait\n", battle_ready_queue_.size());
    }
}

// sub_1E2B1: for each F0648 target, clears [1Eh]&2 and sets [1Fh] = FFFFh (clears the low
// three status bits). sub_1EF9A (counterattack) is battle_counterattack_list in
// combatii_player.cpp.
void CombatII::battle_clear_ailment_flags(int a_index, int b_index) {
    const int idx[2] = {a_index, b_index};
    for (int k = 0; k < 2; ++k) {
        if (idx[k] < 0 || (size_t)idx[k] >= units_.size()) continue;
        auto& u = units_[(size_t)idx[k]];
        if (u.combat_flags_1e & 2) {
            u.ail_1f = 0xFFFF;
            u.combat_flags_1e = (uint8_t)(u.combat_flags_1e & 0xF8);
        }
    }
}

// sub_1EBFE: physical-hit ailment. The original walks the F0648 list (attacker + target);
// the port handles a single pair. Its only XREF is sub_1F738 (player attack), so it is not
// attached to the AI attack path.
//   hit_kind (dword_F0B8A+2) == 0 skips everything. cx = sub_18F52(attacker [+5Bh]); -1
//   falls back to sub_17531(attacker), and another -1 skips.
//   A dodge (result == 2) and targets with sprite_type >= 0x12C are skipped.
//   cx==0: 1762C(tgt,0) > 0 -> [1Eh] = ([1Eh]&F8)|1, [1Fh] = 100.
//   cx==1: 1762C(tgt,1) > 0 -> |2, [1Fh] = 100, 197AD(tgt: queue removed, [56h] = 0).
//   cx==2: 1762C(tgt,2) > 0 -> |4, [1Fh] = 100.
//   cx==3: [1Eh] |= 0x10, [23h] = 100; with [0Eh]==1 (raw) and [56h]==0xFF -> 19718 (queue
//   removal only).
//   cx==-2: [1Eh] |= 0x80, [27h] = 100 (no 1762C gate).
void CombatII::battle_apply_1ebfe(int attacker_index, int target_index, int hit_kind, int result) {
    if (hit_kind == 0) {
        if (battle_trace_ && attacker_index >= 0 && (size_t)attacker_index < units_.size() &&
            target_index >= 0 && (size_t)target_index < units_.size())
            fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (hit_kind 0)\n",
                    units_[(size_t)attacker_index].id, units_[(size_t)target_index].id);
        return; // `cmp dword_F0B8A+2,0; jz` (skip everything)
    }
    if (attacker_index < 0 || target_index < 0 ||
        (size_t)attacker_index >= units_.size() || (size_t)target_index >= units_.size()) return;
    const auto& att = units_[(size_t)attacker_index];
    auto& tgt = units_[(size_t)target_index];
    if (!att.active || !tgt.active) return;
    if (result == 2) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (dodge)\n", att.id, tgt.id);
        return; // word_F0430 == 2 (dodge: skip)
    }
    if (tgt.sprite_type >= 0x12C) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (type>=0x12C)\n", att.id, tgt.id);
        return;
    }
    int cx = battle_item_18f52((int)att.combat_type_5b); // sub_18F52
    if (cx == -1) cx = battle_damage_class(att);        // sub_17531 fallback
    if (cx == -1) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (class -1)\n", att.id, tgt.id);
        return;
    }
    switch (cx) {
        case 0: {
            if (battle_damage_adjustment(tgt, 0) <= 0) {
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (1762C class0<=0)\n", att.id, tgt.id);
                return; // sub_1762C(edx=0)
            }
            tgt.combat_flags_1e = (uint8_t)((tgt.combat_flags_1e & 0xF8) | 1);
            tgt.ail_1f = 100; // 0x64
            break;
        }
        case 1: {
            if (battle_damage_adjustment(tgt, 1) <= 0) {
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (1762C class1<=0)\n", att.id, tgt.id);
                return;
            }
            tgt.combat_flags_1e = (uint8_t)((tgt.combat_flags_1e & 0xF8) | 2);
            tgt.ail_1f = 100;
            // sub_197AD: remove from the queue and clear [56h].
            battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                                  battle_ready_queue_.end(), target_index),
                                      battle_ready_queue_.end());
            tgt.battle_gauge = 0;
            break;
        }
        case 2: {
            if (battle_damage_adjustment(tgt, 2) <= 0) {
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (1762C class2<=0)\n", att.id, tgt.id);
                return;
            }
            tgt.combat_flags_1e = (uint8_t)((tgt.combat_flags_1e & 0xF8) | 4);
            tgt.ail_1f = 100;
            break;
        }
        case 3: {
            tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e | 0x10);
            tgt.ail_23 = 100;
            // [0Eh]==1 (raw army) && [56h]==0xFF (ready) -> sub_19718 (dequeue, keep the gauge).
            if (tgt.army == 1 && tgt.battle_gauge == 0xFF) {
                battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                                      battle_ready_queue_.end(), target_index),
                                          battle_ready_queue_.end());
            }
            break;
        }
        default: {
            if (cx != -2) {
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: 1ebfe skip unit=%d target=%d (class %d unhandled)\n", att.id, tgt.id, cx);
                return;
            }
            tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e | 0x80);
            tgt.ail_27 = 100;
            break;
        }
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 1ebfe unit=%d target=%d class=%d flags1e=%02X ail1f=%u ail23=%u ail27=%u\n",
                att.id, tgt.id, cx, (unsigned)tgt.combat_flags_1e,
                (unsigned)tgt.ail_1f, (unsigned)tgt.ail_23, (unsigned)tgt.ail_27);
}

// ---- summon (sub_29F4D / sub_299DA / sub_29EE4) ----
// Used by dword_F13B0 rows 0..2 d4 and row 5. Arguments (29F4D): eax = caster, edx = k (low
// level), ebx = combat class (from the wrapper, e.g. 5Ah), ecx = template row (0..0Ah),
// stack = monster sprite ([61h]). sub_29F4D picks an empty tile with 29C5A/29D88 (which also
// build the direction table it uses for placement), removes summons holding the same
// [12h] = caster id+10 through sub_29EE4, then creates them with sub_299DA.
// sub_299DA copies the caster's 0x88 record and the dword_28359 template (41 dwords + 1 byte =
// 165 bytes = 11 rows x 15 bytes; the row 0x0A byte at +14 is never read and is 0 in the EXE,
// so kSummonTemplate[41] carrying the first 164 bytes is equivalent). It sets [0Dh]=1
// (row 0x0A -> 2), keeps the copied caster [0Fh], writes [12h]=caster id+10, [0Eh]=caster
// army, [61h]=stack sprite, [64h]=0, [63h]=[64h]=0, [48h]=[4Ch], [50h]=[52h]; the stats come
// from the row ([0]=str, [1]=mag, [2]=[42h] low, [3]=[43h], [4]=max HP/1000 raw,
// [5]=max MP/10, [6..11]->[2Eh..33h] - the byte offsets of 299DA).
// The summon count is low level + 1 (1..3).
namespace {
// Reads dword_28359 as 15-byte rows (sub_299DA: `mov eax,[esp+0C6h]; sar 16; imul 0Fh`).
inline int summon_tbyte(int row, int off) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(kSummonTemplate);
    const int i = row * 15 + off;
    return (i >= 0 && i < (int)sizeof(kSummonTemplate)) ? (int)b[i] : 0;
}
} // namespace

// sub_4EAF3 record write: 0x88 bytes at BLACKBOX.DAT 0x4E26 + (id-1)*0x88.
//   The port keeps no raw SCE record, so it reads the existing record and overwrites only
//   the fields it models; unmodelled fields such as name and equipment keep their file
//   values (the original writes the whole in-memory record).
namespace {
void battle_pack_unit_record(const CombatUnitPlacement& u, uint8_t rec[0x88], bool include_owner) {
    // The caller supplies the 0x88 buffer: a zero-filled one for qsv (port format) and the
    // record read from BLACKBOX.DAT for sub_4EAF3. Not clearing here keeps the original's
    // behaviour of writing the whole in-memory record (unmodelled bytes keep their values).
    auto w16 = [&](int o, int v) { rec[o] = (uint8_t)(v & 0xFF); rec[o + 1] = (uint8_t)((v >> 8) & 0xFF); };
    auto w32 = [&](int o, int v) {
        const uint32_t x = (uint32_t)v;
        rec[o] = (uint8_t)(x & 0xFF); rec[o + 1] = (uint8_t)((x >> 8) & 0xFF);
        rec[o + 2] = (uint8_t)((x >> 16) & 0xFF); rec[o + 3] = (uint8_t)((x >> 24) & 0xFF);
    };
    // The SCE/BLACKBOX name field is NUL-padded (dev.md: 12 bytes at +0x02..+0x0D), so clear the
    // bytes the std::string does not cover. [0x0D]/[0x0E] are written below.
    std::memset(rec + 2, 0, 0x0B);
    const size_t n = std::min<size_t>(u.name.size(), 13u);
    if (n) memcpy(rec + 2, u.name.data(), n);
    rec[0] = (uint8_t)u.x;
    rec[1] = (uint8_t)u.y;
    rec[0x0D] = u.unit_kind_0d;
    rec[0x0E] = (uint8_t)battle_effective_army(u);
    rec[0x0F] = (uint8_t)u.id;
    rec[0x10] = (uint8_t)u.face;
    rec[0x11] = u.combat_class;
    rec[0x12] = u.item_use_12;
    rec[0x13] = u.combat_flags_13;
    rec[0x14] = u.combat_flags_14;
    rec[0x15] = u.combat_flags_15;
    w16(0x16, u.buff_16); w16(0x18, u.buff_18); w16(0x1A, u.buff_1a); w16(0x1C, u.buff_1c);
    rec[0x1E] = u.combat_flags_1e;
    w16(0x1F, u.ail_1f); w16(0x21, u.ail_21); w16(0x23, u.ail_23); w16(0x25, u.ail_25); w16(0x27, u.ail_27);
    rec[0x29] = u.ai_random_29; rec[0x2A] = u.ai_random_2a;
    rec[0x2B] = u.combat_level_2b;
    rec[0x2C] = u.hit_seq_2c; rec[0x2D] = u.hit_seq_2d;
    for (int i = 0; i < 7; ++i) rec[0x2E + i] = u.spell_charge_2e[i];
    rec[0x35] = u.weap_35; rec[0x36] = u.weap_36; rec[0x37] = u.weap_37;
    rec[0x38] = u.weap_cnt_38; rec[0x39] = u.weap_cnt_39; rec[0x3A] = u.weap_cnt_3a;
    rec[0x3B] = u.weap_cnt_3b; rec[0x3C] = u.weap_cnt_3c;
    rec[0x3D] = u.exp_3d; rec[0x3E] = u.combat_stat_3e; rec[0x3F] = u.growth_3f;
    rec[0x40] = u.combat_str_40; rec[0x41] = u.combat_mag41;
    w16(0x42, (int)(uint16_t)u.combat_value_42);
    rec[0x43] = u.combat_value_43;
    w16(0x44, (int)(uint16_t)u.combat_value_44);
    w16(0x46, (int)(uint16_t)u.combat_value_46);
    w32(0x48, battle_hp_raw(u));
    w32(0x4C, battle_max_hp_raw(u));
    w16(0x50, u.combat_mp_50); w16(0x52, u.combat_mp_max_52);
    w16(0x54, (int)(uint16_t)u.combat_value_54);
    rec[0x56] = u.battle_gauge;
    w16(0x57, u.combat_acc57);
    rec[0x59] = u.combat_def59;
    rec[0x5A] = u.combat_type_5a; rec[0x5B] = u.combat_type_5b; rec[0x5C] = u.code_b;
    rec[0x5D] = u.combat_type_5d; rec[0x5E] = u.inv_5e; rec[0x5F] = u.inv_5f;
    rec[0x60] = (uint8_t)u.slot_hint;
    rec[0x61] = (uint8_t)(u.sprite_type & 0xFF); rec[0x62] = (uint8_t)((u.sprite_type >> 8) & 0xFF);
    rec[0x63] = (uint8_t)(u.facing & 3);
    rec[0x64] = u.anim_frame;
    rec[0x65] = (uint8_t)u.walk_off_x;                       // [65h] walk sub-pixel x
    rec[0x66] = (uint8_t)u.walk_off_y;                       // [66h] walk sub-pixel y
    w32(0x67, 0);                                            // [67h] = 0: CC968 next pointer
    rec[0x6B] = u.attacking ? 1 : 0;                         // [6Bh] attacking flag
    rec[0x6C] = u.ai_decision_state;
    rec[0x6D] = u.ai_field_6d; rec[0x6E] = u.ai_field_6e;
    rec[0x6F] = u.ai_home_x; rec[0x70] = u.ai_home_y;
    rec[0x71] = u.ai_watch_sel; rec[0x72] = u.ai_watch_id;
    w32(0x73, 0);
    w32(0x77, 0);
    w32(0x7B, 0);
    rec[0x7F] = u.ai_field_7f; rec[0x80] = u.ai_field_80; rec[0x81] = u.ai_field_81;
    rec[0x82] = (uint8_t)u.ai_mode; rec[0x83] = u.auto_battle; rec[0x84] = u.flags_84;
    w16(0x85, u.reward_money_85);
    rec[0x87] = include_owner ? u.owner_87 : 0; // BLACKBOX write preserves existing [+87h]; qsv stores u.owner_87
}

CombatUnitPlacement battle_unpack_unit_record(const uint8_t* rec) {
    CombatUnitPlacement p;
    p.x = (int8_t)rec[0];
    p.y = (int8_t)rec[1];
    for (int i = 2; i < 0x0F && rec[i]; ++i) p.name.push_back((char)rec[i]);
    p.unit_kind_0d = rec[0x0D];
    p.army = rec[0x0E];
    p.memory_army = rec[0x0E];
    p.group = 2;
    p.id = rec[0x0F];
    p.owner_87 = rec[0x87];
    p.face = rec[0x10];
    p.combat_class = rec[0x11];
    p.item_use_12 = rec[0x12];
    p.combat_flags_13 = rec[0x13];
    p.combat_flags_14 = rec[0x14];
    p.combat_flags_15 = rec[0x15];
    p.combat_flags_1e = rec[0x1E];
    auto r16 = [&](int o) { return (uint16_t)(rec[o] | (rec[o + 1] << 8)); };
    p.buff_16 = r16(0x16); p.buff_18 = r16(0x18); p.buff_1a = r16(0x1A); p.buff_1c = r16(0x1C);
    p.ail_1f = r16(0x1F); p.ail_21 = r16(0x21); p.ail_23 = r16(0x23);
    p.ail_25 = r16(0x25); p.ail_27 = r16(0x27);
    p.ai_random_29 = rec[0x29]; p.ai_random_2a = rec[0x2A];
    p.combat_level_2b = rec[0x2B];
    p.hit_seq_2c = rec[0x2C]; p.hit_seq_2d = rec[0x2D];
    for (int i = 0; i < 7; ++i) p.spell_charge_2e[i] = rec[0x2E + i];
    p.weap_35 = rec[0x35]; p.weap_36 = rec[0x36]; p.weap_37 = rec[0x37];
    p.weap_cnt_38 = rec[0x38]; p.weap_cnt_39 = rec[0x39]; p.weap_cnt_3a = rec[0x3A];
    p.weap_cnt_3b = rec[0x3B]; p.weap_cnt_3c = rec[0x3C];
    p.exp_3d = rec[0x3D]; p.combat_stat_3e = rec[0x3E]; p.growth_3f = rec[0x3F];
    p.combat_str_40 = rec[0x40]; p.combat_mag41 = rec[0x41];
    p.combat_value_42 = (int16_t)r16(0x42); p.combat_value_43 = rec[0x43];
    p.combat_value_44 = (int16_t)r16(0x44); p.combat_value_46 = (int16_t)r16(0x46);
    p.combat_mp_50 = r16(0x50); p.combat_mp_max_52 = r16(0x52);
    p.combat_value_54 = (int16_t)r16(0x54);
    p.battle_gauge = rec[0x56];
    p.combat_def59 = rec[0x59];
    p.combat_type_5a = rec[0x5A]; p.combat_type_5b = rec[0x5B]; p.code_b = rec[0x5C];
    p.combat_type_5d = rec[0x5D]; p.inv_5e = rec[0x5E]; p.inv_5f = rec[0x5F];
    p.slot_hint = rec[0x60];
    p.sprite_type = (int)(uint16_t)(rec[0x61] | (rec[0x62] << 8));
    p.facing = (int8_t)(rec[0x63] & 3);
    p.anim_frame = rec[0x64];
    p.walk_off_x = (int8_t)rec[0x65];
    p.walk_off_y = (int8_t)rec[0x66];
    p.attacking = rec[0x6B] != 0;
    p.ai_decision_state = rec[0x6C];
    p.ai_field_6d = rec[0x6D]; p.ai_field_6e = rec[0x6E];
    p.ai_home_x = rec[0x6F]; p.ai_home_y = rec[0x70];
    p.ai_watch_sel = rec[0x71]; p.ai_watch_id = rec[0x72];
    p.ai_field_7f = rec[0x7F]; p.ai_field_80 = rec[0x80]; p.ai_field_81 = rec[0x81];
    p.ai_mode = (int8_t)rec[0x82]; p.auto_battle = rec[0x83]; p.flags_84 = rec[0x84];
    p.reward_money_85 = r16(0x85);
    p.ai_target_unit = -1;
    apply_record_hp(p, rec);
    // [+57h] is the TP accumulated during the battle. apply_record_hp follows the SCE loader
    // (sub_4ED18), which ignores it, but the qsv and BLACKBOX 0x88 records are the live record
    // that sub_4F85C / sub_4E81F restore as-is, so re-apply it after the zeroing above.
    p.combat_acc57 = r16(0x57);
    p.active = true;
    p.occupancy_hp_known = battle_hp_raw(p) > 0;
    return p;
}
} // namespace

// Shared with the scenario loader: unpack the [+77h] linked record into the preserved-form stash
// (same 0x88 layout as BLACKBOX/qsv records).
CombatUnitPlacement battle_record_to_placement(const uint8_t* rec) {
    return battle_unpack_unit_record(rec);
}

// sub_4E81F: re-reads the 0x88 record at BLACKBOX.DAT 0x4E26+(ID-1)*0x88 and overwrites
// the unit outright, then restores only the coordinates [0]/[1], facing [63h] and the AI
// runtime fields ([6Ch..70h], [73h], [71h], [72h], [80h], [82h]). The [+87h] owner is
// remapped through word_FDAF6[owner] to an army (ASM 84484..84672).
//   - An owner of 0/0x63 is replaced by the low word_FDF85 value (loc_4E8FF).
//   - When army = FDAF6[owner]-1 is 0, CC990 is searched for a record with [0Eh]==1 and
//     [0Fh]==ID and its [56h] is cleared; if none exists, a copy of the record
//     ([0Eh]=1, [56h]=0) is inserted at the front of the list.
//   - When the saved [5Ch] (code_b at call time) is non-zero, the current unit is copied
//     into the [77h] stash and transformed into that form with sub_17E6D, then [48h]=[4Ch]
//     (full HP).
//   The caller (sub_50D9F loc_50EDD) increments [0Eh] and [[77h]+0Eh] right after this
//   call, so that is applied here as well.
void CombatII::battle_reload_record_4e81f(CombatUnitPlacement& u) {
    if (u.id <= 0) return;
    std::string path = game_path("BLACKBOX.DAT");
    if (!file_exists(path.c_str())) path = game_path("blackbox.dat");
    if (!file_exists(path.c_str())) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: 4E81F id=%d: BLACKBOX missing - keeping the inline record\n", u.id);
        return;
    }
    uint8_t rec[0x88] = {};
    bool ok = false;
    if (FILE* fp = fopen(path.c_str(), "rb")) {
        const long base = 0x4E26L + (long)(u.id - 1) * 0x88L;
        ok = fseek(fp, base, SEEK_SET) == 0 && fread(rec, 1, sizeof(rec), fp) == sizeof(rec);
        fclose(fp);
    }
    if (!ok) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: 4E81F id=%d: record read failed - keeping the inline one\n", u.id);
        return;
    }

    // ---- saved temporaries (var_28/var_4/var_2C/var_14/var_3C/var_8..var_18) ----
    const int saved_x = u.x, saved_y = u.y;                  // [0]/[1]
    const int8_t saved_facing = u.facing;                    // [63h]
    const int saved_form = u.code_b;                         // [5Ch]
    auto saved_77 = u.stored_77;                             // [77h]
    const uint8_t s6c = u.ai_decision_state, s6d = u.ai_field_6d, s6e = u.ai_field_6e;
    const uint8_t s6f = u.ai_home_x, s70 = u.ai_home_y;
    const int s73 = u.ai_target_unit;
    const uint8_t s71 = u.ai_watch_sel, s72 = u.ai_watch_id, s80 = u.ai_field_80;
    const int8_t s82 = u.ai_mode;
    // Port-only runtime state (the original keeps these outside the 0x88 record)
    const CombatUnitPlacement keep = u;

    // ---- read_ 0x88: overwrite the whole record ----
    u = battle_unpack_unit_record(rec);
    u.x = saved_x; u.y = saved_y; u.facing = saved_facing;
    // loc_4E982 restores the saved [77h] only when the saved [5Ch] is non-zero:
    //   cmp [esp+40h+var_14],0 ; jz loc_4E9CF
    // With [5Ch]==0 the read_ value of [+77h] stays in the record (the persistent sheet has no
    // live link, so the unit ends up unlinked) and the SCE link node read at loc_4EFCB is dropped
    // (review 3.1).
    const bool link_kept = saved_form != 0 && saved_77 != nullptr;
    u.stored_77 = link_kept ? saved_77 : nullptr;
    u.ai_decision_state = s6c; u.ai_field_6d = s6d; u.ai_field_6e = s6e;
    u.ai_home_x = s6f; u.ai_home_y = s70; u.ai_target_unit = s73;
    u.ai_watch_sel = s71; u.ai_watch_id = s72; u.ai_field_80 = s80; u.ai_mode = s82;
    // sub_174CF reads [[77h]+11h]. When the stash is kept, the transform branch below overwrites it
    // with this record, so the projection is the reloaded class. Without a [77h] there is none.
    u.linked_class = link_kept ? (int)u.combat_class : -1;
    u.ai_target_marker = keep.ai_target_marker;
    u.active = keep.active;
    u.group = keep.group;
    u.list_seq = keep.list_seq;
    u.battle_list_membership_modeled = keep.battle_list_membership_modeled;
    u.anim_counter = keep.anim_counter; u.anim_phase = keep.anim_phase;
    u.walk_arrived = keep.walk_arrived;
    u.walk_off_x = keep.walk_off_x; u.walk_off_y = keep.walk_off_y;
    u.drop_step = keep.drop_step; u.drop_wait = keep.drop_wait; u.drop_sil = keep.drop_sil;
    u.drop_in_cc998 = keep.drop_in_cc998;
    u.knock_dx = keep.knock_dx; u.knock_dy = keep.knock_dy; u.attacking = keep.attacking;
    u.frame_nt = keep.frame_nt; u.frame_mt = keep.frame_mt;
    u.sprite_id = (uint8_t)(u.sprite_type % 222);
    u.team = (u.army == 0) ? 0 : 1;
    // apply_record_hp follows the SCE record convention and zeroes the accumulated TP in
    // [57h], but 4E81F reads the persistent BLACKBOX sheet, so [57h] must come from the file.
    u.combat_acc57 = (uint16_t)(rec[0x57] | (rec[0x58] << 8));

    // ---- [87h] owner -> word_FDAF6 remap (loc_4E8FF..loc_4E982) ----
    int owner = rec[0x87];
    // loc_4E8FF: an owner of 0/63h is replaced by the low byte of word_FDF85 and written back
    // into the record before the FDAF6 remap.
    if (owner == 0 || owner == 0x63) owner = (int)fdf85_lo_;
    u.owner_87 = (uint8_t)owner;                             // mov [ebp+87h], al
    int fdaf6 = sce_fdaf6_lookup(owner);                     // word_FDAF6[owner] low
    if (fdaf6 < 0) fdaf6 = 0;
    int army_byte = (int)(uint8_t)(fdaf6 - 1);               // dec al
    u.army = army_byte;
    u.memory_army = army_byte;
    u.team = (army_byte == 0) ? 0 : 1;
    if (army_byte == 0) {
        bool found = false;
        for (auto& r : battle_roster_cc990_) {
            if (r.id != u.id) continue;
            if ((uint8_t)battle_effective_army(r) != 1) continue;
            r.battle_gauge = 0;                              // mov byte [eax+56h],0
            found = true;
            break;
        }
        if (!found) {                                        // loc_4E942: sub_112FD + copy 0x88
            CombatUnitPlacement copy = u;                    // (army 0 -> inc -> 1)
            copy.army = 1;
            copy.memory_army = 1;
            copy.battle_gauge = 0;
            copy.stored_77.reset();
            copy.linked_class = -1;                          // CC990 copy carries no [77h]
            battle_roster_cc990_.push_back(copy);                // sub_1134F: link at the end of the list
            if (battle_trace_)
                fprintf(stderr, "COMBAT: 4E81F id=%d army0 -> CC990 copy (army 1)\n", u.id);
        }
    }

    // ---- stored [5Ch] != 0: [77h] copy + sub_17E6D + [48h] = [4Ch] ----
    if (saved_form != 0 && saved_77) {
        *saved_77 = u;                                       // repne movsd: ebp -> [77h]
        // The copied 0x88 carries the read_ [+77h] (a stale BLACKBOX pointer in the original); the
        // port keeps the node unlinked because it cannot reuse file pointers.
        saved_77->stored_77.reset();
        saved_77->linked_class = -1;                         // the stash has no [77h] of its own
        u.stored_77 = saved_77;
        u.linked_class = (int)saved_77->combat_class;        // sub_174CF: [[77h]+11h] = the copied record's class
        battle_form_17e6d(u, saved_form);                    // sub_17E6D(unit, stored [5Ch])
        u.hp = u.max_hp;                                     // mov eax,[4Ch]; mov [48h],eax
        u.hp_deficit = u.max_hp_deficit;
    }

    // sub_50D9F loc_50EDD: `inc byte ptr [unit+0Eh]` / `inc byte ptr [[77h]+0Eh]`. The caller
    // adds 1 to the army 4E81F stored ([87h] remap minus 1), so the final effective army is
    // FDAF6[owner].
    const int eff = (int8_t)(uint8_t)(army_byte + 1);
    u.army = eff;
    u.memory_army = eff;
    u.team = (eff == 0) ? 0 : 1;
    if (u.stored_77) {
        const int eff77 = (int8_t)(uint8_t)(u.stored_77->army + 1);
        u.stored_77->army = eff77;
        u.stored_77->memory_army = eff77;
    }

    if (battle_trace_)
        fprintf(stderr, "COMBAT: 4E81F id=%d owner=%d fdaf6=%d army=%d class=%u lv=%u hp=%d/%d (BLACKBOX reload)\n",
                u.id, owner, fdaf6, eff, (unsigned)u.combat_class, (unsigned)u.combat_level_2b,
                u.hp, u.max_hp);
}

void CombatII::battle_write_blackbox_record(const CombatUnitPlacement& u) {
    if (u.id <= 0) return;
    std::string path = game_path("BLACKBOX.DAT");
    if (!file_exists(path.c_str())) path = game_path("blackbox.dat");
    if (!file_exists(path.c_str())) return;
    FILE* fp = fopen(path.c_str(), "r+b");
    if (!fp) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: cleanup record unit=%d: BLACKBOX open failed\n", u.id);
        return;
    }
    const long base = 0x4E26L + (long)(u.id - 1) * 0x88L;
    uint8_t rec[0x88] = {};
    if (fseek(fp, base, SEEK_SET) == 0) fread(rec, 1, sizeof(rec), fp);
    const uint8_t old_owner = rec[0x87];
    battle_pack_unit_record(u, rec);
    rec[0x87] = old_owner; // keep the [+87h] owner
    if (fseek(fp, base, SEEK_SET) == 0 && fwrite(rec, 1, sizeof(rec), fp) == sizeof(rec)) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: BLACKBOX record unit=%d id=%d hp_raw=%d (sub_4EAF3)\n",
                    u.id, u.id, battle_hp_raw(u));
    } else if (battle_trace_) {
        fprintf(stderr, "COMBAT: warning: BLACKBOX record write failed id=%d\n", u.id);
    }
    fclose(fp);
}

// sub_113E4: copy a battle unit (or its [77h] stored base form) into the first CC990 record
// with the same ID, then clear [56h], [5Ch] and [84h] (and dword [67h]). The original keeps
// the roster record's [7Bh] next pointer; the port keeps the vector order in list_seq and the
// port-only runtime flags on the roster entry. Returns true when a CC990 record exists, even
// when [87h] is zero and no copy happens (sub_4EAF3 still processes that record).
bool CombatII::battle_roster_copy_113e4(const CombatUnitPlacement& battle_unit) {
    const CombatUnitPlacement& src = battle_unit.stored_77 ? *battle_unit.stored_77 : battle_unit;
    CombatUnitPlacement* dest = battle_roster_find_500ed(src.id);      // sub_500ED-style list walk
    if (!dest) return false;                                          // loc_1211E
    if (src.owner_87 == 0) return true;                               // cmp byte ptr [eax+87h],0
    CombatUnitPlacement rec = src;                                    // repne movsd 0x88
    rec.list_seq = dest->list_seq;                                    // [edx+7Bh] = old link
    rec.active = dest->active;                                        // port-only CC990 flag
    rec.deploy_roster = dest->deploy_roster;                          // port-only CC990 flag
    rec.group = dest->group;                                          // port-only scheduler field
    rec.battle_list_membership_modeled = dest->battle_list_membership_modeled;
    rec.battle_gauge = 0;                                             // mov byte ptr [edx+56h],0
    rec.code_b = 0;                                                   // mov byte ptr [edx+5Ch],0
    rec.flags_84 = 0;                                                 // mov byte ptr [edx+84h],0
    *dest = rec;                                                      // dword [67h] is not modelled; pack zeroes it
    return true;
}

// sub_4EC51 + sub_4EAF3: after battle, remove the battle units from the army list and
// restore the persistent fields.
//   - HP: when current != max, heal by max/10. For owner == low word_FDF85, raise anything
//     below max/3 to max/3 and clamp above max; other owners are restored to full HP.
//   - MP current = max, [+13h] = 0; [+14h]&1 is cleared with [+61h]--, &2 clears [+83h].
//   - [+14h]/[+1Eh]/[+15h] = 0, buff/ailment words = FFFF, gauge/TP/AI state reset.
//   - Regular units with [+12h]==0 write their 0x88 record back to BLACKBOX.DAT.
//   The original first copies each army-list unit without a summon tag into the matching
//   CC990 record (sub_113E4), then runs sub_4EAF3 over every CC990 record.
void CombatII::battle_battle_cleanup_4ec51() {
    const int party_owner = (int)(fdf85_word_ & 0xFF);
    auto cleanup_one = [&](CombatUnitPlacement& u) {
        int hp_raw = battle_hp_raw(u);
        const int max_raw = battle_max_hp_raw(u);
        int owner = -1;
        if (u.item_use_12 == 0) {
            owner = blackbox_owner_for_id(u.id);              // [+87h] of the record
            if (owner < 0) owner = party_owner;
        }
        if (hp_raw != max_raw) {
            hp_raw += max_raw / 10;                           // add eax(max/10)
            if (owner == party_owner && party_owner >= 0) {
                if (max_raw / 3 > hp_raw) hp_raw = max_raw / 3; // below a third: raise to max/3
                if (hp_raw > max_raw) hp_raw = max_raw;
            } else {
                hp_raw = max_raw;                             // loc_4EB93: other owners are restored to full
            }
            u.hp = hp_raw <= 0 ? 0 : (hp_raw + 99) / 100;
            u.hp_deficit = u.hp > 0 ? u.hp * 100 - hp_raw : 0;
        }
        u.combat_mp_50 = u.combat_mp_max_52;                  // mov ax,[52h]; mov [50h],ax
        u.combat_flags_13 = 0;                                // mov byte [13h],0
        if (u.combat_flags_14 & 1) {                          // mount/transform bit
            u.combat_flags_14 = (uint8_t)(u.combat_flags_14 & 0xFE);
            if (u.sprite_type > 0) --u.sprite_type;           // dec word [61h]
        }
        if (u.combat_flags_14 & 2) u.auto_battle = 0;         // mov byte [83h],0
        u.combat_flags_14 = 0;
        u.combat_flags_1e = 0;
        u.combat_flags_15 = 0;
        u.buff_16 = u.buff_18 = u.buff_1a = u.buff_1c = 0xFFFF;
        u.ail_1f = u.ail_21 = u.ail_23 = u.ail_25 = u.ail_27 = 0xFFFF;
        u.battle_gauge = 0;                                   // mov byte [56h],0
        u.combat_acc57 = 0;                                   // mov word [57h],0
        u.auto_battle = 0;                                    // mov byte [83h],0
        u.ai_field_80 = 0xFF;                                 // mov byte [80h],0FFh
        u.ai_mode = -1;                                       // mov byte [82h],0FFh
        u.flags_84 = 0;                                       // mov byte [84h],0
        u.ai_target_unit = -1;
        reset_unit_pose(u);                                   // sub_12124
        if (u.item_use_12 == 0) {
            battle_write_blackbox_record(u);                  // sub_4EAF3 write_
        } else if (battle_trace_) {
            fprintf(stderr, "COMBAT: cleanup summon unit=%d tag=%u (record not written)\n",
                    u.id, (unsigned)u.item_use_12);
        }
        u.active = false;                                     // sub_113E4 (remove from the army list)
    };
    // sub_4EC51 loop 1: for each army-list unit without a summon tag, sub_113E4 copies the
    // battle record into its CC990 record. Units with a [77h] base form copy that form, so a
    // mounted/transformed unit persists as its base record.
    std::vector<uint8_t> handled(units_.size(), 0);
    for (size_t i = 0; i < units_.size(); ++i) {
        CombatUnitPlacement& u = units_[i];
        if (!u.active || u.item_use_12 != 0) continue;        // cmp cl, [edx+12h]
        if (battle_roster_copy_113e4(u)) {
            handled[i] = 1;
            u.active = false;                                 // sub_113CC: leaves the army list
        }
    }
    // sub_4EC51 loop 2: sub_4EAF3 over every CC990 record, including party records that never
    // entered the battle. This is the only BLACKBOX write path, so a stale roster copy can no
    // longer overwrite the fresh battle-unit record.
    for (auto& r : battle_roster_cc990_)
        cleanup_one(r);
    // The port keeps battle units that have no CC990 record (the original only writes CC990).
    // Apply the same tail to those so their persistent record still sees the cleanup.
    for (size_t i = 0; i < units_.size(); ++i) {
        if (!units_[i].active || handled[i]) continue;
        cleanup_one(units_[i]);
    }
    battle_ready_queue_.clear();
    battle_target_list_.clear();
}

// sub_29EE4: drops existing summons with [12h] == id+10 from the same army list.
// Per matching entry the original runs: 1124A camera -> 197AD ready queue -> 463FB death
// animation -> 119B6([+60h]) image slot -> 1DAEE clear [+73h] references -> 113CC list removal.
// Only sub_463FB is used here (no 46A11/46B2C large-sprite dispatch).
void CombatII::battle_remove_old_summons(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const int caster_army = battle_effective_army(units_[(size_t)unit_index]);
    // Callers pass caster id+10 as a 16-bit value (29F4D/2C36A/1DB1D: mov al,[id]; add eax,0Ah),
    // so keep the full value instead of truncating it to a byte.
    const int tag = (int)units_[(size_t)unit_index].id + 10;
    std::vector<int> summons;
    for (size_t i = 0; i < units_.size(); ++i) {
        const auto& o = units_[i];
        if (!o.active || (int)o.item_use_12 != tag) continue;
        if (battle_effective_army(o) != caster_army) continue; // sub_29EE4 walks dword_CC968[army*8]
        summons.push_back((int)i);
    }
    // sub_29EE4 walks the CC968 chain head to tail; list_seq is the port's chain order.
    std::sort(summons.begin(), summons.end(), [&](int a, int b) {
        const auto& ua = units_[(size_t)a];
        const auto& ub = units_[(size_t)b];
        if (ua.list_seq != ub.list_seq) return ua.list_seq < ub.list_seq;
        return a < b;
    });
    for (int si : summons) {
        if (si < 0 || (size_t)si >= units_.size()) continue;
        if (!units_[(size_t)si].active) continue;
        const int sx = units_[(size_t)si].x;
        const int sy = units_[(size_t)si].y;
        camera_center_on(sx, sy);                         // sub_1124A
        battle_remove_from_ready_queue(si);               // sub_197AD
        play_unit_death_463fb(si);                        // sub_463FB (before the slot release)
        if (should_exit_) break;
        battle_image_slot_release(units_[(size_t)si].slot_hint); // sub_119B6([+60h])
        for (auto& other : units_)
            if (other.ai_target_unit == si) other.ai_target_unit = -1; // sub_1DAEE
        units_[(size_t)si].hp = 0;
        units_[(size_t)si].hp_deficit = 0;
        units_[(size_t)si].active = false;                // sub_113CC
    }
    battle_wc1_occupancy_preserve_or_close("summon replaced");
}

int CombatII::battle_spell_summon(int unit_index, int k, int row, int sprite, int combat_class) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    if (!units_[(size_t)unit_index].active || units_[(size_t)unit_index].hp <= 0) return 4;
    // sub_29F4D entry: count = k+1; rows 4..6 (large) take the 2x2 footprint path (sub_29D88).
    const int count = k + 1;                                          // var_14 = dx+1
    const bool large = (row >= 4 && row <= 6);                        // var_10
    // sub_29C5A (small) / sub_29D88 (large) build the direction table and the marked E8F46
    // placement grid (see battle_summon_grid_paint): diffusion grid, 0x3E8 on valid
    // placement tiles, then radius-3/6 diamond rewrite (0x3E8 -> 1, else -1). The grid is
    // also assigned to battle_range_e8_ so the confirm shading matches the original.
    const int caster_facing = (int)units_[(size_t)unit_index].facing & 3;
    const int dirs[3] = { large ? 1 : caster_facing,
                          large ? 3 : ((caster_facing + 1) & 3),
                          large ? 3 : ((caster_facing + 3) & 3) };
    std::vector<int> summon_grid = battle_summon_grid_paint(unit_index, large, count);
    battle_range_e8_from_grid(summon_grid);
    const int grid_w = (int)map_w_;
    auto grid_read = [&](int x, int y) -> int {                        // sub_13CBD
        if (grid_w <= 0 || map_h_ == 0 || x < 0 || y < 0 || x >= grid_w || y >= (int)map_h_)
            return -0x80;
        const size_t gi = (size_t)y * (size_t)grid_w + (size_t)x;
        return gi < summon_grid.size() ? summon_grid[gi] : -0x80;
    };
    auto step_tile = [](int& x, int& y, int dir) {                     // sub_49ABC
        switch (dir & 3) {
            case 0: y += 1; break;                                     // south
            case 1: x -= 1; break;                                     // west
            case 2: y -= 1; break;                                     // north
            default: x += 1; break;                                    // east
        }
    };
    // 29F4D: sub_28889 announce -> sub_29EE4 remove old summons -> recall.nsp and the two SSPs
    // once for the whole cast -> sub_299DA per tile (35964-35977).
    battle_spell_announce(unit_index, (battle_spell_name_ && *battle_spell_name_) ? battle_spell_name_ : "Summon");
    if (should_exit_) return 0;
    battle_remove_old_summons(unit_index);
    if (should_exit_) return 0;
    const bool summon_nsp = battle_nsp_load("recall.nsp");             // sub_1FEA4
    // ASM 35842..35855: the two 4F460 loads are unconditional (the 1FEA4 return is ignored).
    battle_ssp_play("regen.ssp", 0x32);                                // sub_4F460(32h)
    battle_ssp_play("summon.ssp", 0x33);                               // sub_4F460(33h)
    int spawned = 0;
    for (int n = 0; n < count && !should_exit_; ++n) {
        if ((size_t)unit_index >= units_.size()) break;
        const CombatUnitPlacement& caster = units_[(size_t)unit_index];
        int px = (int)(int8_t)caster.x, py = (int)(int8_t)caster.y;
        // 29F4D loc_2A02A: one step along the table (sub_49ABC).  Large sprites use table[n/2]
        // for even n and table[n] for odd n; even n takes a second step in the same direction
        // (2A04C-2A0A8) and checks both tiles.
        const int dir_index = large ? ((n & 1) ? n : (n >> 1)) : n;
        const int dir = dirs[dir_index < 3 ? dir_index : 2];
        const bool two_step = large && (n & 1) == 0;
        step_tile(px, py, dir);
        if (battle_unit_index_at(px, py) >= 0) continue;               // sub_11DB2 != 0
        if (grid_read(px, py) < 0) continue;                           // sub_13CBD < 0
        if (two_step) {
            step_tile(px, py, dir);
            if (battle_unit_index_at(px, py) >= 0) continue;
            if (grid_read(px, py) < 0) continue;
        }
        // 2A12C: only di 0 and di 2 spawn in the large path; every other index is dropped
        // after its tests (di 1 by `cmp di,2`, di >= 4 by the same test).  di 2 then subtracts
        // one from x (2A151 `dec eax`), so its unit lands at caster+1 east.
        if (large) {
            if (n & 1) continue;
            if (n != 0 && n != 2) continue;
            if (n == 2) --px;
        }
        // ---- sub_299DA: copy the caster's 0x88 record and overwrite only the fields below ----
        CombatUnitPlacement nu = caster;
        nu.stored_77.reset();                                         // [77h]=0
        nu.linked_class = -1;                                         // [77h]=0 -> no [[77h]+11h]
        // sub_299DA 35345-35366: the 9-byte fixed string at VA 0x776E4 ("AD A1 20 D1 C5 20
        // AE 81 00" = "소 환 수") replaces the copied caster name.
        nu.name = std::string("\xAD\xA1 \xD1\xC5 \xAE\x81", 8);
        nu.linked_class = -1;
        nu.x = px;                                                    // [0],[1]
        nu.y = py;
        nu.sprite_type = sprite;                                      // [61h]
        nu.combat_class = (uint8_t)combat_class;                      // [11h]
        nu.combat_flags_13 = 0;                                       // [13h]=0
        nu.combat_flags_14 = (uint8_t)(row == 6 ? 1 : 0);             // [14h] = [13h]; row 6 -> |=1
        nu.combat_flags_15 = 0;                                       // [15h] = [1Eh]
        nu.combat_flags_1e = 0;
        nu.unit_kind_0d = (row == 0x0A) ? 2 : 1;                      // [0Dh]=1, row 0x0A -> 2
        nu.flying = (row == 6);
        nu.anim_frame = 0;                                            // [64h]=0
        nu.facing = 0;                                                // [63h] = [64h]
        nu.attacking = false;                                         // [6Bh]=0 ([67h] dword zeroed too; not modelled, pack writes 0)
        nu.ai_field_81 = 0;                                           // [81h]=0
        nu.ai_field_7f = 0;                                           // [7Fh] = [81h]
        nu.ai_mode = (int8_t)0xFF;                                    // [82h]=0FFh
        nu.ai_field_80 = 0xFF;                                        // [80h] = [82h]
        nu.ai_field_6d = 0;                                           // [6Dh] = [6Eh]
        nu.ai_field_6e = 0;                                           // [6Eh]=0
        nu.ai_decision_state = 0;                                     // [6Ch]
        nu.ai_watch_sel = (uint8_t)0xFF;                              // [71h]=0FFh
        nu.ai_home_x = 0xFF;                                          // [6Fh] = [71h]
        // [70h] is not written by 299DA: it keeps the copied caster value (ai_home_y).
        nu.ai_target_unit = -1;                                       // [73h]=0
        nu.battle_gauge = 0;                                          // [56h]=0
        nu.combat_acc57 = 0;                                          // [57h]=0
        // 15-byte template row: [0]=[40h] [1]=[41h] [2]=[42h] [3]=[43h]
        //   [4]=max HP*10 (raw [4Ch]=tmpl[4]*1000) [5]=MP/10 [6..11] -> [2Eh..33h] (spell charges)
        nu.combat_str_40 = (uint8_t)summon_tbyte(row, 0);
        nu.combat_mag41 = (uint8_t)summon_tbyte(row, 1);
        nu.combat_value_42 = (int16_t)summon_tbyte(row, 2);
        nu.combat_value_43 = (uint8_t)summon_tbyte(row, 3);
        nu.combat_value_44 = (int16_t)(2 * summon_tbyte(row, 0));     // [44h] = 2*[40h]
        nu.max_hp = summon_tbyte(row, 4) * 10;                        // [4Ch] = tmpl[4]*1000 (raw)
        nu.max_hp_deficit = 0;
        nu.hp = nu.max_hp; nu.hp_deficit = 0;                         // [48h]=[4Ch]
        nu.combat_mp_max_52 = (uint16_t)(summon_tbyte(row, 5) * 10);  // [52h] = tmpl[5]*10
        nu.combat_mp_50 = nu.combat_mp_max_52;                        // [50h]=[52h]
        for (int i = 0; i < 6; ++i)
            nu.spell_charge_2e[i] = (uint8_t)summon_tbyte(row, 6 + i); // [2Eh..33h]
        {
            const int cls = (combat_class >= 0 && combat_class < 256) ? combat_class : 0;
            nu.combat_value_46 = (int16_t)(kClass71B68[cls][0] | (kClass71B68[cls][1] << 8));
            const int w71b6c = (int)(kClass71B68[cls][4] | (kClass71B68[cls][5] << 8));
            nu.combat_value_54 = (int16_t)((int)nu.combat_value_42 + w71b6c); // no lower clamp
        }
        nu.item_use_12 = (uint8_t)((unsigned)caster.id + 10u);         // [12h]=[0Fh]+0Ah
        nu.id = caster.id;                                            // [0Fh] keeps the copied value
        if ((int)battle_effective_army(caster) == 1) nu.auto_battle = 2; // [0Eh]==1 -> [83h]=2
        nu.slot_hint = battle_image_slot(sprite);                     // [60h] = sub_1198D([61h])
        nu.active = true;
        nu.occupancy_hp_known = true;
        // sub_11E04 registers the occupancy only after 21944, so the new unit must stay out of
        // the grid-derived render set while the camera moves onto its tile.
        nu.fx_sprite_hidden = true;
        // sub_299DA never calls sub_12124: [64h]=0 above is the pose the summoned unit first
        // appears with. [65h]/[66h] (walk_off_x/y) stay as copied from the caster's record;
        // only the port-only knock offsets are cleared.
        nu.knock_dx = nu.knock_dy = 0;
        nu.list_seq = battle_next_list_seq();                          // [7Bh]
        units_.push_back(nu);
        battle_wc1_occupancy_preserve_or_close("summon");
        const int spawn_index = (int)units_.size() - 1;
        // sub_299DA: 1124A -> 10971/10988(+0Ch) -> sub_21944(recall.nsp), same table as
        // 3C548/4426D.  The NSP/SSP setup already ran once before the loop (29F4D).
        if (summon_nsp) {
            camera_center_on((int)(int8_t)units_.back().x,
                             (int)(int8_t)units_.back().y);   // sub_1124A
            battle_fx_21944(spawn_index, (int)(int8_t)units_.back().x,
                            (int)(int8_t)units_.back().y, 0);
            if (should_exit_) {
                units_[(size_t)spawn_index].fx_sprite_hidden = false;
                battle_nsp_release();
                return 0;
            }
        }
        units_[(size_t)spawn_index].fx_sprite_hidden = false;          // sub_11E04
        ++spawned;
        if (battle_trace_)
            fprintf(stderr, "COMBAT: summon unit=%d id=%d class=%d row=%d sprite=%d at=(%d,%d) hp=%d (sub_29F4D/299DA)\n",
                    units_[(size_t)unit_index].id, units_.back().id, (int)units_.back().combat_class, row,
                    sprite, px, py, units_.back().hp);
    }
    if (summon_nsp) battle_nsp_release();                              // sub_1FFCD (once, after the loop)
    if (!should_exit_ && unit_index < (int)units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
    if (battle_trace_)
        fprintf(stderr, "COMBAT: summon done unit=%d row=%d spawned=%d/%d\n",
                units_[(size_t)unit_index].id, row, spawned, count);
    return 0;
}

// sub_137E7(al = army): picks one record that moved to dword_D6620 (the corpse list) on
// death. al != 0 takes the first corpse not hostile to that army; al == 0 picks any corpse
// at random. The port keeps the unit records, so it looks for
// [active == false && hp <= 0 && [0Dh] != 2 && sprite < 0x12C && [12h] < 0Ah && [77h] == 0].
int CombatII::battle_corpse_take(int unit_index, bool random_pick) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const int army = battle_effective_army(units_[(size_t)unit_index]);
    std::vector<int> cand;
    for (size_t i = 0; i < units_.size(); ++i) {
        const auto& o = units_[i];
        if (o.active || o.hp > 0) continue;
        if (o.sprite_type < 0 || o.sprite_type >= 0x12C) continue;   // 1DB1D: large sprites leave no corpse
        if (o.unit_kind_0d == 2) continue;                          // undead never enter the corpse list
        if (o.item_use_12 >= 0x0A) continue;                        // 1DB1D loc_1DBE3: summons never enter D6620
        if (o.stored_77) continue;                                   // loc_1DD65: [77h] units restore the base form, no corpse
        if (!random_pick &&
            battle_armies_hostile(battle_effective_army(o), army, battle_hostility_inverted_))
            continue;
        cand.push_back((int)i);
    }
    if (cand.empty()) return -1;
    if (random_pick) return cand[(size_t)combat_rand((int)cand.size())];
    return cand.front();
}
// ---- magic (sub_4C72A/4C605 + F13B0) ----
// sub_285E4: spell damage formula (x100 raw).
//   A = clamp([41h]*100/p1, 100, 200), B = A*base/100,
//   def = [59h] + ([15h]&0x20 ? 20 : 0), C = (p2 == 3 ? 100 : 100-def), B = C*B/100,
//   D = signed-byte sum of 184A4(5B/5A/5D, 0x37) plus the weather affinity (+50),
//   B += D*B/100; when p2 != -1 (not terrain), B = B*adj/10 with sub_1762C(target, p2).
int CombatII::battle_spell_damage(const CombatUnitPlacement& caster, const CombatUnitPlacement& target,
                                  int base, int p1, int p2) {
    int t = (int)caster.combat_mag41 * 100;
    int f = (p1 == 0) ? 100 : t / p1;
    if (f < 100) f = 100;
    if (f > 200) f = 200;
    int dmg = f * base / 100;
    const int def = (int)target.combat_def59 + ((target.combat_flags_15 & 0x20) ? 20 : 0);
    const int m = (p2 == 3) ? 100 : (100 - def);
    dmg = dmg * m / 100;
    // ASM 33613..33637: movsx cx,al / cbw / cbw - all three sign-extend and the sum truncates to a
    // word.
    int bonus = (int)(int8_t)battle_lookup_184a4(caster.combat_type_5b, 0x37) +
                (int)(int8_t)battle_lookup_184a4(caster.combat_type_5a, 0x37) +
                (int)(int8_t)battle_lookup_184a4(caster.combat_type_5d, 0x37);
    if ((weather_ == 1 && p2 == 2) || (weather_ == 2 && p2 == 1) || (weather_ == 3 && p2 == 0)) bonus += 50;
    bonus = (int16_t)bonus;                                             // movsx edx,cx
    dmg = dmg + dmg * bonus / 100;
    // ASM 33649..33665: when `mov edx,[esp+0Eh]>>16` (= p2) is not -1, scale by the
    // sub_1762C(target, p2) resistance.
    if (p2 != -1) dmg = dmg * battle_damage_adjustment(target, p2) / 10;
    return dmg;
}

// sub_29437 equivalent: attach a status to the F0648 list. dx = status, bx = chance base,
// ecx = edi (duration index).
//   Status 2 lowers the chance base by 20 (`sub ebx,14h`). The 28947 gate (clamp 10..70,
//   rand(100) < c) is unchanged.
//   Duration: status 1/4 sets `[1Fh]=word_7448A[edi]` (= 74488[edi+1]); status 2 sets
//   `[1Fh]=word_74488[edi]` plus 197AD (queue removed, gauge 0); other statuses only set the
//   `[1Eh]` bit.
//   edi turned out to be the dword-overlap slot ([var_8+2]>>16 = kind), so field/wave pass
//   kind; Ice passes ecx=2 explicitly and stays at 2 as the ASM confirms.
//   RNG order: ASM 0x2945E..0x2947A rolls 28947 for every list member first and only then
//   applies the `[61h]>=12Ch` sprite gate, so a large sprite still consumes a roll. (The
//   F0648 list is not cleared after 28728 damage, so dead or inactive targets are rolled and
//   written too.)
void CombatII::battle_spell_status_29437(int caster_index, int status, int chance, int edi) {
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return;
    const auto& caster = units_[(size_t)caster_index];
    if (status == 2) chance -= 20; // `cmp dx,2; jnz; sub ebx,14h`
    for (size_t slot = 0; slot < battle_target_list_.size(); ++slot) {
        const int ti = battle_target_list_[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& tgt = units_[(size_t)ti];
        const int roll_base = chance + ((int)caster.combat_level_2b - (int)tgt.combat_level_2b);
        int c = roll_base < 10 ? 10 : (roll_base > 70 ? 70 : roll_base); // sub_28947 clamp
        if (combat_rand(100) >= c) continue;
        if (tgt.sprite_type >= 0x12C) continue;                     // 0x29479 cmp [61h],12Ch
        tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e & 0xF8);
        tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e | (status & 0xFF));
        if (status == 1 || status == 4) {
            const int di = edi + 1 < 0 ? 0 : (edi + 1 > 4 ? 4 : edi + 1); // word_7448A[edi]
            tgt.ail_1f = kAilDuration[di];
        } else if (status == 2) {
            const int di = edi < 0 ? 0 : (edi > 4 ? 4 : edi); // word_74488[edi]
            tgt.ail_1f = kAilDuration[di];
            // sub_197AD: remove from the queue and clear [56h].
            battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                                  battle_ready_queue_.end(), ti),
                                      battle_ready_queue_.end());
            tgt.battle_gauge = 0;
        }
        if (battle_trace_)
            fprintf(stderr, "COMBAT: status unit=%d st=%d dur=%u (sub_29437)\n", tgt.id, status, (unsigned)tgt.ail_1f);
    }
}

// sub_2A5BE: Thunder spread status sweep - applies the same status to hostile units outside
// the F0648 list. The original walks dword_CC960[pass*8] for passes 1..4, in list order.
// Frame aliasing confirms: [esp-3]>>24 = var_C (pass number), used for the 1201D gate and
// the CC960 selector, and [esp+6]>>16 = var_4 (chance). The pass gate reads
// `[0Bh]>>24`, which overlaps the effective army byte at [+0Eh], so it is effective-based.
// Duration: status 1/4 -> word_7448C[edi] (= kAilDuration[edi+2]); status 2 ->
// word_7448A[edi] (= kAilDuration[edi+1]) plus 197AD.
void CombatII::battle_thunder_sweep_2a5be(int caster_index, int status, int chance, int edi) {
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return;
    if (!units_[(size_t)caster_index].active || units_[(size_t)caster_index].hp <= 0) return;
    const int caster_eff = battle_effective_army(units_[(size_t)caster_index]);
    // The four lists are CC960[1..4]. list_seq is the modeled [+7Bh] tail-insert order; the
    // initial load shares seq 0, so units_ index breaks that tie just like the original list.
    for (int pass = 1; pass <= 4; ++pass) {
        // sub_1201D(effective army, pass), including byte_E518D's xor.
        if (!battle_armies_hostile(caster_eff, pass, battle_hostility_inverted_)) continue;
        std::vector<int> list;
        list.reserve(units_.size());
        for (size_t i = 0; i < units_.size(); ++i) {
            const auto& u = units_[i];
            // ASM sub_2A5BE walks the CC960 chain with no HP test; a unit that died earlier in
            // the same cast stays in the list until sub_1ED90 settles and still calls 499BD.
            if (!u.active) continue;
            if (battle_effective_army(u) != pass) continue;
            list.push_back((int)i);
        }
        std::sort(list.begin(), list.end(), [&](int a, int b) {
            const uint32_t sa = units_[(size_t)a].list_seq, sb = units_[(size_t)b].list_seq;
            return sa != sb ? sa < sb : a < b;
        });
        for (int i : list) {
            auto& tgt = units_[(size_t)i];
            if (!tgt.active) continue;                 // no HP test in the original
            bool listed = false;
            for (int v : battle_target_list_) if (v == i) { listed = true; break; }
            if (listed) continue;                 // F0648 members are handled by 29437
            if (tgt.combat_flags_15 & 0x80) continue;
            if (tgt.sprite_type >= 0x12C) continue;
            const int roll_base = chance + ((int)units_[(size_t)caster_index].combat_level_2b -
                                            (int)tgt.combat_level_2b);
            int c = roll_base < 10 ? 10 : (roll_base > 70 ? 70 : roll_base); // sub_28947 clamp
            if (combat_rand(100) >= c) continue;
            tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e & 0xF8);
            tgt.combat_flags_1e = (uint8_t)(tgt.combat_flags_1e | (status & 0xFF));
            if (status == 1 || status == 4) {
                const int di = edi + 2 < 0 ? 0 : (edi + 2 > 4 ? 4 : edi + 2); // word_7448C[edi]
                tgt.ail_1f = kAilDuration[di];
            } else if (status == 2) {
                const int di = edi + 1 < 0 ? 0 : (edi + 1 > 4 ? 4 : edi + 1); // word_7448A[edi]
                tgt.ail_1f = kAilDuration[di];
                battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                                      battle_ready_queue_.end(), i),
                                          battle_ready_queue_.end());
                tgt.battle_gauge = 0;
            }
            if (battle_trace_)
                fprintf(stderr, "COMBAT: sweep pass=%d unit=%d st=%d dur=%u (sub_2A5BE)\n",
                        pass, tgt.id, status, (unsigned)tgt.ail_1f);
        }
    }
}

// sub_28728: for every F0648 member 285E4 -> 45BFB (digits) -> HP -= dmg -> 45ED2 (knockback
// tail). No animation and no death handling happen here; the handler runs 12124/287AF and
// then 1ED45/1ED90. defer=true reproduces that split, non-defer keeps the scripted-event path
// where the port used play_hp_change as the whole presentation.
void CombatII::battle_apply_spell_hit(int caster_index, int base, int p1, int p2,
                                      bool defer, bool defer_hp) {
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return;
    const auto& caster = units_[(size_t)caster_index];
    for (size_t slot = 0; slot < battle_target_list_.size(); ++slot) {
        const int ti = battle_target_list_[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& tgt = units_[(size_t)ti];
        if (!tgt.active || tgt.hp <= 0) continue;
        const int dmg = battle_spell_damage(caster, tgt, base, p1, p2);
        const int new_raw = battle_hp_raw(tgt) - dmg;
        const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
        const int delta = new_hp - tgt.hp;
        const int deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
        // 28ED6/29514/2A1C6 call 28728 after their NSP driver, so defer the HP update too;
        // finish_pending applies it before 12124/287AF. Other deferred handlers already call
        // 28728 after their driver and apply the HP here.
        if (defer && defer_hp) battle_spell_hp_pending_.push_back({ti, new_hp, deficit});
        else {
            tgt.hp_deficit = deficit;
            if (defer) tgt.hp = new_hp;         // play_hp_change does this on the non-defer path
        }
        if (battle_trace_)
            fprintf(stderr, "COMBAT: spell unit=%d target=%d base=%d dmg_x100=%d hp -> %d%s\n",
                    caster.id, tgt.id, base, dmg, new_hp, defer ? " (deferred 45BFB/45ED2)" : "");
        if (defer) {
            // 28728 calls 45BFB for every F0648 target; raw <= 0 leaves the buffer empty
            // and 45CCB draws its "miss" branch. The HP update above is unchanged.
            battle_queue_spell_hit(ti, dmg);
            if (!battle_spell_hits_.empty()) battle_spell_hits_.back().tidx = (int)slot;
        } else if (delta != 0) {
            VmEvent hp; hp.type = VmEventType::Hp; hp.hp_unit = ti;
            hp.hp_delta = delta;
            hp.hp_dir = caster.facing;
            hp.hp_killer = caster_index;
            play_hp_change(hp);
        }
        if (should_exit_) return;
    }
    if (defer) return;
    for (int ti : battle_target_list_) {
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        if (units_[(size_t)ti].active && units_[(size_t)ti].hp > 0)
            run_unit_hp_trigger(ti, caster_index, 1); // the sub_1ED45 else branch
        if (should_exit_) return;
    }
}

// sub_462A7(unit, amount_raw): HP healing. Clamp to max HP, halve on map kind 3 / weather 3,
// then require at least 100 (`cmp ecx,64h; jl loc_46356`) and add it in 100-raw steps. Each
// step draws the world, speaker frame and HP bar, presents, adds the chunk and waits one
// timer tick; the final frame gets a fresh 30-tick hold (loc_46342/46356).
void CombatII::battle_heal_462a7(int unit_index, int amount_raw) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
    const int cur = battle_hp_raw(u), maxv = battle_max_hp_raw(u);
    int c = amount_raw;
    if (cur + amount_raw > maxv) c = maxv - cur;       // clamp before loc_462BE
    if (sce_map_kind_ == 3 || weather_ == 3) c /= 2;   // sar/sub/sar 1 (truncates toward 0)
    if (c < 100) return;                               // jl loc_46356
    game_timer_set(3);                                 // mov eax,3; call sub_1033B
    int applied = 0;
    int remaining = c;
    while (remaining > 0 && !should_exit_ && !skip_cutscene_) {
        // sub_454B3 -> sub_4A106 -> sub_5E9E8: draw the pre-chunk HP, present, then add.
        render_battle_frame();
        draw_speaker_frame(unit_index);
        video_.present();
        const int chunk = std::min(100, remaining);
        applied += chunk;
        remaining -= chunk;
        const int new_raw = cur + applied;
        const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
        u.hp_deficit = new_hp * 100 - new_raw;
        u.hp = new_hp;
        wait_game_tick();                              // sub_499E4
    }
    if (should_exit_) return;
    // Esc during the loop skips the presentation; apply the chunks that were not drawn yet
    // so the heal is not lost (the original cannot be interrupted).
    if (remaining > 0) {
        applied += remaining;
        remaining = 0;
        const int new_raw = cur + applied;
        const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
        u.hp_deficit = new_hp * 100 - new_raw;
        u.hp = new_hp;
    }
    // loc_46342: sub_45559 (454B3 + 5E9E8) redraws the map only, then a 30-tick hold.
    if (!skip_cutscene_) {
        present_cutscene_frame();                      // sub_45559
        game_timer_set(0x1E);
        wait_game_tick();
    }
    if (battle_trace_)
        fprintf(stderr, "COMBAT: heal unit=%d +%d_raw hp=%d (sub_462A7)\n", u.id, c, u.hp);
}

// sub_2ACCB(caster, edx = base, bx = p1): handles the F0648 list. [0Dh]==2 takes damage
// (285E4*2), queues 45BFB/45ED2 without 287AF, and sets killflag=1; everything else is
// healed by the 184A4(0x37) bonus percentage, clamped to max HP, through 462A7 when inside
// the 12x12 viewport and added directly when outside. When killflag==1, runs 287AF + 1ED45
// over the entire list (ASM 36987-37118).
void CombatII::battle_spell_heal_2accb(int caster_index, int base, int p1) {
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return;
    battle_spell_hits_.clear();
    game_timer_set(0x1E);                                // mov eax,1Eh; call sub_1033B
    bool killflag = false;
    for (size_t slot = 0; slot < battle_target_list_.size(); ++slot) {
        const int ti = battle_target_list_[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& t = units_[(size_t)ti];
        const auto& caster = units_[(size_t)caster_index];
        if (t.unit_kind_0d == 2) {
            const int dmg = battle_spell_damage(caster, t, base, p1, -1) * 2;
            const int new_raw = battle_hp_raw(t) - dmg;
            const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
            t.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
            t.hp = new_hp;                               // subtract [+48h] once
            battle_queue_spell_hit(ti, dmg);             // sub_45BFB + sub_45ED2 at 287AF time
            if (!battle_spell_hits_.empty())
                battle_spell_hits_.back().tidx = (int)slot;
            killflag = true;
            if (battle_trace_)
                fprintf(stderr, "COMBAT: 2ACCB undead unit=%d target=%d dmg_x100=%d hp -> %d\n",
                        caster.id, t.id, dmg, t.hp);
            continue;
        }
        if (t.code_b > 4) continue;                      // cmp byte [esi+5Ch],4; ja
        int bonus = (int)(int8_t)battle_lookup_184a4(caster.combat_type_5b, 0x37) +
                    (int)(int8_t)battle_lookup_184a4(caster.combat_type_5a, 0x37) +
                    (int)(int8_t)battle_lookup_184a4(caster.combat_type_5d, 0x37);
        bonus = (int)(int16_t)bonus;
        int amount = bonus * base / 100 + base;
        const int cur = battle_hp_raw(t), maxv = battle_max_hp_raw(t);
        if (cur + amount > maxv) amount = maxv - cur;
        const bool inside = t.x >= cam_tile_x_ && t.x <= cam_tile_x_ + 11 &&
                            t.y >= cam_tile_y_ && t.y <= cam_tile_y_ + 11;
        if (inside) {
            battle_heal_462a7(ti, amount);
        } else {
            const int new_raw = cur + amount;
            const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
            t.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
            t.hp = new_hp;
        }
        if (should_exit_) {
            battle_spell_hits_.clear();
            return;
        }
    }
    if (killflag) {                                      // sub_287AF + sub_1ED45
        battle_spell_pace_287af();                       // 12124 over every F0648 member
        if (should_exit_) {
            battle_spell_hits_.clear();
            return;
        }
        battle_spell_1ed45_targets(caster_index);
    }
}

// sub_2A500(caster, base, p1, p2): loops army N=1..4 and uses sub_1201D (which xors the
// byte_E518D inversion) to test hostility to the caster's army, then walks that army's
// CC960 chain. Units not in the F0648 list that pass the sub_28596 gate ([15h]&80 == 0
// and [5Ch] < 7) take sub_285E4 damage subtracted from [48h]. The caster itself is not
// skipped (under a confusion inversion it can be hit with its own army), and there is no
// hp > 0 test beyond active membership. No presentation or death handling here - the
// later sub_1ED90 settles deaths. Returns the damaged units.
std::vector<int> CombatII::battle_spell_2a500_extras(int caster_index, int base, int p1, int p2) {
    std::vector<int> extra;
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return extra;
    const int caster_army = battle_effective_army(units_[(size_t)caster_index]);
    for (int army = 1; army <= 4; ++army) {
        if (!battle_armies_hostile(caster_army, army, battle_hostility_inverted_)) continue; // sub_1201D
        std::vector<int> chain;
        for (size_t i = 0; i < units_.size(); ++i) {
            const auto& o = units_[i];
            if (!o.active) continue;
            if (battle_effective_army(o) != army) continue;
            chain.push_back((int)i);
        }
        std::sort(chain.begin(), chain.end(), [&](int a, int b) {
            const uint32_t sa = units_[(size_t)a].list_seq, sb = units_[(size_t)b].list_seq;
            return sa != sb ? sa < sb : a < b;
        });
        for (int i : chain) {
            auto& o = units_[(size_t)i];
            if (!o.active) continue;
            if ((o.combat_flags_15 & 0x80) || o.code_b >= 7) continue;                 // sub_28596 gate
            if (std::find(battle_target_list_.begin(), battle_target_list_.end(), i) !=
                battle_target_list_.end()) continue; // list members are handled by 28728
            const int dmg = battle_spell_damage(units_[(size_t)caster_index], o, base, p1, p2);
            const int new_raw = battle_hp_raw(o) - dmg;
            const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
            o.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
            o.hp = new_hp;
            extra.push_back(i);
        }
    }
    return extra;
}

// sub_1ED45: walks the prepared F0648 list; HP <= 0 runs sub_1DB1D (death) and removes the
// unit from the list, a survivor gets sub_53797(victim, caster, 1). Called after 287AF.
void CombatII::battle_spell_1ed45_targets(int caster_index) {
    for (size_t slot = 0; slot < battle_target_list_.size(); ++slot) {
        const int ti = battle_target_list_[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        if (!units_[(size_t)ti].active) continue;
        if (units_[(size_t)ti].hp <= 0) {
            play_unit_death(ti, caster_index);                          // sub_1DB1D
            // The death's morale/region/wiped triggers can shrink or rebuild F0648.
            if (slot < battle_target_list_.size()) battle_target_list_[slot] = -1; // dword_F0648[slot] = 0
            if (slot == 0) battle_f0648_slot0_ = -1;
        } else {
            run_unit_hp_trigger(ti, caster_index, 1);                   // sub_53797
        }
        if (should_exit_) return;
    }
}

void CombatII::battle_spell_defer_settle(int caster_index) {
    battle_spell_pending_caster_ = caster_index;
    battle_spell_pending_settle_ = true;
}

void CombatII::battle_spell_defer_status(int status, int chance, int edi) {
    battle_spell_pending_status_ = status;
    battle_spell_pending_chance_ = chance;
    battle_spell_pending_edi_ = edi;
}

void CombatII::battle_spell_clear_pending() {
    battle_spell_pending_caster_ = -1;
    battle_spell_pending_status_ = -1;
    battle_spell_pending_settle_ = false;
    battle_spell_hp_pending_.clear();
    battle_spell_hits_.clear();
}

// 28ED6/29514/2A1C6 run 28728 in the handler, then their NSP driver + 12124 + 287AF +
// 29437 + 1ED45 in battle_magic_fx. This applies the queued post-287AF work in that order.
void CombatII::battle_spell_finish_pending() {
    const int caster = battle_spell_pending_caster_;
    const bool has_caster = caster >= 0 && (size_t)caster < units_.size();
    const bool has_settle = has_caster && battle_spell_pending_settle_;
    const bool has_status = has_caster && battle_spell_pending_status_ >= 0;
    if (should_exit_) {
        battle_spell_clear_pending();
        return;
    }
    // 28728's HP update, queued until after the driver.
    for (const auto& h : battle_spell_hp_pending_) {
        if (h.target < 0 || (size_t)h.target >= units_.size() || !units_[(size_t)h.target].active)
            continue;
        units_[(size_t)h.target].hp = h.hp;
        units_[(size_t)h.target].hp_deficit = h.deficit;
    }
    battle_spell_hp_pending_.clear();
    if (has_caster) reset_unit_pose(units_[(size_t)caster]);  // sub_12124 before 287AF
    battle_spell_pace_287af();                               // sub_287AF
    if (!should_exit_ && has_status)
        battle_spell_status_29437(caster, battle_spell_pending_status_,
                                  battle_spell_pending_chance_,
                                  battle_spell_pending_edi_); // sub_29437 after 287AF
    if (!should_exit_ && has_settle)
        battle_spell_1ed45_targets(caster); // sub_1ED45 after 287AF
    battle_spell_pending_caster_ = -1;
    battle_spell_pending_status_ = -1;
    battle_spell_pending_settle_ = false;
}

// sub_1ED90: walk the four army chains (the caster's own side is skipped exactly like
// sub_2A6C0: army 1/2 -> armies 1/2, army 3 -> army 3, army 4 -> army 4) and settle each
// unit: HP <= 0 -> sub_1DB1D (death), otherwise sub_53797 (hit trigger, mode 1).
// caster_index < 0 reproduces the ASM's eax == 0 call (2C8A4/19AEF): army 0 (no side is
// skipped), killer null (-1), and all four lists are walked.
void CombatII::battle_spell_1ed90_settle(int caster_index) {
    const bool has_caster = caster_index >= 0 && (size_t)caster_index < units_.size();
    if (caster_index >= 0 && !has_caster) return;
    const int caster_army = has_caster ? battle_effective_army(units_[(size_t)caster_index]) : 0;
    const int killer = has_caster ? caster_index : -1;
    for (int army = 1; army <= 4; ++army) {
        if ((caster_army == 1 || caster_army == 2) && army < 3) continue;
        if (caster_army == 3 && army == 3) continue;
        if (caster_army == 4 && army == 4) continue;
        std::vector<int> bucket;
        for (int ei = 0; ei < (int)units_.size(); ++ei) {
            const auto& U = units_[(size_t)ei];
            if (U.active && battle_effective_army(U) == army) bucket.push_back(ei);
        }
        // The original walks each CC968 chain; list_seq is the port's saved chain order
        // (the same ordering battle_atb_step uses).
        std::stable_sort(bucket.begin(), bucket.end(), [&](int a, int b) {
            return units_[(size_t)a].list_seq < units_[(size_t)b].list_seq;
        });
        for (int ei : bucket) {
            auto& U = units_[(size_t)ei];
            if (U.hp <= 0) play_unit_death(ei, killer);
            else run_unit_hp_trigger(ei, killer, 1);
            if (should_exit_) return;
        }
    }
}

// sub_2A75A (rows 0..2 d6 / row 3 d4,d6 / 3BDC7,3C12D): 12x12 area effect.
//   eax = unit, edx = k (level 0..2), ebx = kind (0 Meteor / 1 Star Tearer / 2 Mega Thunder /
//   3 Heal Wind / 4 Sun Light).
//   dword_283FE (ASM 33364) holds exactly three dwords {2000,4000,7000}; every damage and
//   heal below indexes it by k, not by kind.
//   kind 0..2: centre = sub_2A6C0 (highest [43h] in the armies not skipped for the caster's
//     side) or the caster -> 12x12 hostile list -> 28728(table[k], 70, kind) -> 29437/2A5BE
//     (status 1<<kind, 30, edi = k) -> 2A500 (off-list) -> 1ED90. No allied heal.
//   kind 3: allies (armies 1 and 2 when the caster's army < 3, otherwise its own side) with
//     [0Dh] != 2 -> 2ACCB(table[k], 50).
//   kind 4: 12x12 hostile list -> 5A267/5A566 -> 12124 -> 28728(9000, 70, -1) -> 287AF ->
//     2A500 -> 1ED90; with k >= 1 an allied heal of table[k-1].
//   Entry (ASM 36541-36566): paints 1 over the 12x12 block at the camera tile via 13D02
//   with no 13F8A clear, before the manual confirm and sub_28889 announce. Kinds 0..2 end
//   with sub_45559 (present one frame); kinds 3/4 return without it.
void CombatII::battle_item_2a75a(int unit_index, int kind, int sub) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    battle_paint_2a75a_block();                                            // ASM 36541-36566
    static constexpr int kSpellBase[3] = {2000, 4000, 7000};               // dword_283FE
    const int k = (sub < 0) ? 0 : (sub > 2 ? 2 : sub);
    const int caster_army = battle_effective_army(units_[(size_t)unit_index]);
    battle_spell_announce(unit_index, battle_spell_name_);                 // sub_28889
    if (should_exit_ || (size_t)unit_index >= units_.size()) return;
    auto heal_own_side = [&](int base, int p1) {
        battle_target_list_.clear();                       // loc_2AC03: dword_F0B9C+2 = 0
        // loc_2AC19/loc_2AC41 walk the CC968/CC960 army chains in chain order, not units_
        // index order. list_seq is the port's saved chain order.
        auto add_army = [&](int army) {
            std::vector<int> bucket;
            for (size_t i = 0; i < units_.size(); ++i) {
                const auto& o = units_[i];
                if (!o.active || o.hp <= 0 || o.unit_kind_0d == 2) continue; // live army-list members only
                if (battle_effective_army(o) != army) continue;
                bucket.push_back((int)i);
            }
            std::sort(bucket.begin(), bucket.end(), [&](int a, int b) {
                const uint32_t sa = units_[(size_t)a].list_seq, sb = units_[(size_t)b].list_seq;
                return sa != sb ? sa < sb : a < b;
            });
            for (int i : bucket) battle_spell_add_target(i);   // sub_28596
        };
        if (caster_army < 3) { add_army(1); add_army(2); }
        else                 { add_army(caster_army); }
        // 2A75A loc_2AC03..2AC64: 2ACCB(base, 0x32) without 197AD, then 12124(caster).
        battle_spell_heal_2accb(unit_index, base, p1);
        if (!should_exit_ && (size_t)unit_index < units_.size())
            reset_unit_pose(units_[(size_t)unit_index]);   // loc_2AC64
    };
    if (kind == 3) {
        // loc_2AB7A: 25DFE presentation -> 12124 -> 2ACCB(dword_283FE[k], 0x32).
        battle_item_2a75a_fx(unit_index, 3, k,
                             (int)(int8_t)units_[(size_t)unit_index].x,
                             (int)(int8_t)units_[(size_t)unit_index].y);
        if (should_exit_) return;
        reset_unit_pose(units_[(size_t)unit_index]);                        // sub_12124
        heal_own_side(kSpellBase[k], 0x32);                                 // 2ACCB(dword_283FE[k], 50)
        return;
    }
    if (kind == 4) {
        const auto& u0 = units_[(size_t)unit_index];
        int x0 = (int)(int8_t)u0.x - 6, y0 = (int)(int8_t)u0.y - 6;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x0 > (int)map_w_ - 12) x0 = (int)map_w_ - 12;
        if (y0 > (int)map_h_ - 12) y0 = (int)map_h_ - 12;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        battle_target_list_.clear();                       // loc_2A89F: dword_F0B9C+2 = 0
        for (int y = y0; y < y0 + 12; ++y) {
            for (int x = x0; x < x0 + 12; ++x) {
                if (x >= (int)map_w_ || y >= (int)map_h_) continue;
                const int oi = battle_unit_index_at(x, y);
                if (oi < 0 || (size_t)oi >= units_.size()) continue;
                const auto& o = units_[(size_t)oi];
                if (!battle_armies_hostile(caster_army, battle_effective_army(o), battle_hostility_inverted_))
                    continue;
                battle_spell_add_target(oi);                   // sub_28596
            }
        }
        // loc_2AB8E: 5A267/5A566 -> 12124 -> 28728 -> 287AF -> 2A500 -> 1ED90.
        battle_item_2a75a_fx(unit_index, 4, k, x0 + 6, y0 + 6);
        if (should_exit_) return;
        reset_unit_pose(units_[(size_t)unit_index]);                       // sub_12124
        battle_apply_spell_hit(unit_index, 9000, 70, -1, true); // sub_28728 (deferred)
        if (should_exit_) return;
        battle_spell_pace_287af();                                         // sub_287AF
        if (should_exit_) return;
        battle_spell_2a500_extras(unit_index, 9000, 70, -1);               // sub_2A500
        battle_spell_1ed90_settle(unit_index);                              // sub_1ED90
        if (should_exit_) return;
        if (k >= 1) heal_own_side(kSpellBase[k - 1], 0x32);                // 2ACCB(dword_283FE[k-1])
        return;
    }
    // sub_2A6C0(&x, &y, caster army): walks the four CC968 army chains and keeps the unit
    // with the largest [43h]. The caster's own side is skipped (army 1/2 -> lists 0/1, army
    // 3 -> list 2, army 4 -> list 3). `movsx edi,bl` / `movzx esi,[+43h]` makes the running
    // best signed; that only affects the comparison, not the final 0FFh sentinel check.
    int cx = (int)(int8_t)units_[(size_t)unit_index].x;
    int cy = (int)(int8_t)units_[(size_t)unit_index].y;
    {
        int8_t best = -1;
        for (int army = 1; army <= 4; ++army) {
            if ((caster_army == 1 || caster_army == 2) && army < 3) continue;
            if (caster_army == 3 && army == 3) continue;
            if (caster_army == 4 && army == 4) continue;
            std::vector<int> bucket;
            for (int oi = 0; oi < (int)units_.size(); ++oi) {
                const auto& o = units_[(size_t)oi];
                if (!o.active || o.hp <= 0) continue;
                if (battle_effective_army(o) != army) continue;
                bucket.push_back(oi);
            }
            // The original walks each CC968 chain; list_seq is the port's saved chain order.
            std::sort(bucket.begin(), bucket.end(), [&](int a, int b) {
                const uint32_t sa = units_[(size_t)a].list_seq, sb = units_[(size_t)b].list_seq;
                return sa != sb ? sa < sb : a < b;
            });
            for (int oi : bucket) {
                const auto& o = units_[(size_t)oi];
                const int v = (int)o.combat_value_43;                  // movzx esi,[+43h]
                if ((int)best >= v) continue;                          // jge (signed best)
                best = (int8_t)v;                                      // mov bl,[+43h]
                cx = (int)(int8_t)o.x; cy = (int)(int8_t)o.y;
            }
        }
        // sub_2A6C0 returns 0 only when the final bl is 0FFh (`cmp eax,-1; setnz`), so a
        // value in 80h..0FEh still counts as found. loc_2A811 then overwrites the centre
        // with the caster's own tile only for bl == -1.
        if (best == -1) {
            cx = (int)(int8_t)units_[(size_t)unit_index].x;
            cy = (int)(int8_t)units_[(size_t)unit_index].y;
        }
    }
    int x0 = cx - 6, y0 = cy - 6;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 > (int)map_w_ - 12) x0 = (int)map_w_ - 12;
    if (y0 > (int)map_h_ - 12) y0 = (int)map_h_ - 12;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    const int fx_cx = x0 + 6, fx_cy = y0 + 6;                              // loc_2A89F add 6
    battle_2a75a_fx_x_ = fx_cx; battle_2a75a_fx_y_ = fx_cy;
    battle_target_list_.clear();                                           // loc_2A89F: dword_F0B9C+2 = 0
    for (int y = y0; y < y0 + 12; ++y) {
        for (int x = x0; x < x0 + 12; ++x) {
            if (x < 0 || y < 0 || x >= (int)map_w_ || y >= (int)map_h_) continue;
            const int oi = battle_unit_index_at(x, y);
            if (oi < 0 || (size_t)oi >= units_.size()) continue;
            const auto& o = units_[(size_t)oi];
            if (!battle_armies_hostile(caster_army, battle_effective_army(o), battle_hostility_inverted_))
                continue;
            battle_spell_add_target(oi);                                   // sub_28596
        }
    }
    const int base = kSpellBase[k];                                        // dword_283FE[k]
    // loc_2A938/2A9C1/2AAC8: 4F460 + the NSP driver -> 28728 -> 12124 -> 287AF.
    battle_item_2a75a_fx(unit_index, kind, k, fx_cx, fx_cy);
    if (should_exit_) return;
    battle_apply_spell_hit(unit_index, base, 70, kind, true);              // sub_28728 (deferred)
    if (should_exit_) return;
    reset_unit_pose(units_[(size_t)unit_index]);                           // sub_12124
    battle_spell_pace_287af();                                             // sub_287AF
    if (should_exit_) return;
    // 29437 + 2A5BE: status 1<<kind, chance 30, duration index = k.
    battle_spell_status_29437(unit_index, 1 << kind, 30, k);
    battle_thunder_sweep_2a5be(unit_index, 1 << kind, 30, k);
    if (should_exit_) return;
    // 2A500: the same damage to every off-list hostile unit, then 1ED90 settles.
    battle_spell_2a500_extras(unit_index, base, 70, kind);                  // sub_2A500
    battle_spell_1ed90_settle(unit_index);                                  // sub_1ED90
    if (!should_exit_) present_cutscene_frame();                            // loc_2ACB9: sub_45559 (kinds 0..2)
}
// sub_3BDC7 (dx 8): heal / Sun Light / MP +20. Pose 8, delay 0x5A, then it fires when
// rand(10) < (5 for class 0x25, else 3). rand(10) >= 4 gives "MP +20!" (MP += 20, clamped to
// [52h]); otherwise rand(10) < 5 picks Sun Light (4) and the rest Heal Wind (3).
void CombatII::battle_item_3bdc7(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    units_[(size_t)unit_index].anim_frame = 8;           // mov byte [eax+64h],8
    present_cutscene_frame();                            // sub_45559
    game_timer_set(0x5A);                                // sub_1033B(0x5A) + sub_499E4
    wait_game_tick();
    const int thr = (units_[(size_t)unit_index].combat_class == 0x25) ? 5 : 3;
    if (thr > combat_rand(10)) {
        if (combat_rand(10) < 4) {
            const bool auto_saved = battle_spell_auto_;
            battle_spell_auto_ = true;                   // sub_28422(1)
            const int kind = (combat_rand(10) < 5) ? 4 : 3;
            // loc_3BE70/3BE98: the 4F460 loads for the chosen kind run before sub_28883
            // (only dword_F13AC is filled) and sub_2A75A (whose sub_28889 announces).
            if (kind == 4) {
                battle_ssp_play("sun1.ssp", 0x32);       // 4F460(32h)
                battle_ssp_play("sun2.ssp", 0x33);       // 4F460(33h)
                battle_ssp_play("sun.ssp", 0x34);        // 4F460(34h)
            } else {
                battle_ssp_play("heal.ssp", 0x32);       // 4F460(32h)
                battle_ssp_play("cure.ssp", 0x33);       // 4F460(33h)
            }
            battle_spell_name_ = (kind == 4) ? "Sun Light!" : "Heal Wind!";   // sub_28883
            battle_item_2a75a(unit_index, kind, 0);                           // sub_2A75A(edx=0, ebx=kind)
            // 2A75A runs the NSP driver and 287AF pace (kinds 3/4 load SSPs in the caller).
            battle_spell_auto_ = auto_saved;             // sub_28422(0)
            if (should_exit_ || (size_t)unit_index >= units_.size()) return;
        } else {
            battle_unit_label(unit_index, "MP +20!");    // loc_3BEAF: sub_48612(unit, "MP +20!", 0x11)
            if (should_exit_ || (size_t)unit_index >= units_.size()) return;
            // loc_3BEAF: cure.ssp + sub_25C88 (cure.nsp particles, 50 frames).
            battle_ssp_play("cure.ssp", 0x32);               // 4F460("cure.ssp", 32h)
            auto& u = units_[(size_t)unit_index];
            battle_fx_25c88(unit_index, (int)(int8_t)u.x, (int)(int8_t)u.y, 0);
            int mp = (int)u.combat_mp_50 + 0x14;
            if ((int)u.combat_mp_max_52 < mp) mp = (int)u.combat_mp_max_52;
            u.combat_mp_50 = (uint16_t)mp;
            if (battle_trace_) fprintf(stderr, "COMBAT: item MP+20 unit=%d mp=%d\n", u.id, mp);
        }
    }
    reset_unit_pose(units_[(size_t)unit_index]);         // sub_12124
}

// ---- form change (sub_17D82 / sub_18262 / sub_17E6D) ----
// sub_17D82(unit, dx): looks up the form table unk_72E9A[[5Ch]*16]. 3 -> min([40h], w0)+w3,
// 4 -> min([42h], w1)+dword_71B6C[class]+w4, anything else -> w2.
int CombatII::battle_form_17d82(const CombatUnitPlacement& u, int sel) const {
    const int f = u.code_b;
    if (f >= 0x30) return 0;
    const uint16_t* r = kFormStat72E9A[f];
    const int cls = u.combat_class;
    const int w71b6c = cls < 0xC0 ? (int)(kClass71B68[cls][4] | (kClass71B68[cls][5] << 8)) : 0;
    if (sel == 3) {
        int dx = u.combat_str_40;
        const int bx = (int16_t)r[0];
        if (dx > bx) dx = bx;
        return (int16_t)(dx + (int16_t)r[3]);
    }
    if (sel == 4) {
        int dx = (int)(u.combat_value_42 & 0xFF);
        const int bx = (int16_t)r[1];
        if (dx > bx) dx = bx;
        return (int16_t)(dx + w71b6c + (int16_t)r[4]);
    }
    return (int16_t)r[2];
}

// sub_18262(unit, slot 0/1/2 = [5Ah]/[5Bh]/[5Dh]): removes the equipment and subtracts the
// ITEM.DAT bonuses again.
void CombatII::battle_form_18262(CombatUnitPlacement& u, int slot) const {
    int item = 0;
    if (slot == 0) { item = u.combat_type_5a; u.combat_type_5a = 0; }
    else if (slot == 1) { item = u.combat_type_5b; u.combat_type_5b = 0; }
    else if (slot == 2) { item = u.combat_type_5d; u.combat_type_5d = 0; }
    // Dec esi: item 0 would read (0-1)*66 from before the table, but callers only pass a
    // non-zero item.
    if (item <= 0) return;
    auto col = [&](int c) { return battle_lookup_184a4(item, c); };
    u.combat_str_40 = (uint8_t)(u.combat_str_40 - col(0));
    u.combat_mag41 = (uint8_t)(u.combat_mag41 - col(1));
    const uint8_t v42 = (uint8_t)((u.combat_value_42 & 0xFF) - col(2));
    u.combat_value_43 = (uint8_t)(u.combat_value_43 - col(3));
    u.combat_value_42 = (int16_t)(v42 | (u.combat_value_43 << 8));
    u.combat_value_44 = (int16_t)(u.combat_value_44 - (int8_t)col(4));
    if (slot != 0) u.combat_value_46 = (int16_t)(u.combat_value_46 - (int8_t)col(5));
    u.combat_def59 = (uint8_t)(u.combat_def59 - col(7));
    const int cls = u.combat_class;
    const int w71b6c = cls < 0xC0 ? (int)(kClass71B68[cls][4] | (kClass71B68[cls][5] << 8)) : 0;
    int v54 = (int)v42 + w71b6c;
    if ((int16_t)v54 < 0x3C) v54 = 0x3C;
    u.combat_value_54 = (int16_t)v54;
}

// sub_17E6D(unit, form): sets the form code [5Ch] = form, sprite 0x12B+form and class
// form+0x5F, then recomputes the stats from the tables.
void CombatII::battle_form_17e6d(CombatUnitPlacement& u, int form) const {
    form &= 0xFF;
    u.code_b = (uint8_t)form;
    u.sprite_type = (int)(uint16_t)(form + 0x12B);
    u.combat_class = (uint8_t)(form + 0x5F);
    if (u.combat_type_5a != 0) battle_form_18262(u, 0);
    if (u.combat_type_5b != 0) battle_form_18262(u, 1);
    if (u.combat_type_5d != 0) battle_form_18262(u, 2);
    const int cl = (int)(uint8_t)(form + 0x5F);
    u.inv_5e = 0;
    u.inv_5f = 0;
    const int cls = u.combat_class;
    const int w71b68 = cls < 0xC0 ? (int)(kClass71B68[cls][0] | (kClass71B68[cls][1] << 8)) : 0;
    const int b71b6a = cls < 0xC0 ? (int)kClass71B68[cls][2] : 0;
    const int w71b6c = cls < 0xC0 ? (int)(kClass71B68[cls][4] | (kClass71B68[cls][5] << 8)) : 0;
    auto w73108 = [&](int byte_off) -> int { // word at 73108 + byte_off (0 outside the table)
        const int idx = byte_off / 2;
        if (byte_off < 0 || idx < 0 || idx >= (int)(sizeof(kForm73108) / sizeof(kForm73108[0]))) return 0;
        return (int)(int16_t)kForm73108[idx];
    };
    auto set_max_raw = [&](int raw) {
        u.max_hp = raw <= 0 ? 0 : (raw + 99) / 100;
        u.max_hp_deficit = u.max_hp * 100 - raw;
    };
    const int esi = w73108(6 * (cl - 0x86) + 2) >> 1;   // dword_73108[..] sar 11h
    if (cl < 0x86) {
        u.combat_value_44 = (int16_t)battle_form_17d82(u, 3);
        u.combat_value_46 = (int16_t)w71b68;
        u.combat_def59 = (uint8_t)b71b6a;
        int v54 = (int16_t)battle_form_17d82(u, 4);
        if (v54 < 0x3C) v54 = 0x3C;
        u.combat_value_54 = (int16_t)v54;
        const int x = battle_form_17d82(u, 2);
        u.combat_mp_max_52 = 0;
        set_max_raw(x * 100);                           // ((x*3)*8+x)*4
        u.combat_mp_50 = u.combat_mp_max_52;
    } else {
        const int ch = cl - 0x86;
        if (cl < 0x92) {
            const int raw = w73108(6 * ch + 4) * (int)u.combat_value_43;
            set_max_raw(raw);
            const int e = raw / 100;
            u.combat_value_44 = (int16_t)(esi * e / 1000 + esi);
            u.combat_value_46 = (int16_t)w71b68;
            u.combat_def59 = (uint8_t)b71b6a;
            u.combat_value_54 = (int16_t)w73108(6 * ch + 6);
        } else {
            int edx, edi;
            if (cl < 0x99) { edx = (int)u.combat_value_43 * esi; edi = 100; }
            else { edx = (int)(u.combat_value_42 & 0xFF) * esi; edi = 200; }
            u.combat_value_44 = (int16_t)(edx / edi + esi);
            u.combat_value_46 = (int16_t)w71b68;
            u.combat_def59 = (uint8_t)b71b6a;
            u.combat_value_54 = (int16_t)w73108(6 * ch + 6);
            set_max_raw(w73108(6 * ch + 4) * 100);
        }
    }
    (void)w71b6c;
    if (u.code_b == 5 || u.code_b == 6 || u.code_b == 0x20) {   // cmp cl,5/6/20h -> [14h] |= 1
        u.combat_flags_14 = (uint8_t)(u.combat_flags_14 | 1);
        u.flying = true;
    }
}

// sub_3C548(unit, form): when the tile to the east is free, stashes the current record in
// [77h] and summons through a form change (large sprite). 1 = success, 0 = failure.
int CombatII::battle_item_3c548(int unit_index, int form) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    std::vector<int> grid;
    battle_ai_169d7_reset(unit_index, grid);                              // sub_169D7
    const int nx = (int)(int8_t)units_[(size_t)unit_index].x + 1;          // sub_49ABC dir 3 (x+1)
    const int ny = (int)(int8_t)units_[(size_t)unit_index].y;
    const bool padded = nx >= 2 && nx < (int)map_w_ - 2 && ny >= 4 && ny < (int)map_h_ - 4;
    if (padded && battle_unit_index_at(nx, ny) >= 0) return 0;             // sub_11DB2 != 0
    if (battle_ai_wc5_diff_read(grid, nx, ny) != -1) return 0;             // sub_13CBD != -1
    auto& u = units_[(size_t)unit_index];
    // ASM 59300-59316: sub_11EE4 (occupancy) -> sub_119B6([+60h]) -> sub_112FD + copy 0x88.
    // The stash therefore keeps the released slot value, as the original's record copy does.
    battle_image_slot_release(u.slot_hint);
    auto stored = std::make_shared<CombatUnitPlacement>(u);                 // sub_112FD + copy 0x88
    stored->list_seq = 0;                                                   // [edx+7Bh]=0
    // The copy holds the image slot released just above, not a new sub_11B77 allocation.
    // sub_1808A would decrement that same slot again when the saved [5Ch] <= 6
    // (sub_119B6([[77h]+60h]) before the memcpy); every 3C548 form is 0Fh..33h and the script
    // passes ev.army+0Fh, so the `cmp [5Ch],6; ja` gate always skips it. The flag also stops the
    // port from handing back a slot it never took if a <= 6 form ever reached this path
    // (intentional difference from the original double decrement, review 5 (가)).
    stored->slot_owned = false;
    // The copy keeps u's [77h] (ASM repne movsd), so its [[77h]+11h] projection is u.linked_class.
    u.stored_77 = stored;                                                   // [ebp+77h]=node
    u.linked_class = (int)stored->combat_class;                             // sub_174CF: [[77h]+11h] = the pre-transform class
    u.facing = 0;                                                           // [63h]=0
    battle_form_17e6d(u, form);                                             // sub_17E6D
    u.combat_flags_1e = 0;
    u.hp = u.max_hp; u.hp_deficit = u.max_hp_deficit;                       // [48h]=[4Ch]
    u.combat_flags_15 = 0;
    // loc_3C61F: [1Fh+2k] = FFFF and [16h+2k] = the same word for k = 0..4, i.e. all nine
    // words [16h]/[18h]/[1Ah]/[1Ch]/[1Fh]/[21h]/[23h]/[25h]/[27h]. The loop writes 16h..25h
    // from the four 1Fh..25h stores and then 27h once more after edx == 4.
    u.buff_16 = u.buff_18 = u.buff_1a = u.buff_1c = 0xFFFF;
    u.ail_1f = u.ail_21 = u.ail_23 = u.ail_25 = u.ail_27 = 0xFFFF;           // [16h..27h] = FFFF
    // sub_1198D([+61h]) -> [+60h] after the form change (ASM 59344-59348). The port has no
    // image-slot refcount, but [60h] is part of the qsv 0x88 record and of the 21944 argument.
    u.slot_hint = battle_image_slot((int16_t)(uint16_t)u.sprite_type);
    // sub_11EE4 released this unit's tile earlier; sub_11E04 only re-occupies it after 21944,
    // so the transformed unit must not be drawn while the camera moves.
    u.fx_sprite_hidden = true;
    camera_center_on((int)(int8_t)u.x, (int)(int8_t)u.y);                   // sub_1124A
    battle_wc1_occupancy_preserve_or_close("recall transform");             // sub_11EE4/119B6/1198D/11E04 (large-sprite occupancy)
    // Presentation: 61147(1) -> 1124A -> 10971/10988(+0Ch) -> 1FEA4("recall.nsp") ->
    //   4F460("regen.ssp")/4F460("summon.ssp") -> 21944(x, y, [60h]) -> 11E04 ->
    //   61115 -> 1FFCD -> 12124 -> 45559. The shared 21944 driver is battle_fx_21944;
    //   61147/61115 are the tint-LUT setup/restore, covered by its tinted blits in the port.
    if (battle_nsp_load("recall.nsp")) {                                    // sub_1FEA4
        battle_ssp_play("regen.ssp", 0x32);                                 // sub_4F460(32h)
        battle_ssp_play("summon.ssp", 0x33);                                // sub_4F460(33h)
        // 21944 receives [60h] (image slot); the port driver derives the D66A8 entry from
        // sprite_type, so this argument is informational.
        battle_fx_21944(unit_index, (int)(int8_t)u.x, (int)(int8_t)u.y,
                        (int)u.slot_hint);                                  // sub_21944
        battle_nsp_release();                                               // sub_1FFCD
        if (should_exit_) {
            u.fx_sprite_hidden = false;
            return 1;
        }
    }
    u.fx_sprite_hidden = false;                                             // sub_11E04
    reset_unit_pose(u);                                                     // sub_12124
    present_cutscene_frame();                                               // sub_45559
    if (battle_trace_)
        fprintf(stderr, "COMBAT: recall unit=%d form=%d class=%u type=%d hp=%d (sub_3C548)\n",
                u.id, form, (unsigned)u.combat_class, u.sprite_type, u.hp);
    return 1;
}

// sub_1808A: restores from the [77h] stash. The current coordinates, AI fields and list link
// ([7Bh]) are copied into the stash, then 0x88 bytes are copied back, the stash [14h] bit 0
// is cleared and [5Ch] set to 0, and the stash is released (sub_1134A).
// preserve_facing = true overwrites [63h] before the call as 3C70C does; false keeps the
// facing stored with the stash, as 3B614 does. present covers only the sub_45559 of 3C70C.
void CombatII::battle_restore_stored_1808a(int unit_index, bool preserve_facing, bool present) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& cur = units_[(size_t)unit_index];
    if (!cur.stored_77) {
        if (battle_trace_) fprintf(stderr, "COMBAT: revert unit=%d has no stored record (SCE link record unmodeled)\n", cur.id);
        return;
    }
    const int8_t saved_facing = cur.facing;                                 // 3C70C var_4 = [63h]
    const bool was_active = cur.active;                                     // list membership is outside the 0x88 record
    const bool was_membership_modeled = cur.battle_list_membership_modeled;
    CombatUnitPlacement restored = *cur.stored_77;
    restored.x = cur.x; restored.y = cur.y;                                 // [esi]=[ecx], [esi+1]=[ecx+1]
    restored.ai_home_x = cur.ai_home_x; restored.ai_home_y = cur.ai_home_y; // [6Fh]/[70h]
    restored.ai_watch_sel = cur.ai_watch_sel; restored.ai_watch_id = cur.ai_watch_id; // [71h]/[72h]
    restored.ai_target_unit = cur.ai_target_unit;                           // [73h]
    restored.list_seq = cur.list_seq;                                       // [7Bh]
    restored.combat_flags_14 = (uint8_t)(restored.combat_flags_14 & 0xFE);
    restored.flying = false;
    restored.code_b = 0;                                                    // [5Ch]=0
    restored.stored_77.reset();                                             // release the node (sub_1134A)
    restored.linked_class = -1;                                             // [77h]==0 -> [[77h]+11h] projection released too
    // sub_1808A: `cmp byte ptr [ecx+5Ch],6; ja loc_180A9`, then sub_119B6([[77h]+60h])
    // before the memcpy. The stash slot is a real sub_11B77 (sub_1198D) allocation for the
    // loader/deploy/mount/spawn stashes; the recall stash copies the slot 3C548 already
    // released and its forms are > 6, so the gate skips it exactly like the original. A <= 6
    // form on that recall stash would make the original decrement the released slot twice;
    // slot_owned keeps the port from replaying that (review 5 (가)).
    if ((uint8_t)cur.code_b <= 6 && cur.stored_77->slot_owned) {
        battle_image_slot_release(cur.stored_77->slot_hint);
        cur.stored_77->slot_owned = false;
    }
    if (preserve_facing) restored.facing = saved_facing;                    // [63h]=var_4
    cur = restored;
    cur.slot_owned = false;                                                 // the live record holds no stash reference
    cur.active = was_active;                                                // 1808A never changes CC968 membership
    cur.battle_list_membership_modeled = was_membership_modeled;
    cur.occupancy_hp_known = battle_hp_raw(cur) > 0;                        // restored HP is explicit
    battle_wc1_occupancy_preserve_or_close(present ? "recall revert" : "dismount revert");
    reset_unit_pose(cur);                                                   // sub_12124
    if (present) present_cutscene_frame();                                  // sub_45559
    if (battle_trace_)
        fprintf(stderr, "COMBAT: revert unit=%d class=%u type=%d hp=%d (sub_1808A)\n",
                cur.id, (unsigned)cur.combat_class, cur.sprite_type, cur.hp);
}

// sub_3C70C: wipes the current form (sub_46710), restores the stored record through sub_1808A
// keeping [63h], reloads the image slot and redraws.
void CombatII::battle_item_3c70c(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const int8_t saved_facing = units_[(size_t)unit_index].facing;   // [esp+4+var_4]
    battle_fx_46710(unit_index);                                     // sub_46710
    if (should_exit_ || (size_t)unit_index >= units_.size()) return;
    // ASM 59408-59413: sub_46710 -> sub_119B6([+60h]) -> sub_1808A -> sub_1198D([+61h]).
    battle_image_slot_release(units_[(size_t)unit_index].slot_hint);
    units_[(size_t)unit_index].active = true;                        // sub_11E04 (re-occupy)
    units_[(size_t)unit_index].death_dissolve = 0;
    battle_restore_stored_1808a(unit_index, true, true);             // sub_1808A + 12124 + 45559
    if ((size_t)unit_index >= units_.size()) return;
    // sub_1198D([+61h]) -> [+60h] after the restore (ASM 59414-59418).
    units_[(size_t)unit_index].slot_hint =
        battle_image_slot((int16_t)(uint16_t)units_[(size_t)unit_index].sprite_type);
    units_[(size_t)unit_index].facing = saved_facing;                // mov [ecx+63h],al
}

// ---- sub_3B7CE / sub_3B614 (4CB5E dx = 5, mount/dismount) ----
// Both run a cursor loop that takes the destination tile from sub_4A483. In the port the map
// click arrives as tx/ty, so a click that would keep 4A483 running is returned as 3
// (reselect). The ESC/right-click (-1) cancel of 4A483 is handled by the port's item-cancel
// path.

namespace {
// sub_13D53 + sub_13F08: clamps a rectangle into the map and fills the E8F46-equivalent grid
// with a word value. sub_13D53 shrinks the width and moves x to 2 when x < 2, shrinks to
// W-2-x when x+w > W-2, and applies the same rule to y (H-2). sub_13F08 writes the clamped
// rectangle without the (x-2,y-4) guard of 13D02.
void battle_wc5_fill_e8_rect(std::vector<int>& grid, int map_w, int map_h,
                             int x, int y, int w, int h, int value) {
    if (x < 2) { w += x - 2; x = 2; }
    else if (x + w > map_w - 2) w = map_w - 2 - x;
    if (y < 2) { h += y - 2; y = 2; }
    else if (y + h > map_h - 2) h = map_h - 2 - y;
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            const int gx = x + col, gy = y + row;
            if (gx < 0 || gy < 0 || gx >= map_w || gy >= map_h) continue;
            grid[(size_t)gy * (size_t)map_w + (size_t)gx] = value;
        }
    }
}
} // namespace

// sub_3B7CE / sub_3B614 prologue: sub_13F8A clears E8F46 to -1, then the candidate tiles are
// painted through sub_13F08 / sub_13D02. The 4A483 cursor shades this grid while it waits
// (44D67(1)) and the click gate reads it through sub_13CBD.
void CombatII::battle_item_mount_prepare(int unit_index, bool dismount) {
    battle_e8_grid_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (map_w_ == 0 || map_h_ == 0) return;
    const CombatUnitPlacement& cur = units_[(size_t)unit_index];
    const int ux = (int)(int8_t)cur.x;
    const int uy = (int)(int8_t)cur.y;
    battle_e8_grid_.assign((size_t)map_w_ * (size_t)map_h_, -1);         // sub_13F8A
    if (!dismount) {
        // sub_3B7CE: three tiles above (13F08 x,y-1,1,3) and the left/right neighbours.
        battle_wc5_fill_e8_rect(battle_e8_grid_, (int)map_w_, (int)map_h_,
                                ux, uy - 1, 1, 3, 1);                     // sub_13F08
        battle_ai_wc5_diff_write(battle_e8_grid_, ux - 1, uy, 1);         // sub_13D02
        battle_ai_wc5_diff_write(battle_e8_grid_, ux + 1, uy, 1);
        return;
    }
    // sub_3B614: footprint w x (h+2) starting at (x, y-h), plus the left/right columns.
    int fw = 1, fh = 1;
    battle_d66a8_footprint(cur.sprite_type, (int)cur.facing & 3, &fw, &fh); // unk_D66A8 pose 0
    battle_wc5_fill_e8_rect(battle_e8_grid_, (int)map_w_, (int)map_h_,
                            ux, uy - fh, fw, fh + 2, 1);                 // #1
    battle_wc5_fill_e8_rect(battle_e8_grid_, (int)map_w_, (int)map_h_,
                            ux - 1, uy - fh + 1, 1, fh, 1);              // #2
    battle_wc5_fill_e8_rect(battle_e8_grid_, (int)map_w_, (int)map_h_,
                            ux + fw, uy - fh + 1, 1, fh, 1);             // #3
}

// sub_3B7CE(unit): mounting when [5Ch]==0.
//   Clears E8F46 with sub_13F8A, then marks the three tiles above the caster (sub_13F08
//   x,y-1,1,3) and the left/right neighbours (sub_13D02 x+-1,y) with 1. The clicked tile
//   needs 13CBD >= 0 and 11DB2 occupancy, and that unit must have [61h] >= 0x12C,
//   [77h] == 0 and [5Ch] != 0 (a mount).
//   On success: release the caster's occupancy (11F74 ebx=0) -> release the target footprint
//   (11EE4) -> remove the target from the list (1137A) -> hand back the caster's old image
//   slot (119B6) -> copy the caster's name/[10h] into the (discarded) target record -> the
//   new record is a copy of the caster (stash, [7Bh]=0), the caster record becomes the target
//   copy, the caster's [77h] points at the new record, [0Eh]/[6Fh..73h]/[7Bh] keep the
//   caster's values -> sub_17E6D(caster, [5Ch]) for the large form -> sub_11B77 sets the
//   stash [60h] to the rider's image slot -> sub_11E04 occupies the caster footprint.
//   Returns the caster pointer (the caller spends 40 TP, swaps [ecx] and returns -2).
//   The port keys its NC2 cache by type and does not model image slots
//   (1198D/119B6/11B77).
int CombatII::battle_item_3b7ce(int unit_index, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    if (map_w_ == 0 || map_h_ == 0) return 0;
    if (tx < 0 || ty < 0) return 3;                       // no click -> keep the cursor
    const int caster_id = units_[(size_t)unit_index].id;
    battle_item_mount_prepare(unit_index, false);                     // sub_13F8A/13F08/13D02
    if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return 3;
    if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return 3; // sub_13CBD
    const int ti = battle_unit_index_at_footprint(tx, ty);             // sub_11DB2
    if (ti < 0 || ti == unit_index || (size_t)ti >= units_.size()) return 3;
    {
        const auto& target = units_[(size_t)ti];
        if ((int16_t)target.sprite_type < 0x12C || target.stored_77 || target.code_b == 0) {
            if (battle_trace_) fprintf(stderr, "COMBAT: mount unit=%d click (%d,%d) unit=%d rejected type=%d link=%d b=%d\n",
                                        caster_id, tx, ty, target.id, target.sprite_type,
                                        target.stored_77 ? 1 : 0, (int)target.code_b);
            return 3;
        }
    }
    // ASM 58217-58221: the caster hands back its old image slot before the record copy.
    // sub_11B77 later puts the rider slot into the stash record.
    battle_image_slot_release(units_[(size_t)unit_index].slot_hint);
    // Copy of the caster (rider). [7Bh] becomes 0 in the new stash record; the merged unit
    // keeps its own value.
    CombatUnitPlacement saved = units_[(size_t)unit_index];
    const uint32_t caster_seq = saved.list_seq;
    saved.list_seq = 0;                                  // [edx+7Bh]=0
    CombatUnitPlacement merged = units_[(size_t)ti];      // copy of the mount
    // sub_1137A + sub_11EE4: the target leaves the list and its occupancy is cleared. The port
    // expresses the list exit as inactive and derives occupancy from units_. The original
    // leaves the caster's name/[10h] in the discarded target record, so the same values are
    // written here.
    units_[(size_t)ti].active = false;
    units_[(size_t)ti].stored_77.reset();
    units_[(size_t)ti].linked_class = -1;
    units_[(size_t)ti].name = saved.name;
    units_[(size_t)ti].face = saved.face;
    merged.name = saved.name;
    merged.face = saved.face;
    merged.army = saved.army;
    merged.memory_army = saved.memory_army;
    merged.group = saved.group;
    merged.list_seq = caster_seq;
    merged.ai_home_x = saved.ai_home_x; merged.ai_home_y = saved.ai_home_y;
    merged.ai_watch_sel = saved.ai_watch_sel; merged.ai_watch_id = saved.ai_watch_id;
    merged.ai_target_unit = saved.ai_target_unit;
    merged.stored_77 = std::make_shared<CombatUnitPlacement>(saved); // sub_112FD + copy 0x88
    merged.linked_class = saved.combat_class;            // sub_174CF: [[77h]+11h] = the stash record's class
    units_[(size_t)unit_index] = merged;
    battle_form_17e6d(units_[(size_t)unit_index], units_[(size_t)unit_index].code_b); // sub_17E6D
    // sub_11B77: [stash+60h] = 1198D(rider type). The rider type is word_706D4[stash+61h]
    // for forms 0..4, word_70896[stash+61h] for 5/6, plus 1F4h; battle_rider_image_type
    // returns that mapped type and battle_image_slot the 1198D slot number.
    {
        auto& mounted = units_[(size_t)unit_index];
        const int mapped = battle_rider_image_type(mounted);
        if (mounted.stored_77) {
            mounted.stored_77->slot_hint = (mapped >= 0) ? battle_image_slot(mapped) : 0;
            mounted.stored_77->slot_owned = mapped >= 0;
        }
    }
    battle_wc1_occupancy_preserve_or_close("mount (3B7CE)");          // sub_11E04
    present_cutscene_frame();                                         // sub_45559
    if (battle_trace_)
        fprintf(stderr, "COMBAT: mount unit=%d id=%d form=%d type=%d hp=%d target=%d (sub_3B7CE)\n",
                caster_id, units_[(size_t)unit_index].id, (int)units_[(size_t)unit_index].code_b,
                units_[(size_t)unit_index].sprite_type, units_[(size_t)unit_index].hp, ti);
    return 1;
}

// sub_3B614(unit): dismounting when [5Ch] != 0.
//   Using the w/h of the D66A8 pose-0 record it marks x..x+w-1 by y-h..y+1 (13F08, height
//   h+2) and the side columns x-1 / x+w (13F08, height h) with 1. The click needs 13CBD >= 0
//   and no 11DB2 occupancy.
//   On success: a new record (a copy of the current mounted unit with [0Eh]=5, [77h]=0,
//   [10h]=0x64) is appended to the list (1134F, [7Bh]=0), its footprint is occupied (11E04),
//   and sub_1808A restores the caster from the stashed rider record. The caster coordinates
//   then become the clicked tile, with [5Ch]=0, [77h]=0, [60h]=1198D([61h]) and the clicked
//   tile occupied by the caster. [63h] stays the rider facing written by sub_1808A; unlike
//   3C70C, 3B614 does not rewrite it.
//   A placement's linked record is loaded with the unit, so stored_77 is present whenever
//   the original's [+77h] would be.
int CombatII::battle_item_3b614(int unit_index, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    if (map_w_ == 0 || map_h_ == 0) return 0;
    if (!units_[(size_t)unit_index].stored_77) {
        if (battle_trace_) fprintf(stderr, "COMBAT: dismount unit=%d has no stored record\n",
                                    units_[(size_t)unit_index].id);
        return 0;
    }
    if (tx < 0 || ty < 0) return 3;                       // no click -> keep the cursor
    CombatUnitPlacement cur = units_[(size_t)unit_index]; // the mounted unit
    const int caster_id = cur.id;
    battle_item_mount_prepare(unit_index, true);                      // sub_13F8A/13F08
    if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return 3;
    if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return 3; // sub_13CBD
    if (battle_unit_index_at_footprint(tx, ty) >= 0) return 3;          // sub_11DB2 != 0
    // sub_112FD + copy 0x88: the mount record left behind. The original writes only the [0Eh]
    // byte as 5, overwrites [10h] with 0x64 and clears [77h]; the rest stays as it is.
    CombatUnitPlacement fresh = cur;
    fresh.army = 5;
    fresh.memory_army = 5;                               // [0Eh]=5
    fresh.stored_77.reset();                             // [eax+77h]=0
    fresh.linked_class = -1;
    fresh.face = 0x64;                                   // [eax+10h]=64h
    fresh.list_seq = battle_next_list_seq();             // sub_1134F tail insert ([7Bh]=0)
    units_.push_back(fresh);
    // sub_11E04: occupy the new record's footprint - the port derives this from units_.
    battle_restore_stored_1808a(unit_index, /*preserve_facing=*/false, /*present=*/false); // sub_1808A
    auto& u = units_[(size_t)unit_index];
    u.x = (int8_t)tx; u.y = (int8_t)ty;                  // [ebp] = the clicked tile
    u.code_b = 0;                                        // [5Ch]=0
    u.stored_77.reset();                                 // [ebp+77h]=0
    // sub_1198D([61h]) -> [60h] (ASM 58086-58091) before sub_11F74 occupies the click tile.
    u.slot_hint = battle_image_slot((int16_t)(uint16_t)u.sprite_type);
    battle_wc1_occupancy_preserve_or_close("dismount (3B614)");       // sub_11F74
    present_cutscene_frame();                                         // sub_45559
    if (battle_trace_)
        fprintf(stderr, "COMBAT: dismount unit=%d id=%d type=%d hp=%d at=(%d,%d) fresh=%zu (sub_3B614)\n",
                caster_id, u.id, u.sprite_type, u.hp, tx, ty, units_.size() - 1);
    return 1;
}

// sub_3BC67(unit): clone - duplicates its own record onto each free tile at facing +1/+3
// (auto battle, [12h] = id+10). TP/[84h] are handled by the caller.
void CombatII::battle_clone_3bc67(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
        std::vector<int> grid;
        battle_ai_169d7_reset(unit_index, grid);                  // sub_169D7
        // sub_1033B(6) runs once, outside the var_8 = 1,3 loop, so both clones rotate with a
        // 6-tick period (12 x 6 = 72 ticks each) instead of restarting a 3-tick timer.
        game_timer_set(6);                                        // mov eax,6; mov edx,1
        const int caster_id = u.id;
        const int caster_index = unit_index;
        for (int v = 1; v < 4 && !should_exit_; v += 2) {          // var_8 = 1, 3
            if (caster_index >= (int)units_.size()) break;
            const CombatUnitPlacement& src = units_[(size_t)caster_index];
            const int f = ((int)src.facing + v) & 3;
            int nx = (int)(int8_t)src.x, ny = (int)(int8_t)src.y;
            switch (f) { case 0: ++ny; break; case 1: --nx; break; case 2: --ny; break; default: ++nx; break; } // sub_49ABC
            const bool padded = nx >= 2 && nx < (int)map_w_ - 2 && ny >= 4 && ny < (int)map_h_ - 4;
            if (padded && battle_unit_index_at(nx, ny) >= 0) continue;       // sub_11DB2
            if (battle_ai_wc5_diff_read(grid, nx, ny) != -1) continue;       // sub_13CBD != -1
            CombatUnitPlacement nu = src;                                      // copy 0x88 bytes
            nu.auto_battle = 2;                                                // [83h]=2
            nu.item_use_12 = (uint8_t)(src.id + 10);                           // [12h]=[0Fh]+10
            nu.owner_87 = 0;                                                   // mov byte [ebx+87h],0
            nu.x = nx; nu.y = ny;
            nu.list_seq = battle_next_list_seq();                              // sub_1134F tail insert
            nu.battle_gauge = src.battle_gauge;
            nu.active = true;
            // ASM 58608-58611 calls sub_1198D([61h]) after the list insert but discards the
            // return value, so the clone keeps the copied [60h]. The port stores the returned
            // slot instead: in the normal (type-tagged) case it is the same slot, and it keeps
            // the clone's death release balanced even when the source uses a force-new
            // soul-recall slot.
            nu.slot_hint = battle_image_slot((int16_t)(uint16_t)nu.sprite_type);
            units_.push_back(nu);
            const size_t ci = units_.size() - 1;
            battle_wc1_occupancy_preserve_or_close("clone");
            camera_center_on(nx, ny);                                          // sub_1124A
            for (int s = 0; s < 12 && !should_exit_; ++s) {                    // [63h]+1 &3, 12 times
                units_[ci].facing = (int8_t)((units_[ci].facing + 1) & 3);
                present_cutscene_frame();
                wait_game_tick();
            }
            if (battle_trace_)
                fprintf(stderr, "COMBAT: clone unit=%d id=%d at=(%d,%d) facing=%d (sub_3BC67)\n",
                        caster_id, units_[ci].id, nx, ny, (int)units_[ci].facing);
        }
}

// sub_3C09F(unit): Morale Down. Pose 8, delay 0x10, morale -2 (army 1..2 -> F0BA0+2,
// 3..4 -> F0BA0, floor 0x32), then restore the pose.
void CombatII::battle_item_3c09f(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
    game_timer_set(0x10);                                // sub_1033B(0x10)
    u.anim_frame = 8;                                    // mov byte [ecx+64h],8
    present_cutscene_frame();                            // sub_45559
    wait_game_tick();                                    // sub_499E4
    battle_unit_label(unit_index, "Morale Down!");       // sub_48612(unit, "Morale Down!", 0x11), 36 frames
    if (should_exit_ || (size_t)unit_index >= units_.size()) return;
    const int eff = battle_effective_army(u);
    if (eff >= 1 && eff <= 2) {
        morale_hi_ = (int16_t)(morale_hi_ - 2);
        if (morale_hi_ < 0x32) morale_hi_ = 0x32;
    } else if (eff >= 3 && eff <= 4) {
        morale_lo_ = (int16_t)(morale_lo_ - 2);
        if (morale_lo_ < 0x32) morale_lo_ = 0x32;
    }
    reset_unit_pose(u);                                  // sub_12124
    if (battle_trace_) fprintf(stderr, "COMBAT: morale down unit=%d lo=%d hi=%d\n",
                                u.id, (int)morale_lo_, (int)morale_hi_);
}

// sub_3C3A5(unit): Ice Dragon - collect enemies in the 13x12 camera view, then 28728,
// four 2A500 passes and freeze. [84h]/TP are handled by the caller.
void CombatII::battle_item_3c3a5(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
        battle_target_list_.clear();                       // sub_3C3A5 clears F0648 first
        for (int r = 0; r < 12; ++r) {
            for (int c = 0; c < 13; ++c) {
                const int vx = cam_tile_x_ + c, vy = cam_tile_y_ + r;
                if (vx < 0 || vy < 0 || vx >= (int)map_w_ || vy >= (int)map_h_) continue;
                const int oi = battle_unit_index_at(vx, vy);
                if (oi < 0 || (size_t)oi >= units_.size()) continue;
                const auto& other = units_[(size_t)oi];
                if (!battle_armies_hostile(battle_effective_army(u), battle_effective_army(other))) continue;
                battle_spell_add_target(oi);               // sub_28596
            }
        }
        battle_unit_label(unit_index, "Ice Dragon!");  // sub_48612(unit, "Ice Dragon!", 0x11), 36 frames
        if (should_exit_ || (size_t)unit_index >= units_.size()) return;
        // sub_22D18(unit, edx=1770h, ebx=32h): p_light/icedrago presentation (the body reads
        // none of the three arguments).
        battle_fx_22d18(unit_index, 0, 0, 0);
        if (should_exit_) return;
        battle_apply_spell_hit(unit_index, 6000, 50, 1, true); // sub_28728 (deferred)
        if (should_exit_) return;
        // sub_2A500(ecx=1, ebx=0x32, edx=0x1770): the same damage to every off-list hostile
        // unit, walking the N=1..4 army chains. sub_3C3A5 calls it immediately after 28728,
        // before 12124/287AF, so its kills are already visible to 2A5BE below.
        battle_spell_2a500_extras(unit_index, 6000, 50, 1);                 // sub_2A500
        if (should_exit_) return;
        reset_unit_pose(units_[(size_t)unit_index]);                        // sub_12124 before 287AF
        battle_spell_pace_287af();                                          // sub_287AF
        if (should_exit_) return;
        battle_spell_status_29437(unit_index, 2, 30, 2);                    // sub_29437(edx=2, ebx=0x1E, ecx=2): freeze
        battle_thunder_sweep_2a5be(unit_index, 2, 30, 2);                   // sub_2A5BE(edx=2, ebx=0x1E, ecx=2)
        battle_spell_1ed90_settle(unit_index);                              // sub_1ED90
}

// VM 0x09 (sub_51FF7): centres the camera on the unit, then runs subcommands 0..6:
//   0 Berserk (3BC17), 1 "Oh! My Lord!" (rand(2) ? Heal Wind : Sun Light, 2A75A sub 0),
//   2 Morale Down (3C09F), 3 Wish to Win (3C12D), 4 Ice Dragon (3C3A5),
//   5 transform summon (3C548, form = extra+0x0F), 6 clone (3BC67).
void CombatII::play_unit_effect(const VmEvent& ev) {
    const int ui = ev.hp_unit;
    if (ui < 0 || (size_t)ui >= units_.size() || !units_[(size_t)ui].active) return;
    camera_center_on((int)(int8_t)units_[(size_t)ui].x, (int)(int8_t)units_[(size_t)ui].y); // sub_1124A
    switch (ev.value) {
        case 0: battle_berserk_3bc17(ui); break;
        case 1: {
            const bool auto_saved = battle_spell_auto_;
            battle_spell_auto_ = true;                                   // sub_28422(1)
            battle_spell_name_ = "Oh! My Lord!";                         // sub_28883(eax = "Oh! My Lord!"); the announcement is sub_28889 in 2A75A
            const int kind = combat_rand(2) != 0 ? 3 : 4;
            battle_item_2a75a(ui, kind, 0);                              // sub_2A75A(edx=0, ebx=kind)
            // ASM 89324-89344: this event path has no 4F460 call; the kind 3/4 SSPs are
            // loaded only by the spell wrappers and item paths (2BC05/2BDF9/3BDC7/3C12D).
            battle_spell_auto_ = auto_saved;                             // sub_28422(0)
            break;
        }
        case 2: { // sub_3C09F: morale down (same body as 4CB5E dx 11; the caller spends TP)
            battle_item_3c09f(ui);
            break;
        }
        case 3: battle_item_3c12d(ui); break;
        case 4: battle_item_3c3a5(ui); break;
        case 5: battle_item_3c548(ui, ev.army + 0x0F); break;
        case 6: battle_clone_3bc67(ui); break;
        default: break;
    }
    if (battle_trace_) fprintf(stderr, "COMBAT: vm evt09 unit=%d sub=%d done\n", units_[(size_t)ui].id, ev.value);
}

// sub_3C12D (dx 12 / VM 09 sub 3): Wish to Win!!! - heals every ally (caster included) in the
// radius-5 diamond by 10000 (x100); when HP exceeds max-200 (nearly full) it also casts Heal
// Wind (sub 2), and Sun Light (sub 1) when level [2Bh] > 0x3C. It then removes the caster
// from the field (occupancy, image slot, morale +10, queue/list removal, then the
// morale/region/wipe triggers and a final sub_44DF3/sub_45559 frame). The 253DC wideheal
// presentation runs in battle_fx_3c12d.
void CombatII::battle_item_3c12d(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    units_[(size_t)unit_index].anim_frame = 8;           // mov byte [eax+64h],8
    present_cutscene_frame();                            // sub_45559
    battle_unit_label(unit_index, "Wish to Win!!!");     // sub_48612(unit, "Wish to Win!!!", 0x11), 36 frames
    if (should_exit_ || (size_t)unit_index >= units_.size()) return;
    int di;
    {
        const auto& u = units_[(size_t)unit_index];
        if (battle_max_hp_raw(u) - 0xC8 >= battle_hp_raw(u)) di = 0;       // jge -> xor edi,edi
        else di = (u.combat_level_2b > 0x3C) ? 2 : 1;                      // cmp byte [esi+2Bh],3Ch; jbe
    }
    const bool auto_saved = battle_spell_auto_;
    battle_spell_auto_ = true;                           // sub_28422(1)
    // 3C12D: 4F460(heal.ssp) -> 253DC -> (di>0) 2A75A kind 3 -> (di>1) 2A75A kind 4.
    battle_fx_3c12d(unit_index, (int)(int8_t)units_[(size_t)unit_index].x,
                    (int)(int8_t)units_[(size_t)unit_index].y, 0);
    if (should_exit_) { battle_spell_auto_ = auto_saved; return; }
    // sub_28A97(x, y, army, radius=5, ecx=0): adds the non-hostile units (1201D == 0) in the
    // diamond that pass the sub_28596 gate to the list.
    {
        battle_target_list_.clear();                       // sub_28A97 clears F0648 first
        const int cx = (int)(int8_t)units_[(size_t)unit_index].x, cy = (int)(int8_t)units_[(size_t)unit_index].y;
        const int army = battle_effective_army(units_[(size_t)unit_index]);
        for (int y = cy - 5; y <= cy + 5; ++y) {
            for (int x = cx - 5; x <= cx + 5; ++x) {
                if (std::abs(x - cx) + std::abs(y - cy) > 5) continue;
                if (x < 0 || y < 0 || x >= (int)map_w_ || y >= (int)map_h_) continue;
                const int oi = battle_unit_index_at(x, y);
                if (oi < 0 || (size_t)oi >= units_.size()) continue;
                const auto& o = units_[(size_t)oi];
                if (battle_armies_hostile(army, battle_effective_army(o))) continue;
                battle_spell_add_target(oi);               // sub_28596
            }
        }
        if (battle_trace_) fprintf(stderr, "COMBAT: wish-to-win unit=%d di=%d targets=%zu\n",
                                   units_[(size_t)unit_index].id, di, battle_target_list_.size());
        battle_spell_heal_2accb(unit_index, 10000, 0x1E);                    // sub_2ACCB(0x2710)
    }
    if (should_exit_) { battle_spell_auto_ = auto_saved; return; }
    if (di > 0) {
        battle_spell_name_ = "Heal Wind!";                                   // sub_28883(eax="Heal Wind!")
        battle_ssp_play("heal.ssp", 0x32);                                   // 4F460("heal.ssp", 32h)
        battle_ssp_play("cure.ssp", 0x33);                                   // 4F460("cure.ssp", 33h)
        battle_item_2a75a(unit_index, 3, 2);                                 // sub_2A75A(edx=2, ebx=3)
        if (should_exit_) { battle_spell_auto_ = auto_saved; return; }
    }
    if (di > 1) {
        battle_spell_name_ = "Sun Light!";                                   // sub_28883(eax="Sun Light!")
        battle_ssp_play("sun1.ssp", 0x32);                                   // 4F460("sun1.ssp", 32h)
        battle_ssp_play("sun2.ssp", 0x33);                                   // 4F460("sun2.ssp", 33h)
        battle_ssp_play("sun.ssp", 0x34);                                    // 4F460("sun.ssp", 34h)
        battle_item_2a75a(unit_index, 4, 1);                                 // sub_2A75A(edx=1, ebx=4)
        if (should_exit_) { battle_spell_auto_ = auto_saved; return; }
    }
    battle_spell_auto_ = auto_saved;                     // sub_28422(0)
    if ((size_t)unit_index >= units_.size()) return;
    auto& u = units_[(size_t)unit_index];
    const int group = battle_unit_group(u);
    const int ea = battle_effective_army(u);
    if (ea == 1 || ea == 2) morale_lo_ = (int16_t)(morale_lo_ + 10);         // add word F0BA0,0Ah (no cap)
    else if (ea == 3) morale_hi_ = (int16_t)(morale_hi_ + 10);               // add word F0BA0+2,0Ah
    // loc_3C24F..loc_3C275: sub_11EE4 (occupancy) -> `test byte [esi+1Eh],40h` -> sub_119B6
    // ([+60h]), all before loc_3C29B clears [1Eh].
    if (!(u.combat_flags_1e & 0x40)) battle_image_slot_release(u.slot_hint);
    u.combat_flags_1e = 0;                               // mov byte [esi+1Eh],0
    u.combat_flags_15 = 0;                               // mov [esi+15h],al(=0)
    for (auto& o : units_) if (o.ai_target_unit == unit_index) o.ai_target_unit = -1; // sub_1DAEE: drop [+73h] references
    battle_remove_from_ready_queue(unit_index);          // sub_197AD
    u.anim_frame = 0;                                    // mov byte [esi+64h],0
    u.active = false;                                    // sub_11EE4 + sub_1137A + sub_1134F(D6620) + 119B6
    battle_wc1_occupancy_preserve_or_close("wish to win removal");
    battle_roster_copy_113e4(u);                         // sub_113E4 (after 1137A/1134F)
    run_morale_trigger();                                // sub_53E0F
    if (should_exit_) return;
    if (group >= 0 && battle_group_alive_count(group) == 0) run_army_wiped_trigger(group); // sub_53F94
    if (should_exit_) return;
    run_region_count_trigger();                          // sub_53C12
    if (!should_exit_) present_cutscene_frame();         // sub_44DF3 after the triggers
}

// ==== F13B0 spell handlers (dword_F13B0[q1], q1 = g*7+d) ====
// Target collection (28982/28A97/28B24/2AE44/2B031/4258C/42743), the handler bodies, and the
// shared presentation paths (2A75A's 12x12 camera paint and kind drivers, the summon
// confirm grids, 253DC wide-heal, 287AF pacing) are ported; any remaining per-effect
// visual differences are documented at each handler.

// Combined live-unit + sub_28596 gate for collectors that iterate units_ directly.
// sub_28596 itself checks only [15h]&0x80, [5Ch]>=7 and duplicates (battle_spell_add_target).
bool CombatII::battle_spell_can_target(const CombatUnitPlacement& o) const {
    return o.active && o.hp > 0 && !(o.combat_flags_15 & 0x80) && o.code_b < 7;
}

// sub_28596: append the unit to F0648. The original gates only on [15h]&80h and [5Ch]>=7
// and rejects duplicates; it does not inspect active/HP. Collectors that walk the CC998
// occupancy map already exclude dead units, and heal_own_side checks alive explicitly.
// F0648[0] is mirrored for the count==0 stale read (sub_1F738 loc_1F9B7).
bool CombatII::battle_spell_add_target(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    const auto& o = units_[(size_t)unit_index];
    if ((o.combat_flags_15 & 0x80) || o.code_b >= 7) return false;
    if (std::find(battle_target_list_.begin(), battle_target_list_.end(), unit_index) !=
        battle_target_list_.end()) return false;
    if (battle_target_list_.empty()) battle_f0648_slot0_ = unit_index;
    battle_target_list_.push_back(unit_index);
    return true;
}

// sub_28982 / sub_2AE44 manual path: one unit on the clicked tile.
//   mode 1 = hostile (28982 push 1), 0 = ally (28982 push 0), 2 = ally or hostile undead
//   (2AE44). manual_reject_ok reproduces 2AE44's manual tail: a unit that fails the 28596
//   gate is still returned as the selected target, so the spell announces and runs with an
//   empty F0648 list. 28982 keeps this false and re-prompts instead.
int CombatII::battle_spell_pick_single(int unit_index, int tx, int ty, int range_add, int mode,
                                       bool manual_reject_ok) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    battle_target_list_.clear();             // 28982/2AE44: mov word ptr dword_F0B9C+2, 0
    if (map_w_ == 0 || map_h_ == 0) return -1;
    if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return -1;
    const auto& u = units_[(size_t)unit_index];
    const int caster_eff = battle_effective_army(u);
    // 4A483 only returns a tile whose 13CBD value is >= 0. The original paints that E8F46
    // grid with sub_28540 when the handler starts (mode 0) and re-tests it here. The AI
    // path (dword_74492 == 1) never runs 28540 and does not re-check the range here: its
    // selector (41715/42A1D/...) already limits candidates to the 28465 cone and requires
    // sub_49ADF Manhattan distance <= 0x10 before it returns a tile.
    std::vector<int16_t> reach;
    if (!battle_spell_auto_) {
        reach = battle_spell_range_grid(unit_index, range_add, mode == 0 || mode == 2);
        if (reach.size() != (size_t)map_w_ * (size_t)map_h_) return -1;
        if (reach[(size_t)ty * map_w_ + (size_t)tx] < 0) return -1;
    }
    for (size_t i = 0; i < units_.size(); ++i) {
        const auto& o = units_[i];
        if (!o.active || o.hp <= 0) continue;                  // 11DB2: live occupant only
        if ((int)(int8_t)o.x != tx || (int)(int8_t)o.y != ty) continue;
        const bool hostile = battle_armies_hostile(caster_eff, battle_effective_army(o),
                                                   battle_hostility_inverted_);
        if (mode == 1 && !hostile) continue;
        if (mode == 0 && hostile) continue;
        if (mode == 2 && hostile && o.unit_kind_0d != 2) continue;
        if (battle_spell_add_target((int)i)) return (int)i;     // sub_28596 accepted
        // 2AE44 manual ignores 28596's zero return and still announces/casts with an
        // empty list; its AI path and 28982 fail the selection instead.
        if (!battle_spell_auto_ && manual_reject_ok) return (int)i;
        return -1;
    }
    return -1;
}

// sub_28A97 / sub_2AF53 / sub_2AFE0: units inside the Manhattan diamond of radius around
// (cx,cy). mode 1 = hostile, 0 = ally, -1 = no hostility filter; undead_only keeps [0Dh]==2.
int CombatII::battle_spell_diamond(int unit_index, int cx, int cy, int radius, int mode,
                                   bool undead_only, bool exclude_undead) {
    battle_target_list_.clear();              // 28A97/2AF53/2AFE0: dword_F0B9C+2 = 0
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const int caster_eff = battle_effective_army(units_[(size_t)unit_index]);
    if (radius < 0) radius = 0;
    for (int dy = -radius; dy <= radius; ++dy) {
        const int half = radius - (dy < 0 ? -dy : dy);
        for (int dx = -half; dx <= half; ++dx) {
            const int vx = cx + dx, vy = cy + dy;
            if (vx < 0 || vy < 0 || vx >= (int)map_w_ || vy >= (int)map_h_) continue;
            const int oi = battle_unit_index_at(vx, vy);
            if (oi < 0 || (size_t)oi >= units_.size()) continue;
            const auto& o = units_[(size_t)oi];
            if (!battle_spell_can_target(o)) continue;
            if (undead_only) {
                if (o.unit_kind_0d != 2) continue;                 // 2AFE0
            } else {
                if (exclude_undead && o.unit_kind_0d == 2) continue; // 2AF53
                if (mode >= 0) {
                    const bool hostile = battle_armies_hostile(caster_eff, battle_effective_army(o),
                                                               battle_hostility_inverted_);
                    if (mode == 1 && !hostile) continue;
                    if (mode == 0 && hostile) continue;
                }
            }
            battle_spell_add_target(oi);                           // sub_28596
        }
    }
    return (int)battle_target_list_.size();
}

// sub_4258C (Cure AI): paint the 1B7FA reach cone from the caster's front tile with the
// sub_28465(5) range, mark the caster's tile (13D02) and score it first, then walk the cone.
// Every candidate tile is the centre of a sub_1AC08 diamond of radius k; the tile with the
// most allies (non-hostile, [15h]&80 == 0, [5C] < 7, [1Eh] != 0) wins. A winning tile farther
// than 16 tiles (sub_49ADF) is rejected.
int CombatII::battle_spell_ai_pick_4258c(int unit_index, int k, int& ox, int& oy) {
    ox = oy = 0;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    if (map_w_ == 0 || map_h_ == 0) return 0;
    const auto& u = units_[(size_t)unit_index];
    const int radius = k < 0 ? 0 : k;
    const int range = (int)(int8_t)battle_lookup_184a4(u.combat_type_5b, 0x36) + 5; // sub_28465(ecx=5)
    const g2range::Env env = battle_range_env_make();
    g2range::Range r(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    r.los_from_actor(au, 1, 0, range);              // 1B7BF(1,1,0) + 13F8A + 1B7FA
    const g2range::Range::Pt ft = r.front_tile(au, au.facing);         // sub_1A1DE
    r.cone_init(ft.x, ft.y, 1, au.facing, range);                       // sub_1AF22(cx=1)
    const int caster_eff = battle_effective_army(u);
    int tx = 0, ty = 0;
    if (!r.cone_next(tx, ty)) return 0;                                 // sub_1B00D (front tile)
    // 4258C overwrites the first cone tile with the caster's tile and marks it with 13D02, so
    // the caster tile is the first candidate and the front tile is skipped.
    tx = (int)(int8_t)u.x;
    ty = (int)(int8_t)u.y;
    r.grid_write(tx, ty, 1);                                            // sub_13D02(caster,1)
    int best = 0, bx = 0, by = 0;
    do {
        if (r.grid_read(tx, ty) < 0) continue;                          // sub_13CBD < 0
        const g2range::Range::IterState st = r.save_iter();             // sub_1A31D
        int count = 0;
        r.dia_init(tx, ty, radius);                                     // sub_1AC08
        int dx, dy;
        while (r.dia_next(dx, dy)) {                                    // sub_1AC59
            const int oi = r.occupant_at(dx, dy);                       // sub_11DB2
            if (oi < 0 || (size_t)oi >= units_.size()) continue;
            const auto& o = units_[(size_t)oi];
            if (o.combat_flags_15 & 0x80) continue;
            if (o.code_b >= 7) continue;
            if (battle_armies_hostile(caster_eff, battle_effective_army(o),
                                      battle_hostility_inverted_)) continue; // sub_1201D
            if (o.combat_flags_1e == 0) continue;
            ++count;
        }
        r.restore_iter(st);                                             // sub_1A3AE
        if (count > best) { best = count; bx = tx; by = ty; }
    } while (r.cone_next(tx, ty));
    if (best <= 0) return 0;
    const int dist = std::abs((int)(int8_t)u.x - bx) + std::abs((int)(int8_t)u.y - by); // sub_49ADF
    if (dist > 0x10) return 0;
    ox = bx;
    oy = by;
    return best;
}

// sub_42743 (buff/status AI): the same cone walk with a score per diamond:
//   bit < 0xFF (0x08/0x10/0x20/0x40): allies without the bit on [15h]; 0x08 skips weapon
//     class 2, 0x40 scores 2 for units with [1Eh]&7 and 0 otherwise.
//   bit >= 0xFF: hostiles without the bit on [1Eh]; 0x800 needs MP != 0 and a castable spell,
//     0x4000 needs no [1Eh]&0x20. The caster's tile is marked and scored for the buff family;
//     the debuff family starts at the second cone tile.
int CombatII::battle_spell_ai_pick_42743(int unit_index, int bit, int k, int& ox, int& oy) {
    ox = oy = 0;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    if (map_w_ == 0 || map_h_ == 0) return 0;
    const auto& u = units_[(size_t)unit_index];
    const int radius = k < 0 ? 0 : k;
    const bool want_hostile = (bit >= 0xFF);
    // sub_42743 skips the sub_28465 call for 0x4000, leaving the caller's ecx (5).
    const int range = (bit == 0x4000)
        ? 5
        : (int)(int8_t)battle_lookup_184a4(u.combat_type_5b, 0x36) + 5;  // sub_28465(ecx=5)
    const g2range::Env env = battle_range_env_make();
    g2range::Range r(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    r.los_from_actor(au, 1, 0, range);              // 1B7BF(1,1,0) + 13F8A + 1B7FA
    const g2range::Range::Pt ft = r.front_tile(au, au.facing);         // sub_1A1DE
    r.cone_init(ft.x, ft.y, 1, au.facing, range);                       // sub_1AF22(cx=1)
    int tx = 0, ty = 0;
    if (!r.cone_next(ox, oy)) return 0;                                 // first cone tile
    if (!want_hostile) {
        ox = tx = (int)(int8_t)u.x;                                      // loc_42841: caster tile
        oy = ty = (int)(int8_t)u.y;
        r.grid_write(tx, ty, 1);                                        // sub_13D02
    } else if (!r.cone_next(tx, ty)) {
        return 0;                                                       // loc_4282B: second tile
    } else {
        ox = tx; oy = ty;                                               // out vars start at tile 2
    }
    const int caster_eff = battle_effective_army(u);
    int best = 0, bx = 0, by = 0;
    do {
        if (r.grid_read(tx, ty) < 0) continue;                          // sub_13CBD < 0
        const g2range::Range::IterState st = r.save_iter();             // sub_1A31D
        int score = 0;
        r.dia_init(tx, ty, radius);                                     // sub_1AC08
        int dx, dy;
        while (r.dia_next(dx, dy)) {                                    // sub_1AC59
            const int oi = r.occupant_at(dx, dy);                       // sub_11DB2
            if (oi < 0 || (size_t)oi >= units_.size()) continue;
            const auto& o = units_[(size_t)oi];
            if (o.combat_flags_15 & 0x80) continue;
            if (o.code_b >= 7) continue;
            if (battle_armies_hostile(caster_eff, battle_effective_army(o),
                                      battle_hostility_inverted_) != want_hostile) continue; // 1201D
            if (o.sprite_type >= 0x12C) continue;
            if (!want_hostile) {
                if (o.combat_flags_15 & bit) continue;                  // [15h] & bit
            } else if (o.combat_flags_1e & (bit >> 8)) {
                continue;                                               // [1Eh] & (bit >> 8)
            }
            bool scored = false;
            if (bit < 0x40) {
                scored = (bit != 0x08) || (weapon_class(o) != 2);       // sub_174CF
            } else if (bit == 0x40) {
                if (o.combat_flags_1e & 0x07) score += 2;               // loc_42952: no +1
            } else if (bit < 0x800) {
                scored = true;
            } else if (bit == 0x800) {                                  // loc_4295F Silence
                if (o.combat_mp_50 != 0) {
                    for (int g = 0; g < 7 && !scored; ++g)
                        scored = battle_spell_kind(o, g) >= 0;          // sub_28429
                }
            } else if (bit == 0x4000) {                                 // loc_42982 DNA Change
                scored = (o.combat_flags_1e & 0x20) == 0;
            } else {
                scored = true;                                          // 0x2000 Curse
            }
            if (scored) ++score;
        }
        r.restore_iter(st);                                             // sub_1A3AE
        if (score > best) { best = score; bx = tx; by = ty; }
    } while (r.cone_next(tx, ty));
    // 49ADF rejects a positive score farther than 16 tiles; loc_42A15 then returns 0 without
    // clearing dword_F0B9C+2. Every other exit reaches loc_42A08, which clears the global
    // F0648 count while leaving dword_F0648[0] (the port's slot0 scalar) untouched.
    if (best > 0) {
        const int dist = std::abs((int)(int8_t)u.x - bx) + std::abs((int)(int8_t)u.y - by);
        if (dist > 0x10) return 0;
    }
    r.list.clear();                                                     // loc_42A08
    battle_target_list_.clear();                                        // dword_F0B9C+2 = 0
    ox = bx;
    oy = by;
    return best;
}

// sub_28540: the reach grid of the 4A483 cursor. 1B7BF(1,1,0) sets the LOS filters, 13F8A
// clears E8F46, 1B7FA shadows `range` rows from the caster's front tile, and the caller's
// flag adds the caster's own tile with 13D02 (28982 push 0, 2AE44 and 2B031 unconditionally,
// 28B24 when its expectation byte is 0).
std::vector<int16_t> CombatII::battle_spell_range_grid(int unit_index, int range_add,
                                                       bool mark_self) {
    std::vector<int16_t> out;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return out;
    if (map_w_ == 0 || map_h_ == 0) return out;
    const auto& u = units_[(size_t)unit_index];
    const int range = battle_lookup_184a4(u.combat_type_5b, 0x36) + range_add; // sub_28465
    const g2range::Env env = battle_range_env_make();
    g2range::Range r(env);
    r.los_from_actor(battle_range_unit(unit_index), 1, 0, range);  // 1B7BF + 13F8A + 1B7FA
    if (mark_self) r.grid_write((int)(int8_t)u.x, (int)(int8_t)u.y, 1); // sub_13D02
    return std::move(r.e8);
}

// sub_13CBD on the grid currently in E8F46 (the 4A483 cursor's own click test).
bool CombatII::battle_spell_range_ok(int tx, int ty) const {
    if (map_w_ == 0 || map_h_ == 0) return false;
    if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return false;
    if (battle_range_e8_.size() != (size_t)map_w_ * (size_t)map_h_) return false;
    return battle_range_e8_[(size_t)ty * map_w_ + (size_t)tx] >= 0;
}

// sub_28465's second argument (the handler's range add) for the F13B0 entry R. -1 = the
// handler does not run the 4A483 cursor (4A815-only, immediate, or its own cursor).
int CombatII::battle_magic_aim_range_add(int r_code) const {
    if (r_code < 0) return -1;
    const int q1 = r_code / 3, k = r_code % 3;
    switch (q1) {
        case 0: case 7: case 14: return k == 0 ? 5 : 7;       // 28ED6 -> 28982
        case 1: case 8: case 15: return k <= 1 ? 5 : 7;       // 29273 -> 28982 (push 0)
        case 2: case 9: case 16: return k == 1 ? 5 : k + 5;   // 29514 -> 28C8A / 28B24
        case 21: return k <= 1 ? 5 : 7;                        // 2B9C8 -> 2AE44
        case 22: return 5;                                     // 2BA8E -> 2B031
        case 23: case 42: return 5;                            // 2B1D0 -> 28B24(ecx=5)
        case 28: case 29: case 30: case 31: case 32: case 34: return 5; // 2B391 -> 28B24(ecx=5)
        case 43: case 44: case 46: case 47: return 5;          // 28982 / 28B24(ecx=5)
        default: return -1;
    }
}

// Whether the handler's 28540 call also marks the caster's tile (13D02).
bool CombatII::battle_magic_aim_marks_self(int r_code) const {
    if (r_code < 0) return false;
    const int q1 = r_code / 3;
    switch (q1) {
        case 1: case 8: case 15: return true;   // 29273 push 0 (ally enchant)
        case 21: return true;                   // 2AE44 marks the tile unconditionally
        case 22: return true;                   // 2B031 marks the tile unconditionally
        case 23: return true;                   // 2B1D0 Cure: 28B24 expectation 0
        case 28: case 29: case 30: case 31: return true; // 2B391 buff: expectation 0
        default: return false;
    }
}

// sub_29722 range cells. ASM 35118-35175:
//   1. start at 1A146 front_tile(caster, facing) for k != 2; k == 2 keeps the caster tile
//   2. k != 0 adds the loc_3C98B facing offset {-1,0}/{0,-1}/{1,0}/{0,1}
//   3. k == 0: 1A452(count 1, rows 5); k == 1: 1AF22(count 3, rows 4);
//      k == 2: 1A452(count 3, rows 10)
// This reproduces the original iterator order so target collection and the E8F46 paint
// agree with sub_41E41.
std::vector<std::pair<int,int>> CombatII::battle_spell_wave_tiles(int unit_index, int k) {
    std::vector<std::pair<int,int>> tiles;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return tiles;
    const auto& u = units_[(size_t)unit_index];
    const int f = (int)u.facing & 3;
    const g2range::Env env = battle_range_env_make();
    g2range::Range r(env);
    static constexpr int kDirOff[4][2] = { {-1, 0}, {0, -1}, {1, 0}, {0, 1} };
    int ox = (int)(int8_t)u.x, oy = (int)(int8_t)u.y;
    if (k != 2) {
        const g2range::Range::Pt ft = r.front_tile(battle_range_unit(unit_index), f); // sub_1A146
        ox = ft.x; oy = ft.y;
    }
    if (k != 0) { ox += kDirOff[f][0]; oy += kDirOff[f][1]; }
    int x = 0, y = 0;
    if (k == 1) {
        r.cone_init(ox, oy, 3, f, 4);                       // sub_1AF22
        while (r.cone_next(x, y)) tiles.emplace_back(x, y); // sub_1B00D
    } else {
        r.rect_init(ox, oy, (k == 0) ? 1 : 3, f, (k == 0) ? 5 : 10); // sub_1A452
        while (r.rect_next(x, y)) tiles.emplace_back(x, y);          // sub_1A552
    }
    return tiles;
}

// sub_2A75A entry (ASM 36541-36566): writes 1 over the 12x12 block at the camera
// tile (dword_BA83C low word = x, high word = y) via sub_13D02, without sub_13F8A.
// Cells of the previous E8F46 grid outside the block stay as they were.
void CombatII::battle_paint_2a75a_block() {
    if (map_w_ == 0 || map_h_ == 0) return;
    g2range::Range r(battle_range_env_make());
    if (battle_range_e8_.size() == (size_t)map_w_ * (size_t)map_h_)
        r.e8 = battle_range_e8_;
    else
        r.clear_grid();
    for (int y = cam_tile_y_; y < cam_tile_y_ + 12; ++y)
        for (int x = cam_tile_x_; x < cam_tile_x_ + 12; ++x)
            r.grid_write(x, y, 1);                         // sub_13D02(x, y, 1)
    battle_range_e8_ = std::move(r.e8);
}

void CombatII::battle_range_e8_from_grid(const std::vector<int>& grid) {
    if (map_w_ == 0 || map_h_ == 0) return;
    g2range::Range r(battle_range_env_make());
    r.clear_grid();                                        // sub_13F8A
    if (grid.size() == (size_t)map_w_ * (size_t)map_h_) {
        for (size_t i = 0; i < grid.size(); ++i) r.e8[i] = (int16_t)grid[i];
    }
    battle_range_e8_ = std::move(r.e8);
}

// sub_29C5A (small) / sub_29D88 (large) through sub_29F4D / sub_2C36A:
//   sub_14300(budget 0x0C/0x18) -> sub_14032 -> sub_143F3 diffusion grid,
//   0x3E8 on the valid placement tiles (sub_13CBD >= 0) via sub_13D02,
//   then sub_1AC08/sub_1AC59 diamond radius 3/6 rewrites 0x3E8 -> 1 and all
//   other diamond tiles -> -1 (cells outside the diamond keep the diffusion value).
std::vector<int> CombatII::battle_summon_grid_paint(int unit_index, bool large, int count) {
    std::vector<int> grid;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return grid;
    if (map_w_ == 0 || map_h_ == 0) return grid;
    const auto& caster = units_[(size_t)unit_index];
    grid = battle_ai_build_diffusion(unit_index, large ? 0x18 : 0x0C); // sub_14300/14032/143F3
    if (grid.size() != (size_t)map_w_ * (size_t)map_h_) return grid;
    auto step_tile = [](int& x, int& y, int dir) {              // sub_49ABC
        switch (dir & 3) {
            case 0: ++y; break;                                // south
            case 1: --x; break;                                // west
            case 2: --y; break;                                // north
            default: ++x; break;                               // east
        }
    };
    const int ux = (int)(int8_t)caster.x, uy = (int)(int8_t)caster.y;
    if (!large) {
        const int facing = (int)caster.facing & 3;
        const int dirs[3] = { facing, (facing + 1) & 3, (facing + 3) & 3 };
        const int n = count < 1 ? 1 : (count > 3 ? 3 : count);
        for (int i = 0; i < n; ++i) {                          // 29CC5..29D1A
            int tx = ux, ty = uy;
            step_tile(tx, ty, dirs[i]);
            if (battle_ai_wc5_diff_read(grid, tx, ty) >= 0)    // sub_13CBD
                battle_ai_wc5_diff_write(grid, tx, ty, 0x3E8); // sub_13D02
        }
    } else {
        static constexpr int kDirs[2] = { 1, 3 };              // sub_29D88 table {1, 3}
        const int n = (count >= 3) ? 2 : 1;                    // `cmp count,3; jl` exits after di=0
        for (int di = 0; di < n; ++di) {                       // loc_29DBD..loc_29E77
            int x1 = ux, y1 = uy;
            step_tile(x1, y1, kDirs[di]);
            if (battle_ai_wc5_diff_read(grid, x1, y1) < 0) continue;
            int x2 = x1, y2 = y1;
            step_tile(x2, y2, kDirs[di]);
            if (battle_ai_wc5_diff_read(grid, x2, y2) < 0) continue;
            battle_ai_wc5_diff_write(grid, x1, y1, 0x3E8);
            battle_ai_wc5_diff_write(grid, x2, y2, 0x3E8);
        }
    }
    g2range::Range r(battle_range_env_make());
    r.dia_init(ux, uy, large ? 6 : 3);                         // sub_1AC08
    int rx = 0, ry = 0;
    for (int guard = 0; guard < 0x10000 && r.dia_next(rx, ry); ++guard) { // sub_1AC59
        const int v = (battle_ai_wc5_diff_read(grid, rx, ry) == 0x3E8) ? 1 : -1;
        battle_ai_wc5_diff_write(grid, rx, ry, v);             // sub_13D02
    }
    return grid;
}

// The area a handler writes into E8F46 before sub_4A815: 2A75A's 12x12 camera block,
// 29C5A/29D88's summon placement grid, 28A97's diamond, 28C8A's 9x3 slab,
// 2AF53/2AFE0's heal area, 2A1C6's diamond at the caster, or 29722's wave range.
void CombatII::battle_spell_paint_area(int unit_index, int r_code, int cx, int cy) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (r_code < 0 || map_w_ == 0 || map_h_ == 0) return;
    const auto& u = units_[(size_t)unit_index];
    const int q1 = r_code / 3, k = r_code % 3;
    if (q1 == 6 || q1 == 13 || q1 == 20 || q1 == 25 || q1 == 27) {
        // sub_2A75A entry: 12x12 camera block, no 13F8A clear.
        battle_paint_2a75a_block();
        return;
    }
    if (q1 == 4 || q1 == 11 || q1 == 18 || q1 == 45 ||
        (q1 >= 35 && q1 <= 41)) {
        // sub_29C5A (small) / sub_29D88 (large) via sub_29F4D / sub_2C36A.
        bool large = false;
        if (q1 >= 35 && q1 <= 41) {
            const int row = q1 - 35;
            large = (row >= 4 && row <= 6);
        }
        int count = k + 1;
        if (count < 1) count = 1;
        if (count > 3) count = 3;
        battle_range_e8_from_grid(battle_summon_grid_paint(unit_index, large, count));
        return;
    }
    const int base = battle_lookup_184a4(u.combat_type_5b, 0x36);
    const g2range::Env env = battle_range_env_make();
    g2range::Range r(env);
    r.clear_grid();                                        // sub_13F8A
    if (q1 == 3 || q1 == 10 || q1 == 17) {
        // 29722 manual path (ASM 35177-35217): paint every wave tile via 13D02 before
        // the 4A815 confirm. The start/iterators ignore cx/cy and use the caster tile.
        for (const auto& cell : battle_spell_wave_tiles(unit_index, k))
            r.grid_write(cell.first, cell.second, 1);        // sub_13D02(x, y, 1)
    } else if ((q1 == 2 || q1 == 9 || q1 == 16) && k == 1) {
        // 28C8A loc_28DE8: 1A452(x+var_C, y+var_8, count 9, facing, 3). The offsets come
        // from off_28C7A (table indexed by [63h]): south x-4, west y-4, north x+4, east y+4.
        int dx = 0, dy = 0;
        switch (u.facing & 3) {
            case 0: dx = -4; break;
            case 1: dy = -4; break;
            case 2: dx = 4; break;
            default: dy = 4; break;
        }
        r.rect_init(cx + dx, cy + dy, 9, u.facing & 3, 3);
        int x, y;
        while (r.rect_next(x, y)) r.grid_write(x, y, 1);   // sub_13D02(x, y, 1)
    } else {
        int radius = -1;
        switch (q1) {
            case 2: case 9: case 16: radius = k + 3; break;             // 28A97
            case 22: radius = k + 2; break;                             // 2AF53/2AFE0 (2B031 arg0)
            case 23: case 42: radius = k; break;                        // 28A97 (28B24 push k)
            case 28: case 29: case 30: case 31: case 32: case 34:
                radius = k; break;                                      // 28A97 (28B24 push k)
            case 47: radius = k + 3; break;                             // 28A97
            case 5: case 12: case 19: case 24: case 48:
                radius = base + 2 * k + 3; break;                       // 2A1C6
            case 33: radius = base + 2 * k + 1; break;                  // 2A1C6 kind 4 (-2)
            default: return;
        }
        r.dia_init(cx, cy, radius);                                 // sub_1AC08
        int x, y;
        while (r.dia_next(x, y)) r.grid_write(x, y, 1);             // sub_1AC59 + 13D02
    }
    battle_range_e8_ = std::move(r.e8);
}

// Paint what the handler puts on screen while its cursor/confirm is up: the 28540 reach for
// the 4A483 handlers, or the 2A75A camera block / summon grid / 2A1C6 area for the
// 4A815-only spells.
void CombatII::battle_magic_aim_paint(int unit_index, int r_code) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const int add = battle_magic_aim_range_add(r_code);
    if (add >= 0) {
        battle_range_e8_ = battle_spell_range_grid(
            unit_index, add, battle_magic_aim_marks_self(r_code));
        return;
    }
    if (battle_magic_aim_mode(r_code) == MagicAimMode::ConfirmOnly) {
        const auto& u = units_[(size_t)unit_index];
        battle_spell_paint_area(unit_index, r_code, (int)(int8_t)u.x, (int)(int8_t)u.y);
    }
}

// sub_28ED6 (rows 0/1/2 d0): Fire Arrow/Fire Ball/Fire Blast, Ice Missile/C.Missile/Diamond
// Dust, L.Bolt/D.L.Bolt/T.L.Bolt. 28982(push 1) picks one hostile unit, then
// 28728(3000+1500*k, 20, 2 for row 2 only). Range = 184A4(5B,0x36) + (k==0 ? 5 : 7).
int CombatII::battle_spell_28ed6(int unit_index, int row, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    const int target = battle_spell_pick_single(unit_index, tx, ty, k == 0 ? 5 : 7, 1);
    if (target < 0) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: spell %s target rejected unit=%d tile=(%d,%d)\n",
                    battle_spell_name_ ? battle_spell_name_ : "?",
                    units_[(size_t)unit_index].id, tx, ty);
        return 3;
    }
    battle_spell_announce(unit_index, battle_spell_name_);       // 28982 -> 28889
    if (should_exit_) return 0;
    battle_apply_spell_hit(unit_index, 3000 + 1500 * k, 20,
                           (row == 2) ? 2 : 0, true, true);      // sub_28728 (deferred until driver)
    if (should_exit_) return 0;
    // 12124 + 287AF + 1ED45 run in battle_magic_fx after the driver's NSP playback.
    battle_spell_defer_settle(unit_index);                       // sub_1ED45 after 287AF
    return 0;
}

// sub_29273 (rows 0/1/2 d1): Fire/Ice/T.Blade. 28982(push 0 = ally) picks one unit, then
// ASM 292EA..2942B: 4F460("enchant.ssp",32h) -> 4F4CD(32h) -> element effect
// (204E8 / 5637D / 2262C / 22767 / 229CC) -> 12124(caster) -> 2914A(target).
// Manual casters with code_b > 4 loop back to target selection after the announce (29273
// `cmp byte ptr [esi+5Ch],4; ja loc_292CA`); the AI path skips that loop.
// 2914A sets [15h] = ([15h]&0xF8) | bit (bit = 1/2/4) with enchant duration
// [16h] = word_74488[k+2]. When code_b >= 7 the buff is skipped entirely (2914A
// `cmp byte ptr [eax+5Ch],7; jnb`).
int CombatII::battle_spell_29273(int unit_index, int bit, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    const int target = battle_spell_pick_single(unit_index, tx, ty, k <= 1 ? 5 : 7, 0);
    if (target < 0) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: blade target rejected unit=%d tile=(%d,%d)\n",
                    units_[(size_t)unit_index].id, tx, ty);
        return 3;
    }
    battle_spell_announce(unit_index, battle_spell_name_);       // 29273 -> 28889
    if (should_exit_) return 0;
    // ASM 29273+74: after the manual 28982 pick/announce, `cmp [esi+5Ch],4; ja loc_292CA`
    // reopens the 4A483 target cursor for a caster form above 4. Only the AI path (292C1)
    // skips this check. 28982 clears F0B9C+2 on entry, so clear the target list before 3.
    if (!battle_spell_auto_ && units_[(size_t)unit_index].code_b > 4) {
        battle_target_list_.clear();
        return 3;
    }
    const int q1 = (bit == 1) ? 1 : (bit == 2) ? 8 : 15;         // fire / ice / thunder
    const int r_code = q1 * 3 + k;
    battle_spell_load_ssps(r_code);                              // 4F460 enchant.ssp 32h
    sfx(0x32);                                                   // 4F4CD(32h)
    // 204E8/2262C/22767/229CC also call 4F4CD(32h) inside (5637D does not), matching the
    // original second play. On load failure, keep the cleanup battle_magic_fx used to do.
    if (!battle_fx_driver(r_code, unit_index, tx, ty)) {          // 204E8/5637D/2262C/22767/229CC
        magic_fx_draws_.clear();
        battle_nsp_release();
    }
    if (should_exit_) return 0;
    if ((size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);             // 29411 -> sub_12124(caster)
    auto& tgt = units_[(size_t)target];
    if (tgt.code_b < 7) {                                        // 2914A `cmp [eax+5Ch],7; jnb`
        // ASM 34619..34634: when [15h]&7 is already set, the shipped code still prints the
        // debug text "AI Check! %x", waits for a key with getch_ and then continues.
        if (tgt.combat_flags_15 & 0x07) {
            char dbg[32];
            snprintf(dbg, sizeof(dbg), "AI Check! %x", (unsigned)tgt.combat_flags_15);
            draw_small_text_outlined(0, 0, dbg, 1);              // sub_60944(0,0,1,1)
            video_.present();
            wait_info_dismiss(0x40);                             // call getch_
        }
        tgt.combat_flags_15 = (uint8_t)((tgt.combat_flags_15 & 0xF8) | (bit & 0x07));
        // 2914A: after `add dl,2`, word_74488[dl] -> duration = kAilDuration[k+2]; [16h] is
        // shared by bits 1/2/4.
        const int di = (k + 2 > 4) ? 4 : (k + 2);
        tgt.buff_16 = kAilDuration[di];                          // [16h] = word_74488[k+2]
        // 2914A loc_29230: 8 silhouette frames, colours selected by the bit (the stored word
        // 0/1/2 in the original indexes dword_28332 at 0x00/0x08/0x10), then 12124. [64h] is
        // explicitly 0 during the flash.
        static const uint8_t kEnchantSil[3][8] = {
            {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17},   // bit 1
            {0x1F, 0x1E, 0x1D, 0x1D, 0x1B, 0x1A, 0x19, 0x18},   // bit 2
            {0x0F, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01},   // bit 4
        };
        const int sil = (bit == 1) ? 0 : (bit == 2) ? 1 : 2;
        tgt.anim_frame = 0;                                      // [64h] = 0
        game_timer_set(0x0C);                                    // sub_1033B(0Ch)
        present_cutscene_frame();                                // sub_45559
        for (int f = 0; f < 8 && !should_exit_; ++f) {
            battle_fx_silhouette_13669(target, kEnchantSil[sil][f]);
            battle_fx_commit();                                  // sub_5E9E8
            wait_game_tick();                                    // sub_499E4
        }
        reset_unit_pose(tgt);                                    // sub_12124
    } else if (battle_trace_) {
        fprintf(stderr, "COMBAT: blade skip unit=%d target=%d (code_b>=7)\n",
                units_[(size_t)unit_index].id, tgt.id);
    }
    return 0;
}

// sub_2A1C6 (rows 0/1/2 d5, row 3 d3, row 4 d5, row 6 d6): automatic diamond.
//   Radius = 184A4(5B,0x36) + (2*k+3); kind 4 (Barrier) is 2 smaller and picks allies.
//   kind 0/1/2 = Explosion (25000) / Leopard (20000) / P.Lighting (24000+2000k), p1 = 50,
//     p2 = kind, status 1/2/4 (chance 30, edi = k). kind 3 = Turn Undead (hostile [0Dh]==2
//     dies outright). kind 4 = Barrier: [15h] |= 0xE0, [1Eh] = 0, [1Ch] = word_7448A[k].
//   kind 5 = Dark Zone / Atomic Blast / Amageddon: 30000/70/3.
int CombatII::battle_spell_2a1c6(int unit_index, int kind, int k) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    // The q1 24 wrapper sub_2BBDB and the q1 33 wrapper sub_2BF08 load their SSP before
    // calling 2A1C6, so the load must happen before the target collection / announce /
    // early auto-return as well.
    if (kind == 3) battle_spell_load_ssps(24 * 3 + k);
    if (kind == 4) battle_spell_load_ssps(33 * 3 + k);
    const auto& u = units_[(size_t)unit_index];
    const int cx = (int)(int8_t)u.x, cy = (int)(int8_t)u.y;
    int radius = battle_lookup_184a4(u.combat_type_5b, 0x36) + (2 * k + 3); // 28465 + 2*k+3
    if (kind == 4) radius -= 2;
    const int mode = (kind == 4) ? 0 : 1;                        // 28A97 filter (1201D result)
    const int target_count = battle_spell_diamond(unit_index, cx, cy, radius, mode);
    // Manual 2A1C6 still runs 4A815, announces and returns 1 even when the
    // diamond is empty (4C605 then spends MP/TP). Only the AI target collector
    // fails early with -1 when it has no target.
    if (target_count <= 0 && battle_spell_auto_) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);       // sub_28889
    if (should_exit_) return 0;
    switch (kind) {
        case 0: battle_apply_spell_hit(unit_index, 25000, 50, 0, true, true); break;
        case 1: battle_apply_spell_hit(unit_index, 20000, 50, 1, true, true); break;
        case 2: battle_apply_spell_hit(unit_index, 24000 + 2000 * k, 50, 2, true, true); break;
        case 3: {                                                // Turn Undead (loc_2A36E)
            const int caster_eff = battle_effective_army(u);
            // sub_59675 -> sub_12124 -> target/hostility/[0Dh]==2 -> sub_1DB1D, once per
            // F0648 member. The star runs even for non-undead members. sub_1DB1D's triggers
            // can change F0648, so re-read its size every iteration.
            for (size_t slot = 0; slot < battle_target_list_.size(); ++slot) {
                const int ti = battle_target_list_[slot];
                if (ti < 0 || (size_t)ti >= units_.size()) continue;
                battle_fx_59675(ti);                             // sub_59675 (bstar.nsp)
                if (should_exit_) return 0;
                auto& o = units_[(size_t)ti];
                reset_unit_pose(o);                              // sub_12124
                if (!o.active || o.hp <= 0) continue;
                if (!battle_armies_hostile(caster_eff, battle_effective_army(o),
                                           battle_hostility_inverted_)) continue;      // sub_1201D
                if (o.unit_kind_0d != 2) continue;               // cmp byte ptr [edx+0Dh],2
                play_unit_death(ti, unit_index);                 // sub_1DB1D
                if (should_exit_) return 0;
            }
            // loc_2A3BF/loc_2A4F5: kind 3 returns without 12124(caster).
            return 0;
        }
        case 4: {                                                // Barrier
            // ASM 36176..36196: sub_2690B plays before any target is touched, then
            // sub_12124 resets the caster, then the status loop applies [15h]/[1Eh]/[1Ch].
            (void)battle_fx_driver(33 * 3 + k, unit_index, cx, cy); // sub_2690B / 2690B caller
            if (should_exit_) return 0;
            if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
            for (int ti : battle_target_list_) {
                if (ti < 0 || (size_t)ti >= units_.size()) continue;
                auto& o = units_[(size_t)ti];
                if (!o.active || o.hp <= 0 || o.sprite_type >= 0x12C) continue;
                o.combat_flags_15 = (uint8_t)(o.combat_flags_15 | 0xE0);
                o.combat_flags_1e = 0;
                const int di = (k + 1 > 4) ? 4 : (k + 1);        // word_7448A[k]
                o.buff_1c = kAilDuration[di];                    // [1Ch]
            }
            return 0;
        }
        default: battle_apply_spell_hit(unit_index, 30000, 70, 3, true, true); break;
    }
    if (should_exit_) return 0;
    // 12124 + 287AF + 29437 + 1ED45 run in battle_magic_fx after the driver's NSP playback.
    battle_spell_defer_settle(unit_index);                       // sub_1ED45 after 287AF
    if (kind < 3) {
        const int status = (kind == 2) ? 4 : (kind + 1);
        battle_spell_defer_status(status, 30, k);                // sub_29437 after 287AF
    }
    return 0;
}

// sub_2B1D0 (row 3 d2 Cure / row 6 d0 Confuse): 28B24 manual single target.
//   kind 0: [1Eh] = 0 (clears every status). If the unit was army 1 with gauge FF, not
//   auto-controlled and confused, 196D0 requeues it.
//   kind 1: 28947 roll at 30% -> [1Eh] |= 0x10, [23h] = word_7448C[k]; army 1 with gauge FF
//   is removed from the queue with 19718.
int CombatII::battle_spell_2b1d0(int unit_index, int kind, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    // sub_2BBB7 (Cure) and sub_2BFEA (Confuse) call 4F460 before sub_2B1D0, so the sample
    // is already loaded when sub_25C88 plays 4F4CD(32h) inside the target loop.
    battle_spell_load_ssps((kind == 0 ? 23 : 42) * 3 + k);
    const auto& c = units_[(size_t)unit_index];
    int cx = tx, cy = ty;
    // 2BBB7 (Cure, kind 0) / 2BFEA (Confuse, kind 1) -> 2B1D0 loc_2B27D:
    //   sub_28B24(ecx=5, push k, push kind) = 28540 reach of sub_28465(5), then the 28A97
    //   diamond of radius k around the clicked tile filtered by kind (0 = allies, 1 =
    //   hostiles). 28B24 marks the caster tile when the expectation byte is 0.
    if (!battle_spell_auto_) {
        if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return 3;
        const std::vector<int16_t> reach = battle_spell_range_grid(unit_index, 5, kind == 0);
        if (reach.size() != (size_t)map_w_ * (size_t)map_h_ ||
            reach[(size_t)ty * map_w_ + (size_t)tx] < 0) return 3;
    } else {
        // AI: sub_2B1D0 calls 4258C for Cure and 42743(0x1000) for Confuse, then runs the
        // 28A97 diamond around the collector's chosen tile.
        const int best = (kind == 0)
            ? battle_spell_ai_pick_4258c(unit_index, k, cx, cy)
            : battle_spell_ai_pick_42743(unit_index, 0x1000, k, cx, cy);
        if (best <= 0) return 3;
    }
    if (battle_spell_diamond(unit_index, cx, cy, k, kind == 0 ? 0 : 1) <= 0) return 3; // 28B24 -> eax=-1
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    const int caster_level = (int)c.combat_level_2b;
    for (int target : battle_target_list_) {
        auto& t = units_[(size_t)target];
        if (t.sprite_type >= 0x12C) continue;
        // sub_25C88: 50-frame cure.nsp particle. The original calls it before applying the
        //   status (ecx = target, eax/edx = target type x/y, ebx = k for Cure, k+3 for
        //   Confuse; the frame number is ebx*5 + age/2).
        battle_fx_25c88(target, (int)(int8_t)t.x, (int)(int8_t)t.y,
                        (kind == 1) ? k + 3 : k);
        if (kind == 0) {
            const bool had_confuse = (t.combat_flags_1e & 0x10) != 0;
            const bool ready_unit = battle_effective_army(t) == 1 && t.battle_gauge == 0xFF &&
                                    t.auto_battle == 0;
            t.combat_flags_1e = 0;
            if (had_confuse && ready_unit) {                     // sub_196D0: re-add to queue tail
                if (std::find(battle_ready_queue_.begin(), battle_ready_queue_.end(), target) ==
                    battle_ready_queue_.end())
                    battle_ready_queue_.push_back(target);
            }
        } else {
            const int roll_base = 0x1E + (caster_level - (int)t.combat_level_2b);
            const int chance = roll_base < 10 ? 10 : (roll_base > 70 ? 70 : roll_base); // 28947
            if (combat_rand(100) < chance) {
                t.combat_flags_1e = (uint8_t)(t.combat_flags_1e | 0x10);
                const int di = (k + 2 > 4) ? 4 : (k + 2);
                t.ail_23 = kAilDuration[di];                      // word_7448C[k] (= 74488[k+2])
                if (battle_effective_army(t) == 1 && t.battle_gauge == 0xFF) { // sub_19718
                    battle_ready_queue_.erase(std::remove(battle_ready_queue_.begin(),
                                                          battle_ready_queue_.end(), target),
                                              battle_ready_queue_.end());
                }
            }
        }
    }
    if (!should_exit_ && (size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);                     // 2B1D0 tail sub_12124(caster)
    return 0;
}

// sub_2B391 (row 4 d0..d4,d6): one-shot diamond buff for allies and hostiles.
//   The wrappers pass the duration slot in cx (sub_2BE3B..2BF2F asm: ecx=1/2/3/1/3):
//   bit 0x08/0x10/0x20/0x40 = Power UP/Speed UP/Magic Armor/Bless -> [15h] |= bit,
//   [16h+2*cx] = word_7448A[k] (cx 1 -> +18h, 2 -> +1Ah, 3 -> +1Ch). 0x20 is skipped
//   when 0x40 is already set.
//   bit 0x800 (Silence) -> [1Eh] |= 8, [1Fh+2*cx] = [21h] = word_7448A[k].
//   bit 0x2000 (Curse)  -> [1Eh] |= 0x20, [1Fh+2*cx] = [25h] = word_74488[k].
//   For each target the original plays the effect at the target tile first
//   (261FC/26391/26584/26672/26810/26B1F), then applies the status.
int CombatII::battle_spell_2b391(int unit_index, int bit, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    // Wrapper 4F460(assist-u/assist-d.ssp, 32h) before sub_2B391.
    int q1 = 0;
    switch (bit) {
        case 0x08: q1 = 28; break;
        case 0x10: q1 = 29; break;
        case 0x20: q1 = 30; break;
        case 0x40: q1 = 31; break;
        case 0x800: q1 = 32; break;
        case 0x2000: q1 = 34; break;
        default: break;
    }
    if (q1 != 0) battle_spell_load_ssps(q1 * 3 + k);
    const auto& u = units_[(size_t)unit_index];
    int cx = tx, cy = ty;
    if (cx < 0 || cy < 0 || cx >= (int)map_w_ || cy >= (int)map_h_) {
        cx = (int)(int8_t)u.x; cy = (int)(int8_t)u.y;
    }
    const bool on_hostiles = ((bit & 0x2800) != 0);              // `test byte [var_4+1],28h`
    // 2B391 loc_2B426 -> sub_28B24(ecx=5, push k, push expectation): the 28540 reach is
    // sub_28465(5), and the affected area is the 28A97 diamond of radius k (the pushed k),
    // not the whole reach. The caster tile is marked for the buff family (expectation 0).
    if (!battle_spell_auto_) {
        const std::vector<int16_t> reach = battle_spell_range_grid(unit_index, 5, !on_hostiles);
        const size_t ci = (size_t)cy * (size_t)map_w_ + (size_t)cx;
        if (reach.size() != (size_t)map_w_ * (size_t)map_h_ || ci >= reach.size() ||
            reach[ci] < 0) return 3;
    } else {
        // AI: sub_2B391 calls 42743(bit,k) and then 28A97 around the chosen tile.
        if (battle_spell_ai_pick_42743(unit_index, bit, k, cx, cy) <= 0) return 3;
    }
    const int radius = (k < 0) ? 0 : k;
    if (battle_spell_diamond(unit_index, cx, cy, radius, on_hostiles ? 1 : 0) <= 0) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    const int di = (k < 0) ? 0 : (k > 4 ? 4 : k);
    const int di_a = (di + 1 > 4) ? 4 : di + 1;              // word_7448A[i] = T[i+1]
    for (int ti : battle_target_list_) {
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& o = units_[(size_t)ti];
        if (!o.active || o.hp <= 0 || o.sprite_type >= 0x12C) continue;
        const int ux = (int)(int8_t)o.x, uy = (int)(int8_t)o.y;
        switch (bit) {
            case 0x08: {                                           // loc_2B4B2 Power UP
                battle_fx_261fc(unit_index, ux, uy, k);
                if (should_exit_) return 0;
                o.combat_flags_15 = (uint8_t)(o.combat_flags_15 | 0x08);
                o.buff_18 = kAilDuration[di_a];                    // cx=1 -> [18h] = word_7448A[k]
                break;
            }
            case 0x10: {                                           // loc_2B4CA Speed UP
                battle_fx_26391(unit_index, ux, uy, k);
                if (should_exit_) return 0;
                o.combat_flags_15 = (uint8_t)(o.combat_flags_15 | 0x10);
                o.buff_1a = kAilDuration[di_a];                    // cx=2 -> [1Ah] = word_7448A[k]
                break;
            }
            case 0x20:                                             // loc_2B4E2 Magic Armor
                if (o.combat_flags_15 & 0x40) continue;            // `test byte [ecx+15h],40h`
                battle_fx_26584(unit_index, ux, uy, k);
                if (should_exit_) return 0;
                o.combat_flags_15 = (uint8_t)(o.combat_flags_15 | 0x20);
                o.buff_1c = kAilDuration[di_a];                    // cx=3 -> [1Ch] = word_7448A[k]
                break;
            case 0x40: {                                           // loc_2B504 Bless
                battle_fx_26672(unit_index, ux, uy, k);
                if (should_exit_) return 0;
                o.combat_flags_15 = (uint8_t)(o.combat_flags_15 | 0x40);
                o.buff_1c = kAilDuration[di_a];                    // cx=3 -> [1Ch] = word_7448A[k]
                break;
            }
            case 0x800: {                                          // loc_2B558 Silence
                battle_fx_26810(unit_index, ux, uy, k);
                if (should_exit_) return 0;
                o.combat_flags_1e = (uint8_t)(o.combat_flags_1e | 0x08);
                o.ail_21 = kAilDuration[di_a];                     // cx=1 -> [1Fh+2] = [21h]
                break;
            }
            case 0x2000: {                                         // loc_2B58F Curse
                battle_fx_26b1f(unit_index, ux, uy, k);
                if (should_exit_) return 0;
                o.combat_flags_1e = (uint8_t)(o.combat_flags_1e | 0x20);
                o.ail_25 = kAilDuration[di];                       // cx=3 -> [1Fh+6] = [25h]
                break;
            }
            default: break;
        }
    }
    if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
    return 0;
}

// sub_2B9C8 (row 3 d0 Heal): 2AE44 picks one target (ally or hostile undead) ->
//   2ACCB((k+1)*5000, 30). Range = 184A4(5B, 0x36) + (k == 0 ? 5 : 7).
int CombatII::battle_spell_2b9c8(int unit_index, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    const int target = battle_spell_pick_single(unit_index, tx, ty, k <= 1 ? 5 : 7, 2, true);
    if (target < 0) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    // ASM 38156..38195: 4F460(heal.ssp, 32h) -> 2476E / 25047(0/1) -> 12124(caster) ->
    // 2ACCB. The effect runs before the caster pose reset and before the heal numbers.
    const int r_code = 21 * 3 + k;
    const int fx_tx = (int)(int8_t)units_[(size_t)target].x;
    const int fx_ty = (int)(int8_t)units_[(size_t)target].y;
    battle_spell_load_ssps(r_code);                              // 4F460("heal.ssp", 32h)
    (void)battle_fx_driver(r_code, unit_index, fx_tx, fx_ty);     // sub_2476E / sub_25047
    if (should_exit_) return 0;
    if ((size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);             // sub_12124 before 2ACCB
    battle_spell_heal_2accb(unit_index, (k + 1) * 5000, 0x1E);
    return 0;
}

// sub_2BA8E (row 3 d1 Wide Heal): 2B031 manual centre -> 2AF53 heals allies
//   ([0Dh] != 2) with dword_2840A[k] = 5000/8000/12000, p1 = 30, then 2AFE0 damages
//   undead ([0Dh] == 2) with dword_2840A[k+2] = 12000/15000/18000, p1 = 30.
//   Reach = 184A4(5B, 0x36) + 5; the 2AF53/2AFE0 area radius is the pushed k+2.
int CombatII::battle_spell_2ba8e(int unit_index, int k, int tx, int ty) {
    static constexpr int kWide[3] = {5000, 8000, 12000};   // dword_2840A (only 3 dwords copied)
    const int wk = (k < 0) ? 0 : (k > 2 ? 2 : k);
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return 3;
    // 2B031 manual loc_2B0D4: sub_28465(5) after the 28540 grid; 4A483 only returns tiles
    // with 13CBD >= 0. The handler also marks the caster tile (13D02) unconditionally.
    // The AI branch takes sub_42375's centre as-is (only its 49ADF <= 10h final check).
    if (!battle_spell_auto_) {
        const std::vector<int16_t> reach = battle_spell_range_grid(unit_index, 5, true);
        if (reach.size() != (size_t)map_w_ * (size_t)map_h_ ||
            reach[(size_t)ty * map_w_ + (size_t)tx] < 0) return 3;
    }
    // 2B031 stores sub_28465(5) for the 4A483 reach, but the value it passes to
    // 2AF53/2AFE0 is its pushed arg0 (k+2), not the reach. 2BA8E's later 2AFE0
    // pass also adds 2 to the saved k, so the area never includes 184A4.
    const int radius = wk + 2;
    // 2B031/2BA8E use two separate F0648 passes: 2AF53 (non-hostile, non-undead) first,
    // then 2BA8E clears the count and runs 2AFE0 (all undead). 2ACCB consumes the
    // current F0648 list, so each pass is healed before the next collection.
    const int friends = battle_spell_diamond(unit_index, tx, ty, radius, 0, false, true);
    int undead = 0;
    if (friends == 0) {
        // 2B031 checks the undead pass when no ally was found; 2BA8E reuses that list.
        undead = battle_spell_diamond(unit_index, tx, ty, radius, -1, true);
        if (undead == 0) return 3;
    }
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    // ASM 38245..38278: 4F460(heal.ssp, 32h) -> 25254/253DC/25591(centre tile) ->
    // 12124(caster) -> ally 2ACCB -> 2AFE0 undead -> undead 2ACCB.
    const int r_code = 22 * 3 + wk;
    battle_spell_load_ssps(r_code);                              // 4F460("heal.ssp", 32h)
    (void)battle_fx_driver(r_code, unit_index, tx, ty);          // sub_25254/253DC/25591
    if (should_exit_) return 0;
    // ASM 38222..38233: only 3 dwords of dword_2840A are copied, and both the ally heal
    // and the undead damage use arr[k] (the original has no upper 3 values).
    reset_unit_pose(units_[(size_t)unit_index]);   // 2BA8E calls 12124 before either 2ACCB
    if (friends > 0) {
        battle_spell_heal_2accb(unit_index, kWide[wk], 0x1E);
        if (should_exit_) return 0;
        // 2BA8E clears the count before its own 2AFE0 pass, exactly as 38276.
        battle_target_list_.clear();
        undead = battle_spell_diamond(unit_index, tx, ty, radius, -1, true);
    }
    if (undead > 0) battle_spell_heal_2accb(unit_index, kWide[wk], 0x1E);
    return 0;
}

// sub_2BC3B (row 3 d5 Revible): picks a same-side corpse from the corpse list (137E7)
//   and raises it in the front tile. HP/MP = 30%/60%/100% for k 0/1/2
//   (2BC3B loc_2BD55/2BD91/2BDC1). An empty or unreachable tile re-selects.
int CombatII::battle_spell_2bc3b(int unit_index, int k) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    const int ci = battle_corpse_take(unit_index, false);        // sub_137E7(legion)
    if (ci < 0) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: revible unit=%d no corpse\n", units_[(size_t)unit_index].id);
        return 4;
    }
    const auto& caster = units_[(size_t)unit_index];
    int nx = (int)(int8_t)caster.x, ny = (int)(int8_t)caster.y;
    switch (caster.facing & 3) {                                 // sub_49ABC
        case 0: ++ny; break;
        case 1: --nx; break;
        case 2: --ny; break;
        default: ++nx; break;
    }
    std::vector<int> grid;
    battle_ai_169d7_reset(unit_index, grid);                     // sub_169D7
    if (battle_ai_wc5_diff_read(grid, nx, ny) != -1) return 4;    // sub_13CBD
    if (battle_unit_index_at(nx, ny) >= 0) return 4;              // sub_11DB2
    battle_spell_announce(unit_index, battle_spell_name_);        // sub_28889
    if (should_exit_ || (size_t)unit_index >= units_.size()) return 0;
    // 2BC3B: heal.ssp + sun2.ssp -> sub_59A70(revible.nsp). The original plays this
    //   before placing the unit ([0]/[1]/[60h] are written after the effect ends).
    battle_ssp_play("heal.ssp", 0x32);                            // 4F460(32h)
    battle_ssp_play("sun2.ssp", 0x33);                            // 4F460(33h)
    battle_fx_59a70(unit_index, ci);                              // sub_59A70(eax=caster, edx=revived)
    if (should_exit_) return 0;
    auto& z = units_[(size_t)ci];
    z.active = true;
    z.x = (int8_t)nx; z.y = (int8_t)ny;
    z.stored_77.reset();
    z.linked_class = -1;
    const int pct = (k >= 2) ? 100 : (k == 1 ? 60 : 30);
    const int hp_raw = battle_max_hp_raw(z) * pct / 100;          // [48h] = [4Ch]*pct/100
    z.hp = hp_raw <= 0 ? 0 : (hp_raw + 99) / 100;
    z.hp_deficit = z.hp * 100 - hp_raw;
    z.combat_mp_50 = (uint16_t)((int)z.combat_mp_max_52 * pct / 100); // [50h]
    reset_unit_pose(z);                                          // sub_12124
    battle_wc1_occupancy_preserve_or_close("revible");            // sub_11E04
    present_cutscene_frame();                                    // sub_45559
    if (battle_trace_)
        fprintf(stderr, "COMBAT: revible unit=%d corpse=%d id=%d at=(%d,%d) hp=%d pct=%d\n",
                caster.id, ci, z.id, nx, ny, z.hp, pct);
    return 0;
}

// sub_19600: items exempt from unequip/destroy (0x16, 0x19, 0x1A, 0x1D, 0x20..0x24, 0x3C, 0x46,
// 0x67, 0x78).
static bool battle_item_protected_19600(int id) {
    if (id == 0x16) return true;
    if (id >= 0x19 && id <= 0x1A) return true;
    if (id == 0x1D) return true;
    if (id >= 0x20 && id <= 0x24) return true;
    if (id == 0x3C) return true;
    if (id == 0x46) return true;
    if (id == 0x67) return true;
    return id == 0x78;
}

// sub_2C00E (row 6 d1 Melt Item): 28982/42A1D picks one hostile, then announce ->
//   4F460("assist-d.ssp",32h) -> 204E8(F0648[0] target x/y, 0Bh, repeat k+1) -> 1/(8>>k)
//   roll -> destroys one item. Check order [5Eh] -> [5Fh] -> [5Dh] -> [5Ah] -> [5Bh];
//   [5A/5B/5D] roll back stat bonuses with 18262. On every post-selection path, 12124
//   resets the caster.
int CombatII::battle_spell_2c00e(int unit_index, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    const int target = battle_spell_pick_single(unit_index, tx, ty, 5, 1);
    if (target < 0) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    const int r_code = 43 * 3 + k;
    const int fx_tx = (int)(int8_t)units_[(size_t)target].x;
    const int fx_ty = (int)(int8_t)units_[(size_t)target].y;
    battle_spell_load_ssps(r_code);                              // 4F460("assist-d.ssp", 32h)
    (void)battle_fx_driver(r_code, unit_index, fx_tx, fx_ty);     // sub_204E8(ebx=0Bh, repeat k+1)
    if (should_exit_) return 0;
    auto& o = units_[(size_t)target];
    if (combat_rand(8 >> k) != 0) {                              // `mov eax,8; sar eax,cl; 499BD`
        if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
        return 0;
    }
    bool destroyed = false;
    int destroyed_item = 0;
    auto take = [&](uint8_t& slot, int slot_kind) {
        if (destroyed || slot == 0) return;
        if (battle_item_protected_19600((int)slot)) return;
        if (slot_kind == 2) battle_form_18262(o, 2);             // [5Dh]
        else if (slot_kind == 0) battle_form_18262(o, 0);        // [5Ah]
        else if (slot_kind == 1) battle_form_18262(o, 1);        // [5Bh]
        destroyed_item = (int)slot;
        slot = 0;
        destroyed = true;
    };
    take(o.inv_5e, -1);                                          // [5Eh]
    take(o.inv_5f, -1);                                          // [5Fh]
    take(o.combat_type_5d, 2);                                   // [5Dh]
    take(o.combat_type_5a, 0);                                   // [5Ah]
    take(o.combat_type_5b, 1);                                   // [5Bh]
    if (destroyed) {
        // ASM 38889..38930: 184CA yields the destroyed item name, then an icon is drawn
        // with sub_5E048(x, 5Ch, "[%s] ..."). Deviation: the port puts the name in the
        // label instead of the icon popup (sub_5F3FD / EFDB4 table).
        std::string iname_raw;
        if (!battle_lookup_table_.empty() && destroyed_item >= 1) {
            const size_t off = ((size_t)destroyed_item - 1) * 66 + 1;
            for (size_t k = off; k < battle_lookup_table_.size() && battle_lookup_table_[k] != 0; ++k)
                iname_raw.push_back((char)battle_lookup_table_[k]);
        }
        const std::string label = iname_raw.empty() ? std::string("Melt Item!")
                                                    : ("[" + Font::johab_to_utf8(iname_raw) + "]");
        battle_unit_label(unit_index, label.c_str());
        if (battle_trace_)
            fprintf(stderr, "COMBAT: melt unit=%d target=%d item=%d (sub_2C00E)\n",
                    units_[(size_t)unit_index].id, o.id, destroyed_item);
    }
    if (!should_exit_ && (size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
    return 0;
}

// sub_2C28F (row 6 d2 Death): 28982/42A1D picks one hostile, then announce -> death1/death2
//   SSP -> 26C9A(target tile, k) -> 1/(8>>k) roll -> sprite < 0x12C and [43h] < 32 gate ->
//   1DB1D death -> 12124(caster). The effect therefore plays while the target is still alive.
int CombatII::battle_spell_2c28f(int unit_index, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    const int target = battle_spell_pick_single(unit_index, tx, ty, 5, 1);
    if (target < 0) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    const int r_code = 44 * 3 + k;
    const int fx_tx = (int)(int8_t)units_[(size_t)target].x;
    const int fx_ty = (int)(int8_t)units_[(size_t)target].y;
    battle_spell_load_ssps(r_code);                              // 4F460 death1.ssp/death2.ssp
    (void)battle_fx_driver(r_code, unit_index, fx_tx, fx_ty);     // sub_26C9A
    if (should_exit_) return 0;
    const auto& o = units_[(size_t)target];
    if (combat_rand(8 >> k) == 0 && o.sprite_type >= 0 && o.sprite_type < 0x12C &&
        (int)o.combat_value_43 < 0x32) {
        play_unit_death(target, unit_index);                     // sub_1DB1D
        if (should_exit_) return 0;
    }
    if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
    return 0;
}

// sub_2C36A + sub_2B5C4 (row 6 d3 Soul Recall): checks sub_113DD corpse list first,
//   builds sub_29C5A E8F46 grid (14300(0Ch)+14032+143F3), removes old summons, then raises
//   one corpse per valid front/side tile with regen/summon.ssp + 272AD + 11E04 + 4F4CD(33h).
int CombatII::battle_spell_2c36a(int unit_index, int k) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    // sub_113DD(dword_D6620, dword_D6624): return -1 immediately when the corpse list is empty.
    const bool has_corpse = battle_has_corpse_record(units_);
    if (!has_corpse) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: soul recall unit=%d no corpse (113DD == 0 -> -1)\n",
                    units_[(size_t)unit_index].id);
        return 4;
    }
    const int count = std::min(std::max(k + 1, 1), 3);           // 29C5A count = edx+1
    const int facing = (int)units_[(size_t)unit_index].facing & 3;
    // sub_29C5A (ASM 35546-35623): build the marked E8F46 placement grid (see
    // battle_summon_grid_paint): 0x3E8 on the valid direction tiles, then the radius-3
    // diamond rewrites 0x3E8 -> 1 and all other diamond tiles -> -1. sub_2C36A's
    // 3-iteration loop therefore only raises at most `count` corpses. The grid is also
    // assigned to battle_range_e8_ (the manual confirm shows the same marked grid).
    int dirs[3] = {facing, (facing + 1) & 3, (facing + 3) & 3};  // 29C5A var_C[0..2]
    std::vector<int> grid = battle_summon_grid_paint(unit_index, false, count);
    battle_range_e8_from_grid(grid);
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    battle_remove_old_summons(unit_index);                       // sub_29EE4
    if (should_exit_ || (size_t)unit_index >= units_.size()) return 0;
    const int ux = (int)(int8_t)units_[(size_t)unit_index].x;
    const int uy = (int)(int8_t)units_[(size_t)unit_index].y;
    int raised = 0;
    for (int i = 0; i < count && !should_exit_; ++i) {          // 29C5A sets other r<=3 tiles to -1
        int nx = ux, ny = uy;
        switch (dirs[i]) {                                       // sub_49ABC
            case 0: ++ny; break;
            case 1: --nx; break;
            case 2: --ny; break;
            default: ++nx; break;
        }
        if (battle_unit_index_at(nx, ny) >= 0) continue;         // sub_11DB2
        if (battle_ai_wc5_diff_read(grid, nx, ny) < 0) continue;  // sub_13CBD
        const int ci = battle_corpse_take(unit_index, true);      // sub_137E7(al=0): random corpse
        if (ci < 0) break;
        auto& z = units_[(size_t)ci];
        auto& c = units_[(size_t)unit_index];
        z.active = true;
        z.x = (int8_t)nx; z.y = (int8_t)ny;
        z.unit_kind_0d = 2;                                      // [0Dh]=2
        z.id = 0xFF;                                             // [0Fh]=0xFF
        z.item_use_12 = (uint8_t)((unsigned)c.id + 10u);         // [12h]=[0Fh]+0Ah
        z.army = c.army; z.memory_army = c.memory_army;          // [0Eh]
        z.battle_list_membership_modeled = c.battle_list_membership_modeled;
        z.facing = c.facing;                                     // [63h]
        z.anim_frame = 3;                                        // [64h]=3
        z.combat_flags_14 = 0;                                   // [14h]=0
        z.flying = false;
        z.combat_mp_50 = 0;                                      // [50h]=0
        z.battle_gauge = 0;                                      // [56h]=0
        z.combat_acc57 = 0;                                      // [57h]=0
        z.ai_field_81 = 0;                                       // [81h]=0
        z.ai_mode = (int8_t)0xFF;                                // [82h]=0xFF
        z.ai_field_7f = 0;                                       // [7Fh]=0
        z.ai_field_80 = 0xFF;                                    // [80h]=0xFF
        z.combat_flags_1e = 0;
        if (battle_effective_army(c) == 1) z.auto_battle = 2;    // [0Eh]==1 -> [83h]=2
        z.hp = z.max_hp; z.hp_deficit = z.max_hp_deficit;        // [48h]=[4Ch]
        z.stored_77.reset();
        z.linked_class = -1;
        z.walk_off_x = z.walk_off_y = 0;
        z.knock_dx = z.knock_dy = 0;
        z.list_seq = battle_next_list_seq();                     // sub_1134F
        // sub_2B5C4: unk_E502D[type] = FFh, then sub_1198D allocates a fresh slot and
        // [60h] = slot; sub_6104A(2) + sub_100F2 recolor its 44 frames with LUT page 2.
        // sub_2B5C4 restores the type's tag afterwards, so other units of this type keep
        // the original slot and colors.
        const int soul_slot = battle_image_slot_force_new();
        z.slot_hint = soul_slot;                                 // [60h]
        battle_slot_recolor(soul_slot);
        z.occupancy_hp_known = true;
        battle_ssp_play("regen.ssp", 0x32);                      // 4F460("regen.ssp", 32h)
        battle_ssp_play("summon.ssp", 0x33);                     // 4F460("summon.ssp", 33h)
        battle_fx_272ad(unit_index, nx, ny, 0);                  // sub_272AD
        if (should_exit_) return 0;
        battle_wc1_occupancy_preserve_or_close("soul recall");   // sub_11E04
        sfx(0x33);                                               // sub_4F4CD(33h) summon.ssp
        ++raised;
        if (battle_trace_)
            fprintf(stderr, "COMBAT: soul recall unit=%d corpse=%d at=(%d,%d) (sub_2B5C4)\n",
                    units_[(size_t)unit_index].id, ci, nx, ny);
    }
    if (!should_exit_ && (size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);             // sub_12124(caster)
    if (battle_trace_)
        fprintf(stderr, "COMBAT: soul recall done unit=%d raised=%d/3 count=%d\n",
                units_[(size_t)unit_index].id, raised, count);
    return 0;
}

// sub_2C468 (row 6 d4 DNA Change): 28982/42743 picks one hostile. Only when the gate
//   (sprite < 0x12C, neither status 0x20 nor 0x40 set) passes does it run
//   4F460("assist-d.ssp",32h) -> 275A4(dna.nsp) and then apply [1Eh] |= 0x40,
//   release [60h], slot 64h and [25h] = word_7448C[k]. 12124(caster) runs either way.
int CombatII::battle_spell_2c468(int unit_index, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    int target = -1;
    if (battle_spell_auto_) {
        // sub_2C468 -> sub_42743(0x4000, k=0): the chosen tile's occupant is the victim.
        int cx = 0, cy = 0;
        if (battle_spell_ai_pick_42743(unit_index, 0x4000, 0, cx, cy) <= 0) return 3;
        target = battle_unit_index_at(cx, cy);
        if (target >= 0) battle_spell_add_target(target);      // sub_28596 in the AI branch too
    } else {
        target = battle_spell_pick_single(unit_index, tx, ty, 5, 1);
    }
    if (target < 0) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);
    if (should_exit_) return 0;
    auto& o = units_[(size_t)target];
    if (o.sprite_type >= 0 && o.sprite_type < 0x12C &&
        !(o.combat_flags_1e & 0x20) && !(o.combat_flags_1e & 0x40)) {
        const int r_code = 46 * 3 + k;
        const int fx_tx = (int)(int8_t)o.x, fx_ty = (int)(int8_t)o.y;
        battle_spell_load_ssps(r_code);                          // 4F460("assist-d.ssp", 32h)
        (void)battle_fx_driver(r_code, unit_index, fx_tx, fx_ty); // sub_275A4 (target still untransformed)
        if (should_exit_) return 0;
        o.combat_flags_1e = (uint8_t)(o.combat_flags_1e | 0x40);
        // ASM 39170-39181: `or [1Eh],40h` then sub_119B6([+60h]) then `[60h] = 64h`.
        battle_image_slot_release(o.slot_hint);
        o.slot_hint = 0x64;                                      // [60h]=64h
        const int di = (k + 2 > 4) ? 4 : (k + 2);
        o.ail_25 = kAilDuration[di];                             // [25h] = word_7448C[k]
    }
    if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
    return 0;
}

// sub_2C566 (row 6 d5 Black Hole): 28B24 centre (clicked tile), radius 184A4+5, hostile
//   roster. Each unit dies when the 1/(8>>k) roll, sprite < 0x12C and [43h] < 32 pass.
int CombatII::battle_spell_2c566(int unit_index, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return 3;
    // 2C566: 28B24(ecx=5, push k+3, push 1). The 4A483 cursor is gated by the 28540 grid.
    // The AI branch takes sub_419F1's centre as-is (only its 49ADF <= 10h final check).
    if (!battle_spell_auto_) {
        const std::vector<int16_t> reach = battle_spell_range_grid(unit_index, 5, false);
        if (reach.size() != (size_t)map_w_ * (size_t)map_h_ ||
            reach[(size_t)ty * map_w_ + (size_t)tx] < 0) return 3;
    }
    // 2C566: 28B24 push radius = k+3 (unlike 2k+3 in 2A1C6).
    if (battle_spell_diamond(unit_index, tx, ty, k + 3, 1) <= 0) return 3;
    battle_spell_announce(unit_index, battle_spell_name_);       // 28B24 -> sub_28889
    if (should_exit_) return 0;
    // loc_2C5A2 (ASM 39215-39231): the handler itself runs 4F460("b-hole.ssp", 32h), then
    // 4F460("bolt3.ssp", 33h), then sub_26E1F, and only after that 12124 and the 1DB1D
    // death loop. battle_cast_magic must not run battle_magic_fx for q1 47 as well.
    const int r_code = 47 * 3 + k;
    battle_spell_load_ssps(r_code);
    // sub_2C566 ignores sub_26E1F's result and falls through to 12124 + the 1DB1D loop, so a
    // missing b_hole.nsp plays no effect here (no generic caster->target interpolation).
    (void)battle_fx_driver(r_code, unit_index, tx, ty);
    if (should_exit_) return 0;
    reset_unit_pose(units_[(size_t)unit_index]);                 // sub_12124 before the loop
    for (size_t slot = 0; slot < battle_target_list_.size(); ++slot) {
        const int ti = battle_target_list_[slot];
        // ASM loc_2C5E5: 499BD(8>>k) is called for EVERY slot before the [61h]/[43h]
        // checks, and neither live HP nor [active] is tested.
        if (combat_rand(8 >> k) != 0) continue;
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        const auto& o = units_[(size_t)ti];
        if (o.sprite_type < 0 || o.sprite_type >= 0x12C) continue;
        if ((int)o.combat_value_43 >= 0x32) continue;
        play_unit_death(ti, unit_index);                         // sub_1DB1D
        if (should_exit_) return 0;
    }
    return 0;
}

// sub_29514 (row 0/1/2 d2): Fire Field / Ice Fog / E.Field.
//   ASM: dx = k (level), bx = row (0/1/2 - sub_2B75A/2B848/2B919 pass 0/1/2).
//   bx == 1 (Ice Fog) -> 22AF9(icewind/icestor/icetypho) with 1000 damage.
//   Otherwise -> dx branch k0 = 20620(f_field) / k1 = 2095A / k2 = 20DDF(energy_f) with
//   2000 damage. Collection: k == 1 uses the 9x3 slab of sub_28C8A (1A452 count=9 rows=3),
//   otherwise 28B24 -> 28A97 diamond of radius k+3. Range = 184A4 + (k == 1 ? 5 : k+5).
//   28728(edx=base, ebx=0x1E, ecx=bx) and 29437(edx=bx==2?4:bx+1, ebx=0x32, ecx=k).
int CombatII::battle_spell_field(int unit_index, int g, int k, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    auto& u = units_[(size_t)unit_index];
    const int bx = g;                                   // SCE row = ebx of sub_2B75A/848/919
    const int sel = (bx == 2) ? 4 : bx + 1;             // loc_296D2/loc_296FE
    // ASM 29552/295DA: collection radius = k+3, reach = sub_28465(=184A4[5Bh][36]) + (k+5).
    // ASM 2952C: k == 1 goes through sub_28C8A(ecx=5), so only +5 is added
    //   (28C8A var_10 = 5 -> 28465).
    // The AI branch takes sub_419F1/sub_41BF5's centre as-is (only their 49ADF <= 10h check).
    if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return 3;
    if (!battle_spell_auto_) {
        // 29514 -> 28C8A(ecx=5) / 28B24(ecx=k+5): 4A483 accepts only tiles of the 28540 grid.
        const std::vector<int16_t> reach = battle_spell_range_grid(unit_index, k == 1 ? 5 : k + 5, false);
        if (reach.size() != (size_t)map_w_ * (size_t)map_h_ ||
            reach[(size_t)ty * map_w_ + (size_t)tx] < 0) {
            if (battle_trace_) fprintf(stderr, "COMBAT: field epicenter rejected unit=%d tile=(%d,%d)\n", u.id, tx, ty);
            return 3;
        }
    }
    battle_target_list_.clear();                                 // 28C8A/28A97 clear F0648
    auto add_victim = [&](int vx, int vy) {
        if (vx < 0 || vy < 0 || vx >= (int)map_w_ || vy >= (int)map_h_) return;
        const int oi = battle_unit_index_at(vx, vy);
        if (oi < 0 || (size_t)oi >= units_.size()) return;
        // 29514 AI k!=1 path: sub_11EE4 clears the caster occupancy before sub_28A97, so
        // the caster is never a victim even when hostility is inverted. k==1 (28C8A)
        // does not clear it.
        if (battle_spell_auto_ && k != 1 && oi == unit_index) return;
        const auto& other = units_[(size_t)oi];
        if (!battle_armies_hostile(battle_effective_army(u), battle_effective_army(other),
                                   battle_hostility_inverted_)) return;
        battle_spell_add_target(oi);                              // sub_28596
    };
    if (k == 1) {
        // sub_29514 local 2953E -> sub_28C8A: build a 3-row x 9-column slab around the
        //   clicked tile. 28C8A starts at +/-4 columns and row 0, while sub_1A452(push 3,
        //   ecx=9) steps back (row length - 1) per row, giving an axis-aligned 9x3 slab.
        //   Rows advance along the caster facing, the first row being the clicked row.
        int fx = 0, fy = 0;
        switch (u.facing & 3) {
            case 0: fy = 1; break;      // south
            case 1: fx = -1; break;     // west
            case 2: fy = -1; break;     // north
            default: fx = 1; break;     // east
        }
        const int px = -fy, py = fx;
        for (int row = 0; row < 3; ++row) {
            const int cx = tx + fx * row, cy = ty + fy * row;
            for (int w = -4; w <= 4; ++w) add_victim(cx + px * w, cy + py * w);
        }
        if (battle_target_list_.empty()) {
            if (battle_trace_) fprintf(stderr, "COMBAT: field slab empty unit=%d tile=(%d,%d)\n", u.id, tx, ty);
            return 3;                                        // 28C8A -> eax=-1
        }
    } else {
        // 28B24 -> 28A97: Manhattan diamond of radius k+3 around the clicked tile.
        const int rad = k + 3;
        for (int dy = -rad; dy <= rad; ++dy) {
            const int half = rad - (dy < 0 ? -dy : dy);
            for (int dx = -half; dx <= half; ++dx) add_victim(tx + dx, ty + dy);
        }
        if (battle_target_list_.empty()) {
            if (battle_trace_) fprintf(stderr, "COMBAT: field diamond empty unit=%d tile=(%d,%d)\n", u.id, tx, ty);
            return 3;                                        // 28B24 loops back to 4A483
        }
    }
    battle_spell_announce(unit_index, battle_spell_name_);        // 29514 -> sub_28889
    // loc_2963E(7D0h) / loc_296A1(3E8h) - only Ice Fog (bx == 1) uses 1000.
    battle_apply_spell_hit(unit_index, bx == 1 ? 1000 : 2000, 0x1E, bx, true, true);
    // 12124 + 287AF + 29437 + 1ED45 run in battle_magic_fx after the driver's NSP playback.
    battle_spell_defer_settle(unit_index);                       // sub_1ED45 after 287AF
    battle_spell_defer_status(sel, 0x32, k);                     // sub_29437 after 287AF
    if (battle_trace_) fprintf(stderr, "COMBAT: field done unit=%d victims=%zu\n",
                                units_[(size_t)unit_index].id, battle_target_list_.size());
    return 0;
}

// sub_29722 (row 0/1/2 d3): Fire Gazer / Diamond Fist / E.Wave. Frontal cone of the
//   caster (k 0/1/2). dx = k (level), bx = row (0/1/2). Damage =
//   dword_28352 word table {15000,10000,12000}[bx] (`mov ecx,[esp+1Eh]>>16` = bx,
//   `mov edx,[esp+ecx*2+6]>>16`).
//   28728(ebx=0x1E, ecx=bx) and 29437(edx=bx==2?4:bx+1, ebx=0x1E, ecx=k).
int CombatII::battle_spell_wave(int unit_index, int g, int k, int tx, int ty,
                                bool play_visual, bool* out_had_targets) {
    (void)tx; (void)ty;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    auto& u = units_[(size_t)unit_index];
    const int bx = g;
    const int sel = (bx == 2) ? 4 : bx + 1;             // loc_29968/loc_299AE
    battle_target_list_.clear();                        // 29722: dword_F0B9C+2 = 0
    for (const auto& cell : battle_spell_wave_tiles(unit_index, k)) {
        const int vx = cell.first, vy = cell.second;
        if (vx < 0 || vy < 0 || vx >= (int)map_w_ || vy >= (int)map_h_) continue;
        const int oi = battle_unit_index_at(vx, vy);
        if (oi < 0 || (size_t)oi >= units_.size()) continue;
        const auto& other = units_[(size_t)oi];
        // 29722 loc_29844: after 11DB2/1201D, append when sub_28596 passes
        // (active + [15h]&80h + [5Ch]<7 + no duplicate).
        if (!battle_armies_hostile(battle_effective_army(u), battle_effective_army(other),
                                   battle_hostility_inverted_)) continue;
        battle_spell_add_target(oi);
    }
    if (out_had_targets) *out_had_targets = !battle_target_list_.empty();
    // sub_29722 only fails on an empty list in the auto branch (dword_74492 == 1); the
    // manual branch fails only on a sub_4A815 cancel, so an empty list still casts.
    if (battle_target_list_.empty() && battle_spell_auto_) return 4; // 29722 loc_2976F -> -1
    battle_spell_announce(unit_index, battle_spell_name_);       // 29722 -> sub_28889
    if (should_exit_) return 0;
    if (play_visual) {
        // AI F13D8 has no separate battle_magic_fx call: run the original row-3 handler's
        // 21114/2132B/215FE limb here, after the announcement and before damage.
        // The wrapper's 4F460 SSP load (2B79C/2B86C/2B95B) already ran before sub_29722
        // started (begin_magic_aim / battle_ai_cast_spell / the 43CF0 5B call site).
        const int r_code = g * 21 + 9 + k; // wave row is d=3 (q1 3/10/17)
        battle_fx_driver(r_code, unit_index, (int)(int8_t)u.x, (int)(int8_t)u.y);
        if (should_exit_) return 0;
    }
    static constexpr int kWaveDamage[3] = { 15000, 10000, 12000 };
    battle_apply_spell_hit(unit_index, kWaveDamage[bx < 0 ? 0 : (bx > 2 ? 2 : bx)], 0x1E, bx,
                           play_visual);
    if (should_exit_) return 0;
    if ((size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);             // sub_12124 before 287AF
    if (play_visual) battle_spell_pace_287af();                  // 287AF before 29437
    battle_spell_status_29437(unit_index, sel, 0x1E, k);
    battle_spell_1ed45_targets(unit_index);                      // sub_1ED45
    if (battle_trace_) fprintf(stderr, "COMBAT: wave done unit=%d victims=%zu\n",
                                units_[(size_t)unit_index].id, battle_target_list_.size());
    return 0;
}

// ==== Spell effects (sub_4F460 SSP / sub_1FEA4 NSP / sub_287AF / sub_5EE51) ====
// The original handler (1) loads and plays MAGICSPR\<spell>.ssp into the sound slot via
// 4F460, (2) has a driver (2016A/203CC/22172/.../inside 2A1C6) put the <spell>.nsp frames
// into the table with 1FEA4 and drop the timer period to 3 so each frame draws with
// (454B3+5E9E8) and waits with 499E4, then (3) runs 287AF for 24 frames of [64h] hit poses,
// stands the victims up with 12124, restores the tick period with 499DA(0x24) and clears
// the table with 1FFCD.
// The port keeps (1) and (2) as-is and folds (3) into a 24-frame loop. The 37 drivers are
// dispatched by the battle_fx_driver table (one file each); only a missing or failed file
// falls back to the shared player (caster -> target interpolation, evenly split frames).

// Loads one NSP file into the unk_F0DAA table (frame array).
//   File: 0x42 = u16 frame count, entries start at 0x80. A 32-byte entry header is
//   {u32 size, u16 w, u16 h, u32 unused, i16 x, i16 y, 16 bytes unused} followed by
//   size bytes (size = 4 + w*h; the payload is a [w][h] header plus a flat w*h pixel
//   block, matching the sub_5EE51 input).
bool CombatII::battle_nsp_load(const char* name) {
    if (!name || !*name) return false;
    if (magic_frames_name_ == name && !magic_frames_.empty()) return true;
    battle_nsp_release();
    const std::string path = game_path((std::string("MAGICSPR/") + name).c_str());
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: cannot open '%s'\n", path.c_str());
        return false;
    }
    uint16_t count = 0;
    if (fseek(fp, 0x42, SEEK_SET) != 0 || fread(&count, 2, 1, fp) != 1 || count == 0 || count > 512) {
        fclose(fp);
        return false;
    }
    if (fseek(fp, 0x80, SEEK_SET) != 0) { fclose(fp); return false; }
    magic_frames_.reserve(count);
    for (uint16_t i = 0; i < count; ++i) {
        uint8_t hdr[32];
        if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) break;
        const uint32_t size = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                              ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        const uint16_t w = (uint16_t)(hdr[4] | (hdr[5] << 8));
        const uint16_t h = (uint16_t)(hdr[6] | (hdr[7] << 8));
        const int16_t xo = (int16_t)(hdr[12] | (hdr[13] << 8));
        const int16_t yo = (int16_t)(hdr[14] | (hdr[15] << 8));
        if (size == 0 || size > 0x100000 || w == 0 || h == 0 || (int)w * (int)h > 250000) break;
        std::vector<uint8_t> raw(size);
        if (fread(raw.data(), 1, size, fp) != size) break;
        MagicFxFrame fr;
        fr.w = w; fr.h = h; fr.xo = xo; fr.yo = yo; fr.xo0 = xo; fr.yo0 = yo;
        if (size >= 4 && size >= 4u + (uint32_t)w * h) {
            fr.flat.assign(raw.begin() + 4, raw.begin() + 4 + (size_t)w * h); // skip the [w][h] header
        } else {
            fr.flat.assign(raw.begin(), raw.end());
            fr.flat.resize((size_t)w * h, 0xFF);
        }
        magic_frames_.push_back(std::move(fr));
    }
    fclose(fp);
    magic_frames_name_ = name;
    if (battle_trace_)
        fprintf(stderr, "COMBAT: nsp '%s' frames=%zu/%u\n", name, magic_frames_.size(), (unsigned)count);
    return !magic_frames_.empty();
}

// sub_1FFCD: clears the magic sprite table (unk_F0DAA, word_F0DA8).
void CombatII::battle_nsp_release() {
    magic_frames_.clear();
    magic_frames_name_.clear();
    magic_fx_frame_ = -1;
}

// sub_4F460(name, id): stops SFX channels 2..7 (5CD0D for each) and loads MAGICSPR\<name>
// into sample slot id+1 with 5CA62. It does NOT play; the effect driver later calls
// 4F4CD(id) at the impact point, which starts the sample on a free channel 2..7.
void CombatII::battle_ssp_play(const char* name, int id) {
    if (!name || !*name) return;
    const int slot = id + 1;
    if (slot < 0 || (size_t)slot >= battle_ssp_slot_path_.size()) return;
    Audio::stop_sfx_channels();                      // 5CD0D(2..7)
    battle_ssp_slot_path_[(size_t)slot] =
        game_path((std::string("MAGICSPR/") + name).c_str());
    // sub_5CA62 reads the file into dword_1124B0[slot] immediately (after the 0x40 header), so
    // the later 4F4CD play has no load latency. Decode the chunk here for the same effect.
    Audio::preload_cached(battle_ssp_slot_path_[(size_t)slot]);
    if (battle_trace_) fprintf(stderr, "COMBAT: ssp load '%s' id %d -> slot %d (4F460)\n",
                               name, id, slot);
}

// sub_55B59 (ASM 94625-94673 and 94688-94721): after sub_4F3BD it loads the 34 basic battle
// samples through sub_4F460, ids 1..0x22, with a sub_44C75 progress mark after id 0x12. The
// original loops the two blocks unconditionally; the caller splits them at the marks.
void CombatII::battle_sfx_preload_55b59(int first_id, int last_id) {
    static const char* const kSamples[] = {
        nullptr,
        "sword.vsp",    "fist.vsp",     "bow.vsp",       "whip.vsp",     "cannon.vsp",
        "bow2.vsp",     "battler.vsp",  "gun.vsp",       "shout.vsp",    "shield.vsp",
        "dry-step.vsp", "sno-step.vsp", "gra-step.vsp",  "wat-step.vsp", "walkmany.vsp",
        "horse-w.vsp",  "fly-mech.vsp", "fly-dra.vsp",   "wong.vsp",     "ha-m.vsp",
        "ha-f.vsp",     "damage-m.vsp", "damage-f.vsp",  "dmg-mech.vsp", "dead-m.vsp",
        "dead-f.vsp",   "bury.vsp",     "dead-c.vsp",    "turn.vsp",     "item.vsp",
        "command.vsp",  "skeleton.vsp", "l_mon-a.vsp",   "dragon.vsp",
    };
    if (first_id < 1) first_id = 1;
    if (last_id > 0x22) last_id = 0x22;
    for (int id = first_id; id <= last_id; ++id) {
        if (kSamples[id]) battle_ssp_play(kSamples[id], id);
    }
}

// All SSPs a handler loads through 4F460, with the slot id of each call site (the id is not
// a property of the file: cure.ssp is 32h in 2BBB7/2A75A kind1 and 33h in 2BC05).
void CombatII::battle_spell_load_ssps(int r_code) {
    if (r_code < 0 || r_code >= 147) return;
    const int q1 = r_code / 3, k = r_code % 3;
    auto load = [&](const char* n, int id) { battle_ssp_play(n, id); };
    switch (q1) {
        case 0:  // 28ED6 fire: k<=1 f-arrow 32h + f-wave 33h; k2 f-blast 32h
            if (k == 2) load("f-blast.ssp", 0x32);
            else { load("f-arrow.ssp", 0x32); load("f-wave.ssp", 0x33); }
            break;
        case 1:  case 8:  case 15: load("enchant.ssp", 0x32); break;
        case 2:  // 2B75A: f-field 32h, ddoing 33h, effect2 34h (all three before 29514)
            load("f-field.ssp", 0x32); load("ddoing.ssp", 0x33); load("effect2.ssp", 0x34);
            break;
        case 16:  // 2B919
            load("f-field.ssp", 0x32); load("ddoing.ssp", 0x33); load("bolt3.ssp", 0x34);
            break;
        case 3:  load("f-wave.ssp", 0x32); break;   // 2B79C
        case 4:  case 11: case 18: load("regen.ssp", 0x32); break;
        case 45: load("regen.ssp", 0x32); load("summon.ssp", 0x33); break;
        case 5:  // 2B7DC
            load("fire.ssp", 0x32); load("m-wind.ssp", 0x33); load("hell.ssp", 0x34);
            break;
        case 6:  // 2A75A kind 0
            if (k == 2) { load("promi-1.ssp", 0x32); load("promi-2.ssp", 0x33); }
            else { load("f-meteo1.ssp", 0x32); load("f-meteo2.ssp", 0x33); }
            break;
        case 7:  // 28ED6 ice: i-shoot/i-piece 32h + pierce 33h
            load(k >= 2 ? "i-piece.ssp" : "i-shoot.ssp", 0x32);
            load("pierce.ssp", 0x33);
            break;
        case 9:  load("m-wind.ssp", 0x32); break;
        case 10: load("i-fist.ssp", 0x32); break;   // 2B86C
        case 12:  // 2B8A6
            load("f-blast.ssp", 0x32); load("m-wind.ssp", 0x33); load("boom.ssp", 0x34);
            break;
        case 13:  // 2A75A kind 1
            if (k >= 2) { load("regen.ssp", 0x32); load("i-fist.ssp", 0x33); }
            else { load("cure.ssp", 0x32); load("i-star.ssp", 0x33); }
            break;
        case 14: load("bolt1.ssp", 0x32); break;   // 28ED6 thunder; 23882 plays 32h
        case 17: load("bolt2.ssp", 0x32); break;
        case 19: load("thunder1.ssp", 0x32); break; // 2B995
        case 20:  // 2A75A kind 2
            load("thunder3.ssp", 0x32);
            load("bolt1.ssp", 0x33);
            if (k == 1) load("elect.ssp", 0x34);
            else if (k == 2) load("thunder1.ssp", 0x34);
            break;
        case 21: case 22: load("heal.ssp", 0x32); break;   // 2B9C8 / 2BA8E
        case 26:  // 2BC3B
            load("heal.ssp", 0x32); load("sun2.ssp", 0x33);
            break;
        case 23: load("cure.ssp", 0x32); break;    // 2BBB7
        case 24: load("assist-d.ssp", 0x32); break;
        case 25: load("heal.ssp", 0x32); load("cure.ssp", 0x33); break; // 2BC05
        case 27:  // 2BDF9
            load("sun1.ssp", 0x32); load("sun2.ssp", 0x33); load("sun.ssp", 0x34);
            break;
        case 28: case 29: case 30: case 31: case 33: load("assist-u.ssp", 0x32); break;
        case 32: case 34: case 43: case 46: load("assist-d.ssp", 0x32); break;
        case 35: case 36: case 37: case 38: case 39: case 40: case 41:
            break;   // 2BF59..2BFD4: the load happens inside sub_29F4D
        case 42: load("poison.ssp", 0x32); break;
        case 44:  // 2C28F
            load("death1.ssp", 0x32); load("death2.ssp", 0x33);
            break;
        case 47:  // 2C566: b-hole 32h then bolt3 33h (both after 28B24 succeeds)
            load("b-hole.ssp", 0x32); load("bolt3.ssp", 0x33);
            break;
        case 48:  // 2A1C6 kind 5
            if (k == 1) load("f-meteo2.ssp", 0x32);
            else { load("atomic.ssp", 0x32); load("darkzone.ssp", 0x33); }
            break;
        default: break;
    }
}

// NSP loaded by the drivers through 1FEA4. Only confirmed entries are listed
// (2016A/203CC/22172/22486/23882/5666E/57766/57AC4/57F18/241F7/24466); an empty string
// means sound and hit poses only.
const char* CombatII::battle_spell_nsp(int r_code) const {
    if (r_code < 0 || r_code >= 147) return "";
    const int q1 = r_code / 3, k = r_code % 3;
    switch (q1) {
        case 0:  return (k == 2) ? "f_blast.nsp" : "f_arrow.nsp";   // 2016A / 203CC
        case 5:  return (k == 0) ? "explosio.nsp" : (k == 1 ? "firestor.nsp" : "hellfire.nsp");
        case 7:  return (k == 2) ? "diamondd.nsp" : "icemiss.nsp";  // 22172 / 22486
        case 12: return (k == 0) ? "leopard.nsp" : (k == 1 ? "icestorm.nsp" : "blizzard.nsp");
        case 14: return "lbolt.nsp";                                 // 23882
        case 19: return "p_light.nsp";                               // 241F7/24466
        default: return "";
    }
}

// sub_287AF: hit pacing after 28728 prepared the damage.
//   1033B(3,1); 24 times { 454B3 -> for every F0648 member 45F29(45ccb) -> 5E9E8 -> 499E4 };
//   then 12124 on every member and 499DA(0x24). The numbers therefore animate at the same
//   time for every target instead of one target at a time.
void CombatII::battle_spell_pace_287af() {
    battle_prepare_spell_hits();                          // 45BFB/45ED2 per F0648 slot
    if (!small_font_tried_) load_small_font();
    const bool damage_small_font = small_font_loaded_;    // sub_608E6 -> TEXT.CHR
    game_timer_set(3);                                    // sub_1033B(3, 1)
    for (int f = 1; f <= 0x18 && !should_exit_; ++f) {
        // 454B3 draws the old [65h]/[66h] offsets; 45F29 advances them afterwards, so the
        // kick is visible on the next frame. 45CCB then draws every F0648 slot, including
        // heal-only members whose buffer keeps the previous contents of the slot.
        render_battle_frame();                            // sub_454B3
        for (size_t slot = 0; slot < battle_spell_hits_.size(); ++slot) {
            const auto& p = battle_spell_hits_[slot];
            if (p.target < 0 || (size_t)p.target >= units_.size()) continue;
            apply_knockback_hit(units_[(size_t)p.target], (int)slot, f); // sub_45F29(F0648 slot)
            battle_dmg_45ccb_step((int)slot, f);          // sub_45CCB y animation
        }
        for (size_t slot = 0; slot < battle_spell_hits_.size(); ++slot) {
            const auto& p = battle_spell_hits_[slot];
            if (p.target < 0) continue;
            battle_dmg_45ccb_draw(p.target, (int)slot, damage_small_font); // sub_45CCB
        }
        render_overlay();
        video_.present();                                 // sub_5E9E8
        wait_game_tick();                                 // sub_499E4
    }
    for (int ti : battle_target_list_) {                  // F0648 12124 loop
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        reset_unit_pose(units_[(size_t)ti]);
    }
    // 45CCB moved word_F9708 in place; the shared slot buffer keeps the end-of-animation y
    // for the next 2ACCB heal-only member that reuses this slot without a 45BFB call.
    battle_spell_hits_.clear();
    game_timer_set(0x24);                                 // sub_499DA(0x24)
    wait_game_tick();                                     // 499DA falls through to 499E4
}

// sub_2016A: f_arrow.nsp projectile (Fire Arrow / Fire Ball, q1 0 d0 k0/k1).
//   eax = caster, edx = sub-frame (k), the target tile is a separate argument. Loads
//   "f_arrow.nsp" with 1FEA4, plays 200DE(caster,3), then each frame moves the screen
//   position "remaining distance / 5" of the way from the caster tile centre (+12,+2) to
//   the target unit centre (135EB). Frame layout (24):
//     0..3 = north, 4..7 = south, 8..11 = west, 12..15 = east, 16..23 = impact.
//   Sub-frame = k%4 (one NSP, per-step flight art). It stops at |dy| <= 6 for vertical
//   travel or |dx| <= 6 for horizontal travel (arrival included), then after 1033B(9) and
//   4F4CD(0x33) draws the impact frame over the target and frees the table with 1FFCD.
bool CombatII::battle_fx_projectile_2016a(int unit_index, int tx, int ty, int subframe) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    if (!battle_nsp_load("f_arrow.nsp") || magic_frames_.empty()) return false;
    {
        auto& C = units_[(size_t)unit_index];
        int cam_x = 0, cam_y = 0;
        if (battle_camera_ahead_200de((int)(uint8_t)C.facing, (int)(int8_t)C.x, (int)(int8_t)C.y,
                                      3, cam_x, cam_y))
            camera_center_on(cam_x, cam_y);                         // sub_200DE(caster, 3)
    }
    int sx = 0, sy = 0;
    unit_screen_center(units_[(size_t)unit_index], sx, sy);         // 10971/10988
    sx += 12; sy += 2;                                             // +0Ch / +2
    int ex = sx, ey = sy;
    const bool tile_ok = (tx >= 0 && ty >= 0 && tx < (int)map_w_ && ty < (int)map_h_);
    const int ti = tile_ok ? battle_unit_index_at(tx, ty) : -1;
    if (ti >= 0 && (size_t)ti < units_.size()) {
        unit_screen_center(units_[(size_t)ti], ex, ey);             // sub_135EB target centre
    } else if (tile_ok) {
        ex = (tx - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 12;
        ey = (ty - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y + 2;
    }
    // Direction block: port facing 0=south 1=west 2=north 3=east -> first frame 4/8/0/12
    // (off_2015A order).
    static const int kDirBlock[4] = {4, 8, 0, 12};
    int dir = 0;
    {
        const int dx = ex - sx, dy = ey - sy;
        if (std::abs(dx) > std::abs(dy)) dir = (dx > 0) ? 3 : 1;
        else dir = (dy > 0) ? 0 : 2;
    }
    int frame = kDirBlock[dir & 3] + (subframe & 3);
    if (frame >= (int)magic_frames_.size()) frame = (int)magic_frames_.size() - 1;
    magic_fx_frame_ = frame;
    game_timer_set(3);                                             // sub_1033B(3)
    int x = sx, y = sy;
    for (int guard = 0; guard < 0x100 && !should_exit_; ++guard) {
        const int nx = x + (ex - x) / 5;                            // remaining distance / 5
        const int ny = y + (ey - y) / 5;
        magic_fx_x_ = nx + magic_frames_[(size_t)frame].xo;
        magic_fx_y_ = ny + magic_frames_[(size_t)frame].yo;
        present_cutscene_frame();                                   // sub_454B3 + sub_5E9E8
        const bool reached = (nx == ex && ny == ey);
        const bool near = ((dir == 0 || dir == 2) ? std::abs(ny - ey) : std::abs(nx - ex)) <= 6;
        if (reached || near) { x = nx; y = ny; break; }
        x = nx; y = ny;
        wait_game_tick();                                           // sub_499E4
    }
    if (should_exit_) { battle_nsp_release(); return true; }
    game_timer_set(9);                                             // sub_1033B(9)
    for (int i = 16; i < (int)magic_frames_.size() && !should_exit_; ++i) {
        magic_fx_frame_ = i;                                        // impact frame
        magic_fx_x_ = ex + magic_frames_[(size_t)i].xo;
        magic_fx_y_ = ey + magic_frames_[(size_t)i].yo;
        present_cutscene_frame();
        wait_game_tick();
    }
    magic_fx_frame_ = -1;
    battle_nsp_release();                                           // sub_1FFCD
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 2016A f_arrow unit=%d dir=%d sub=%d target=(%d,%d)\n",
                units_[(size_t)unit_index].id, dir, subframe, ex, ey);
    return true;
}

// sub_203CC: f_blast.nsp screen-shake effect (Fire Blast, q1 0 d0 k2).
//   eax/edx are the target tile: the original centres the camera on it (1124A), looks the unit
//   up there (11DB2) and takes its centre (135EB). It then runs 50 frames at timer 5: the low
//   word of [BA838] (camera fine y) alternates odd = 0 / even = -2 to shake the screen, 4F4CD(32h)
//   replays the f-blast sample every 10th frame, and the frame index (i%10)/2 cycles
//   0,0,1,1,2,2,3,3,4,4 (F_BLAST.NSP is 5 frames per 10-frame cycle). sub edx,10h moves the
//   target centre 0x10 to the left (var_8 is the x output of 135EB, var_4 the y output);
//   y only adds the frame's [+6]. The final frame (49, odd) leaves fine y at 0.
bool CombatII::battle_fx_blast_203cc(int unit_index, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    if (!battle_nsp_load("f_blast.nsp") || magic_frames_.empty()) return false;
    camera_center_on(tx, ty);                                       // sub_1124A(target tile)
    int ex = 0, ey = 0;
    const bool tile_ok = (tx >= 0 && ty >= 0 && tx < (int)map_w_ && ty < (int)map_h_);
    const int ti = tile_ok ? battle_unit_index_at(tx, ty) : -1;
    if (ti >= 0 && (size_t)ti < units_.size()) {
        unit_screen_center(units_[(size_t)ti], ex, ey);             // sub_135EB
    } else if (tile_ok) {
        ex = (tx - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 12;
        ey = (ty - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y + 8;
    } else {
        unit_screen_center(units_[(size_t)unit_index], ex, ey);
    }
    ex -= 0x10;                                                     // sub edx,10h on var_8 (x)
    game_timer_set(5);                                              // sub_1033B(5)
    const int nframes = (int)magic_frames_.size();
    for (int i = 0; i < 0x32 && !should_exit_; ++i) {
        cam_fine_y_ = (int16_t)((i & 1) ? 0 : -2);                  // low word of dword_BA838
        if (i % 10 == 0) sfx(0x32);                                 // loc_2045A: sub_4F4CD(32h)
        int f = (i % 10) / 2;                                       // `idiv 10; sar edx,1` -> 5 frames per 10
        if (f >= nframes) f = nframes - 1;
        // 203CC builds dword_12764C with 611AA(dword_1FA02, 5, 0x40) and draws with 5F305:
        // x is the target centre unchanged, y adds only the frame's [6] (yo).
        battle_fx_blit_tinted(f, ex, ey + magic_frames_[(size_t)f].yo, 0x40,
                              {0x10, 0x11, 0x12, 0x13, 0x14});
        present_cutscene_frame();                                   // sub_454B3 + sub_5E9E8
        wait_game_tick();
    }
    cam_fine_y_ = 0;
    magic_fx_frame_ = -1;
    battle_nsp_release();                                           // sub_1FFCD
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 203CC f_blast unit=%d target=(%d,%d)\n",
                units_[(size_t)unit_index].id, ex, ey);
    return true;
}

// R_code -> per-driver dispatch table. Each handler calls these effect routines by level
//   k (0..2); r_code = 3*q1 + k and the names match kSpellNames in battle_tables.h.
//   Call sites in the original (ASM):
//     28ED6 (x = row 0/1/2) - row0 k0/k1 -> 2016A, k2 -> 203CC; row1 k0,k1 -> 22172(ecx=k),
//       k2 -> 22486; row2 all -> 23882. (kDirBlock and the frame layout live in the 2016A port)
//     29273 (bit 1/2/4 = fire/ice/thunder) - fire: k2 -> 5637D, else 204E8(ebx=k+8);
//       ice: k0 -> 2262C(ebx=5), k1 -> 22767, k2 -> 229CC; thunder: k2 -> 2262C(ebx=7),
//       else 2262C(ebx=6).
//     2A1C6 (kind di) - kind0 Explosion/Fire Storm/Hell Fire -> 5666E/56896/56BD4,
//       kind1 Leopard/Ice Storm/Blizzard -> 57766/57AC4/57F18,
//       kind2 P.Lighting/T.Storm/G.Thunder -> 241F7(edx=0)/241F7(edx=1)/24466,
//       kind3 Turn Undead -> 59675 on each listed unit, kind4 Barrier -> 2690B,
//       kind5 Dark Zone/Atomic/Amageddon -> 276B9/2799A/27C5A.
//     2B9C8 Heal -> 2476E(k0)/25047(k2); 2BA8E Wide Heal -> 25254/253DC/25591.
//     2B391 (bit) - 8 Power UP -> 261FC, 10 Speed UP -> 26391, 20 Magic Armor -> 26584,
//       40 Bless -> 26672, 800 Silence/Steal MP -> 26810, 2000 Curse -> 26B1F.
//     2C00E Melt Item -> 204E8(ebx=0Bh); 2C28F Death -> 26C9A; 2C36A Soul Recall -> 272AD;
//     2C468 DNA Change -> 275A4; 2C566 Black Hole -> 26E1F.
//   A driver that returns 0 (missing file and so on) makes the caller fall back to the
//   shared player.
//
// sub_2A75A's kind branch (off_2A746) dispatch:
//   kind 0 Meteor      : k<=1 -> 21E16(meteo)   / k==2 -> 570A1(promi)
//   kind 1 Star Tearer : k<=1 -> 23074(i-star)  / k==2 -> 58619(moon)
//   kind 2 Mega Thunder: 58C87 / 58E95 / 592B0
//   kind 3 Heal Wind   : 25DFE(k)
//   kind 4 Sun Light   : k==0 -> 5A267(sunl)    / else -> 5A566(sunl2)
// Kinds 0..2 run their 4F460 loads here, inside sub_2A75A's kind branch. The kind 3/4
// loads are in the wrappers/items (2BC05, 2BDF9, 3BDC7, 3C12D) before sub_2A75A.
// battle_magic_fx skips the SSP for these codes.
bool CombatII::battle_item_2a75a_fx(int unit_index, int kind, int k, int tx, int ty) {
    const int lv = (k < 0) ? 0 : (k > 2 ? 2 : k);
    // sub_2A75A loc_2AAFA/2AB1A/2AB44 load ebx = [unit+0Bh] sar 18h (the caster army) for all
    // three Mega Thunder drivers; the level only selects which one runs. Guarded because this
    // dispatcher normally leaves the index check to each battle_fx_* callee.
    const int caster_army =
        (unit_index >= 0 && (size_t)unit_index < units_.size())
            ? battle_effective_army(units_[(size_t)unit_index]) : 0;
    switch (kind) {
        case 0:
            if (lv <= 1) {
                battle_ssp_play("f-meteo1.ssp", 0x32);                  // 4F460(32h)
                battle_ssp_play("f-meteo2.ssp", 0x33);                  // 4F460(33h)
                return battle_fx_21e16(unit_index, tx, ty, lv) != 0;    // sub_21E16
            }
            battle_ssp_play("promi-1.ssp", 0x32);
            battle_ssp_play("promi-2.ssp", 0x33);
            return battle_fx_570a1(unit_index, tx, ty, lv) != 0;        // sub_570A1
        case 1:
            if (lv <= 1) {
                battle_ssp_play("cure.ssp", 0x32);
                battle_ssp_play("i-star.ssp", 0x33);
                return battle_fx_23074(unit_index, tx, ty, lv) != 0;    // sub_23074
            }
            battle_ssp_play("regen.ssp", 0x32);
            battle_ssp_play("i-fist.ssp", 0x33);
            return battle_fx_58619(unit_index, tx, ty, lv) != 0;        // sub_58619
        case 2:
            // ASM 36808..36861: thunder3.ssp (32h) and bolt1.ssp (33h) are loaded for every
            // level; only the third sample depends on k.
            battle_ssp_play("thunder3.ssp", 0x32);                      // 4F460(32h)
            battle_ssp_play("bolt1.ssp", 0x33);                         // 4F460(33h)
            if (lv == 0) return battle_fx_58c87(unit_index, tx, ty, caster_army) != 0; // sub_58C87
            if (lv == 1) {
                battle_ssp_play("elect.ssp", 0x34);                     // 4F460(34h)
                return battle_fx_58e95(unit_index, tx, ty, caster_army) != 0; // sub_58E95
            }
            battle_ssp_play("thunder1.ssp", 0x34);                      // 4F460(34h)
            return battle_fx_592b0(unit_index, tx, ty, caster_army) != 0; // sub_592B0
        case 3:
            return battle_fx_25dfe(unit_index, lv) != 0;                // sub_25DFE
        case 4:
            if (lv == 0) return battle_fx_5a267(unit_index, tx, ty, lv) != 0;  // sub_5A267
            return battle_fx_5a566(unit_index, tx, ty, lv) != 0;               // sub_5A566
        default: return false;
    }
}

bool CombatII::battle_fx_driver(int r_code, int unit_index, int tx, int ty) {
    const int k = r_code % 3;
    switch (r_code) {
        // ---- Fire ----
        // ASM 34421/34444/34468: all three sites `xor ecx,ecx` -> sub-frame fixed at 0
        // (not the level k).
        case 0: case 1: return battle_fx_projectile_2016a(unit_index, tx, ty, 0);   // sub_2016A
        case 2:         return battle_fx_blast_203cc(unit_index, tx, ty);           // sub_203CC
        case 3: case 4: return battle_fx_204e8(unit_index, tx, ty, k, 1) != 0;      // sub_204E8 (ebx=k+8, repeat 1)
        case 5:         return battle_fx_5637d(unit_index, tx, ty, k) != 0;         // sub_5637D
        // ---- Field (q1=2/9/16, sub_29514) ----
        case 6:         return battle_fx_20620(unit_index, tx, ty, 0) != 0;          // 29514 k0
        case 7:         return battle_fx_2095a(unit_index, tx, ty, 0) != 0;          // 29514 k1 (loc_29652)
        case 8:         return battle_fx_20ddf(unit_index, tx, ty, 0) != 0;          // 29514 k2
        case 27: case 28: case 29:                                                   // Ice Fog(bx=1): 22AF9
                        return battle_fx_22af9(unit_index, tx, ty, k) != 0;
        case 48:        return battle_fx_20620(unit_index, tx, ty, 2) != 0;          // E.Field(bx=2) 20620
        case 49:        return battle_fx_2095a(unit_index, tx, ty, 2) != 0;          // E.Field k1 (loc_29652)
        case 50:        return battle_fx_20ddf(unit_index, tx, ty, 2) != 0;          // E.Field 20DDF
        // ---- Wave (q1=3/10/17, sub_29722) ----
        case 9:         return battle_fx_21114(unit_index, tx, ty, 0) != 0;          // Fire Gazer k0
        case 10:        return battle_fx_2132b(unit_index, tx, ty, 0) != 0;
        case 11:        return battle_fx_215fe(unit_index, tx, ty, 0) != 0;
        case 30:        return battle_fx_21114(unit_index, tx, ty, 1) != 0;          // Diamond Fist(bx=1)
        case 31:        return battle_fx_2132b(unit_index, tx, ty, 1) != 0;
        case 32:        return battle_fx_215fe(unit_index, tx, ty, 1) != 0;
        // E.Wave (bx=2) is the thunder branch of 29722+1C6: use the thundwav family, not boom.
        case 51:        return battle_fx_23aba(unit_index, tx, ty, 0) != 0;          // loc_2994A (k0)
        case 52:        return battle_fx_23c36(unit_index, tx, ty, 1) != 0;          // loc_29958 (k1)
        case 53:        return battle_fx_23f3a(unit_index, tx, ty, 2) != 0;          // loc_29961 (k2)
        case 15:        return battle_fx_5666e(unit_index, tx, ty, k) != 0;
        case 16:        return battle_fx_56896(unit_index, tx, ty, k) != 0;
        case 17:        return battle_fx_56bd4(unit_index, tx, ty, k) != 0;
        // ---- Ice ----
        case 21: case 22: return battle_fx_22172(unit_index, tx, ty, k) != 0;       // ecx=0 / ecx=1
        case 23:          return battle_fx_22486(unit_index, tx, ty, 0) != 0;
        case 24:          return battle_fx_2262c(unit_index, tx, ty, 0) != 0;       // ebx=5
        case 25:          return battle_fx_22767(unit_index, tx, ty, 0) != 0;
        case 26:          return battle_fx_229cc(unit_index, tx, ty, 0) != 0;
        case 36:          return battle_fx_57766(unit_index, tx, ty, k) != 0;
        case 37:          return battle_fx_57ac4(unit_index, tx, ty, k) != 0;
        case 38:          return battle_fx_57f18(unit_index, tx, ty, k) != 0;
        // ---- Thunder (blade uses bit 4 = ebx 6/7) ----
        case 42: case 43: case 44: return battle_fx_23882(unit_index, tx, ty, k) != 0;
        case 45: case 46: return battle_fx_2262c(unit_index, tx, ty, 1) != 0;       // ebx=6
        case 47:          return battle_fx_2262c(unit_index, tx, ty, 2) != 0;       // ebx=7
        case 57: case 58: return battle_fx_241f7(unit_index, tx, ty, k) != 0;       // edx=0 / edx=1
        case 59:          return battle_fx_24466(unit_index, tx, ty, 0) != 0;
        // ---- Heal ----
        case 63:          return battle_fx_2476e(unit_index, tx, ty, k) != 0;
        // 2B9C8 calls sub_25047 with ebx=0 for k=1 and ebx=1 for k=2 (ASM 38176/38181).
        case 64:          return battle_fx_25047(unit_index, tx, ty, 0) != 0;
        case 65:          return battle_fx_25047(unit_index, tx, ty, 1) != 0;
        case 66:          return battle_fx_25254(unit_index, tx, ty, k) != 0;
        case 67:          return battle_fx_253dc(unit_index, tx, ty, k) != 0;
        case 68:          return battle_fx_25591(unit_index, tx, ty, k) != 0;
        case 72: case 73: case 74: {                                    // Turn Undead: each listed unit
            const int ti = battle_unit_index_at(tx, ty);
            return ti >= 0 && (size_t)ti < units_.size() && battle_fx_59675(ti) != 0;
        }
        // ---- Buff / status (2B391) ----
        case 84: case 85: case 86: return battle_fx_261fc(unit_index, tx, ty, k) != 0;   // Power UP
        case 87: case 88: case 89: return battle_fx_26391(unit_index, tx, ty, k) != 0;   // Speed UP
        case 90: case 91: case 92: return battle_fx_26584(unit_index, tx, ty, k) != 0;   // Magic Armor
        case 93: case 94: case 95: return battle_fx_26672(unit_index, tx, ty, k) != 0;   // Bless
        case 96: case 97: case 98: return battle_fx_26810(unit_index, tx, ty, k) != 0;   // Silence / Steal MP
        case 99: case 100: case 101: return battle_fx_2690b(unit_index, tx, ty, k) != 0; // Barrier
        case 102: case 103: case 104: return battle_fx_26b1f(unit_index, tx, ty, k) != 0;// Curse
        // ---- Row 6: item / instant death / summon ----
        case 129: case 130: case 131: return battle_fx_204e8(unit_index, tx, ty, 3, k + 1) != 0; // Melt Item (ebx=0Bh, repeat k+1)
        case 132: case 133: case 134: return battle_fx_26c9a(unit_index, tx, ty, k) != 0; // Death
        case 135: case 136: case 137: return battle_fx_272ad(unit_index, tx, ty, k) != 0; // Soul Recall
        case 138: case 139: case 140: return battle_fx_275a4(unit_index, tx, ty, k) != 0; // DNA Change
        case 141: case 142: case 143: return battle_fx_26e1f(unit_index, tx, ty, k) != 0; // Black Hole
        // ---- sub_2A75A kind 0..4 (off_2A746 branch inside the routine) ----
        case 18: case 19: case 20: return battle_item_2a75a_fx(unit_index, 0, k, tx, ty); // Meteor
        case 39: case 40: case 41: return battle_item_2a75a_fx(unit_index, 1, k, tx, ty); // Star Tearer
        case 60: case 61: case 62: return battle_item_2a75a_fx(unit_index, 2, k, tx, ty); // Mega Thunder
        case 75: case 76: case 77: return battle_item_2a75a_fx(unit_index, 3, k, tx, ty); // Heal Wind
        case 81: case 82: case 83: return battle_item_2a75a_fx(unit_index, 4, k, tx, ty); // Sun Light
        case 144: return battle_fx_276b9(unit_index, tx, ty, k) != 0;               // Dark Zone
        case 145: return battle_fx_2799a(unit_index, tx, ty, k) != 0;               // Atomic
        case 146: return battle_fx_27c5a(unit_index, tx, ty, k) != 0;               // Amageddon
        default: return false;
    }
}

// sub_2C863: 0x40 frames of screen shake (dword_BA838 = rand(5) - 2), then 0 and one last
// 45559. Shared by sub_2C8A4(effect != 0) and the 0x19A branch of sub_4426D.
void CombatII::battle_fx_2c863() {
    game_timer_set(3);                                   // sub_1033B(3)
    for (int i = 0; i < 0x40 && !should_exit_; ++i) {    // `cmp dx,40h; jl`
        cam_fine_y_ = (int16_t)(combat_rand(5) - 2);     // 499BD(5)-2 -> dword_BA838
        present_cutscene_frame();                        // sub_45559
        wait_game_tick();                                // sub_499E4
    }
    cam_fine_y_ = CAM_FINE_Y_REST;
    present_cutscene_frame();                            // sub_45559 after restoring 0
}

// sub_2C8A4 (spell >= 0x64 of VM 0x08/0x6C): damages EVERY unit by
//   (100 - (def + ([15h]&20h ? 20 : 0))) * 10000 / 100 raw HP, friend or foe. The 12x12
//   camera box only gates the 45BFB/45ED2 presentation and the F0648 entry; HP is subtracted
//   on the common path (loc_2C9B6), so off-screen units also take damage.
//   ASM 39400..39510: walks the four CC968 lists and, for units inside the camera box
//   [camX,camX+0Ch) x [camY,camY+0Ch), calls 45BFB (damage digit), 45ED2 (knockback) and
//   then `sub [ecx+48h], esi`.
//   effect == 0 plays dragon.ssp/f-meteo2.ssp plus the sub_21BE8(meteo) effect; otherwise
//   sub_2C863 shakes the screen for 0x40 frames with dword_BA838 = rand(5)-2.
void CombatII::battle_spell_2c8a4(int effect) {
    if (effect == 0) {
        battle_ssp_play("dragon.ssp", 0x32);
        battle_ssp_play("f-meteo2.ssp", 0x33);
        // sub_21BE8 (b_dragon.nsp): takes no arguments (the call site clears eax/edx/ebx).
        battle_fx_21be8(0, 0, 0, 0);
        if (should_exit_) return;
    } else {
        // sub_2C863: camera-shake variant without dragon.nsp.
        battle_fx_2c863();
    }
    battle_target_list_.clear();   // loc_2C8D8: mov word ptr dword_F0B9C+2, 0
    const int left = cam_tile_x_, top = cam_tile_y_;
    const int right = left + 12, bottom = top + 12;
    // ASM 39419..39490: walk the four CC968 army chains in list order (no caster skip),
    // prepare 45BFB/45ED2 for every unit inside the camera box, subtract [48h], and then
    // let 287AF animate the whole F0648 list.
    std::vector<int> order;
    for (int army = 1; army <= 4; ++army) {
        std::vector<int> bucket;
        for (int i = 0; i < (int)units_.size(); ++i) {
            const auto& u = units_[(size_t)i];
            if (u.active && u.hp > 0 && battle_effective_army(u) == army) bucket.push_back(i);
        }
        std::stable_sort(bucket.begin(), bucket.end(), [&](int a, int b) {
            return units_[(size_t)a].list_seq < units_[(size_t)b].list_seq;
        });
        order.insert(order.end(), bucket.begin(), bucket.end());
    }
    std::vector<BattleDamageFx> fx;
    std::vector<int> targets;
    for (int ti : order) {
        CombatUnitPlacement& t = units_[(size_t)ti];
        const int tx = (int)(int8_t)t.x, ty = (int)(int8_t)t.y;
        int def = (int)t.combat_def59;
        if (t.combat_flags_15 & 0x20) def += 20;             // `test dl,20h; add eax,14h`
        const int dmg = (100 - def) * 10000 / 100;           // imul 2710h; idiv 64h
        if (tx < left || tx >= right || ty < top || ty >= bottom) {
            // loc_2C9B6: the camera box gates only 45BFB (digits) / 45ED2 (knockback) and
            // the F0648 registration. `sub [ecx+48h], esi` is on the common path, so an
            // off-screen unit still loses HP (and 1ED90 settles deaths below).
            const int old_raw = battle_hp_raw(t);
            const int new_raw = old_raw - dmg;
            t.hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
            t.hp_deficit = t.hp > 0 ? t.hp * 100 - new_raw : -new_raw;
            if (battle_trace_)
                fprintf(stderr, "COMBAT: 2C8A4 meteor offscreen unit=%d def=%d dmg=%d hp_raw %d->%d (%d,%d)\n",
                        t.id, def, dmg, old_raw, new_raw, tx, ty);
            continue;
        }
        const size_t before = fx.size();
        // 45BFB + 45ED2: the ASM passes the target's own [+63h] facing as the knockback
        // direction, so the target itself doubles as the "caster" here.
        battle_damage_fx_prepare(ti, ti, (int)fx.size(), dmg, fx);
        if (fx.size() == before) continue;
        targets.push_back(ti);
        if (battle_target_list_.empty()) battle_f0648_slot0_ = ti;
        battle_target_list_.push_back(ti);            // in-box unit enters F0648 (45BFB block)
        if (battle_trace_)
            fprintf(stderr, "COMBAT: 2C8A4 meteor unit=%d def=%d dmg=%d hp=%d (%d,%d)\n",
                    t.id, def, dmg, t.hp, tx, ty);
    }
    // 287AF (45F29/45CCB, period 3) -> 12124 on the F0648 list -> 1ED90 (eax=0).
    // The original calls 287AF even when F0648 is empty (24 present/wait frames).
    battle_damage_fx_play(fx, targets);
    battle_spell_1ed90_settle(-1);
    if (battle_trace_)
        fprintf(stderr, "COMBAT: 2C8A4 effect=%d targets=%zu camera=(%d,%d)\n",
                effect, fx.size(), left, top);
}

// F13B0 driver replacement: play SSP -> NSP frame loop (period 3) -> 287AF pacing ->
// 1FFCD release.
void CombatII::battle_magic_fx(int r_code, int unit_index, int tx, int ty) {
    if (r_code < 0 || r_code >= 147) return;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    // For the sub_2A75A kinds 0..2 (the original calls 4F460 inside those kind branches)
    // the driver plays the SSP too. Kind 3/4 are loaded by their wrappers/callers before
    // sub_2A75A (2BC05/2BDF9/3BDC7/3C12D), and every other handler loads before its driver.
    const int q0 = r_code / 3;
    const bool ssp_in_driver = (q0 == 6 || q0 == 13 || q0 == 20);
    if (!ssp_in_driver) battle_spell_load_ssps(r_code);  // sub_4F460
    // Only the hit handlers (28ED6/29514/29722/2A1C6/2A75A/2C00E/2C28F/2C566) call 287AF.
    const int q1 = r_code / 3, k = r_code % 3;
    auto pace = [&]() {
        switch (q1) {
            // Routines that call 287AF: 28ED6(d0)/29514(d2)/29722(d3)/2A1C6(d5). The 2A75A
            // family and the 29722 wave handler run the driver and the pace inside the handler.
            case 0: case 2: case 3: case 5:
            case 7: case 9: case 10: case 12:
            case 14: case 16: case 17: case 19:
            case 48:                                      // 2A1C6 kind 5: Dark Zone
                battle_spell_finish_pending();            // 12124 -> 287AF -> 29437 -> 1ED45
                break;
            default: break;
        }
    };
    // Try the individually ported drivers first (2016A, 203CC, 22172 ... 27C5A,
    // 5EE51/5F305) and fall back to the shared player below when they fail
    // (missing NSP file and so on).
    (void)q1; (void)k;
    if (battle_fx_driver(r_code, unit_index, tx, ty)) {
        pace();
        return;
    }
    // Only when the driver could not open its NSP: play the skipped SSP here.
    if (ssp_in_driver) battle_spell_load_ssps(r_code);
    magic_fx_draws_.clear();                              // draws left behind by a failed driver
    const bool loaded = battle_nsp_load(battle_spell_nsp(r_code));   // sub_1FEA4
    int sx0 = 0, sy0 = 0;
    unit_screen_center(units_[(size_t)unit_index], sx0, sy0);        // sub_10971/10988
    int sx1 = sx0, sy1 = sy0;
    const bool tile_ok = (tx >= 0 && ty >= 0 && tx < (int)map_w_ && ty < (int)map_h_);
    const int ti = tile_ok ? battle_unit_index_at(tx, ty) : -1;
    if (ti >= 0 && (size_t)ti < units_.size()) {
        unit_screen_center(units_[(size_t)ti], sx1, sy1);            // sub_135EB
    } else if (tile_ok) {
        sx1 = (tx - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 12;
        sy1 = (ty - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y + 8;
    } // with no tile (AI auto target) the effect stays on the caster
    const int total = 0x18;
    if (loaded && !magic_frames_.empty()) {
        game_timer_set(3);                                // 1033B(3) of the drivers
        const int nframes = (int)magic_frames_.size();
        for (int i = 1; i <= total && !should_exit_; ++i) {
            const int f = std::min(nframes - 1, (i - 1) * nframes / total);
            magic_fx_frame_ = f;
            magic_fx_x_ = sx0 + (sx1 - sx0) * i / total + magic_frames_[(size_t)f].xo;
            magic_fx_y_ = sy0 + (sy1 - sy0) * i / total + magic_frames_[(size_t)f].yo;
            present_cutscene_frame();
            wait_game_tick();
        }
        magic_fx_frame_ = -1;
    }
    pace();
    battle_nsp_release();                                 // sub_1FFCD
}

// ==== Common drawing (used by every driver) ====
// Drivers queue the sprites to draw here and emit one frame with battle_fx_present().
// render_magic_effect_layer draws them in order over map and units (later entries on
// top) and battle_fx_present clears the list after present.
void CombatII::battle_fx_blit(int frame, int x, int y) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    magic_fx_draws_.push_back(MagicFxDraw{frame, x, y, -1, 0, 0});       // sub_5EE51
}

void CombatII::battle_fx_blit_1fffe(int frame, int x, int y) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    const MagicFxFrame& fr = magic_frames_[(size_t)frame];
    battle_fx_blit(frame, x + fr.xo, y + fr.yo);                         // sub_1FFFE: 5EE51 + xo/yo
}

// sub_1FFFE drawn between sub_10AEB (map) and sub_12BEE (tops + units). The original
// 26B1F blits confuse.nsp frame 0 there, so the unit sprites cover it; queueing it through
// battle_fx_blit would draw it on top. render_battle_map() consumes the queue in call order
// between the base tiles and the unit pass, so sub_56BD4's chain and sub_229CC's early
// diamond frames can stack several sprites there.
void CombatII::battle_fx_blit_under_units(int frame, int x, int y) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    magic_fx_under_units_draws_.push_back(MagicFxDraw{frame, x, y, -1, 0, 0});
}

void CombatII::battle_fx_blit_under_units_1fffe(int frame, int x, int y) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    const MagicFxFrame& fr = magic_frames_[(size_t)frame];
    battle_fx_blit_under_units(frame, x + fr.xo, y + fr.yo);             // sub_1FFFE in 10AEB->12BEE gap
}

// sub_5EFB9 between sub_10AEB and sub_12BEE (sub_59675's bstar frames): same gap as above but
// through the clipped 13Fh/C7h blitter.
void CombatII::battle_fx_blit_clipped_under_units(int frame, int x, int y) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    MagicFxDraw d{frame, x, y, -1, 0, 0};
    d.clip319 = true;
    magic_fx_under_units_draws_.push_back(d);
}

// sub_5F611/sub_5F570 between sub_10AEB and sub_12BEE (sub_2690B's barrier ring): the scaled
// blit must be covered by the unit pass, so it joins the same gap queue.
void CombatII::battle_fx_blit_scaled_under_units(int frame, int x, int y, int dst_w, int dst_h,
                                                 bool expand_only, bool shrink_only) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    if (dst_w <= 0 || dst_h <= 0) return;
    magic_fx_under_units_draws_.push_back(
        MagicFxDraw{frame, x, y, -1, dst_w, dst_h, expand_only, false, false, shrink_only});
}

// sub_5EDDE: dim pixels already in the backbuffer through the page fx_shade_lut_build built.
// Queued like a sprite so 454B3's scene is dimmed before later 5EE51/5F29D draws, matching the
// original call order (58619's particle columns, 59A70's full-screen pass).
void CombatII::battle_fx_shade_rect(int x0, int y0, int x1, int y1) {
    MagicFxDraw d{};
    d.shade_rect = true;
    d.x = x0;
    d.y = y0;
    d.dst_w = x1;
    d.dst_h = y1;
    magic_fx_draws_.push_back(d);
}

void CombatII::battle_fx_blit_clipped(int frame, int x, int y) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    magic_fx_draws_.push_back(MagicFxDraw{frame, x, y, -1, 0, 0, false, false, true}); // sub_5EFB9
}

void CombatII::battle_fx_blit_tinted(int frame, int x, int y, int tint_pct) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    magic_fx_draws_.push_back(MagicFxDraw{frame, x, y, tint_pct, 0, 0}); // sub_5F305
}

void CombatII::battle_fx_blit_tinted(int frame, int x, int y, int tint_pct,
                                     std::initializer_list<int> colors, bool mode1) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    MagicFxDraw d{frame, x, y, tint_pct, 0, 0}; // sub_5F305
    d.tint_limited = true;
    d.tint_mode1 = mode1;
    int n = 0;
    bool order_ok = true;
    for (int c : colors) {
        if (c < 0 || c >= 256) continue;
        d.tint_mask[(size_t)(c >> 6)] |= 1ull << (c & 63);
        if (n < (int)d.tint_order.size()) d.tint_order[(size_t)n++] = (uint8_t)c;
        else order_ok = false;
    }
    d.tint_count = order_ok ? (uint8_t)n : 0;
    magic_fx_draws_.push_back(d);
}

void CombatII::battle_fx_blit_tinted_unclipped(int frame, int x, int y, int tint_pct) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    magic_fx_draws_.push_back(MagicFxDraw{frame, x, y, tint_pct, 0, 0, false, true}); // sub_5F29D
}

void CombatII::battle_fx_blit_tinted_unclipped(int frame, int x, int y, int tint_pct,
                                               std::initializer_list<int> colors, bool mode1) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    MagicFxDraw d{frame, x, y, tint_pct, 0, 0, false, true}; // sub_5F29D
    d.tint_limited = true;
    d.tint_mode1 = mode1;
    int n = 0;
    bool order_ok = true;
    for (int c : colors) {
        if (c < 0 || c >= 256) continue;
        d.tint_mask[(size_t)(c >> 6)] |= 1ull << (c & 63);
        if (n < (int)d.tint_order.size()) d.tint_order[(size_t)n++] = (uint8_t)c;
        else order_ok = false;
    }
    d.tint_count = order_ok ? (uint8_t)n : 0;
    magic_fx_draws_.push_back(d);
}

void CombatII::battle_fx_redraw_unit(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    MagicFxDraw d{};
    d.frame = -1;
    d.tint_pct = -1;
    d.redraw_unit = unit_index;                 // sub_12F2A between queued sprites
    magic_fx_draws_.push_back(d);
}

// sub_5F093(eax=x, edx=y, ebx=[w][h]+pixels, cl=colour): solid silhouette. Every source pixel
//   that is not 0FFh is replaced by the colour byte, with no palette lookup and no clip. The
//   original walks the 480-stride framebuffer without bounds tests; the port keeps the same
//   linear walk but drops writes outside the buffer.
void CombatII::battle_fx_blit_silhouette(int frame, int x, int y, int color) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    magic_fx_draws_.push_back(MagicFxDraw{frame, x, y, -1, 0, 0, false, false, false, false,
                                          color & 0xFF}); // sub_5F093
}

// sub_5F570 / sub_5F611: draw a frame scaled up or down to the target size (the
// Barrier/Black Hole/Amagedon family changes size over the 0Fh/0Eh timers). A target at
// least as large as the source uses expand (5F570) and a smaller one shrink (5F611); the
// original also calls them separately.
// expand_only covers call sites where the original only calls 5F570 (276B9/2799A/27C5A):
// a smaller target then still goes through 5F570 instead of the shrink routine.
void CombatII::battle_fx_blit_scaled(int frame, int x, int y, int dst_w, int dst_h,
                                     bool expand_only, bool shrink_only) {
    if (frame < 0 || (size_t)frame >= magic_frames_.size()) return;
    if (dst_w <= 0 || dst_h <= 0) return;
    magic_fx_draws_.push_back(MagicFxDraw{frame, x, y, -1, dst_w, dst_h, expand_only, false,
                                          false, shrink_only});
}

void CombatII::battle_fx_present() {
    present_cutscene_frame();                                     // sub_454B3 + sub_5E9E8
    magic_fx_draws_.clear();
}

// sub_5F305(x=eax, y=edx, flat=ebx): same [w][h]+flat input as sub_5EE51, but pixels go
//   through a colour LUT (dword_12764C[source colour]) instead of being copied. sub_611AA
//   builds that LUT once per source colour:
//     effect colour = sub_6098B(source) = RGB(source) * shade / 100  (shade = 100 - ebx)
//     LUT[dest colour] = dword_12854C: RGB(dest)*alpha/100 + effect colour + 9, matched against
//                        the master palette. sub_55B59 installed sub_60B06 (mode 1) here, so
//                        this is not the sub_609F9 nearest match used for dialogue rows 0/1.
//   611AA/6098B: the argument is the effect-colour weight (ebx). 6098B multiplies the source
//   colour by it, and the generator weights the destination by (100 - it) and adds 9 to each
//   channel. The target is stored through `al`, so it wraps modulo 256 exactly like
//   `mov [var], al`.
//   611AA only allocates LUT pages for the colours in its list. sub_5F29D/sub_5F305 test
//   dword_12764C[source] and copy the source byte unchanged when it is NULL, so tint_mask
//   must skip the lookup for every colour outside that list.
//   `mode1` = false is the fireblad exception: sub_5637D installs sub_609F9, builds one 61147
//   page and switches back, so that page must not use sub_60B06 or touch byte_128571.
//   `order`/`order_count` carry sub_611AA's colour list: all pages are built in that order
//   before the pixel loop, so the shared state advances exactly as the original's 611AA call.
void CombatII::blit_frame_tinted(int x, int y, const MagicFxFrame& fr, int tint_pct, bool clip,
                                 const std::array<uint64_t, 4>* tint_mask, bool mode1,
                                 const uint8_t* order, int order_count) {
    if (fr.flat.empty() || fr.w <= 0 || fr.h <= 0) return;
    uint8_t* dst = video_.get_backbuffer();
    if (!dst) return;
    // Drop the cache when the weather- or time-adjusted master palette changes. A page that
    // inherited byte_128571 (no mode-1 candidate) depends on the shared global, so it is
    // rebuilt once per call instead of keeping the value from its first build. Mode is part of
    // the key because fireblad's 61147 page is built while sub_609F9 is installed.
    struct TintLut { std::vector<uint8_t> lut; bool order_dependent = false; uint32_t gen = 0; };
    static std::unordered_map<uint32_t, TintLut> cache;
    static uint32_t cache_pal = 0;
    static uint32_t cache_gen = 0;
    uint32_t pal_hash = 2166136261u;
    for (int i = 0; i < 256; ++i)
        pal_hash = (pal_hash ^ (uint32_t)(battle_master_palette_[i][0] |
                                          (battle_master_palette_[i][1] << 8) |
                                          (battle_master_palette_[i][2] << 16))) * 16777619u;
    if (pal_hash != cache_pal) { cache.clear(); cache_pal = pal_hash; }
    ++cache_gen;

    const int arg = std::max(0, std::min(100, tint_pct));   // 611AA ebx
    auto tint_key = [&](uint8_t c) -> uint32_t {
        return ((uint32_t)c << 8) | (uint32_t)arg | (mode1 ? 0x10000u : 0u);
    };
    // sub_611AA builds every listed page in list order, then 5F305/5F29D draws pixels without
    // touching the generator. Reproduce that order here: a complete cached page replays the
    // value it ended on, while a page that inherited byte_128571 is rebuilt from the value the
    // preceding page left. The pixel loop below must not advance the global again.
    if (order && order_count > 0) {
        for (int k = 0; k < order_count; ++k) {
            const uint8_t c = order[k];
            const uint32_t key = tint_key(c);
            auto it = cache.find(key);
            if (it == cache.end() || (mode1 && it->second.order_dependent)) {
                std::vector<uint8_t> lut(256);
                const bool complete = build_shade_row_original(battle_master_palette_, c, arg,
                                                               lut.data(), mode1);
                if (it == cache.end()) it = cache.emplace(key, TintLut{}).first;
                it->second.lut = std::move(lut);
                it->second.order_dependent = !complete;
                it->second.gen = cache_gen;
            } else if (mode1) {
                shade_mode1_replay_last(it->second.lut[255]);
            }
        }
    }

    const long base = (long)y * SCREEN_W + x;               // sub_5EB00 destination
    const long limit = (long)SCREEN_W * SCREEN_H;
    for (int row = 0; row < fr.h; ++row) {
        for (int col = 0; col < fr.w; ++col) {
            long off;
            if (clip) {
                const int dy = y + row;
                if (dy < 0 || dy >= 0xC7) continue;       // 5F305 clips at C7h
                const int dx = x + col;
                if (dx < 0 || dx >= 0x13F) continue;      // 5F305 clips at 13Fh
                off = (long)dy * SCREEN_W + dx;
            } else {
                // sub_5F29D advances the framebuffer pointer by the stride with no bounds
                // test. Keep the same linear walk but drop writes outside the buffer.
                off = base + (long)row * SCREEN_W + col;
                if (off < 0 || off >= limit) continue;
            }
            const uint8_t px = fr.flat[(size_t)row * (size_t)fr.w + (size_t)col];
            if (px == 0xFF) continue;                               // transparent
            if (tint_mask &&
                (((*tint_mask)[(size_t)(px >> 6)] >> (px & 63)) & 1ull) == 0) {
                dst[(size_t)off] = px;                               // no LUT: source colour
                continue;
            }
            const uint32_t key = tint_key(px);
            auto it = cache.find(key);
            if (it == cache.end() ||
                (it->second.order_dependent && it->second.gen != cache_gen)) {
                std::vector<uint8_t> lut(256);
                // 611AA calls 6098B(px) and then dword_12854C for every destination entry;
                // after sub_55B59 that pointer is sub_60B06 (mode 1).
                const bool complete = build_shade_row_original(battle_master_palette_, px, arg,
                                                               lut.data(), mode1);
                if (it == cache.end()) it = cache.emplace(key, TintLut{}).first;
                it->second.lut = std::move(lut);
                it->second.order_dependent = !complete;
                it->second.gen = cache_gen;
            }
            dst[(size_t)off] = it->second.lut[dst[(size_t)off]];
        }
    }
}

// sub_5EE51: blit a [w][h]+flat block (0xFF transparent) to the back buffer.
// One queued draw, shared by the post-unit flush and by the under-units gap
// (render_battle_map), so the z-order differs but the blitter selection is identical.
void CombatII::battle_fx_draw_magic_effect(const MagicFxDraw& d) {
    if (d.shade_rect) {
        fx_shade_rect(d.x, d.y, d.dst_w, d.dst_h);            // sub_5EDDE
        return;
    }
    if (d.redraw_unit >= 0) {
        battle_draw_unit_now(d.redraw_unit);                 // sub_12F2A marker
        return;
    }
    if (d.frame < 0 || (size_t)d.frame >= magic_frames_.size()) return;
    const MagicFxFrame& fr = magic_frames_[(size_t)d.frame];
    if (fr.flat.empty()) return;
    static std::vector<uint8_t> dbuf;
    dbuf.resize(4 + fr.flat.size());
    dbuf[0] = (uint8_t)(fr.w & 0xFF); dbuf[1] = (uint8_t)(fr.w >> 8);
    dbuf[2] = (uint8_t)(fr.h & 0xFF); dbuf[3] = (uint8_t)(fr.h >> 8);
    std::memcpy(dbuf.data() + 4, fr.flat.data(), fr.flat.size());
    if (d.dst_w > 0) {
        // sub_5F570 / sub_5F611: expand when the target is at least the source size;
        // explicit 5F611 call sites force shrink even for a larger target.
        if (d.expand_only || (!d.shrink_only && d.dst_w >= fr.w && d.dst_h >= fr.h))
            blit_scale_expand(d.x, d.y, dbuf.data(), d.dst_w, d.dst_h);
        else
            blit_scale_shrink(d.x, d.y, dbuf.data(), d.dst_w, d.dst_h);
    } else if (d.silhouette >= 0) {
        // sub_5F093: fill every non-transparent pixel with the colour byte.
        const long base = (long)d.y * SCREEN_W + d.x;
        const long limit = (long)SCREEN_W * SCREEN_H;
        for (int row = 0; row < fr.h; ++row) {
            for (int col = 0; col < fr.w; ++col) {
                if (fr.flat[(size_t)row * (size_t)fr.w + (size_t)col] == 0xFF) continue;
                const long off = base + (long)row * SCREEN_W + col;
                if (off < 0 || off >= limit) continue;
                video_.get_backbuffer()[off] = (uint8_t)d.silhouette;
            }
        }
    } else if (d.clip319) {
        blit_flat_clip319(d.x, d.y, dbuf.data());                       // sub_5EFB9
    } else if (d.tint_pct < 0) {
        blit_flat_transparent(d.x, d.y, dbuf.data());                   // sub_5EE51
    } else {
        blit_frame_tinted(d.x, d.y, fr, d.tint_pct, !d.unclipped,
                          d.tint_limited ? &d.tint_mask : nullptr,
                          d.tint_mode1,
                          d.tint_count ? d.tint_order.data() : nullptr,
                          d.tint_count);                                 // sub_5F305 / 5F29D
    }
}

void CombatII::render_magic_effect_layer() {
    for (const MagicFxDraw& d : magic_fx_draws_)
        battle_fx_draw_magic_effect(d);
    magic_fx_draws_.clear();
    if (magic_fx_frame_ < 0 || (size_t)magic_fx_frame_ >= magic_frames_.size()) return;
    const MagicFxFrame& fr = magic_frames_[(size_t)magic_fx_frame_];
    if (fr.flat.empty()) return;
    static std::vector<uint8_t> buf;
    buf.resize(4 + fr.flat.size());
    buf[0] = (uint8_t)(fr.w & 0xFF); buf[1] = (uint8_t)(fr.w >> 8);
    buf[2] = (uint8_t)(fr.h & 0xFF); buf[3] = (uint8_t)(fr.h >> 8);
    std::memcpy(buf.data() + 4, fr.flat.data(), fr.flat.size());
    blit_flat_transparent(magic_fx_x_, magic_fx_y_, buf.data());
}

// sub_4C605 + F13B0: validate R -> pick target -> run -> spend MP -> drain TP.
// Returns 0 = done, 3 = the handler wants its target/area cursor again, 4 = failure.
// The caller keeps the 4A483 cursor on 3 for 28982 and loops the 4A483 centre for
// 28B24/28C8A/2B031; every failure returns to 4D674 (the ring).
// The handler table follows the order sub_2C643 writes into dword_F13B0[49]:
//   q1 = g*7+d -> {row 0: 2B73F,2B74A,2B75A,2B79C,2B7C0,2B7DC,2B822},
//   {row 1: 2B82D,2B83D,2B848,2B86C,2B890,2B8A6,2B8F3},
//   {row 2: 2B903,2B90E,2B919,2B95B,2B97F,2B995,2B9BD},
//   {row 3: 2B9C8,2BA8E,2BBB7,2BBDB,2BC05,2BC3B,2BDF9},
//   {row 4: 2BE3B,2BE69,2BE90,2BEB7,2BEDE,2BF08,2BF2F},
//   {row 5: 2BF59,2BF6C,2BF82,2BF95,2BFA8,2BFBE,2BFD4},
//   {row 6: 2BFEA,2C00E,2C28F,2C36A,2C468,2C566,2C62C}.
int CombatII::battle_cast_magic(int unit_index, int r_code, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 4;
    auto& u = units_[(size_t)unit_index];
    if (r_code == -1) {                                  // sub_4C605: cmp ebx,-1 -> "Wrong Spell!" (sub_48612)
        battle_unit_label(unit_index, "Wrong Spell!");
        return 4;
    }
    const int g = r_code / 21, q1 = r_code / 3, d = q1 % 7, k = r_code % 3;
    if (g < 0 || g > 6 || d < 0 || d > 6 || k < 0 || k > 2) return 4;
    battle_spell_clear_pending();   // a previous aborted cast must not settle in this one
    // dword_74492 == 1 (sub_28422 AI auto target): the caller sub_432A0 handles the gates
    // and the MP/TP cost.
    const bool ai = battle_spell_auto_;
    // 4C605 gates, in order.
    if (!ai && battle_spell_kind(u, g) != k) {
        battle_unit_label(unit_index, "Wrong Spell!");   // sub_4C605 -> sub_48612
        if (battle_trace_) fprintf(stderr, "COMBAT: magic Wrong Spell! unit=%d R=%d\n", u.id, r_code);
        return 4;
    }
    const int thr = battle_spell_thr(u, d);
    if (!ai && (int)u.combat_acc57 + battle_tp() < thr) {
        battle_unit_label(unit_index, "No TP!");         // sub_4C605 -> sub_48612
        if (battle_trace_) fprintf(stderr, "COMBAT: magic No TP! unit=%d R=%d\n", u.id, r_code);
        return 4;
    }
    if (!ai && (int)u.combat_mp_50 < (int)kSpellCost[d]) {
        battle_unit_label(unit_index, "No MP!");         // sub_4C605 -> sub_48612
        if (battle_trace_) fprintf(stderr, "COMBAT: magic No MP! unit=%d R=%d\n", u.id, r_code);
        return 4;
    }
    battle_spell_name_ = kSpellNames[r_code];   // sub_28883: dword_F13AC = off_7423C[R]
    if (battle_trace_) fprintf(stderr, "COMBAT: magic cast unit=%d R=%d %s\n", u.id, r_code, kSpellNames[r_code]);
    // Wrappers 2BC05 (Heal Wind) and 2BDF9 (Sun Light) load their SSPs before the
    // sub_2A75A call. Manual casts load in begin_magic_aim; an AI cast reaches the
    // handler directly, so load the kind 3/4 SSPs here for the AI path.
    if (ai && (q1 == 25 || q1 == 27)) battle_spell_load_ssps(r_code);
    int rc = 4;
    // Effect target coordinates (the handler's tile once chosen, otherwise the click = -1)
    const int fx_tx = tx, fx_ty = ty;
    switch (q1) {
        // ---- Row 0: Fire (Fire Arrow/Blade/Field/Gazer/Salamanda/Explosion/Meteor) ----
        case 0: rc = battle_spell_28ed6(unit_index, 0, k, tx, ty); break;
        case 1: rc = battle_spell_29273(unit_index, 0x01, k, tx, ty); break;
        case 2: rc = battle_spell_field(unit_index, 0, k, tx, ty); break;
        case 3: rc = battle_spell_wave(unit_index, 0, k, tx, ty, true); break;
        case 4: rc = battle_spell_summon(unit_index, k, 7, 0x17A, 0x5A); break;   // Salamanda
        case 5: rc = battle_spell_2a1c6(unit_index, 0, k); break;           // Explosion
        case 6: battle_item_2a75a(unit_index, 0, k); rc = 0; break;         // Meteor
        // ---- Row 1: Ice (Ice Missile/Blade/Fog/Fist/Marid/Leopard/Star Tearer) ----
        case 7:  rc = battle_spell_28ed6(unit_index, 1, k, tx, ty); break;
        case 8:  rc = battle_spell_29273(unit_index, 0x02, k, tx, ty); break;
        case 9:  rc = battle_spell_field(unit_index, 1, k, tx, ty); break;
        case 10: rc = battle_spell_wave(unit_index, 1, k, tx, ty, true); break;
        case 11: rc = battle_spell_summon(unit_index, k, 8, 0x176, 0x59); break;  // Marid
        case 12: rc = battle_spell_2a1c6(unit_index, 1, k); break;          // Leopard
        case 13: battle_item_2a75a(unit_index, 1, k); rc = 0; break;        // Star Tearer
        // ---- Row 2: Thunder (L.Bolt/T.Blade/E.Field/E.Wave/Djinni/P.Lighting/Mega Thunder) ----
        case 14: rc = battle_spell_28ed6(unit_index, 2, k, tx, ty); break;
        case 15: rc = battle_spell_29273(unit_index, 0x04, k, tx, ty); break;
        case 16: rc = battle_spell_field(unit_index, 2, k, tx, ty); break;
        case 17: rc = battle_spell_wave(unit_index, 2, k, tx, ty, true); break;
        case 18: rc = battle_spell_summon(unit_index, k, 9, 0x16E, 0x58); break;  // Djinni
        case 19: rc = battle_spell_2a1c6(unit_index, 2, k); break;          // P.Lighting
        case 20: battle_item_2a75a(unit_index, 2, k); rc = 0; break;        // Mega/Giga/Pow Thunder
        // ---- Row 3: Heal family (q1 21..27) ----
        //   dword_F13B0 holds 49 entries (sub_2C643 initialises 7 rows x 7 columns,
        //   q1 = 7g+d). k (= R%3) is a stage variant of the same spell, so one handler
        //   per q1. The name table off_7423C[R] also has 147 (= 49x3) entries, so R >= 147
        //   does not exist.
        case 21: rc = battle_spell_2b9c8(unit_index, k, tx, ty); break;         // 2B9C8 Heal
        case 22: rc = battle_spell_2ba8e(unit_index, k, tx, ty); break;         // 2BA8E Wide Heal
        case 23: rc = battle_spell_2b1d0(unit_index, 0, k, tx, ty); break;      // 2BBB7 Cure -> 2B1D0
        case 24: rc = battle_spell_2a1c6(unit_index, 3, k); break;              // 2BBDB Turn Undead
        case 25: battle_item_2a75a(unit_index, 3, k); rc = 0; break;            // 2BC05 Heal Wind
        case 26: rc = battle_spell_2bc3b(unit_index, k); break;                 // 2BC3B Revible
        case 27: battle_item_2a75a(unit_index, 4, k); rc = 0; break;            // 2BDF9 Sun Light
        // ---- Row 4: buff / debuff (q1 28..34) ----
        case 28: rc = battle_spell_2b391(unit_index, 0x08, k, tx, ty); break;   // 2BE3B Power UP
        case 29: rc = battle_spell_2b391(unit_index, 0x10, k, tx, ty); break;   // 2BE69 Speed UP
        case 30: rc = battle_spell_2b391(unit_index, 0x20, k, tx, ty); break;   // 2BE90 Magic Armor
        case 31: rc = battle_spell_2b391(unit_index, 0x40, k, tx, ty); break;   // 2BEB7 Bless
        case 32: rc = battle_spell_2b391(unit_index, 0x800, k, tx, ty); break;  // 2BEDE Silence / Steal MP
        case 33: rc = battle_spell_2a1c6(unit_index, 4, k); break;              // 2BF08 Barrier
        case 34: rc = battle_spell_2b391(unit_index, 0x2000, k, tx, ty); break; // 2BF2F Curse
        // ---- Row 5: summon (q1 35..41, Bat/Slime/Goblin/Orc/Ogre/Golem/Gargoyle) ----
        case 35: rc = battle_spell_summon(unit_index, k, 0, 0x72, 0x4C); break;  // 2BF59
        case 36: rc = battle_spell_summon(unit_index, k, 1, 0x80, 0x48); break;  // 2BF6C
        case 37: rc = battle_spell_summon(unit_index, k, 2, 0x6D, 0x3F); break;  // 2BF82
        case 38: rc = battle_spell_summon(unit_index, k, 3, 0x6F, 0x41); break;  // 2BF95
        case 39: rc = battle_spell_summon(unit_index, k, 4, 0x177, 0x43); break; // 2BFA8
        case 40: rc = battle_spell_summon(unit_index, k, 5, 0x173, 0x53); break; // 2BFBE
        case 41: rc = battle_spell_summon(unit_index, k, 6, 0x16F, 0x52); break; // 2BFD4
        // ---- Row 6: status / instant death (q1 42..48) ----
        case 42: rc = battle_spell_2b1d0(unit_index, 1, k, tx, ty); break;      // 2BFEA Confuse
        case 43: rc = battle_spell_2c00e(unit_index, k, tx, ty); break;         // 2C00E Melt Item
        case 44: rc = battle_spell_2c28f(unit_index, k, tx, ty); break;         // 2C28F Death
        case 45: rc = battle_spell_2c36a(unit_index, k); break;                 // 2C36A Soul Recall
        case 46: rc = battle_spell_2c468(unit_index, k, tx, ty); break;         // 2C468 DNA Change
        case 47: rc = battle_spell_2c566(unit_index, k, tx, ty); break;         // 2C566 Black Hole
        case 48: rc = battle_spell_2a1c6(unit_index, 5, k); break;              // 2C62C Dark Zone/Atomic/Amageddon
        default:
            // Q1 only ranges 0..48 (all of dword_F13B0[49] is handled above). Defensive only.
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: magic q1=%d out of range unit=%d\n", q1, u.id);
            return 4;
    }
    if (rc != 0) {
        if (battle_trace_)
            fprintf(stderr, "COMBAT: magic handler q1=%d rc=%d unit=%d\n", q1, rc, u.id);
        return rc;
    }
    if (should_exit_ || (size_t)unit_index >= units_.size()) return 0;
    // The 2A75A family (off_2A746), the 29722 wave handler (q1 3/10/17), and Soul Recall
    // (q1 45: per-corpse 2B5C4 -> 272AD) load their SSP and run the NSP driver inside the
    // handler; every other handler leaves the presentation to battle_magic_fx here.
    const int q1_fx = r_code / 3;
    // Turn Undead (q1 24) plays its per-target 59675 star in the handler, so it must not also
    // run the 72..74 fx_driver through battle_magic_fx.
    const bool fx_inside_handler =
        (q1_fx == 1 || q1_fx == 3 || q1_fx == 4 || q1_fx == 6 || q1_fx == 8 ||
         q1_fx == 10 || q1_fx == 11 || q1_fx == 13 || q1_fx == 15 || q1_fx == 17 ||
         q1_fx == 18 || q1_fx == 20 || q1_fx == 21 || q1_fx == 22 || q1_fx == 23 ||
         q1_fx == 24 || q1_fx == 25 || q1_fx == 26 || q1_fx == 27 ||
         q1_fx == 28 || q1_fx == 29 || q1_fx == 30 || q1_fx == 31 ||
         q1_fx == 32 || q1_fx == 33 || q1_fx == 34 || q1_fx == 42 ||
         q1_fx == 43 || q1_fx == 44 || q1_fx == 45 || q1_fx == 46 || q1_fx == 47);
    // 29273 (q1 1/8/15) loads/plays enchant.ssp and runs its driver before 2914A;
    // 2B391 (q1 28..32/34) plays its effect per target inside the handler;
    // 2A1C6 kind 4 (q1 33) runs 2690B before the status loop; 2B9C8/2BA8E (q1 21/22) load
    // heal.ssp and run 2476E/25047/25254/253DC/25591 before 12124/2ACCB; 2B1D0 (q1 23/42)
    // loads cure/poison.ssp from its wrapper before 25C88; summon (q1 4/11/18) and Revible
    // (q1 26) load their SSPs and run their effects inside the handler;
    // 2C00E/2C28F/2C468 (q1 43/44/46) load their SSP and run 204E8/26C9A/275A4 before
    // their roll/state step; 2C566 loads b-hole/bolt3 and plays 26E1F in the handler.
    if (!fx_inside_handler) {
        battle_magic_fx(r_code, unit_index, fx_tx, fx_ty);
        if (should_exit_ || (size_t)unit_index >= units_.size()) return 0;
    }
    auto& uc = units_[(size_t)unit_index];
    if (!ai) { // MP/TP cost (tail of 4C605); AI (sub_432A0) is settled by the caller.
        uc.combat_mp_50 = (uint16_t)((int)uc.combat_mp_50 - (int)kSpellCost[d]);
        battle_consume_tp(unit_index, thr);
    }
    if (battle_trace_) fprintf(stderr, "COMBAT: magic done unit=%d MP=%u TP=%d\n",
                                uc.id, (unsigned)uc.combat_mp_50, battle_tp());
    return 0;
}

// ==== Items (sub_4C19D/4CDBD/4CB5E) ====
// sub_4C19D: builds the dx list in code order. cap = kClassCapFlat with stride 15.
std::vector<int> CombatII::battle_item_menu_ids(int unit_index) {
    std::vector<int> ids;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return ids;
    const auto& u = units_[(size_t)unit_index];
    const int cls = (int)u.combat_class;
    auto cap = [&](int off) { return battle_class_cap15(cls, off); };
    // [5Ch] 1..4 -> 5, 0Fh..16h -> 16: append that one entry and end the list (jmp loc_4C4EB).
    if (u.code_b >= 1 && u.code_b <= 4) { ids.push_back(5); return ids; }
    if (u.code_b >= 0x0F && u.code_b <= 0x16) { ids.push_back(16); return ids; }
    // HP: item 0 only while max/10 < cur (x100 raw) (`cmp eax,[48h]; jge skip`).
    if (battle_max_hp_raw(u) / 10 < battle_hp_raw(u)) ids.push_back(0);
    // sub_4C19D compares every table gate with `cmp ...,1`; a value of 2 does not count.
    if (cap(0) == 1) ids.push_back(5);
    // With byte_BA84E == 0, id/[5Bh]/word_FD8Bx == 0 adds 16 (one-shot summon).
    if (sce_map_kind_ == 0 &&
        ((u.id == 2 && u.combat_type_5b == 0x20 && battle_fd8bc_ == 0) ||
         (u.id == 0x16 && u.combat_type_5b == 0x3B && battle_fd8be_ == 0) ||
         (u.id == 0x1D && u.combat_type_5b == u.id && battle_fd8c0_ == 0))) ids.push_back(16);
    if (cap(1) == 1 && sce_map_kind_ < 2) {
        // loc_4C281 (81410..81430): unk_731AD == 1, kind < 2, class 26h needs [0Dh] == 1,
        // then sub_1093D(x,y): raw > 100 subtracts 100 and the low nibble must not be 8.
        const size_t ti = (size_t)(int8_t)u.y * map_w_ + (size_t)(int8_t)u.x;
        int attr = (!tile_attr_.empty() && ti < tile_attr_.size()) ? (int)tile_attr_[ti] : 0;
        if (attr > 0x64) attr -= 0x64;
        if ((attr & 0xF) != 8 && !(cls == 0x26 && u.unit_kind_0d != 1)) ids.push_back(1);
    }
    if (cap(2) == 1) ids.push_back(3);
    if (cap(3) == 1) ids.push_back(6);
    if (cap(4) == 1) ids.push_back(4);
    if (cap(5) == 1) {
        const size_t ti = (size_t)(int8_t)u.y * map_w_ + (size_t)(int8_t)u.x;
        int attr = (!tile_attr_.empty() && ti < tile_attr_.size()) ? (int)tile_attr_[ti] : 0;
        if (attr > 0x64 && (((attr - 0x64) & 0xF) == 2 || ((attr - 0x64) & 0xF) == 3)) ids.push_back(2);
    }
    if (cap(6) == 1) ids.push_back(7);
    if (cap(7) == 1) ids.push_back(8);
    if (cap(8) != 0) ids.push_back(9);                        // unk_731B4 != 0 (cmp ..,0; jz)
    if (cap(9) == 1 && !(u.flags_84 & 2)) ids.push_back(0x0A);  // unk_731B5==1 && !([84h]&2)
    if (cap(10) == 1) ids.push_back(0x0B);
    if (cap(11) == 1) ids.push_back(0x0C);
    if (cap(12) == 1) ids.push_back(0x0D);
    if (battle_class_capflat(cls, 13) == 1 && !(u.flags_84 & 4)) ids.push_back(0x0E);
    if (battle_class_capflat(cls, 14) == 1) ids.push_back(0x0F);
    if (u.combat_value_43 > 0x32) ids.push_back(0x11);
    return ids;
}

// Test hook (G2_INPUT_SCRIPT KEY m) for magic selection: fills battle_magic_options_ with
// the 7 spells of the current group page (R = g*21+d*3+k) and draws nothing (the original
// UI is the 4C72A graphic ring).
void CombatII::battle_magic_show_page(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    const auto& u = units_[(size_t)unit_index];
    battle_magic_options_.clear();
    if (!battle_magic_groups_.empty()) {
        if (battle_magic_page_ < 0 || (size_t)battle_magic_page_ >= battle_magic_groups_.size())
            battle_magic_page_ = 0;
        const int g = battle_magic_groups_[(size_t)battle_magic_page_];
        const int k = battle_spell_kind(u, g);
        if (k >= 0)
            for (int d = 0; d < 7; ++d) battle_magic_options_.push_back(g * 21 + d * 3 + k);
    }
}

// sub_2CACA: ITEM.DAT 0x39 percentage bonus. eax = unit (only [5Bh] is used),
//   edx = incoming damage.
//   out = in + in*184A4([5Bh],0x39)/100 (the 184A4 byte is signed, idiv 100).
int CombatII::battle_weapon_2caca(int attacker_index, int damage) {
    if (attacker_index < 0 || (size_t)attacker_index >= units_.size()) return damage;
    const auto& a = units_[(size_t)attacker_index];
    const int adj = (int8_t)battle_lookup_184a4(a.combat_type_5b, 0x39);
    return damage + damage * adj / 100;
}

// sub_2CC3A: runs a V normal attack (2F47F/2F68C call it with edx=5/7/0x0C, ecx=1 and
//   ebx = the fixed damage add: 1000 for 2F47F, 0 for 2F68C, 2000 for 2FED7). Returns -1
//   when the 1D124 gate fails. The tail si is 0x14 (20) for variant 5, 0x19 (25) for 7 and
//   0x1E (30) for 0x0C.
//   Targets are the whole F0648 list (= battle_target_list_) filled by 1D124; per target it
//   computes base = 1D770(attacker, target, ebx=0, ecx=0), scaled = si*base/10,
//   final = 2CACA(scaled + add), then applies 45BFB / HP loss / 45ED2, finishes with the
//   287AF/1ED45/12124 equivalents and returns 1.
//   Deviation: presentation (454B3/5F517/5F3FD/5EECF/5EE51/5E9E8/44D6E family, the large
//   0x90-frame sequence) is replaced by log output; gameplay (targets, damage, death,
//   triggers) is equivalent. Extra F0648 collection (28B24 and so on) is approximated by
//   1D124.
int CombatII::battle_weapon_2cc3a(int unit_index, int variant, int sfx_id, int add) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    int si = -1;
    if (variant == 5) si = 0x14;
    else if (variant == 7) si = 0x19;
    else if (variant == 0x0C) si = 0x1E;
    if (si < 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 2cc3a unit=%d variant=%d unknown -> -1\n",
                                    units_[(size_t)unit_index].id, variant);
        return -1;
    }
    const int n = battle_range_collect(unit_index);
    if (n <= 0 || battle_target_list_.empty()) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 2cc3a unit=%d variant=%d 1D124 empty -> -1\n",
                                    units_[(size_t)unit_index].id, variant);
        return -1;
    }
    const std::vector<int> targets = battle_target_list_;
    if (battle_trace_) fprintf(stderr, "COMBAT: 2cc3a unit=%d variant=%d si=%d targets=%zu\n",
                                units_[(size_t)unit_index].id, variant, si, targets.size());
    auto& A = units_[(size_t)unit_index];
    // Original sub_2CC3A (ASM 39805..39806): `sub_11F74(x, y, ebx=0)` is not a camera move
    // but a call that clears the unit's own cell in the occupancy map (dword_CC998); the
    // restore is sub_11E04 at the end (ASM 40313). Then `[+64h]=5` and sub_10971/10988 give
    // the screen position to draw at. There is no camera call inside this routine; that is
    // the caller's job (AI: sub_3FFD4 calls sub_1124A right before the handler; player:
    // sub_4C98A does not, because entering the ring already centred the unit).
    // The port models the cleared CC998 base cell (sub_11F74) with fx_base_cell_cleared;
    // the presentation sets it after registering the targets and clears it at the end.
    // The presentation (44D89 all targets -> [+64h]=5 -> 5 swing poses -> dim -> afterimage,
    // shake, cleanup) lives in combatii_fx_weapon.cpp; the damage loop follows it.
    battle_fx_2cc3a_anim(unit_index, variant, sfx_id);
    std::vector<BattleDamageFx> fx;
    fx.reserve(targets.size());
    for (size_t slot = 0; slot < targets.size(); ++slot) {
        const int ti = targets[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& T = units_[(size_t)ti];
        if (!T.active || T.hp <= 0) continue;
        const int base = battle_damage(unit_index, ti, 0, 0, 0); // sub_1D770(ebx=0, ecx=0)
        const int scaled = si * base / 10;
        // `mov edx,[esp+76h]; sar edx,10h; add edx,eax` folds the 4th argument (bx, stored
        // at var_18 = the high word of [esp+76h]) into the damage before 2CACA (ASM 0x2D3F8).
        const int fin = battle_weapon_2caca(unit_index, scaled + add);
        if (battle_trace_) fprintf(stderr, "COMBAT: 2cc3a unit=%d -> target=%d base=%d scaled=%d add=%d final=%d\n",
                                    A.id, T.id, base, scaled, add, fin);
        battle_damage_fx_prepare(unit_index, ti, (int)slot, fin, fx); // 45BFB + [48h] -= fin + 45ED2
    }
    battle_damage_fx_play(fx, targets);                              // sub_287AF
    game_timer_set(6);                                               // sub_1033B(6)
    battle_damage_fx_triggers(targets, unit_index);                  // sub_1ED45(caster)
    if (!should_exit_ && (size_t)unit_index < units_.size())
        reset_unit_pose(units_[(size_t)unit_index]);                 // sub_12124(caster)
    return 1;
}

// sub_2CA40: V-weapon 1..3 branch (first step of the si != 0 path). Picks a threshold pair
// from [+35], compares unk_74144[[+36]*20+[+37]] against it and returns 3/2/1.
// With [+37] == 0 it first sets [+36] = rand(12); at the end [+37] = ([+37]+1)%20.
// The threshold table is 20 bytes at EXE file offset 0x32DFA (off_2C9FA; IDA mislabels the
// first 2 dwords as offsets - the low/high words are the thresholds):
// (6,16),(2,12),(0,10),(0,6),(0,2). All static SCE values of [35] are <= 4, so only 0..4 is
// supported and anything else trips a warning and returns 1. The port LCG differs from DOS
// rand() in general.
int CombatII::battle_weapon_2ca40(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 1;
    auto& u = units_[(size_t)unit_index];
    static constexpr int kThresh[5][2] = {{6,16},{2,12},{0,10},{0,6},{0,2}};
    const int sel = (int)u.weap_35;
    if (sel < 0 || sel > 4) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: 2ca40 unit=%d sel35=%d out of range (Tripwire, return 1)\n",
                                    u.id, sel);
        return 1;
    }
    if (u.weap_37 == 0) {
        u.weap_36 = (uint8_t)combat_rand(12);
        if (battle_trace_) fprintf(stderr, "COMBAT: 2ca40 unit=%d randomize row36=%u ([37]==0)\n",
                                    u.id, (unsigned)u.weap_36);
    }
    const int row = (int)u.weap_36, col = (int)u.weap_37;
    int pattern = 0;
    if (row >= 0 && row < kBattleHitPatternRows && col >= 0 && col < kBattleHitPatternCols)
        pattern = (int)(int8_t)kBattleHitPattern[(size_t)row * 20u + (size_t)col];
    else if (battle_trace_)
        fprintf(stderr, "COMBAT: warning: 2ca40 unit=%d row/col out of range (%d,%d, Tripwire pattern=0)\n",
                u.id, row, col);
    const int lo = kThresh[sel][0], hi = kThresh[sel][1];
    int ret = 1;
    if (pattern < lo) ret = 3;
    else if (pattern < hi) ret = 2;
    else ret = 1;
    u.weap_37 = (uint8_t)(((int)u.weap_37 + 1) % 20);
    if (battle_trace_) fprintf(stderr, "COMBAT: 2ca40 unit=%d sel=%d row=%d col=%d pat=%d lo=%d hi=%d -> %d (next col=%u)\n",
                                u.id, sel, row, col, pattern, lo, hi, ret, (unsigned)u.weap_37);
    return ret;
}

// sub_301BB: V-weapon self-damage plus presentation. eax = unit, edx = weapon idx (0..12),
//   ebx = 0 (si != 0) / 1 (si == 0).
//   ecx = (bx == 0 ? 753F4 : 75440)[idx] >> 16, skipped when <= 0.
//   dmg = min(fixed, [48h]-100) and [48h] -= dmg.
//   1124A -> 45BFB -> 45ED2(facing) -> 1033B(3) -> 25 frames
//   (454B3/45F29/45CCB/5E9E8/499E4) -> 12124 -> 53797(mode 1) -> 499DA(0x24).
//   Self-damage always leaves at least 100 raw HP (1 displayed), so it cannot kill. The
//   digits follow the same convention as play_hp_change (45BFB/45CCB).
void CombatII::battle_weapon_301bb(int unit_index, int weapon_idx, int is_leader) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (weapon_idx < 0 || weapon_idx > 24) return;
    if (is_leader && weapon_idx > 12) return; // dword_75440 covers si == 0 (0..12) only
    auto& u = units_[(size_t)unit_index];
    const int fixed = is_leader ? (int)battle_weapon_fixed75440(weapon_idx)
                                : (int)battle_weapon_fixed753f4(weapon_idx);
    if (fixed <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 301bb unit=%d idx=%d leader=%d fixed=%d <=0 skip\n",
                                    u.id, weapon_idx, is_leader, fixed);
        return;
    }
    const int old_raw = battle_hp_raw(u);
    int dmg = old_raw - 100;
    if (dmg > fixed) dmg = fixed;
    if (dmg < 0) dmg = 0;
    if (dmg == 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 301bb unit=%d idx=%d fixed=%d hp_raw=%d -> no damage (clamp)\n",
                                    u.id, weapon_idx, fixed, old_raw);
        return;
    }
    camera_center_on(u.x, u.y); // sub_1124A
    battle_dmg_45bfb(unit_index, 0, dmg); // sub_45BFB(slot 0, raw damage)
    const int new_raw = old_raw - dmg;
    const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
    u.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
    u.hp = new_hp;
    setup_knockback_hit(u, u.facing & 3); // sub_45ED2 edx=[60h]>>24==[63h] facing
    if (battle_trace_) fprintf(stderr, "COMBAT: 301bb unit=%d idx=%d leader=%d fixed=%d dmg=%d hp_raw %d->%d (hp %d)\n",
                                u.id, weapon_idx, is_leader, fixed, dmg, old_raw, new_raw, new_hp);
    if (!small_font_tried_) load_small_font();
    const bool damage_small_font = small_font_loaded_;
    game_timer_set(3); // mov eax,3; call sub_1033B (edx=1 is ignored)
    // The original loops 1..24 (starts at bx=1 and exits at 0x19); the 45F29/45CCB counter
    // also starts at 1.
    for (int f = 1; f < 0x19 && !should_exit_ && !skip_cutscene_; f++) {
        render_battle_frame(); // sub_454B3
        apply_knockback_hit(u, 0, f); // sub_45F29(U, 0, f)
        battle_dmg_45ccb_step(0, f); // sub_45CCB y animation
        battle_dmg_45ccb_draw(unit_index, 0, damage_small_font); // sub_45CCB digits
        render_overlay(); // sub_5E9E8
        video_.present();
        wait_game_tick(); // sub_499E4
    }
    reset_unit_pose(u); // sub_12124 (eax=esi, ebx=1)
    run_unit_hp_trigger(unit_index, -1, 1); // sub_53797(eax=esi, edx=0, ebx=1)
    if (should_exit_) return;
    game_timer_set(0x24);
    wait_game_tick();     // mov eax,24h; call sub_499DA -> falls through to 499E4
}

// sub_2F47F family (F1474 vector idx = si-1, sub_300A0 0..12). 1 on success, -1 on failure.
//   idx0=2F47F, idx8=2F68C: dx1 -> 5, dx2 -> 7, dx3 -> 0x0C passed to 2CC3A, else -1.
//   idx2=2F56C: 2D5A3 plus the [13h] bits (and E3h, or 4<<(dx-1)), always 1.
//   idx4/12=2F5A7: 2D684 and [13h] &= 9Fh, then or 20h when dx < 3 else or 40h, always 1.
//   idx11=2F71E: 1D124 area collection + 1E2EA trails + 2CAF7(mul dx==1?0:dx, add 3000).
//   The remaining vectors (2F592/2F5D7/2F5EF/loc_2F4DE/2F68C/2F6EB/2F706/2F80B/2F98A/
//   2FA1E/2FA41/2FA6E/2FD03/2FED7/2FF36/2FF4B/2FFF9/30049) are handled in
//   battle_weapon_f1474 / battle_weapon_f1474_ext above; the ext dispatcher is entered for
//   idx >= 13, and the fall-through below is only reached for an out-of-table idx.
//   4C98A returns to the ring without spending on -1, and on 1 runs 301BB plus the cost when
//   class != 0x32.
int CombatII::battle_weapon_f1474(int unit_index, int idx, int dx) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    auto& u = units_[(size_t)unit_index];
    if (idx == 0 || idx == 8 || idx == 19) { // idx19=2FED7: same dx 1/2/3 -> 5/7/0xC.
        //   ebx is the fixed add handed to 2CC3A (2F47F: dword_74492>>16 = 1000,
        //   2F68C: dword_744A0>>16 = 0, 2FED7: dword_744B8>>16 = 2000); ecx is the 4th
        //   argument (cx) of 2CC3A and becomes the switch hit-sound id (1 vs 2).
        int variant = -1;
        if (dx == 1) variant = 5;
        else if (dx == 2) variant = 7;
        else if (dx == 3) variant = 0x0C;
        if (variant < 0) {
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[%d]=%s unit=%d dx=%d invalid -> -1\n",
                                        idx, idx == 19 ? "2FED7" : (idx == 8 ? "2F68C" : "2F47F"), u.id, dx);
            return -1;
        }
        const int sfx_id = (idx == 19) ? 2 : 1;   // sub_2FED7 does `mov ecx,2`, the rest `mov ecx,1`
        const int add = (idx == 0) ? 1000 : (idx == 19 ? 2000 : 0);   // dword_74492/744B8>>16
        const int r = battle_weapon_2cc3a(unit_index, variant, sfx_id, add);
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=%s unit=%d dx=%d -> 2CC3A edx=%d add=%d -> %d\n",
                                    idx, idx == 0 ? "2F47F" : (idx == 19 ? "2FED7" : "2F68C"),
                                    u.id, dx, variant, add, r);
        return r;
    }
    if (idx == 2) { // sub_2F56C
        battle_fx_2d5a3(unit_index);                             // sub_2D5A3(counter.nsp)
        if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
        u.combat_flags_13 = (uint8_t)((u.combat_flags_13 & 0xE3) | (4 << (dx - 1)));
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[2]=2F56C unit=%d dx=%d -> [13h]=%02X (return 1)\n",
                                    u.id, dx, (unsigned)u.combat_flags_13);
        return 1;
    }
    if (idx == 4 || idx == 12 || idx == 20) { // sub_2F5A7 (duplicated by F1484/F14A4/F14C4)
        battle_fx_2d684(unit_index);                             // sub_2D684(critical.nsp)
        if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
        u.combat_flags_13 = (uint8_t)(u.combat_flags_13 & 0x9F);
        if (dx < 3) u.combat_flags_13 = (uint8_t)(u.combat_flags_13 | 0x20);
        else u.combat_flags_13 = (uint8_t)(u.combat_flags_13 | 0x40);
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=2F5A7 unit=%d dx=%d -> [13h]=%02X (return 1)\n",
                                    idx, u.id, dx, (unsigned)u.combat_flags_13);
        return 1;
    }
    if (idx == 11) { // sub_2F71E: 1D124 gate -> poses 7/8/9 + 1E2EA arcs -> 2CAF7
        if (dx < 1 || dx > 3) {
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[11]=2F71E unit=%d dx=%d invalid -> -1\n",
                                        u.id, dx);
            return -1;
        }
        // sub_1D124(unit, x, y, facing): rebuild F0648 from the caster's own tile/facing;
        // 2CAF7 then damages every collected target.
        const int n = battle_range_collect(unit_index);
        if (n <= 0) {
            if (battle_trace_) fprintf(stderr, "COMBAT: f1474[11]=2F71E unit=%d dx=%d empty -> -1\n",
                                        u.id, dx);
            return -1;
        }
        load_effect_sprites();                                   // sub_11BB8 (WEA_EFFC table)
        const int mul = (dx == 1) ? 0 : dx;                      // `cmp di,1` -> edi=0
        // loc_2F751: poses 7/8 with 45559+499E4, 4F4CD(14h)+499E4, 4F4CD(1),
        // pose 9, then two 454B3 + 1E2EA(1/2) + 5E9E8 frames.
        u.anim_frame = 7;                                        // mov [esi+64h],7
        game_timer_set(0x10);                                    // sub_1033B(10h)
        battle_fx_present_454b3();                               // sub_45559
        wait_game_tick();                                        // sub_499E4
        u.anim_frame = 8;
        battle_fx_present_454b3();                               // sub_45559
        wait_game_tick();                                        // sub_499E4
        sfx(0x14);                                               // sub_4F4CD(14h)
        wait_game_tick();                                        // sub_499E4
        sfx(1);                                                  // sub_4F4CD(1)
        u.anim_frame = 9;
        render_battle_frame();                                   // 454B3 + 454D5 (fall-through)
        battle_draw_weapon_trail(unit_index, 0, 1);              // sub_1E2EA(edx=1, ebx=1)
        battle_fx_commit();                                      // sub_5E9E8
        wait_game_tick();                                        // sub_499E4
        if (should_exit_) return 1;
        render_battle_frame();                                   // 454B3 + 454D5
        battle_draw_weapon_trail(unit_index, 1, 1);              // sub_1E2EA(edx=2, ebx=1)
        battle_fx_commit();                                      // sub_5E9E8
        battle_weapon_2caf7_loop(unit_index, mul, 3000);
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[11]=2F71E unit=%d dx=%d -> 2CAF7(%d,3000)\n",
                                    u.id, dx, mul);
        return 1;                                               // sub_2F71E: mov eax,1
    }
    if (idx == 1 || idx == 7) { // loc_2F4DE (restrain.nsp, F14D8 auto approximation)
        // The original fills F0648 with a 1AC08 diamond of radius 2D4EB+2CBFB
        // (ITEM[5Bh][0x38]+dx) through 1AC59/1A1F8 and then runs 2D527 (restrain.nsp)
        // plus 197AD (queue removal) per target, with no damage. The port matches the
        // diamond collection, 2CBA1/dim, the per-target 2D527 loop and 197AD. An empty
        // collection still runs the shared 2CBA1/dim/cleanup tail and returns -1.
        if (dx < 1 || dx > 3) {
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[%d]=2F4DE unit=%d dx=%d invalid -> -1\n",
                                        idx, u.id, dx);
            return -1;
        }
        // loc_2F4DE: 2D4EB intro (timer 19h, poses 7/8) and bolt1.ssp before the
        // diamond collection; the restrain table load also precedes it.
        game_timer_set(0x19);                                   // sub_1033B(19h)
        for (int i = 0; i < 2 && !should_exit_; ++i) {
            u.anim_frame = (uint8_t)(7 + i);                    // `add al,7`
            battle_fx_present_454b3();                          // 454B3 + 5E9E8
            wait_game_tick();                                   // sub_499E4
        }
        if (should_exit_) return 1;
        const bool have_restrain = battle_nsp_load("restrain.nsp"); // sub_1FEA4
        battle_ssp_play("bolt1.ssp", 0x32);                     // sub_4F460
        const int base_r = (int8_t)battle_lookup_184a4(u.combat_type_5b, 0x38) + dx; // sub_2CBFB
        const int radius = base_r < 0 ? 0 : base_r;
        const int n = battle_weapon_collect_diamond(unit_index, radius);
        const bool has_targets = n > 0;
        if (battle_trace_) {
            if (has_targets)
                fprintf(stderr, "COMBAT: f1474[%d]=2F4DE unit=%d dx=%d radius=%d targets=%zu (restrain)\n",
                        idx, u.id, dx, radius, battle_target_list_.size());
            else
                fprintf(stderr, "COMBAT: f1474[%d]=2F4DE unit=%d dx=%d radius=%d empty (cleanup, return -1)\n",
                        idx, u.id, dx, radius);
        }
        // loc_2E80C is shared even with an empty F0648: 2CBA1 register -> 44D6E(1,0) ->
        // per target {4F4CD(32h), 2D527, 197AD} -> 44D6E(0) -> 44D75 -> 12124 -> 1FFCD.
        battle_highlight_add_depth(unit_index);                 // sub_2CBA1
        battle_dim_row0_ = true;                                // sub_44D6E(1,0)
        for (int ti : battle_target_list_) {
            if (ti < 0 || (size_t)ti >= units_.size()) continue;
            if (!units_[(size_t)ti].active) continue;
            sfx(0x32);                                         // sub_4F4CD(32h)
            if (have_restrain) battle_fx_2d527(ti);             // sub_2D527
            if (should_exit_) break;
            battle_remove_from_ready_queue(ti);                // sub_197AD
            if (should_exit_) break;
        }
        battle_dim_row0_ = false;                               // sub_44D6E(0)
        battle_highlight_clear();                               // sub_44D75
        battle_target_list_.clear();
        if (!should_exit_ && (size_t)unit_index < units_.size())
            reset_unit_pose(units_[(size_t)unit_index]);        // sub_12124
        battle_nsp_release();                                   // sub_1FFCD (also on empty)
        return has_targets ? 1 : -1;                            // loc_2E80C: count == 0 -> -1
    }
    if (idx == 3 || idx == 9 || idx == 21) { // sub_2F592/2F6EB/2FF36 -> sub_2EB61 (single 1D770+2CACA, add 3000/3000/0)
        const int edi2eb = (idx == 3) ? 0 : (idx == 9 ? 1 : 2); // 2EB61 edx: radius +6+edx; edx<2 adds 2E896 knockback
        // Entry state: ecx=3000, edx=0/1, ebx=dx (1..3). The original picks one target
        // through F14D8 automatic (2EA0C) or manual (4A483), doubles [44h] when dx > 1,
        // then applies base = 1D770, tmp = 3000+base, fin = 2CACA(tmp) to that target.
        // Automatic collection is the lowest scoring unit among 17531/1762C along the front
        // ray at distance 2..R. The manual path uses the F0648 list built by the 1A1F8 calls
        // in the cursor loop (the clicked tile drives 2DA5E, F0648[0] takes the damage).
        if (dx < 1 || dx > 3) {
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[%d]=2EB61 unit=%d dx=%d invalid -> -1\n",
                                        idx, u.id, dx);
            return -1;
        }
        // sub_200DE(unit, 3): centre the camera three tiles ahead before the cursor/collection.
        // The player path already did this when the 4A483 cursor opened (battle_use_weapon).
        if (battle_f14d8_ == 1) {
            const int facing = (int)(uint8_t)u.facing;
            if (facing <= 3) {
                int ccx = (int)(int8_t)u.x, ccy = (int)(int8_t)u.y;
                switch (facing) {
                    case 0: ccy += 3; break;
                    case 1: ccx -= 3; break;
                    case 2: ccy -= 3; break;
                    default: ccx += 3; break;
                }
                camera_center_on(ccx, ccy);                     // sub_200DE(unit, 3)
            }
        }
        const int base_r = (int8_t)battle_lookup_184a4(u.combat_type_5b, 0x38); // sub_2CBFB
        int ti = -1;
        int anim_tx = 0, anim_ty = 0;   // tile passed to 49ADF/2DA5E
        if (battle_f14d8_ == 1) {
            // sub_2EA0C automatic collection; the selected target tile becomes var_10/var_4.
            const int n = battle_weapon_collect_2ea0c(unit_index, (int16_t)(base_r + 6 + edi2eb));
            if (n <= 0) {
                if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=2EB61 unit=%d dx=%d no target -> -1\n",
                                            idx, u.id, dx);
                return -1;
            }
            ti = battle_target_list_[0];
            anim_tx = (int)(int8_t)units_[(size_t)ti].x;
            anim_ty = (int)(int8_t)units_[(size_t)ti].y;
        } else {
            // Manual 4A483 path: F0648 was filled by the 1A1F8 calls in the cursor loop
            // (rejected clicks stay in the list). The clicked tile drives 49ADF/2DA5E,
            // while the damage target is F0648[0].
            if (battle_target_list_.empty()) {
                if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=2EB61 unit=%d dx=%d no target -> -1\n",
                                            idx, u.id, dx);
                return -1;
            }
            ti = battle_target_list_[0];
            anim_tx = battle_pick_tx_ >= 0 ? battle_pick_tx_ : (int)(int8_t)units_[(size_t)ti].x;
            anim_ty = battle_pick_ty_ >= 0 ? battle_pick_ty_ : (int)(int8_t)units_[(size_t)ti].y;
        }
        auto& A = units_[(size_t)unit_index];
        // 2EB61 loc_2ECB5: 49ADF/2CBA1 -> 44D6E(1) -> sub_2DA5E(slight/spearfly/fistlv3) ->
        //   44D6E(0) -> 44D75, then [44h] *= 2 when dx > 1 -> 1D770/2CACA -> [48h] -= fin.
        battle_highlight_add_depth(unit_index);                 // sub_2CBA1 (2EB61 loc_2ECB5)
        // 2EB61 writes no pose here; 2DA5E sets [64h]=9 itself after the 7/8 intro.
        battle_dim_row0_ = true;                                 // sub_44D6E(1)
        // 2EB61 passes the 4A483 click tile (manual) or F0648[0] tile (auto) to 49ADF/2DA5E.
        battle_fx_2da5e(unit_index, anim_tx, anim_ty, edi2eb);
        battle_dim_row0_ = false;                                // sub_44D6E(0)
        battle_highlight_clear();                                // sub_44D75
        if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
        const int16_t orig44 = A.combat_value_44;
        if (dx > 1) A.combat_value_44 = (int16_t)((int32_t)orig44 * 2); // [44h] *= 2 when dx > 1
        const int base = battle_damage(unit_index, ti, 0, 0, 0);
        const int add2eb = (idx == 21) ? 0 : 3000; // 2F6FB: ecx = high word of 744A0+2/744BE (idx21 = 744C0 = 0)
        const int tmp = add2eb + base;
        const int fin = battle_weapon_2caca(unit_index, tmp);
        // loc_2ED0D: [F0648[0]+48h] -= fin (exact raw HP, including the x100 remainder).
        {
            auto& T = units_[(size_t)ti];
            const int new_raw = battle_hp_raw(T) - fin;
            const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
            T.hp = new_hp;
            T.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
        }
        A.combat_value_44 = orig44;                              // restore [44h]
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=2EB61 unit=%d dx=%d -> target=%d base=%d tmp=%d final=%d (2DA5E)\n",
                                    idx, u.id, dx, units_[(size_t)ti].id, base, tmp, fin);
        // loc_2ED0D: edx < 2 runs sub_2E896(target, caster facing) after the HP subtract.
        if (edi2eb < 2) battle_knockback_2e896(ti, A.facing & 3);
        if (should_exit_) return 1;
        // loc_2ED58: sub_46359(target, fin) -> sub_1ED45(caster) -> sub_12124(caster).
        battle_terrain_damage_46359(ti, fin);                    // sub_46359
        if (should_exit_) return 1;
        battle_damage_fx_triggers(battle_target_list_, unit_index); // sub_1ED45(caster)
        if (should_exit_) return 1;
        if ((size_t)unit_index < units_.size())
            reset_unit_pose(units_[(size_t)unit_index]);         // sub_12124(caster)
        return 1;
    }
    if (idx == 5 || idx == 10) { // sub_2F5D7/2F706 -> sub_2E25B (hon.nsp slash + 2CAF7)
        // Entry state: idx5 ecx=7449C>>16 edx=0, idx10 ecx=744A4>>16 edx=1, ebx=dx.
        // R = base+5 (idx5) / base+6 (idx10) with base = 184A4(5Bh, 0x38).
        if (dx < 1 || dx > 3) {
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[%d]=2E25B unit=%d dx=%d invalid -> -1\n",
                                        idx, u.id, dx);
            return -1;
        }
        const int add = (idx == 5) ? 5000 : 3000; // 7449C>>16=1388h, 744A4>>16=0BB8h
        const int base_r = (int8_t)battle_lookup_184a4(u.combat_type_5b, 0x38); // sub_2CBFB
        const int radius = base_r + (idx == 5 ? 5 : 6);
        int end_x = (int)(int8_t)u.x, end_y = (int)(int8_t)u.y;
        int n = 0;
        if (battle_f14d8_ == 1) {
            // sub_2E0F0: automatic E8 landing cell behind the farthest hostile. An empty
            // result returns -1 (loc_2E2B6).
            n = battle_weapon_collect_2e0f0(unit_index, radius, &end_x, &end_y);
            if (n <= 0) {
                if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=2E25B unit=%d dx=%d R=%d empty -> -1\n",
                                            idx, u.id, dx, radius);
                return -1;
            }
        } else {
            if (battle_pick_tx_ < 0 || battle_pick_ty_ < 0) {
                if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[%d]=2E25B unit=%d no 4A483 pick -> -1\n",
                                            idx, u.id);
                return -1;
            }
            // loc_2E37D accepted the cell. loc_2E405 sees si 1 < 2 and loops back to
            // loc_2E2C7, which rebuilds F0648 with edi = sub_49ADF(caster, pick) as the
            // 1A452 range. There is no empty-list gate: the dash and landing still happen.
            const int cx = (int)(int8_t)u.x, cy = (int)(int8_t)u.y;
            const int dist = std::abs(cx - battle_pick_tx_) + std::abs(cy - battle_pick_ty_); // sub_49ADF
            int fx = 0, fy = 0;
            battle_weapon_front_tile(unit_index, fx, fy);          // sub_1A1DE
            n = battle_weapon_collect_rect_actor(unit_index, fx, fy, 1, dist); // loc_2E2C7
        }
        const std::vector<int> targets = battle_target_list_;

        // loc_2E40F: 44D6E(1) -> 2CBA1 -> hon.nsp + death/bomb -> 200DE(unit,3).
        battle_dim_row0_ = true;                                  // sub_44D6E(1)
        battle_highlight_add_depth(unit_index);                   // sub_2CBA1 (41768)
        const bool hon_ok = battle_nsp_load("hon.nsp");           // sub_1FEA4
        battle_ssp_play("death.ssp", 0x32);                       // sub_4F460
        battle_ssp_play("bomb.ssp", 0x33);                        // sub_4F460
        {
            int ccx = 0, ccy = 0;
            if (battle_camera_ahead_200de((int)(uint8_t)u.facing, (int)(int8_t)u.x, (int)(int8_t)u.y,
                                          3, ccx, ccy))
                camera_center_on(ccx, ccy);                       // sub_200DE(unit,3)
        }

        // loc_2E49A: pose 6, 1033B(1Eh), then 3 present/wait frames (6 -> 7 -> 8 -> 9).
        u.anim_frame = 6;
        game_timer_set(0x1E);
        for (int i = 0; i < 3 && !should_exit_; ++i) {
            battle_fx_present_454b3();                            // 454B3 + 5E9E8
            ++u.anim_frame;
            wait_game_tick();                                     // sub_499E4
        }
        battle_highlight_clear();                                 // sub_44D75
        for (int ti : targets) battle_highlight_add(ti);          // sub_44D89 per target
        // sub_11F74(unit.x, unit.y, 0): clear only the base cell of the CC998 footprint.
        u.fx_base_cell_cleared = true;
        u.fx_base_clear_x = (int)(int8_t)u.x;
        u.fx_base_clear_y = (int)(int8_t)u.y;

        // loc_2E54D..loc_2E69D: 12-frame caster NC2 trail (poses 5..9). Each step moves
        // var_20/var_18 (the caster) by (target - caster)/5, so index 11 is the first
        // afterimage and index 0 is the final position near the target. The draw loop
        // then stamps pose 9 silhouettes plus the pose 9/pose 6 main frame at the target.
        const NC2Frame* poses[5] = {};
        for (int i = 0; i < 5; ++i)
            poses[i] = nc2_frame_for_slot(u.sprite_type, u.facing & 3, 5 + i, u.slot_hint);
        const int ax = ((int)u.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 0x0C;
        const int ay = ((int)u.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y - 2;
        int ex = ax, ey = ay;
        if (battle_f14d8_ == 1) {
            // sub_2E0F0 output: the empty E8 tile behind the farthest hostile, not the
            // hostile's own tile. sub_2E25B interpolates the trail to this point.
            ex = (end_x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 0x0C;
            ey = (end_y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y - 2;
        } else if (battle_pick_tx_ >= 0 && battle_pick_ty_ >= 0) {
            // loc_2E37D: sub_4A483 writes the cursor tile into var_1C/var_8. The trail
            // interpolates to that cell and loc_2E6B5 converts it back into the landing
            // tile; the 2E25B cursor only accepts an empty cell at distance >= 2.
            ex = (battle_pick_tx_ - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 0x0C;
            ey = (battle_pick_ty_ - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y - 2;
        }
        int trail_x[12], trail_y[12];
        int tx = ax, ty = ay;                                     // var_20/var_18 start at the caster
        for (int i = 11; i >= 0; --i) {
            tx += (ex - tx) / 5;                                  // var_20 += (var_1C-var_20)/5
            ty += (ey - ty) / 5;                                  // var_18 += (var_8-var_18)/5
            trail_x[i] = tx; trail_y[i] = ty;
        }
        // sub_5F517 reads the 5-dword table copied from loc_2CA23+2. The dword load is
        // [var_4C-2 + 4*(si/3)], so `sar 10h` yields the first word of entry si/3:
        // 3D3Dh, 3C3Ch, 3A3Ah, 3939h (the 5th entry 3838h is past si=11).
        static const uint8_t kHonTrailColor[4] = {0x3D, 0x3C, 0x3A, 0x39};
        sfx(0x32);                                                // sub_4F4CD(32h)
        for (int f = 11; f >= 0 && !should_exit_; --f) {
            game_timer_set((0x0F - f) >> 1);                      // sub_1033B((0Fh-f)>>1)
            // 454B3 falls through 454D5 (dim -> 44DCC -> 13546 -> HUD), so the trail
            // silhouettes and the body pose go on top of the dim/HUD, not under them.
            battle_fx_454b3();                                    // sub_454B3 + sub_454D5
            // The draw loop reads the high word of the dword at `[esp+2si+16h]` (= x[si] at
            // esp+2si+18h) and at `[esp+2si-2]` (= y[si] at esp+2si), so si = 0..f-1 maps
            // straight onto trail_x/trail_y (ASM 0x2E60A-0x2E642). The colour index is si/3.
            for (int s = 0; s < f; ++s) {
                if (!poses[4]) break;
                blit_nc2_frame_solid(trail_x[s] + poses[4]->x_off,
                                     trail_y[s] + poses[4]->y_off,
                                     *poses[4], kHonTrailColor[s / 3]); // sub_5F517
            }
            const NC2Frame* mainf = (f == 11) ? poses[4] : poses[1]; // var_38[4] then var_38[1]
            if (mainf)
                blit_nc2_frame(ex + mainf->x_off, ey + mainf->y_off, *mainf); // sub_5F3FD
            if (f == 11) {
                // sub_2D48A(14h): full-palette 3Fh flash, restored 14h ticks later.
                uint8_t flash[0x100 * 3];
                for (int p = 0; p < 0x100 * 3; ++p) flash[p] = 0x3F;
                wait_retrace(1);                          // 5F9AE waits before writing the DAC
                pal_load_range(0, 0x100, flash);
                video_.present();
                game_timer_set(0x14);
                wait_game_tick();
                wait_retrace(1);                          // 5F9AE waits before writing the DAC
                pal_load_range(0, 0x100, &battle_master_palette_[0][0]);
                video_.present();
                game_timer_set(3);                                // 2D48A -> 1033B(3)
            }
            battle_fx_commit();                                   // sub_5E9E8 after 2D48A
            wait_game_tick();                                     // sub_499E4
        }

        // loc_2E6B5: after the last trail frame the caster lands on the var_1C/var_8
        // endpoint tile (the 2E0F0 E8 cell or the 4A483 landing cell): sub_109A3(var_1C),
        // sub_109CE(var_8+4), then sub_11E04 occupies the new tile (clears
        // fx_base_cell_cleared, which modelled sub_11F74 releasing the start tile). The original has no
        // target-count gate here, so an empty list still lands on the picked cell.
        // var_1C/var_8 are the fixed endpoints ex/ey; var_20/var_18 are only the
        // interpolated trail positions and never reach the endpoint exactly.
        // 109A3 subtracts only the 4px base (the trail's +0C centre offset stays inside
        // the idiv), while 109CE(var_8+4) cancels its own -4 before the sar 4.
        if ((size_t)unit_index < units_.size()) {
            auto& M = units_[(size_t)unit_index];
            const int nx = (ex - cam_fine_x_ - TILE_ANCHOR_X) / TOWN_TILE_W + cam_tile_x_;
            const int ny = ((ey - cam_fine_y_) >> 4) + cam_tile_y_;
            M.x = nx;
            M.y = ny;
            M.anim_frame = 6;                                     // [ebp+64h] = 6
            M.fx_base_cell_cleared = false;                       // sub_11E04 re-occupies the landing tile
        }

        // loc_2E6FD/loc_2E726: 44D75 -> 2CBA1 -> 1214F targets, then 1033B(9), sfx(33)
        // and the 5-frame hon.nsp impact loop (1FFFE at each target centre).
        battle_highlight_clear();                                 // sub_44D75
        battle_highlight_add_depth(unit_index);                   // sub_2CBA1 (41979)
        for (int ti : targets) {
            if (ti < 0 || (size_t)ti >= units_.size()) continue;
            auto& T = units_[(size_t)ti];
            T.anim_frame = (T.sprite_type < 0x12C) ? (uint8_t)0x0A : (uint8_t)0x00; // sub_1214F
        }
        // loc_2E6FD computes each target's 135EB screen centre before the frame loop
        // overwrites the trail-array slots. Fix the centres here so the later map pass
        // (including map_kind 6 facing) cannot move them.
        std::vector<int> stamp_x, stamp_y;
        stamp_x.reserve(targets.size());
        stamp_y.reserve(targets.size());
        for (int ti : targets) {
            if (ti < 0 || (size_t)ti >= units_.size()) continue;
            int scx = 0, scy = 0;
            unit_screen_center(units_[(size_t)ti], scx, scy);      // sub_135EB
            stamp_x.push_back(scx);
            stamp_y.push_back(scy);
        }
        game_timer_set(9);                                        // sub_1033B(9)
        sfx(0x33);                                                // sub_4F4CD(33h)
        if (hon_ok) {
            // loc_2E74A stamps every F0648 entry at its fixed centre; there is no
            // 12-entry cap on the target count.
            // 2E74A reads [var_8+2]>>16, which aliases the low word of var_4: the same
            // 0..4 frame counter loaded into the magic frame index, so f is exact.
            for (int f = 0; f < 5 && !should_exit_; ++f) {
                battle_fx_world_dim();                            // sub_454B3 + sub_454D5
                if (f < (int)magic_frames_.size()) {
                    const MagicFxFrame& fr = magic_frames_[(size_t)f];
                    for (size_t s = 0; s < stamp_x.size(); ++s) {
                        battle_fx_blit(f, stamp_x[s] + fr.xo, stamp_y[s] + fr.yo); // sub_1FFFE
                    }
                    battle_fx_flush();                            // stamp after the dim
                    magic_fx_draws_.clear();                      // consume the stamp queue
                }
                battle_fx_commit();                               // sub_5E9E8
                wait_game_tick();                                 // sub_499E4
            }
        }
        battle_highlight_clear();                                 // sub_44D75
        battle_dim_row0_ = false;                                 // sub_44D6E(0)
        if (should_exit_) { battle_nsp_release(); return 1; }
        const int r = battle_weapon_2caf7_loop(unit_index, dx, add); // sub_2CAF7
        if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]); // 12124
        if (!should_exit_) battle_fx_present_454b3();             // 454B3 + 5E9E8 (before 1FFCD)
        battle_nsp_release();                                     // sub_1FFCD
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d]=2E25B unit=%d dx=%d R=%d -> 2CAF7(%d,%d) -> %d\n",
                                    idx, u.id, dx, radius, dx, add, r);
        if (!should_exit_ && (size_t)unit_index < units_.size() && units_[(size_t)unit_index].active)
            battle_after_move(unit_index);                        // sub_5401B
        return 1;
    }
    if (idx == 6) { // sub_2F5EF (r5 diamond + 2CBA1 + 2D7D2 + 2CAF7 add 4000)
        // The original fills F0648 with a 1AC08 r5 diamond through 1A1F8, goes through
        // 2CBA1/2D7D2 (swstr.nsp) and applies the damage in one go with 2CAF7.
        // add = 7449C+2>>16 = 4000. mul = [esp+2]>>16 = var_8 = dx (the stack alias at
        // [esp+4]); both are exact. An empty collection still runs the presentation and
        // returns 1.
        if (dx < 1 || dx > 3) {
            if (battle_trace_) fprintf(stderr, "COMBAT: warning: f1474[6]=2F5EF unit=%d dx=%d invalid -> -1\n",
                                        u.id, dx);
            return -1;
        }
        // sub_2F5EF: after collecting the r5 diamond (sub_1AC08/1A1F8) it still runs
        // 2CBA1/44D6E/2D7D2/44D6E/44D75 + sub_2CAF7 with an EMPTY list and returns eax=1.
        const int n = battle_weapon_collect_diamond(unit_index, 5);
        if (n <= 0 && battle_trace_)
            fprintf(stderr, "COMBAT: f1474[6]=2F5EF unit=%d dx=%d empty list (still returns 1)\n",
                    u.id, dx);
        // 2CBA1 -> 44D6E(1) -> 2D7D2(swstr.nsp, dl=dx) -> 44D6E(0) -> 44D75 -> 2CAF7.
        battle_highlight_add_depth(unit_index);                  // sub_2CBA1
        battle_dim_row0_ = true;                                 // sub_44D6E(1)
        battle_fx_2d7d2(unit_index, dx);                         // sub_2D7D2
        battle_dim_row0_ = false;                                // sub_44D6E(0)
        battle_highlight_clear();                                // sub_44D75
        if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
        const int r = battle_weapon_2caf7_loop(unit_index, dx, 4000);
        if (battle_trace_) fprintf(stderr, "COMBAT: f1474[6]=2F5EF unit=%d dx=%d -> 2CAF7(%d,4000) -> %d\n",
                                    u.id, dx, dx, r);
        return 1;                                               // sub_2F5EF: mov eax,1
    }
    if (idx >= 13 && idx <= 24) return battle_weapon_f1474_ext(unit_index, idx, dx);
    if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d] unit=%d dx=%d out of vector range (-1)\n",
                                idx, u.id, dx);
    return -1;
}

// sub_1A1F8 12x12 screen sweep shared by sub_31283/32BCB/341C7/367EE/3AEE8. The x argument
// is EAX, set by the compare (`movsx eax,cx/si/di`) before the call, so the loop's `inc`
// (before or after the call) does not move the tested column: the sweep is camX..camX+11,
// camY..camY+11. x86emu 1A1F8 call logs for 341C7/32BCB with cam=(0,0) show x/y = 0..11.
// sub_32BCB checks its 0x32 cap after each row (`cmp [F0B9C+2],32h; jge`), not per cell.
int CombatII::battle_weapon_collect_screen(int unit_index, int cap) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    for (int row = 0; row < 12; ++row) {
        for (int col = 0; col < 12; ++col)
            rg.add_by_army(cam_tile_x_ + col, cam_tile_y_ + row, au.army); // sub_1A1F8
        if (cap > 0 && (int)rg.list.size() >= cap) break;                      // sub_32BCB
    }
    battle_target_list_ = rg.list;
    return (int)battle_target_list_.size();
}

// sub_398F3: walk the six-tile caster-anchored ray with 1A452(1, 6). Each candidate starts by clearing
// the F0648 count (`mov word ptr dword_F0B9C+2, cx`, cx == 0), then collects that candidate's
// radius-2 1AC08 diamond. The tile with the largest per-tile count is kept; ties retain the
// earlier tile. The original returns -1 when the last processed tile's count is zero, even if
// an earlier tile had targets. cell_x/cell_y receive the chosen tile.
int CombatII::battle_weapon_collect_39a49_auto(int unit_index, int* cell_x, int* cell_y) {
    battle_target_list_.clear();
    if (cell_x) *cell_x = -1;
    if (cell_y) *cell_y = -1;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const auto& A = units_[(size_t)unit_index];
    if (!A.active || A.hp <= 0) return -1;
    const int ax_eff = battle_effective_army(A);

    // 1AC59 walks the diamond row by row, and 1A1F8 appends only a hostile not already in
    // F0648. The caller clears the count before each candidate, so this list holds one
    // candidate's diamond at a time.
    auto add_diamond = [&](int cx, int cy) {
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                if (std::abs(dx) + std::abs(dy) > 2) continue;
                const int oi = battle_unit_index_at(cx + dx, cy + dy);
                if (oi < 0 || (size_t)oi >= units_.size() || oi == unit_index) continue;
                const auto& o = units_[(size_t)oi];
                if (!o.active || o.hp <= 0) continue;
                if (!battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_)) continue;
                if (std::find(battle_target_list_.begin(), battle_target_list_.end(), oi) !=
                    battle_target_list_.end()) continue;
                battle_target_list_.push_back(oi);
            }
        }
    };

    // sub_1A452(width 1, length 6) -> sub_1A552, started at the caster's own [unit+0]/
    // [unit+1]. sub_398F3 never calls 1A1DE/1A146, so the ray covers distances 0..5 and the
    // 13CBD band test (3..6 marked by 39A49) keeps 3, 4 and 5. Starting from front_tile()
    // would shift every candidate one tile forward.
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    const int ax0 = (int)(int8_t)A.x, ay0 = (int)(int8_t)A.y;
    rg.rect_init(ax0, ay0, 1, au.facing, 6);
    int best_count = 0, best_x = -1, best_y = -1;
    int last_count = 0;
    int px = ax0, py = ay0;
    for (int guard = 0; guard < 0x1000 && rg.rect_next(px, py); ++guard) {
        // ASM 55903: the count is cleared before 13CBD, so a rejected tile also leaves the
        // final count at zero. The accumulator is never shared across candidate tiles.
        battle_target_list_.clear();
        last_count = 0;
        // 39A49 first clears E8 with 13F8A and marks only the 3..6 band with 13D02, so
        // 13CBD rejects both out-of-map cells and the three nearest ray tiles.
        if (battle_ai_wc5_diff_read(battle_e8_grid_, px, py) < 0) continue; // sub_13CBD
        add_diamond(px, py);
        last_count = (int)battle_target_list_.size();
        if (best_count < last_count) {
            best_count = last_count;
            best_x = px;
            best_y = py;
        }
    }
    // ASM 55941: `cmp word ptr dword_F0B9C+2, 0 / jnz` tests the last candidate, not the best
    // candidate. A zero final diamond therefore returns -1 even after an earlier hit.
    if (last_count == 0 || best_x < 0) return -1;

    // loc_399DA: reset the count and collect the winning diamond again through 1AC08/1AC59.
    const int n = battle_weapon_collect_dia_at(unit_index, best_x, best_y, 2);
    if (n <= 0) return -1;
    if (cell_x) *cell_x = best_x;
    if (cell_y) *cell_y = best_y;
    return n;
}

// sub_1AC08/sub_1AC59 diamond around the unit, inserted through 1A1F8 in iterator order
// (row by row), not in units_ order.
int CombatII::battle_weapon_collect_diamond(int unit_index, int radius) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const auto& A = units_[(size_t)unit_index];
    if (!A.active || A.hp <= 0) return 0;
    return battle_weapon_collect_dia_at(unit_index, (int)(int8_t)A.x, (int)(int8_t)A.y, radius);
}

// sub_49ABC + 1A1F8 front single tile (32589): step one tile along [+63h] and let 1A1F8
// add the hostile occupant (11DB2 + 1201D + duplicate check).
int CombatII::battle_weapon_collect_front(int unit_index) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    int fx = au.x, fy = au.y;
    // sub_49ABC: `cmp bl,3; ja` leaves the tile unchanged for a raw [+63h] outside 0..3.
    switch ((int)units_[(size_t)unit_index].facing) {
        case 0: fy += 1; break; // south y+1 (49ABC dir 0)
        case 1: fx -= 1; break; // west x-1
        case 2: fy -= 1; break; // north y-1
        case 3: fx += 1; break; // east x+1
        default: break;
    }
    rg.add_by_army(fx, fy, au.army);                            // sub_1A1F8
    battle_target_list_ = rg.list;
    return (int)battle_target_list_.size();
}

// F1474 handlers that use the 4A483/1F19C target cursor - 2EB61 (idx3/9/21),
// 2E25B (idx5/10) and 2FD03 (idx18). With F14D8 == 1 (AI/script) the original also collects
// automatically without a cursor, so those are not listed here.
bool CombatII::battle_weapon_needs_cursor(int idx) const {
    return idx == 3 || idx == 5 || idx == 9 || idx == 10 || idx == 18 || idx == 21;
}

// Kind of 4A483 cursor used by the si == 0 path (sub_302E6 routines) and by the
// cursor-using F1474 slots (si > 0, idx = si - 1).
//   308EE (edi 0): with F14D8 != 1, picks an EMPTY tile (distance >= 2) on the 7-tile front
//     ray as the landing spot (ASM 44960..45040).
//   356DB (edi 6): with F14D8 != 1, picks an occupied tile on the 7-tile front ray
//     (ASM 50716..50830).
//   39A49 (edi 11): with F14D8 != 1, picks any tile and collects the radius-2 diamond
//     around it (ASM 56113..56200).
//   The other routines (31283/341C7/34C48/377A6/37FA4 and so on) never look at F14D8 and
//   collect the screen or ray automatically.
int CombatII::battle_weapon_cursor_kind(int unit_index, int si) const {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    if (battle_f14d8_ == 1) return 0;                 // AI(sub_3FFD4)/script(loc_51F86) auto target
    if (si > 0) {
        const int idx = si - 1;
        // 2E25B (idx 5/10) runs its own 4A483 loop and picks an EMPTY cell at distance >= 2
        // on the first 1A452 ray (ASM loc_2E37D: 13CBD, 49ADF >= 2, 11DB2 == 0), not a unit.
        if (idx == 5 || idx == 10) return 5;
        // 2FD03 (idx 18) uses sub_1F19C, not the 4A483 grid; keep its existing unit cursor.
        if (idx == 18) return 6;
        return battle_weapon_needs_cursor(idx) ? 1 : 0;   // 2EB61 (idx 3/9/21)
    }
    const int edi = battle_weapon_match_4bc3c(units_[(size_t)unit_index].id);
    if (edi == 0) return 2;                           // 308EE (bird.nsp)
    if (edi == 6) return 3;                           // 356DB (f-arrow/growl)
    if (edi == 11) return 4;                          // 39A49 (f-wave/rain)
    return 0;
}

// sub_2E25B loc_2E2C7 / sub_308EE loc_3094D first pass: sub_169D7 rebuilds E8F46 (-1 walkable
// empty / -2 blocked or occupied), then the 1A452(front, count 1, facing, range) ray is walked
// and every cell still at -1 is painted with 1 through 13D02. 2E25B uses base+5/6 (si is the
// 1-based F1474 slot); 308EE (si == 0) uses the fixed 7-tile front ray. The cursor then accepts
// only cells whose 13CBD value is >= 0.
void CombatII::battle_weapon_cursor_grid_init(int unit_index, int si) {
    battle_e8_grid_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    if (map_w_ == 0 || map_h_ == 0) return;
    const int kind = battle_weapon_cursor_kind(unit_index, si);
    if (kind == 6) {
        // sub_2FD03: sub_13F08(2, 2, W-4, H-4, 1) fills the map interior with 1. The border keeps
        // the previous E8F46 contents (the ring's 1CC09 range grid).
        battle_e8_grid_.assign((size_t)map_w_ * (size_t)map_h_, -1);
        if (battle_range_e8_.size() == battle_e8_grid_.size()) {
            for (size_t i = 0; i < battle_range_e8_.size(); ++i)
                battle_e8_grid_[i] = battle_range_e8_[i];
        }
        battle_wc5_fill_e8_rect(battle_e8_grid_, (int)map_w_, (int)map_h_,
                                2, 2, (int)map_w_ - 4, (int)map_h_ - 4, 1);
        return;
    }
    if (kind < 1 || kind > 5) return;

    if (kind == 2 || kind == 5) {
        // 308EE (loc_3094D) / 2E25B (loc_2E2C7): 169D7 lays down -1 walkable / -2 blocked,
        // then the 1A452 ray from the 1A1DE front tile paints every cell still at -1.
        battle_ai_169d7_reset(unit_index, battle_e8_grid_);              // sub_169D7
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return;
        int range = 7;                                                   // 308EE 1A452(...,7)
        if (kind == 5) {
            const int idx = si - 1;
            const int base_r = (int)(int8_t)battle_lookup_184a4(units_[(size_t)unit_index].combat_type_5b, 0x38);
            range = base_r + (idx == 5 ? 5 : 6);                         // sub_2CBFB
        }
        const g2range::Env env = battle_range_env_make();
        g2range::Range rg(env);
        const g2range::Unit au = battle_range_unit(unit_index);
        const auto pt = rg.front_tile(au, au.facing);                    // sub_1A1DE
        rg.rect_init(pt.x, pt.y, 1, au.facing, range);                   // sub_1A452
        int x = 0, y = 0;
        for (int guard = 0; guard < 0x1000 && rg.rect_next(x, y); ++guard) { // sub_1A552
            if (battle_ai_wc5_diff_read(battle_e8_grid_, x, y) == -1)    // loc_2E311 / loc_30995
                battle_ai_wc5_diff_write(battle_e8_grid_, x, y, 1);      // sub_13D02
        }
        return;
    }

    // 2EB61 (loc_2EBD2), 356DB (loc_3575B), 39A49 (loc_39A45): 13F8A clears E8F46 to -1 and
    // the routine paints its candidates through 13D02.
    battle_e8_grid_.assign((size_t)map_w_ * (size_t)map_h_, -1);         // sub_13F8A
    const auto& A = units_[(size_t)unit_index];
    if (kind == 4) {
        const int ux = (int)(int8_t)A.x;
        const int uy = (int)(int8_t)A.y;
        switch ((uint8_t)A.facing) {
            case 1:                                                      // west
                for (int i = 3; i <= 6; ++i)
                    battle_ai_wc5_diff_write(battle_e8_grid_, ux - i, uy, 1);
                break;
            case 3:                                                      // east
                for (int i = 3; i <= 6; ++i)
                    battle_ai_wc5_diff_write(battle_e8_grid_, ux + i, uy, 1);
                break;
            case 0:                                                      // south
                for (int i = 3; i <= 6; ++i)
                    battle_ai_wc5_diff_write(battle_e8_grid_, ux, uy + i, 1);
                break;
            case 2:                                                      // north
                for (int i = 3; i <= 6; ++i)
                    battle_ai_wc5_diff_write(battle_e8_grid_, ux, uy - i, 1);
                break;
            default:
                break;
        }
        return;
    }

    // kind 1 (2EB61) / kind 3 (356DB): 1A452 starts at the caster's own tile; the first
    // 1A552 consumes that tile, then each candidate is painted until sub_1093D attr == 0.
    int range = 7;                                                       // 356DB 1A452(...,7)
    if (kind == 1) {
        const int idx = si - 1;
        const int edi2eb = (idx == 3) ? 0 : (idx == 9 ? 1 : 2);
        range = battle_weapon_2cbfb(unit_index, edi2eb + 6);             // sub_2CBFB(unit, edx+6)
    }
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    rg.rect_init(au.x, au.y, 1, au.facing, range);                       // sub_1A452
    int x = 0, y = 0;
    if (!rg.rect_next(x, y)) return;                                     // consume caster tile
    for (int guard = 0; guard < 0x1000 && rg.rect_next(x, y); ++guard) { // sub_1A552
        const long ai = (long)y * (long)map_w_ + (long)x;
        const uint8_t attr =
            (ai >= 0 && ai < (long)map_w_ * (long)map_h_ &&
             (size_t)ai < tile_attr_.size()) ? tile_attr_[(size_t)ai] : 0; // sub_1093D
        if (attr == 0) break;
        battle_ai_wc5_diff_write(battle_e8_grid_, x, y, 1);              // sub_13D02
    }
}

// Whether the tile chosen in battle_pick_tx_/ty_ fits that cursor rule (si is the 1-based
// F1474 slot, needed for the 2E25B ray length).
//   1 = 2EB61 hostile on the painted front ray (13CBD >= 0 after 1A1F8),
//   2 = 308EE landing (empty tile, front 7, distance >= 2),
//   3 = 356DB hostile on the painted front 7 ray (13CBD >= 0 after 1A1F8),
//   4 = 39A49 painted front cell whose radius-2 diamond holds a hostile,
//   5 = 2E25B empty tile on the first base+5/6 ray (distance >= 2),
//   6 = 2FD03 target unit (sub_1F19C).
bool CombatII::battle_weapon_pick_valid(int unit_index, int kind, int si) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    if (battle_pick_tx_ < 0 || battle_pick_ty_ < 0) return false;
    const int tx = battle_pick_tx_, ty = battle_pick_ty_;
    if (tx >= (int)map_w_ || ty >= (int)map_h_) return false;
    if (kind == 6) {
        // sub_1F19C(edx=1) accept (loc_1F3FA): only the last hovered hostile unit (edi)
        // decides; the click tile is not re-validated with 13CBD/11DB2 here.
        if (!battle_1f19c_active_ || battle_1f19c_hover_ < 0 ||
            (size_t)battle_1f19c_hover_ >= units_.size()) return false;
        return true;
    }
    const auto& A = units_[(size_t)unit_index];
    const int ax = (int)(int8_t)A.x, ay = (int)(int8_t)A.y;
    if (kind == 1 || kind == 3) {
        // 2EB61 loc_2EC78 / 356DB loc_35800 order: 1A1F8 runs BEFORE the 13CBD gate. An
        // accepted hostile is appended to F0648; a click whose 13CBD is negative is rejected
        // but the hostile stays in the list (the original does not undo the append).
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_)
            battle_weapon_cursor_grid_init(unit_index, si);              // fallback rebuild
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return false;
        bool added = false;
        {
            const g2range::Env env = battle_range_env_make();
            g2range::Range rg(env);
            rg.list = battle_target_list_;
            added = rg.add_by_army(tx, ty, (int)(int8_t)battle_effective_army(A)); // sub_1A1F8
            battle_target_list_ = rg.list;
        }
        if (!added) return false;                                        // 1A1F8 == 0 -> keep cursor
        return battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) >= 0;    // sub_13CBD
    }
    if (kind == 4) {
        // sub_39A49 loc_39B8D: clear the count, require 13CBD >= 0, then collect the radius-2
        // diamond with 1AC08/1AC59/1A1F8. An empty diamond keeps the cursor open.
        battle_target_list_.clear();                                     // mov F0B9C+2, 0
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_)
            battle_weapon_cursor_grid_init(unit_index, si);              // fallback rebuild
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return false;
        if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return false; // sub_13CBD
        return battle_weapon_collect_dia_at(unit_index, tx, ty, 2) > 0;  // 1AC08 r2 + 1A1F8
    }
    // sub_13CBD guard (2..w-2, 4..h-4)
    if (tx < 2 || tx >= (int)map_w_ - 2 || ty < 4 || ty >= (int)map_h_ - 4) return false;
    if (kind == 5) {
        // loc_2E37D order: 13CBD -> 49ADF >= 2 -> 11DB2 == 0. The E8F46 grid was rebuilt by
        // 169D7 and painted with the first 1A452(front, count 1, facing, base+5/6) ray when
        // the cursor opened (battle_weapon_cursor_grid_init), so 13CBD already excludes
        // off-ray, blocked and occupied cells. The pick distance then becomes the range of
        // the second 1A452 collection (loc_2E405).
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_)
            battle_weapon_cursor_grid_init(unit_index, si);                   // fallback rebuild
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return false;
        if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return false; // sub_13CBD
        if (std::abs(ax - tx) + std::abs(ay - ty) < 2) return false;          // sub_49ADF < 2 -> repick
        const int oi = battle_unit_index_at(tx, ty);                          // sub_11DB2
        return !(oi >= 0 && (size_t)oi < units_.size() && units_[(size_t)oi].active &&
                 units_[(size_t)oi].hp > 0);                                  // must be empty
    }
    if (kind == 2) {
        // sub_308EE loc_30A2B: 13CBD >= 0 (169D7 + first 1A452(...,7) ray painted by 13D02)
        // -> 49ADF >= 2 -> 11DB2 == 0.
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_)
            battle_weapon_cursor_grid_init(unit_index, si);                   // fallback rebuild
        if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return false;
        if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return false; // sub_13CBD
        if (std::abs(ax - tx) + std::abs(ay - ty) < 2) return false;          // sub_49ADF < 2 -> repick
        const int oi = battle_unit_index_at(tx, ty);                          // sub_11DB2
        return !(oi >= 0 && (size_t)oi < units_.size() && units_[(size_t)oi].active &&
                 units_[(size_t)oi].hp > 0);                                  // must be empty
    }
    return false;
}

// Unit on the tile the player clicked (the cell 4A483 picks inside the 11DB2 guard).
int CombatII::battle_weapon_pick_target(int unit_index, bool hostile_only) const {
    if (battle_pick_tx_ < 0 || battle_pick_ty_ < 0) return -1;
    const int ti = battle_unit_index_at(battle_pick_tx_, battle_pick_ty_);
    if (ti < 0 || (size_t)ti >= units_.size() || ti == unit_index) return -1;
    const CombatUnitPlacement& T = units_[(size_t)ti];
    if (!T.active || T.hp <= 0) return -1;
    if (hostile_only && unit_index >= 0 && (size_t)unit_index < units_.size() &&
        !battle_armies_hostile(battle_effective_army(units_[(size_t)unit_index]),
                               battle_effective_army(T), battle_hostility_inverted_)) return -1;
    return ti;
}

// Move the manual target to the head of F0648, which 2CAF7/1D770 read first. When it is
// missing from the automatic list (a pick outside the screen collection, as with 2FD03) it is
// inserted at the head.
bool CombatII::battle_weapon_apply_pick(int unit_index) {
    if (battle_f14d8_ == 1) return false;
    const int ti = battle_weapon_pick_target(unit_index, true);
    if (ti < 0) return false;
    auto it = std::find(battle_target_list_.begin(), battle_target_list_.end(), ti);
    if (it == battle_target_list_.end()) battle_target_list_.insert(battle_target_list_.begin(), ti);
    else if (it != battle_target_list_.begin()) std::rotate(battle_target_list_.begin(), it, it + 1);
    return true;
}

// sub_2EA0C/4A483 single-target approximation (356DB): nearest hostile (49ADF Manhattan,
// first one wins a tie).
int CombatII::battle_weapon_collect_nearest(int unit_index) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const auto& A = units_[(size_t)unit_index];
    if (!A.active || A.hp <= 0) return 0;
    const int ax_eff = battle_effective_army(A);
    int best = -1, best_d = INT_MAX;
    for (size_t i = 0; i < units_.size(); ++i) {
        if ((int)i == unit_index) continue;
        const auto& o = units_[i];
        if (!o.active || o.hp <= 0) continue;
        if (!battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_)) continue;
        const int d = std::abs(o.x - A.x) + std::abs(o.y - A.y); // sub_49ADF
        if (d < best_d) { best_d = d; best = (int)i; }
    }
    if (best < 0) return 0;
    battle_target_list_.push_back(best);
    return 1;
}

// sub_2EA0C single automatic target (emulator-confirmed):
//   hostiles on the 1A452+1A552 front ray (R+1 tiles; two tile pre-consumption at the origin
//   means only dist 2..R count) are collected in ascending distance the way 1A1F8 does
//   (occupancy + 1201D hostility, no duplicates on a ray), then the lowest
//   "17531/1762C chain plus facing correction" score goes into F0648.
//   di = 17531(actor); for each candidate di = 1762C(tgt, di) when di >= 0, else di = 10;
//   ax = [tgt+46h] (signed); a facing tie halves ax (ax >>= 1), otherwise ax -= ax >> 2 when
//   (af+tf)&1. score = 2*ax - trunc(ax*di/10) compared strictly as 16-bit. No candidate -> 0.
int CombatII::battle_weapon_collect_2ea0c(int unit_index, int radius) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const auto& A = units_[(size_t)unit_index];
    if (!A.active || A.hp <= 0) return 0;
    if (radius < 2) return 0;
    const int ax_eff = battle_effective_army(A);
    int dx = 0, dy = 0;
    switch (A.facing & 3) {
        case 0: dy = 1; break; // south y+1 (1A452 bx=0)
        case 1: dx = -1; break; // west x-1 (bx=1)
        case 2: dy = -1; break; // north y-1 (bx=2)
        default: dx = 1; break; // east x+1 (bx=3)
    }
    int di = battle_damage_class(A); // sub_17531(attacker)
    int best16 = 0x7FFF, best = -1;
    for (int s = 2; s <= radius; ++s) { // start at 2, matching the pre-consumed dist 0..1
        const int oi = battle_unit_index_at(A.x + dx * s, A.y + dy * s);
        if (oi < 0 || (size_t)oi >= units_.size()) continue;
        const auto& o = units_[(size_t)oi];
        if (!o.active || o.hp <= 0) continue;
        if (!battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_)) continue;
        if (di >= 0) di = battle_damage_adjustment(o, di); // sub_1762C chain
        else di = 10;
        int ax = (int16_t)o.combat_value_46; // mov ax,[46h]+cwde
        if (A.facing == o.facing) ax >>= 1; // sar eax,1
        else if ((((A.facing & 3) + (o.facing & 3)) & 1) != 0) ax -= (ax >> 2); // sar edx,2
        const int score = 2 * ax - (ax * di) / 10; // imul+idiv(trunc)+add/sub
        const int16_t s16 = (int16_t)score; // cmp ax (16-bit)
        if (s16 < best16) { best16 = s16; best = oi; }
    }
    if (best < 0) return 0;
    battle_target_list_.push_back(best);
    return 1;
}

// sub_37FA4 front 7-tile line, single target (approximates 1A452+1A552+1D124/165C2+49ABC):
// the first hostile along the facing line.
int CombatII::battle_weapon_collect_line(int unit_index, int range) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const auto& A = units_[(size_t)unit_index];
    if (!A.active || A.hp <= 0) return 0;
    const int ax_eff = battle_effective_army(A);
    int dx = 0, dy = 0;
    switch (A.facing & 3) {
        case 0: dy = 1; break;
        case 1: dx = -1; break;
        case 2: dy = -1; break;
        default: dx = 1; break;
    }
    for (int s = 1; s <= range; ++s) {
        const int tx = A.x + dx * s, ty = A.y + dy * s;
        const int oi = battle_unit_index_at(tx, ty);
        if (oi < 0) continue;
        if ((size_t)oi >= units_.size()) continue;
        const auto& o = units_[(size_t)oi];
        if (!o.active || o.hp <= 0) continue;
        if (!battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_)) continue;
        battle_target_list_.push_back(oi);
        return 1;
    }
    return 0;
}

// sub_2E0F0 automatic (emulator-confirmed):
//   eax = actor, edx = R (2CBFB base+5/6; 308EE fixes it at 7). 169D7 lays down E8
//   (empty -1 / blocked -2); the front ray is scanned from the far point (dist R) back
//   toward the caster. Every empty walkable tile updates the recorded endpoint, and the
//   first hostile encountered after one succeeds (1201D + 11DB2). Exhausting the ray
//   without such an endpoint/hostile pair fails with 0. On success 1A25F starts at the
//   tile where the scan stopped (the first hostile after an empty tile) and collects
//   inward; hostiles farther out that were passed before the endpoint are not collected.
//   The far endpoint itself is therefore never a target; a blocked or occupied segment
//   behind the farthest hostile is the E8 gate that makes the whole scan fail. out_x/out_y
//   are the last empty E8==-1 tile before that hostile, which sub_2E25B uses as the
//   trail/landing endpoint.
int CombatII::battle_weapon_collect_2e0f0(int unit_index, int radius,
                                          int* out_x, int* out_y) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const auto& A = units_[(size_t)unit_index];
    if (!A.active || A.hp <= 0) return 0;
    if (radius < 2) return 0; // dist < R needs at least one tile, so R < 2 finds nothing (emulator fails at R=2)
    const int ax_eff = battle_effective_army(A);
    int dx = 0, dy = 0;
    switch (A.facing & 3) {
        case 0: dy = 1; break; // south y+1 (49ABC bx=0)
        case 1: dx = -1; break; // west x-1 (bx=1)
        case 2: dy = -1; break; // north y-1 (bx=2)
        default: dx = 1; break; // east x+1 (bx=3)
    }

    // sub_169D7: E8F46 becomes -1 (walkable empty) / -2 (blocked or occupied) before the
    // scan. sub_2E0F0 always uses this gate, independent of F14D8.
    std::vector<int> grid;
    battle_ai_169d7_reset(unit_index, grid);                         // sub_169D7
    int end_x = (int)(int8_t)A.x, end_y = (int)(int8_t)A.y;
    int collect_from = radius - 1;
    bool empty_seen = false;
    bool success = false;
    for (int s = radius; s >= 1; --s) { // far to near, including the far endpoint
        const int tx = (int)(int8_t)A.x + dx * s;
        const int ty = (int)(int8_t)A.y + dy * s;
        const int oi = battle_unit_index_at(tx, ty);
        bool hostile = false;
        if (oi >= 0 && (size_t)oi < units_.size()) {
            const auto& o = units_[(size_t)oi];
            hostile = o.active && o.hp > 0 &&
                battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_);
        }
        if (hostile) {
            if (empty_seen) { success = true; collect_from = s; break; }
        } else if (oi < 0 && battle_ai_wc5_diff_read(grid, tx, ty) == -1) {
            empty_seen = true;
            end_x = tx;
            end_y = ty;
        }
    }
    if (!success) return 0;
    if (out_x) *out_x = end_x;
    if (out_y) *out_y = end_y;

    for (int s = collect_from; s >= 1; --s) { // 1A25F: from the scan stop inward
        const int tx = (int)(int8_t)A.x + dx * s;
        const int ty = (int)(int8_t)A.y + dy * s;
        const int oi = battle_unit_index_at(tx, ty);
        if (oi < 0 || (size_t)oi >= units_.size()) continue;
        const auto& o = units_[(size_t)oi];
        if (!o.active || o.hp <= 0) continue;
        if ((o.combat_flags_14 & 1) && !(A.combat_flags_14 & 1)) continue;
        if (!battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_)) continue;
        battle_target_list_.push_back(oi);
    }
    return (int)battle_target_list_.size();
}

// sub_2CBFB(eax=unit, edx=delta): 16-bit (signed ITEM[5Bh][0x38] byte + delta).
int CombatII::battle_weapon_2cbfb(int unit_index, int delta) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const auto& u = units_[(size_t)unit_index];
    const int b = (int8_t)battle_lookup_184a4(u.combat_type_5b, 0x38);
    return (int16_t)(b + delta);
}

// sub_1A452/1A552 + sub_1A1F8 rect line collection: from (x,y) along the facing for range
// tiles with the given width, add the hostile occupant of each tile to F0648
// (= battle_target_list_) without duplicates. last_x/last_y hold the last tile returned
// (1A552 leaves its outputs untouched on false, so the original local variable keeps the
// last tile - the start of the second ray in 2F80B).
int CombatII::battle_weapon_collect_rect(int unit_index, int x, int y, int count, int range,
                                         int* last_x, int* last_y) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    rg.rect_init(x, y, count, au.facing, range);                  // sub_1A452
    int px = x, py = y;
    if (last_x) *last_x = x;
    if (last_y) *last_y = y;
    for (int guard = 0; guard < 0x10000 && rg.rect_next(px, py); ++guard) { // sub_1A552
        rg.add_by_army(px, py, au.army);                          // sub_1A1F8
        if (last_x) *last_x = px;
        if (last_y) *last_y = py;
    }
    battle_target_list_ = rg.list;
    return (int)battle_target_list_.size();
}

// sub_1A452/1A552 + sub_1A25F: from (x, y) along the actor's facing, add each tile's
// occupant through the actor variant (the [+14h]&1 rule). 2E25B's player pass rebuilds
// F0648 this way with the 4A483 pick distance as the range (loc_2E2C7/loc_2E311).
int CombatII::battle_weapon_collect_rect_actor(int unit_index, int x, int y, int count, int range) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    rg.rect_init(x, y, count, au.facing, range);                   // sub_1A452
    int px = x, py = y;
    for (int guard = 0; guard < 0x10000 && rg.rect_next(px, py); ++guard) { // sub_1A552
        rg.add_by_actor(px, py, au);                               // sub_1A25F
        if (battle_e8_grid_.size() == (size_t)map_w_ * (size_t)map_h_ &&
            battle_ai_wc5_diff_read(battle_e8_grid_, px, py) == -1) // loc_2E311
            battle_ai_wc5_diff_write(battle_e8_grid_, px, py, 1);   // sub_13D02
    }
    battle_target_list_ = rg.list;
    return (int)battle_target_list_.size();
}

// sub_1AC08/1AC59 + sub_1A1F8 (or sub_1A25F when actor_rule) diamond collection around
// (x,y,r). Rebuilds F0648. sub_3B9E1 is the one caller that collects through sub_1A25F (ASM
// 58309-58330), so its [+14h]&1 filter has to be selectable here.
int CombatII::battle_weapon_collect_dia_at(int unit_index, int x, int y, int r, bool actor_rule) {
    battle_target_list_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    rg.dia_init(x, y, r);                                         // sub_1AC08
    int px = 0, py = 0;
    for (int guard = 0; guard < 0x10000 && rg.dia_next(px, py); ++guard) { // sub_1AC59
        if (actor_rule) rg.add_by_actor(px, py, au);              // sub_1A25F
        else            rg.add_by_army(px, py, au.army);          // sub_1A1F8
    }
    battle_target_list_ = rg.list;
    return (int)battle_target_list_.size();
}

// sub_3BFAC prologue: sub_169D7 rebuilds E8F46, then sub_1AC08/sub_1AC59 walk the radius
// 5/7 diamond and sub_13D02 writes 1 into every cell that is still empty (-1). The marking
// is what makes sub_165C2's `13CBD >= 0` test accept the clicked destination; a footprint
// cell outside the diamond stays -1 and still fails there (the original limitation).

// sub_3C7D1 prologue: sub_169D7 rebuilds E8F46, then the 1A452/1A552 7-tile front ray is
// walked. Every cell still at -1 through 13CBD is marked with 13D02(...,1); the ray stops at
// the first cell that is not -1, and also stops after marking a cell with a hostile
// (sub_1201D) neighbour. The cursor accepts only marked cells (13CBD >= 0).
void CombatII::battle_warp_prepare(int unit_index) {
    battle_e8_grid_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    battle_ai_169d7_reset(unit_index, battle_e8_grid_);                // sub_169D7
    if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return;
    const CombatUnitPlacement& u = units_[(size_t)unit_index];
    static constexpr int kDxy[4][2] = { {0, 1}, {-1, 0}, {0, -1}, {1, 0} };   // sub_49ABC 0..3
    const int fdir = (int)((uint8_t)u.facing) & 3;
    int rx = (int)(int8_t)u.x + kDxy[fdir][0];
    int ry = (int)(int8_t)u.y + kDxy[fdir][1];
    for (int step = 0; step < 7; ++step, rx += kDxy[fdir][0], ry += kDxy[fdir][1]) {
        if (battle_ai_wc5_diff_read(battle_e8_grid_, rx, ry) != -1) break;  // sub_13CBD != -1
        bool hostile_adjacent = false;
        for (int c = 0; c < 4 && !hostile_adjacent; ++c) {
            if (battle_ai_hostile_unit_at(rx + kDxy[c][0], ry + kDxy[c][1], unit_index) >= 0)
                hostile_adjacent = true;                                   // sub_11DB2 + 1201D == 1
        }
        battle_ai_wc5_diff_write(battle_e8_grid_, rx, ry, 1);              // sub_13D02(...,1)
        if (hostile_adjacent) break;                                       // cx < 4 stops the ray
    }
}

void CombatII::battle_teleport_prepare(int unit_index) {
    battle_e8_grid_.clear();
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return;
    battle_ai_169d7_reset(unit_index, battle_e8_grid_);                // sub_169D7
    if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return;
    const CombatUnitPlacement& u = units_[(size_t)unit_index];
    // sub_3BFAC reads unk_731B4[class*15] (class_stat_guard_kind): 1 -> 5, else 7.
    const int radius = ((int)class_stat_guard_kind(u.combat_class) == 1) ? 5 : 7;
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    rg.dia_init((int)(int8_t)u.x, (int)(int8_t)u.y, radius);           // sub_1AC08
    int px = 0, py = 0;
    for (int guard = 0; guard < 0x10000 && rg.dia_next(px, py); ++guard) { // sub_1AC59
        if (battle_ai_wc5_diff_read(battle_e8_grid_, px, py) != -1) continue; // sub_13CBD
        battle_ai_wc5_diff_write(battle_e8_grid_, px, py, 1);          // sub_13D02(..., 1)
    }
}

// sub_1A1DE+1A146: the attacker's front tile.
void CombatII::battle_weapon_front_tile(int unit_index, int& fx, int& fy) {
    const g2range::Env env = battle_range_env_make();
    g2range::Range rg(env);
    const g2range::Unit au = battle_range_unit(unit_index);
    const auto pt = rg.front_tile(au, au.facing);
    fx = pt.x; fy = pt.y;
}

// sub_2E896(eax=target, edx=facing): knockback. Does nothing when [61h] >= 0x12C or
//   [5Ch] != 0.
//   Sets [64h] = 0Ah, builds the 169D7 selector grid (impassable/occupied -2), then walks up
//   to 3 tiles along the facing: a 13CBD result of -2 takes one tile back and stops (the
//   out-of-range -128 passes), and zero moved tiles leaves only pose 0Ah. A move records
//   occupancy through 11EE4/11E04 and sets the [65h]/[66h] pixel offsets
//   (facing 0: [66h] = -16n, 1: [65h] = 24n, 2: [66h] = +16n, 3: [65h] = -24n), then slides
//   over 9 frames (45559) shrinking each by *0x46/100 (truncating toward 0) under the
//   sub_1033B(7) timer, and ends with 12124 + 45559.
void CombatII::battle_knockback_2e896(int target_index, int dir) {
    if (target_index < 0 || (size_t)target_index >= units_.size()) return;
    auto& T = units_[(size_t)target_index];
    if (T.sprite_type >= 0x12C) return;
    if (T.code_b != 0) return;
    T.anim_frame = 0x0A;
    std::vector<int> grid;
    battle_ai_169d7_reset(target_index, grid);                   // sub_169D7
    dir &= 3;
    static constexpr int kStepX[4] = { 0, -1, 0, 1 };           // sub_49ABC 0=S 1=W 2=N 3=E
    static constexpr int kStepY[4] = { 1, 0, -1, 0 };
    int cx = (int)(int8_t)T.x, cy = (int)(int8_t)T.y;
    int count = 0;
    for (int si = 0; si < 3; ++si) {
        cx += kStepX[dir]; cy += kStepY[dir];
        if (battle_ai_wc5_diff_read(grid, cx, cy) == -2) {      // sub_13CBD
            const int back = (dir + 2) & 3;
            cx += kStepX[back]; cy += kStepY[back];
            break;
        }
        ++count;
    }
    if (battle_trace_) fprintf(stderr, "COMBAT: knockback 2E896 target=%d dir=%d steps=%d\n", T.id, dir, count);
    if (count == 0) return;
    T.x = (decltype(T.x))cx; T.y = (decltype(T.y))cy;           // 11EE4 -> [0]/[1] -> 11E04
    switch (dir) {
        case 0: T.walk_off_y = -(count * 16); break;
        case 1: T.walk_off_x = count * 24; break;
        case 2: T.walk_off_y = count * 16; break;
        default: T.walk_off_x = -(count * 24); break;
    }
    game_timer_set(7);                                           // sub_1033B(7)
    for (int f = 0; f < 9 && !should_exit_ && !skip_cutscene_; ++f) {
        present_cutscene_frame();                                // sub_45559
        auto& U = units_[(size_t)target_index];
        U.walk_off_x = U.walk_off_x * 0x46 / 100;                // imul 46h; idiv 64h (truncating)
        U.walk_off_y = U.walk_off_y * 0x46 / 100;
        wait_game_tick();                                        // sub_499E4
    }
    reset_unit_pose(units_[(size_t)target_index]);               // sub_12124
    present_cutscene_frame();                                    // sub_45559
}

// sub_2ED9A(eax=attacker, edx=radius): automatic centre selection. Walks the 1AF22 triangle
// iterator (cx=1, facing, radius) from the front tile, discarding the first step's result,
// and returns the position of the hostile with the strictly lowest per-[6Ch] score.
//   [6Ch] 0/1/5/6: 49ADF distance; 2: [48h]/100; 3: 0BB8-(12C-b)*sub_17531 with the
//   facing-adjusted defence b; 4: 0C8-[attacker+43h]; > 6 is skipped.
//   Compared as signed 16-bit (cmp ax,cx; jge skip) starting from 7FFF.
bool CombatII::battle_weapon_2ed9a_pick(int unit_index, int radius, int& out_x, int& out_y) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return false;
    const auto& A = units_[(size_t)unit_index];
    int fx = 0, fy = 0;
    battle_weapon_front_tile(unit_index, fx, fy);               // sub_1A1DE
    const int ax_eff = battle_effective_army(A);
    const int di = battle_damage_class(A);                       // sub_17531 (ecx=1 preserved)
    Wc5Iter it;
    battle_ai_wc5_iter_init(it, fx, fy, 1, A.facing & 3, (int16_t)radius); // sub_1AF22
    int px = 0, py = 0;
    battle_ai_wc5_iter_next(it, px, py);                         // the first 1B00D result is discarded
    int best16 = 0x7FFF, best = -1;
    int guard = 0;
    while (guard++ < 0x10000 && battle_ai_wc5_iter_next(it, px, py)) {
        const int oi = battle_unit_index_at(px, py);             // sub_11DB2
        if (oi < 0) continue;
        const auto& o = units_[(size_t)oi];
        if (!battle_armies_hostile(ax_eff, battle_effective_army(o), battle_hostility_inverted_)) continue;
        const int state = A.ai_decision_state;
        if (state > 6) continue;
        int score;
        switch (state) {
            case 2: score = battle_hp_raw(o) / 100; break;
            case 3: {
                int b;
                const int def = (int16_t)o.combat_value_46;
                if ((o.facing & 0xFF) == (A.facing & 0xFF)) b = def >> 1;
                else if ((((o.facing & 3) + (A.facing & 3)) & 1) != 0) b = def - (def >> 2);
                else b = def;
                score = 0xBB8 - (0x12C - b) * di;
                break;
            }
            case 4: score = 0xC8 - (int)A.combat_value_43; break;
            default: {
                const int d = std::abs((int)(int8_t)o.x - (int)(int8_t)A.x) + std::abs((int)(int8_t)o.y - (int)(int8_t)A.y);
                score = d; // sub_49ADF (Manhattan)
                break;
            }
        }
        const int s16v = (int16_t)score;
        if (s16v < best16) { best16 = s16v; best = oi; }
    }
    if (best < 0) return false;
    out_x = (int)(int8_t)units_[(size_t)best].x;
    out_y = (int)(int8_t)units_[(size_t)best].y;
    return true;
}

// sub_2EF4A(eax=attacker, edx=di, ebx=type(dx 1..3), ecx=add): diamond area damage around
//   the automatic centre (2ED9A).
//   Radius = 2CBFB(1AEF3) (5/7). Collects the hostiles in the diamond of radius
//   (type == 3 && di ? 1 : 0) around the centre, then:
//   di == 0 (idx15): for type 3, type becomes 2 when the target level >= attacker level;
//     base = 1D770(hit_kind = type-1) + add.
//   di != 0 (idx16): base = 1D770(0,0), then add+base for type 1 or add+2*base otherwise,
//     corrected by 2CACA.
//   Every listed unit takes the same damage. Always 1 (or -1 when there is no centre).
int CombatII::battle_weapon_2ef4a(int unit_index, int di, int type, int add) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    auto& A = units_[(size_t)unit_index];
    const int saved_pose = A.anim_frame;
    const int radius = battle_weapon_2cbfb(unit_index,
        battle_ai_wc5_aef3(A.combat_class)); // 2CBFB(unit, 1AEF3)
    int cx = 0, cy = 0;
    if (battle_f14d8_ == 1 || battle_pick_tx_ < 0) {
        if (!battle_weapon_2ed9a_pick(unit_index, radius, cx, cy)) {
            if (battle_trace_) fprintf(stderr, "COMBAT: 2ef4a unit=%d no center (radius=%d) -> -1\n",
                                        A.id, radius);
            return -1;
        }
    } else {
        cx = battle_pick_tx_; cy = battle_pick_ty_;          // 1F19C player centre
    }
    battle_atk_tx_ = cx;                                     // sub_2ED9A/1F19C -> dword_FA8B0+2
    battle_atk_ty_ = cy;                                     // word_FA8B4
    const int r = (type == 3 && di != 0) ? 1 : 0;
    const int n = battle_weapon_collect_dia_at(unit_index, cx, cy, r);
    const std::vector<int> targets = battle_target_list_;
    if (battle_trace_) fprintf(stderr, "COMBAT: 2ef4a unit=%d di=%d type=%d center=(%d,%d) r=%d targets=%d\n",
                                A.id, di, type, cx, cy, r, n);

    // ASM 2EF4A loc_2EFC0: automatic path only, 1F179 == 0 (class 15h..18h) runs
    // 1033B(20h), pose 5, 45559, 499E4, pose 6, 45559 before the collection effect.
    if (battle_f14d8_ == 1 && A.combat_class >= 0x15 && A.combat_class <= 0x18) {
        game_timer_set(0x20);
        A.anim_frame = 5;
        present_cutscene_frame();                            // sub_45559
        wait_game_tick();                                    // sub_499E4
        A.anim_frame = 6;
        present_cutscene_frame();
    }

    // loc_2F0BC: per-target 1214F -> 2CBA1 -> 44D6E(1) -> 46DF1 -> 4F4CD(3) -> 46E27.
    for (int ti : targets) {
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& T = units_[(size_t)ti];
        T.anim_frame = (T.sprite_type < 0x12C) ? (uint8_t)0x0A : (uint8_t)0x00; // sub_1214F
    }
    battle_highlight_add_depth(unit_index);                   // sub_2CBA1 (42840)
    battle_dim_row0_ = true;                                  // sub_44D6E(1)
    camera_center_on((int)A.x + ((cx - (int)A.x) >> 1),
                     (int)A.y + ((cy - (int)A.y) >> 1));      // sub_46DF1 midpoint
    sfx(3);                                                    // sub_4F4CD(3)
    play_weapon_class5_projectile_at(A, cx, cy, true, kSub46E27StackVar8); // sub_46E27 (42854, edx=1)

    int tmp = 0;
    int flash_mode = 0;                                       // sub_1E565(var_10 - 1)
    if (di == 0) {
        if (n > 0) {
            const int t0 = targets[0];
            int ty = type;
            if (ty == 3 && units_[(size_t)t0].combat_level_2b >= A.combat_level_2b) ty = 2;
            tmp = battle_damage(unit_index, t0, ty - 1, 0, 0) + add; // 1D770(hit_kind = ty-1)
            if (ty > 1) flash_mode = ty - 1;
        }
        // loc_2F2C1: 44D75 -> 44D6E(0) -> 1E565(type-1) when type > 1.
        battle_highlight_clear();                             // sub_44D75
        battle_dim_row0_ = false;                             // sub_44D6E(0)
        if (flash_mode) battle_fx_1e565(flash_mode);          // sub_1E565
    } else {
        if (n > 0) {
            const int t0 = targets[0];
            const int base = battle_damage(unit_index, t0, 0, 0, 0); // 1D770(0,0)
            tmp = add + (type == 1 ? base : 2 * base);
            tmp = battle_weapon_2caca(unit_index, tmp);       // sub_2CACA
        }
        // loc_2F199: type 2 -> 4 frames, type 3 -> 0Fh frames, type 1 -> 1 frame.
        const int count = (type == 2) ? 4 : (type == 3 ? 0x0F : 1);
        game_timer_set(2);                                    // sub_1033B(2)
        for (int i = 0; i < count && !should_exit_; ++i) {
            A.anim_frame = 5;                                 // pose 5
            present_cutscene_frame();                         // sub_45559
            A.anim_frame = 6;                                 // pose 6
            present_cutscene_frame();
            // loc_2F261: 4F4CD(3) -> 46E27(unit, edi != 0) -> facing nudge on [65h]/[66h].
            // loc_2F1D6: on the 0Fh-frame type-3 finisher each frame rerolls the
            // centre target tile: 499BD(2) selects the axis and 499BD(3)-1 the -1..1
            // offset. 11DB2/1201D keep the occupant only when it is hostile, and
            // 46E19 records the jittered tile even when it is empty.
            int nudge_ti = targets.empty() ? -1 : targets[0];
            if (type == 3 && !targets.empty()) {
                const auto& T0 = units_[(size_t)targets[0]];
                int jx = (int)(int8_t)T0.x, jy = (int)(int8_t)T0.y;
                if (combat_rand(2) != 0) jx += combat_rand(3) - 1;
                else jy += combat_rand(3) - 1;
                battle_atk_tx_ = jx;                         // sub_46E19
                battle_atk_ty_ = jy;
                nudge_ti = battle_unit_index_at(jx, jy);      // sub_11DB2
                if (nudge_ti >= 0 && (size_t)nudge_ti < units_.size()) {
                    const auto& O = units_[(size_t)nudge_ti];
                    if (!O.active || O.hp <= 0 ||
                        !battle_armies_hostile(battle_effective_army(A),
                                               battle_effective_army(O),
                                               battle_hostility_inverted_))
                        nudge_ti = -1;                       // sub_1201D != 1 -> edi = 0
                } else {
                    nudge_ti = -1;
                }
            }
            sfx(3);                                           // sub_4F4CD(ebx=3)
            // loc_2F261: 46E27 re-runs on every frame. Type 3 uses the jittered
            // FA8B0/FA8B4 tile; types 1/2 keep the selected centre. edx is 1 only
            // when edi (the first target or the jittered hostile) is present.
            const int ptx = (type == 3) ? battle_atk_tx_ : cx;
            const int pty = (type == 3) ? battle_atk_ty_ : cy;
            play_weapon_class5_projectile_at(A, ptx, pty, nudge_ti >= 0,
                                             kSub46E27StackVar8); // sub_46E27
            if (nudge_ti >= 0 && (size_t)nudge_ti < units_.size()) {
                auto& T = units_[(size_t)nudge_ti];
                switch (A.facing & 3) {                       // off_2EF3A
                    case 0: T.walk_off_y += 1; break;         // inc [edi+66h]
                    case 1: T.walk_off_x -= 1; break;         // dec [edi+65h]
                    case 2: T.walk_off_y -= 1; break;         // dec [edi+66h]
                    default: T.walk_off_x += 1; break;        // inc [edi+65h]
                }
            }
            wait_game_tick();                                 // sub_499E4
        }
        battle_highlight_clear();                             // sub_44D75
        battle_dim_row0_ = false;                             // sub_44D6E(0)
    }

    std::vector<BattleDamageFx> fx;
    fx.reserve(targets.size());
    if (n > 0) {
        for (size_t slot = 0; slot < targets.size(); ++slot) {
            const int ti = targets[slot];
            if (ti < 0 || (size_t)ti >= units_.size()) continue;
            auto& T = units_[(size_t)ti];
            if (!T.active || T.hp <= 0) continue;
            battle_damage_fx_prepare(unit_index, ti, (int)slot, tmp, fx); // 45BFB + [48h] -= tmp + 45ED2
        }
    }
    battle_damage_fx_play(fx, targets);                            // sub_287AF + 12124
    battle_damage_fx_triggers(targets, unit_index);                // sub_1ED45(caster)
    if ((size_t)unit_index < units_.size())
        units_[(size_t)unit_index].anim_frame = (uint8_t)saved_pose;
    return 1;
}

// F1474 idx 13..24 (sub_2F80B/2F98A/2FA1E/2FA41/2FA6E/2FD03/2FED7/2FF36/2FF4B/2FFF9/30049).
//   add comes from COMBATII.EXE object 2: word 744AE=4000(idx13), 744B0=6000(idx14),
//   744B2=1000/744B4=2000 (idx15/16 add), 744B8=3000(idx17). idx 19/20/21 are handled by the
//   0/8, 4/12 and 3/9 branches above.
int CombatII::battle_weapon_f1474_ext(int unit_index, int idx, int dx) {
    auto& u = units_[(size_t)unit_index];
    switch (idx) {
        case 13: { // sub_2F80B: front line damage, R=2CBFB(5+(dx>1)) (add 4000, mul dx);
                   //   dx > 2 fires a second line from the last tile
            const int R = battle_weapon_2cbfb(unit_index, 5 + (dx > 1 ? 1 : 0));
            int fx = 0, fy = 0;
            battle_weapon_front_tile(unit_index, fx, fy);
            int lx = fx, ly = fy;
            int n = battle_weapon_collect_rect(unit_index, fx, fy, 1, R, &lx, &ly);
            if (battle_trace_) fprintf(stderr, "COMBAT: f1474[13]=2F80B unit=%d dx=%d R=%d targets=%d\n", u.id, dx, R, n);
            // 2F80B: 2CBA1 -> 44D6E(1) -> 2DD7A(axefly.nsp, edx = dx>1 ? 1 : 0) -> 44D6E(0) ->
            // 44D75.
            battle_highlight_add_depth(unit_index);                  // sub_2CBA1
            battle_dim_row0_ = true;                                 // sub_44D6E(1)
            battle_fx_2dd7a(unit_index, 0, 0, dx > 1 ? 1 : 0);       // sub_2DD7A
            battle_dim_row0_ = false;                                // sub_44D6E(0)
            battle_highlight_clear();                                // sub_44D75
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            if (n > 0) battle_weapon_2caf7_loop(unit_index, dx, 4000);
            if (should_exit_ || (size_t)unit_index >= units_.size() || !units_[(size_t)unit_index].active) return 1;
            if (dx > 2) {
                n = battle_weapon_collect_rect(unit_index, lx, ly, 1, R, nullptr, nullptr);
                if (n > 0) battle_weapon_2caf7_loop(unit_index, dx, 4000);
            }
            // The 2DD7A tail (ASM 41367) restores the pose with sub_12124 even with no target.
            if (!should_exit_ && (size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]);
            return 1;
        }
        case 14: { // sub_2F98A: radius-1 diamond around the caster -> 2CBA1 -> 44D6E(1) ->
                   //   2DFC1(unit, dx-1) -> 44D6E(0) -> 44D75 -> 2CAF7(mul dx+2, add 6000). Always 1.
            const int n = battle_weapon_collect_dia_at(unit_index, (int)(int8_t)u.x, (int)(int8_t)u.y, 1);
            if (battle_trace_) fprintf(stderr, "COMBAT: f1474[14]=2F98A unit=%d dx=%d targets=%d\n", u.id, dx, n);
            battle_highlight_add_depth(unit_index);                  // sub_2CBA1
            battle_dim_row0_ = true;                                 // sub_44D6E(1)
            battle_fx_2dfc1(unit_index, dx - 1);                     // sub_2DFC1(madaxe.nsp)
            battle_dim_row0_ = false;                                // sub_44D6E(0)
            battle_highlight_clear();                                // sub_44D75
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            if (n > 0) battle_weapon_2caf7_loop(unit_index, (int16_t)(dx + 2), 6000);
            else {
                // sub_2CAF7 runs sub_287AF even with an empty F0648 (24 frames + 499DA 24h),
                // then sub_1ED45(caster), which is a no-op on the empty list. 2DFC1 already
                // restored the pose.
                std::vector<BattleDamageFx> none;
                battle_damage_fx_play(none, {});                // sub_287AF
                reset_unit_pose(units_[(size_t)unit_index]);
            }
            return 1;
        }
        case 15: { // sub_2FA1E: 2D684(critical.nsp) -> 2EF4A(di=0, add 1000)
            battle_fx_2d684(unit_index);
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            return battle_weapon_2ef4a(unit_index, 0, dx, 1000);
        }
        case 16: return battle_weapon_2ef4a(unit_index, 1, dx, 2000); // sub_2FA41 (2EF4A di=1)
        case 17: { // sub_2FA6E: t_arrow line of R=2CBFB(9); automatic returns -1 with no target.
                   //   Presentation: 2CBA1 depth highlight -> 44D6E(1) -> t_arrow.nsp +
                   //   bolt2.ssp -> poses 7..9 -> flight loop -> 2CAF7(mul dx, add 3000) -> 12124.
                   //   The ASM's final 29437 call passes eax=4. sub_29437 forwards eax to
                   //   sub_28947, which reads [eax+2Bh], so eax is a BattleUnit*, not an
                   //   effect id or unit index. 4 is a low DGROUP offset; 2CAF7/287AF/1ED45
                   //   do not clear F0648, so the original performs a garbage-pointer status
                   //   roll rather than a no-op. The port does not reproduce that UB.
            const int R = battle_weapon_2cbfb(unit_index, 9);
            // sub_200DE(unit, 5, &var_14): centre the camera five tiles ahead.
            {
                int ccx = (int)(int8_t)u.x, ccy = (int)(int8_t)u.y;
                switch (u.facing & 3) {
                    case 0: ccy += 5; break;
                    case 1: ccx -= 5; break;
                    case 2: ccy -= 5; break;
                    default: ccx += 5; break;
                }
                camera_center_on(ccx, ccy);                     // sub_200DE(unit, 5)
            }
            int fx = 0, fy = 0, last_x = 0, last_y = 0;
            battle_weapon_front_tile(unit_index, fx, fy);
            const int n = battle_weapon_collect_rect(unit_index, fx, fy, 1, R, &last_x, &last_y);
            if (battle_trace_) fprintf(stderr, "COMBAT: f1474[17]=2FA6E unit=%d dx=%d R=%d targets=%d last=(%d,%d)\n",
                                       u.id, dx, R, n, last_x, last_y);
            // sub_2FA6E: only `word_F14D8 == 1 && count == 0` returns -1. On the player path
            // (F14D8 != 1) the presentation/journal runs even with an empty target list and the
            // routine still returns 1.
            if (battle_f14d8_ == 1 && n <= 0) return -1;

            battle_highlight_add_depth(unit_index);          // sub_2CBA1
            battle_dim_row0_ = true;                         // sub_44D6E(1)
            const bool nsp_ok = battle_nsp_load("t_arrow.nsp"); // sub_1FEA4
            battle_ssp_play("bolt2.ssp", 0x32);              // sub_4F460
            // off_2FA5E: 0 -> +4y, 1 -> -4x, 2 -> -4y, 3 -> +4x.
            int step_x = 0, step_y = 0;
            switch (u.facing & 3) {
                case 0: step_y = 4; break;
                case 1: step_x = -4; break;
                case 2: step_y = -4; break;
                default: step_x = 4; break;
            }
            // sub_49ADF(caster, last ray tile) - 1, scaled by 6 for E/W and 4 for N/S facing.
            // At 4 px/frame this is 24 px per E/W tile and 16 px per N/S tile.
            int frames = (std::abs((int)u.x - last_x) + std::abs((int)u.y - last_y) - 1) *
                         ((u.facing & 1) ? 6 : 4);
            if (frames < 0) frames = 0;

            // ASM 43738..43780: 1033B(20h), then poses 7,8,9 each presented once.
            u.anim_frame = 7;                                // [64h]=7
            game_timer_set(0x20);                            // sub_1033B(20h)
            for (int i = 0; i < 3 && !should_exit_; ++i) {
                battle_fx_present_454b3();                   // sub_45559
                ++u.anim_frame;                              // 7 -> 8 -> 9 -> 10
                wait_game_tick();                            // sub_499E4
            }
            // ASM 43780..43795: 1033B(10h), [64h]=9, 1F179 decides whether to reset.
            game_timer_set(0x10);                            // sub_1033B(10h)
            u.anim_frame = 9;
            if (u.combat_class >= 0x15 && u.combat_class <= 0x18)
                reset_unit_pose(u);                          // sub_12124 (1F179 == 0)

            // ASM 437FA..43815: anchor = 10971(caster x)+0Ch, 10988(caster y)-2.
            int px = ((int)u.x - cam_tile_x_) * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X + 0x0C;
            int py = ((int)u.y - cam_tile_y_) * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y - 2;
            game_timer_set(3);                               // sub_1033B(3)
            sfx(0x32);                                       // sub_4F4CD(32h)
            const int facing_base = (u.facing & 3) * 5;      // [unit+60h]>>24 == [63h] facing
            for (int i = 0; i < frames && !should_exit_; ++i) {
                const int frame = facing_base + (i % 5);
                battle_fx_world_dim();                       // 454B3 + sub_454D5
                if (nsp_ok && frame < (int)magic_frames_.size()) {
                    const MagicFxFrame& fr = magic_frames_[(size_t)frame];
                    battle_fx_blit(frame, px + fr.xo, py + fr.yo); // sub_1FFFE
                }
                battle_fx_flush();                           // sub_5EE51 above the dim
                battle_fx_commit();                          // sub_5E9E8
                wait_game_tick();                            // sub_499E4
                px += step_x;                                // var_C / var_10
                py += step_y;
            }
            battle_highlight_clear();                        // sub_44D75
            battle_dim_row0_ = false;                        // sub_44D6E(0)
            if (should_exit_) { battle_nsp_release(); return 1; }
            battle_weapon_2caf7_loop(unit_index, dx, 3000);  // sub_2CAF7
            if ((size_t)unit_index < units_.size()) reset_unit_pose(units_[(size_t)unit_index]); // 12124
            battle_nsp_release();                            // sub_1FFCD
            return 1;
        }
        case 18: { // sub_2FD03: with F14D8 == 1 (AI/script) there is no target (-1). The player
            // Picks one with the 1F19C cursor, then 2CAF7(mul=dx, add=[744B6]=4000) -> 12124.
            // sub_2FD03 uses sub_1F19C(edx=1) directly: the confirmed cursor unit is the
            // only F0648 entry (count 1), not a 12x12 screen collection.
            if (battle_f14d8_ == 1) {
                if (battle_trace_) fprintf(stderr, "COMBAT: f1474[18]=2FD03 unit=%d dx=%d auto(no target) -> -1\n", u.id, dx);
                return -1;
            }
            // sub_1F19C(edx=1) already set F0B9C+2=1 and F0648[0]=edi (the last hovered
            // hostile unit), while 46E19 stored the click tile in FA8B0/FA8B4.
            const int picked = battle_target_list_.empty() ? -1 : battle_target_list_[0];
            if (picked < 0 || (size_t)picked >= units_.size()) {
                if (battle_trace_) fprintf(stderr, "COMBAT: f1474[18]=2FD03 unit=%d dx=%d no hostile cursor target -> -1\n", u.id, dx);
                return -1;
            }
            battle_target_list_.assign(1, picked);
            battle_atk_tx_ = battle_pick_tx_;                     // sub_46E19 (click tile)
            battle_atk_ty_ = battle_pick_ty_;
            if (battle_trace_)
                fprintf(stderr, "COMBAT: f1474[18]=2FD03 unit=%d dx=%d player cursor tile=(%d,%d) target=%d\n",
                        u.id, dx, battle_pick_tx_, battle_pick_ty_, picked);
            // ASM 43922..43944: 1124A(caster tile) -> 1033B(18h) -> 1F179 branch.
            camera_center_on((int)u.x, (int)u.y);            // sub_1124A
            game_timer_set(0x18);                            // sub_1033B(18h)
            // sub_1F179 returns 0 for [unit+11h] in 15h..18h: two waits, pose 0, one present.
            if (u.combat_class >= 0x15 && u.combat_class <= 0x18) {
                wait_game_tick();                            // sub_499E4 x2
                wait_game_tick();
                u.anim_frame = 0;
                battle_fx_present_454b3();                   // sub_45559
            } else {
                for (int f = 7; f < 0x0A && !should_exit_; ++f) { // poses 7,8,9
                    u.anim_frame = (uint8_t)f;
                    battle_fx_present_454b3();               // sub_45559
                    wait_game_tick();                        // sub_499E4
                }
            }
            if (should_exit_) return 1;
            sfx(3);                                          // sub_4F4CD(3)
            // ASM 43948~44016: 49A3E master -> white (step 0Ah), camera clamp, 49A3E white ->
            // master (step 14h), 5F9AE(master).
            battle_fx_white_flash_up(0x0A);
            int cam_x = battle_atk_tx_ - 6;                   // 43965..43983
            if (cam_x < 0) cam_x = 0;
            else if (cam_x > (int)map_w_ - 12) cam_x = (int)map_w_ - 12;
            int cam_y = battle_atk_ty_ - 6;                   // 43986..44004
            if (cam_y < 0) cam_y = 0;
            else if (cam_y > (int)map_h_ - 12) cam_y = (int)map_h_ - 12;
            cam_tile_x_ = cam_x;
            cam_tile_y_ = cam_y;
            battle_fx_white_flash_down(0x14);
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            // ASM 44017~44022: ebx=[esp+2FEh]>>16 = dx(mul), edx=unk_744B4>>16 = [744B6]=4000(add).
            battle_weapon_2caf7_loop(unit_index, dx, 4000);
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            reset_unit_pose(units_[(size_t)unit_index]);         // sub_12124
            return 1;
        }
        case 22: { // sub_2FF4B: fistlv4 presentation then [13h] |= 80h, always 1
            battle_fx_2ff4b(unit_index);                    // sub_2FF4B (fistlv4.nsp)
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            if (battle_trace_) fprintf(stderr, "COMBAT: f1474[22]=2FF4B unit=%d -> [13h]=%02X (return 1)\n",
                                        units_[(size_t)unit_index].id,
                                        (unsigned)units_[(size_t)unit_index].combat_flags_13);
            return 1;
        }
        case 23: { // sub_2FFF9: 1D124 gate -> 2F3B2(0) presentation -> 2E896 knockback on the
                   //   first target -> 12124, always 1
            if (battle_range_collect(unit_index) <= 0 || battle_target_list_.empty()) return -1;
            const int ti = battle_target_list_[0];
            battle_fx_2f3b2(unit_index, 0);               // sub_2F3B2(edx=0 -> fistlv5.nsp)
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            battle_knockback_2e896(ti, units_[(size_t)unit_index].facing & 3);
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            reset_unit_pose(units_[(size_t)unit_index]);
            return 1;
        }
        case 24: { // sub_30049: 1D124 gate -> 2F3B2(1) presentation -> 2CAF7(mul dx, add 7D00)
                   //   -> 12124, always 1
            if (battle_range_collect(unit_index) <= 0 || battle_target_list_.empty()) return -1;
            battle_fx_2f3b2(unit_index, 1);               // sub_2F3B2(edx=1 -> fistlv6.nsp)
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            battle_weapon_2caf7_loop(unit_index, dx, 0x7D00);
            if (should_exit_ || (size_t)unit_index >= units_.size()) return 1;
            reset_unit_pose(units_[(size_t)unit_index]);
            return 1;
        }
        default: break;
    }
    if (battle_trace_) fprintf(stderr, "COMBAT: f1474[%d] unit=%d dx=%d unported (-1)\n", idx, u.id, dx);
    return -1;
}

void CombatII::battle_weapon_apply_status(int target_index, int bit, int duration) {
    if (target_index < 0 || (size_t)target_index >= units_.size()) return;
    auto& t = units_[(size_t)target_index];
    t.combat_flags_1e = (uint8_t)(t.combat_flags_1e | (uint8_t)bit); // or [1Eh],bit
    t.ail_1f = (uint16_t)duration; // mov [1Fh],dur (word)
}

// ---- batched damage presentation shared by sub_2CAF7/2CC3A/2EF4A/34C48 ----
// sub_45BFB prepares one target's number, start position and walk-off reset. It does not
// touch [+48h] and does not set 45ED2; battle_damage_fx_prepare adds the HP subtract and
// knockback. The whole list is prepared before sub_287AF animates it in parallel
// (45F29/45CCB), so every caller uses this same entry point.
CombatII::BattleDamageFx CombatII::battle_attack_fx_prepare(int ti, int slot, int fin) {
    BattleDamageFx d;
    d.unit = ti;
    d.slot = slot;
    battle_dmg_45bfb(ti, slot, fin);   // sub_45BFB: digits, y and the [65h]/[66h] reset
    return d;
}

void CombatII::battle_damage_fx_step_and_draw(std::vector<BattleDamageFx>& fx, int f,
                                              bool damage_small_font) {
    // sub_45CCB: every prepared slot moves its own y array first, then draws. The slots are
    // independent, so stepping them all before the draw pass matches the per-target order.
    for (const BattleDamageFx& d : fx) battle_dmg_45ccb_step(d.slot, f);
    for (const BattleDamageFx& d : fx) battle_dmg_45ccb_draw(d.unit, d.slot, damage_small_font);
}

void CombatII::battle_damage_fx_prepare(int caster_index, int ti, int slot, int fin,
                                        std::vector<BattleDamageFx>& fx,
                                        int record_slot, bool apply_knockback,
                                        bool require_live) {
    if (caster_index < 0 || (size_t)caster_index >= units_.size()) return;
    if (ti < 0 || (size_t)ti >= units_.size()) return;
    auto& A = units_[(size_t)caster_index];
    auto& T = units_[(size_t)ti];
    if (require_live && (!T.active || T.hp <= 0)) return;
    const int old_raw = battle_hp_raw(T);
    int new_raw = old_raw - fin;
    if (new_raw > battle_max_hp_raw(T)) new_raw = battle_max_hp_raw(T);
    const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
    if (battle_trace_) fprintf(stderr, "COMBAT: damage fx unit=%d -> target=%d final=%d hp_raw %d->%d\n",
                                A.id, T.id, fin, old_raw, new_raw);
    // 45BFB and 45ED2 index their global slot arrays with ebx, while 45CCB/45F29 play back
    // with the F0648 index. Callers that pass a record slot therefore keep the playback slot
    // separate (sub_34C48 records everything in slot 0 but plays slot i for target i).
    const int write_slot = (record_slot >= 0) ? record_slot : slot;
    BattleDamageFx d = battle_attack_fx_prepare(ti, write_slot, fin);
    d.slot = slot;                                         // 45CCB/45F29 playback slot
    T.hp = new_hp;
    T.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw; // exact [+48h] after the subtract
    if (apply_knockback) setup_knockback_hit(T, A.facing & 3); // sub_45ED2
    fx.push_back(d);
}

// sub_287AF: period 3, 24 frames with every prepared target animated together (45F29/45CCB),
// then sub_12124 for all targets and sub_499DA(0x24).
void CombatII::battle_damage_fx_play(std::vector<BattleDamageFx>& fx,
                                     const std::vector<int>& targets) {
    if (!small_font_tried_) load_small_font();
    const bool damage_small_font = small_font_loaded_;
    game_timer_set(3);
    for (int f = 1; f <= 0x18 && !should_exit_ && !skip_cutscene_; ++f) {
        render_battle_frame();                                 // sub_454B3 before 45F29
        for (BattleDamageFx& d : fx) {
            if (d.unit < 0 || (size_t)d.unit >= units_.size()) continue;
            apply_knockback_hit(units_[(size_t)d.unit], d.slot, f); // sub_45F29(U, slot, frame)
        }
        battle_damage_fx_step_and_draw(fx, f, damage_small_font);   // sub_45CCB
        render_overlay();
        video_.present();
        wait_game_tick();                                      // sub_499E4
    }
    if (!should_exit_) {
        for (int ti : targets) {                               // 12124 loop of sub_287AF
            if (ti < 0 || (size_t)ti >= units_.size()) continue;
            reset_unit_pose(units_[(size_t)ti]);
        }
    }
    game_timer_set(0x24);                                      // sub_499DA(0x24)
    wait_game_tick();                                          // 499DA falls through to 499E4
}

// sub_1ED45(caster): a dead target runs sub_1DB1D and leaves F0648, a survivor gets
// sub_53797(victim, caster, 1).
void CombatII::battle_damage_fx_triggers(const std::vector<int>& targets, int caster_index) {
    if (should_exit_) return;
    for (size_t slot = 0; slot < targets.size(); ++slot) {
        const int ti = targets[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        if (units_[(size_t)ti].hp <= 0) {
            play_unit_death(ti, caster_index);                 // sub_1DB1D
            if (should_exit_) break;
            if (slot < battle_target_list_.size()) battle_target_list_[slot] = -1;
            if (slot == 0) battle_f0648_slot0_ = -1;
        } else {
            run_unit_hp_trigger(ti, caster_index, 1);          // sub_53797
            if (should_exit_) break;
        }
    }
}

// sub_2CAF7 gameplay core (eax=unit, ebx=mul, dx=add).
//   [44h] = orig*mul (low 16 bits) -> per target sub_1D770(0,0) -> dmg = add+base ->
//   45BFB (damage number) / HP -= dmg / 45ED2 (knockback). The whole list is prepared before
//   any animation: sub_287AF then runs 24 frames at period 3 with every target animated in
//   parallel (45F29/45CCB), stands all of them up (12124) and restores the period (499DA 24h).
//   sub_1ED45(caster) follows: a dead target runs sub_1DB1D and leaves F0648, a survivor gets
//   sub_53797(victim, caster, 1). The caller owns the caster's pose.
int CombatII::battle_weapon_2caf7_loop(int unit_index, int mul, int add) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    // sub_2CAF7 has no empty-list branch: sub_287AF still runs its 24 frames and the
    // 499DA(24h) period restore when F0648 is empty.
    const std::vector<int> targets = battle_target_list_;
    auto& A = units_[(size_t)unit_index];
    const int16_t orig44 = A.combat_value_44;
    const int32_t prod = (int32_t)orig44 * (int32_t)mul;
    A.combat_value_44 = (int16_t)(prod & 0xFFFF); // imul + mov [44h],ax
    if (battle_trace_) fprintf(stderr, "COMBAT: 2caf7 unit=%d mul=%d add=%d orig44=%d temp44=%d targets=%zu\n",
                                A.id, mul, add, (int)orig44, (int)A.combat_value_44, targets.size());

    // sub_45BFB/45ED2 prepare every target before sub_287AF animates the whole list at once.
    std::vector<BattleDamageFx> fx;
    fx.reserve(targets.size());
    for (size_t slot = 0; slot < targets.size(); ++slot) {
        const int ti = targets[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& T = units_[(size_t)ti];
        // sub_2CAF7's loop has no active/HP test: every slot in F0648 gets 45BFB, the
        // [+48h] subtract and 45ED2, dead or alive. Keep the same order by passing
        // require_live=false instead of skipping here.
        const int base = battle_damage(unit_index, ti, 0, 0, 0); // sub_1D770(ebx=0, ecx=0)
        const int fin = add + base;
        if (battle_trace_) fprintf(stderr, "COMBAT: 2caf7 unit=%d -> target=%d base=%d final=%d\n",
                                    A.id, T.id, base, fin);
        // 45BFB/45ED2 index their slot arrays with ebx = edi (the F0648 slot), unlike 34C48.
        battle_damage_fx_prepare(unit_index, ti, (int)slot, fin, fx, -1, true, false);
    }
    A.combat_value_44 = orig44; // restore [44h]

    battle_damage_fx_play(fx, targets);                        // sub_287AF
    battle_damage_fx_triggers(targets, unit_index);            // sub_1ED45(caster)
    return 1;
}

// sub_308EE (edi 0, fire.ssp+bird.nsp): front 7-tile ray + bird landing + [1E] |= 1 /
//   [1F] = 5Ah + 2CAF7(2,10000).
//   With F14D8 == 1 (AI/script) it collects targets with 2E0F0(edx=7) and uses the distance
//   to the selected ray endpoint (ASM 44917..44940).
//   With F14D8 == 0 (player) it scans 1A452 (width 1, length 7)/1A552 from the 1A1DE front
//   tile, collects hostiles with 1A1F8, then picks an empty tile as the landing spot with
//   the 4A483 cursor (sub_49ADF distance >= 2, no 11DB2 occupant) (ASM 44946..45040).
//   An empty collection returns -1 from 30A97. The other edi values (1/3/4/8/11) use the
//   screen sweep.
//   Common tail: after the bird.nsp presentation the caster moves that distance along its
//   facing (ASM 45320..45345, 11E04 occupancy), every target gets [1E] |= 1 / [1F] = 5Ah,
//   then 2CAF7(mul 2, add 2710h).
//   The port approximates the bird.nsp frames by distance interpolation (the original is a
//   trail of 6 packets x 4 frames).
// battle_fx_308ee_anim owns the whole gameplay and presentation of sub_308EE (a direct
// transcription of the routine).
int CombatII::battle_weapon_308ee(int unit_index) {
    return battle_fx_308ee_anim(unit_index);
}

// sub_31283 (edi 1, kang+f-blast+slash+asura2.nsp): 12x12 screen sweep + 2CAF7(10,1000).
//   The 3108E [65h] shuffle and 12124 reset are presentation/pose work, covered by
//   play_hp_change plus reset.
// battle_fx_31283_anim owns the whole gameplay and presentation of sub_31283 (a direct
// transcription of the routine).
int CombatII::battle_weapon_31283(int unit_index) {
    return battle_fx_31283_anim(unit_index);
}

// sub_32589 (edi 2, chang+slash+arcion.nsp): front adjacent single target, then instant death
// (1DB1D) after the 129-frame arcion presentation.
int CombatII::battle_weapon_32589(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const int n = battle_weapon_collect_front(unit_index);
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 32589 unit=%d no front target -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    const int ti = battle_target_list_[0];
    if (battle_trace_) fprintf(stderr, "COMBAT: 32589 unit=%d -> target=%d arcion 1DB1D\n",
                                units_[(size_t)unit_index].id, units_[(size_t)ti].id);
    // 46914..47381 presentation: 129 arcion.nsp frames (27+15+45+6+36). sub_32589 does not
    // move the camera, change the caster pose, or add a post-animation timer; the target's
    // instant death (1DB1D) happens at the tail of the presentation.
    battle_fx_32589_anim(unit_index, ti);
    if (should_exit_) return 1;
    return 1;
}

// sub_32BCB (edi 3, i-star2+slash+ice+icer.nsp): screen sweep (cap 50) + 2CAF7(4,0).
int CombatII::battle_weapon_32bcb(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const int n = battle_weapon_collect_screen(unit_index, 50); // 0x32 cap checked per row
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 32bcb unit=%d empty -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    // 429-frame presentation (33C31/33E06 ice particle engine + icer.nsp); the trailing
    // 2CAF7(4,0) sits inside original frame 428, so the anim calls it and this does not.
    if (!battle_fx_32bcb_anim(unit_index)) {
        // Without the NSP asset, skip only the presentation and still apply the damage.
        return battle_weapon_2caf7_loop(unit_index, 4, 0);
    }
    return 1;
}

// sub_341C7 (edi 4, thunder1+f-blast+thunder3+boom+f_quake.nsp): screen sweep + f_quake
// presentation + 2CAF7(2,20000).
int CombatII::battle_weapon_341c7(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    // sub_341C7 sweeps camX..camX+11 (the call's x is the pre-increment EAX).
    const int n = battle_weapon_collect_screen(unit_index, 0);
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 341c7 unit=%d empty -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    battle_fx_341c7_anim(unit_index);   // 44D89 registers all, 5E9D0/305A2/30824 for 10 frames, f_quake 6+7 frames
    reset_unit_pose(units_[(size_t)unit_index]); // sub_12124(caster), ASM 49658 before 2CAF7
    const int result = battle_weapon_2caf7_loop(unit_index, 2, 0x4E20); // sub_2CAF7(2, 4E20h)
    battle_nsp_release();                        // sub_1FFCD
    weather_tick_enabled_ = true;                // sub_103A0
    return result;
}

// sub_34C48 (edi 5, ju+shak2.nsp): 1A1DE front tile -> 1A452(1 wide, 3 deep) -> 1A552/1A1F8
// (ASM 496B4..496CF), shak2 presentation (106 frames) + per target base*4+6000 through 2CACA.
int CombatII::battle_weapon_34c48(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    int front_x = 0, front_y = 0;
    battle_weapon_front_tile(unit_index, front_x, front_y);              // sub_1A1DE
    const int n = battle_weapon_collect_rect(unit_index, front_x, front_y, 1, 3); // sub_1A452/1A552/1A1F8
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 34c48 unit=%d empty -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    const std::vector<int> targets = battle_target_list_;
    auto& A = units_[(size_t)unit_index];
    if (battle_trace_) fprintf(stderr, "COMBAT: 34c48 unit=%d targets=%zu\n", A.id, targets.size());
    // sub_34C48 does not call sub_1124A: after the 1A1DE/1A452/1A552 sweep it goes straight
    // to 1FEA4("shak2.nsp")/103A8/1033B(5), so the effect starts on the current camera (C-017).
    A.anim_frame = 5;
    // 49681..50380 presentation: 106 shak2.nsp frames (3 waves x 24 plus a 33-frame tail).
    // Damage follows the presentation.
    battle_fx_34c48_anim(unit_index);
    if (should_exit_) return 1;
    if (targets.empty()) return -1;
    std::vector<BattleDamageFx> fx;
    fx.reserve(targets.size());
    for (size_t slot = 0; slot < targets.size(); ++slot) {
        const int ti = targets[slot];
        if (ti < 0 || (size_t)ti >= units_.size()) continue;
        auto& T = units_[(size_t)ti];
        const int base = battle_damage(unit_index, ti, 0, 0, 0);
        const int tmp = 4 * base + 0x1770;
        const int fin = battle_weapon_2caca(unit_index, tmp);
        if (battle_trace_) fprintf(stderr, "COMBAT: 34c48 unit=%d -> target=%d base=%d tmp=%d final=%d\n",
                                    A.id, T.id, base, tmp, fin);
        // loc_354CA (ASM 50411-50433) has no active/HP test: every F0648 slot gets the 45BFB
        // record (ebx=0), the HP subtract and 45ED2 (ebx=0), even an already dead one.
        battle_damage_fx_prepare(unit_index, ti, (int)slot, fin, fx, 0, false, false);
        // 45ED2 ignores its target pointer and only writes velocity slot 0, so one call
        // reproduces the repeated ebx=0 call for every target.
        if (slot == 0) setup_knockback_hit(T, A.facing & 3); // sub_45ED2(ebx=0)
    }
    battle_damage_fx_play(fx, targets);                     // sub_287AF + 12124
    battle_damage_fx_triggers(targets, unit_index);         // sub_1ED45(caster)
    battle_nsp_release();                                   // sub_1FFCD
    weather_tick_enabled_ = true;                           // sub_103A0
    return 1;
}

// sub_356DB (edi 6, f-arrow+growl+sarah.nsp): single target, base*5+3000 through 2CACA.
//   With F14D8 == 1 it collects with 2EA0C(7). With F14D8 == 0 it scans the 1A452
//   (width 1, length 7)/1A552 ray, picks a tile with the 4A483 cursor and puts its occupant
//   in F0648 with 1A1F8; an empty collection keeps the cursor open (ASM 50716..50830).
//   F0648[0] is the wobble/damage target and the clicked tile drives the arrow geometry.
// battle_fx_356db_anim owns the whole gameplay and presentation of sub_356DB (a direct
// transcription of the routine).
int CombatII::battle_weapon_356db(int unit_index) {
    return battle_fx_356db_anim(unit_index);
}

// sub_35FC2 (edi 7, i-fist+m-wind+stormaxe.nsp): radius-2 diamond + 2CAF7(5,3000).
// battle_fx_35fc2_anim owns the whole gameplay and presentation of sub_35FC2 (a direct
// transcription of the routine).
int CombatII::battle_weapon_35fc2(int unit_index) {
    return battle_fx_35fc2_anim(unit_index);
}

// sub_367EE (edi 8, shoot+f-arrow+bomb1+nang.nsp): screen sweep + nang.nsp presentation
// (40-shot wave) + 2CAF7(4,6000).
int CombatII::battle_weapon_367ee(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const int n = battle_weapon_collect_screen(unit_index, 0); // camX..camX+11
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 367ee unit=%d empty -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    battle_fx_367ee_anim(unit_index);   // nang.nsp; the anim calls the trailing 2CAF7(4,1770h)
    return 1;
}

// sub_377A6 (edi 9, pazizik+f-blast+shu.nsp): front 3 rows x 7 tiles + [1E] |= 4 /
// [1F] = 90 + 2CAF7(2,10000).
// battle_fx_377a6_anim owns the whole gameplay and presentation of sub_377A6 (a direct
// transcription of the routine).
int CombatII::battle_weapon_377a6(int unit_index) {
    return battle_fx_377a6_anim(unit_index);
}

// sub_37FA4 (edi 10, elect+irus.nsp): front 7-tile single target, 10 hits of
// base(ecx=1)+5000 applied directly. Returns 0 on the normal path.
int CombatII::battle_weapon_37fa4(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const int n = battle_weapon_collect_line(unit_index, 7);
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 37fa4 unit=%d no line target -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    int ti = battle_target_list_[0];
    auto& A = units_[(size_t)unit_index];
    if (battle_trace_) fprintf(stderr, "COMBAT: 37fa4 unit=%d -> target=%d\n",
                                A.id, units_[(size_t)ti].id);
    camera_center_on(A.x, A.y);
    A.anim_frame = 5;
    // Lightning presentation ((1) clear the list, (2) 44D89 in facing order, (3)-(7)
    // dim/305A2/30824/irus for 9 frames, (8) dash).
    battle_fx_37fa4_anim(unit_index);
    // (9) 10 hits (loc_383A2..loc_385E6). One turn of the original is
    //     [A] 1 frame (pose 5) -> 4F4CD(1) -> [B] 4 frames (pose 6) -> var_C++ ->
    //     [48h] -= var_20 -> 4F4CD(14h) -> [C] 2 frames (pose 7,8) -> 4F4CD(1) ->
    //     [D] 4 frames (pose 9) -> shake (target [65h]/[66h] +/-1 along the facing) ->
    //     var_C++ -> [48h] -= var_20 -> repeat while [48h] >= 0,
    //   and var_C >= 0Ah jumps to loc_3860F before another A/B block.  So there are 10
    //   damage applications and the frames are A1+B4 + C2+D4 = 11 per turn over 5 turns.
    //   B and D start their loop at di = 1 and run while di < 5 (loc_38426/loc_38546), i.e.
    //   four frames, not five.
    //   The original computes var_20 once before the loop (38124: 1D770 + 1388h) and only
    //   recomputes it after a retarget (38715).  It subtracts [48h] directly: no 45BFB/
    //   45ED2 number animation and no per-hit 53797 trigger.
    int hit_damage = 0;                                 // var_20
    auto refresh_hit_damage = [&]() {
        const int base = battle_damage(unit_index, ti, 0, 1, 0); // sub_1D770(ebx=0, ecx=1)
        hit_damage = base + 0x1388;
        if (battle_trace_) fprintf(stderr, "COMBAT: 37fa4 unit=%d target=%d base=%d dmg=%d (cached)\n",
                                    units_[(size_t)unit_index].id, units_[(size_t)ti].id, base, hit_damage);
    };
    refresh_hit_damage();
    // var_C: the hit counter compared at loc_383A2 and loc_3860F. It is incremented after
    // block B and again after block D, before the damage of each pair is applied.
    int hit = 0;
    // Returns 0 to stop the strike, 1 to continue the current block, 2 when the dead target was
    // replaced and the original jumps back to loc_381EF (dash + lightning) before loc_383A2.
    auto apply_hit = [&](int hit_no) -> int {           // [48h] -= var_20
        if (ti < 0 || (size_t)ti >= units_.size() || !units_[(size_t)ti].active) return 0;
        auto& T = units_[(size_t)ti];
        const int old_raw = battle_hp_raw(T);
        const int new_raw = old_raw - hit_damage;
        T.hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
        T.hp_deficit = T.hp > 0 ? T.hp * 100 - new_raw : -new_raw;
        if (battle_trace_) fprintf(stderr, "COMBAT: 37fa4 unit=%d -> target=%d hit=%d dmg=%d hp_raw %d->%d\n",
                                    units_[(size_t)unit_index].id, T.id, hit_no, hit_damage, old_raw, new_raw);
        if (new_raw >= 0) return 1;                       // cmp [48h],0 / jge loc_383A2
        // loc_3860F: 44D75, 44D89(caster), 13F08 (grid mark), 1DB1D, then F0648 = 0.
        // 463FB adds the dying unit itself and removes it again (44D81), leaving the caster.
        battle_highlight_clear();
        battle_highlight_add(unit_index);
        play_unit_death(ti, unit_index);
        ti = -1;
        if (should_exit_ || hit >= 0x0A) return 0;        // var_C >= 0Ah -> loc_3873C
        // loc_386A1..38715: rescan the seven-tile line; a new target recomputes var_20 and
        // resumes at loc_381EF. loc_38676 clears the list and rebuilds it as [caster, target]
        // for facing 0 and [target, caster] otherwise, before the re-entry.
        if (battle_weapon_collect_line(unit_index, 7) <= 0) return 0;
        ti = battle_target_list_[0];
        battle_highlight_clear();
        const bool front_first = ((units_[(size_t)unit_index].facing & 3) == 0);
        if (front_first) battle_highlight_add(unit_index);
        battle_highlight_add(ti);
        if (!front_first) battle_highlight_add(unit_index);
        refresh_hit_damage();
        if (battle_trace_) fprintf(stderr, "COMBAT: 37fa4 unit=%d retarget -> %d (hit %d)\n",
                                    units_[(size_t)unit_index].id, units_[(size_t)ti].id, hit_no);
        return 2;
    };
    while (!should_exit_) {
        if (hit >= 0x0A) break;                           // cmp var_C,0Ah / jge loc_3860F
        const int ent = hit % 3;                         // [esp+12h]>>16 % 3 (F0DAA entry)
        fx_37fa4_hit_block(unit_index, ent, 5, 1);       // [A] 1 frame
        sfx(0x01);                                        // 4F4CD(1)
        fx_37fa4_hit_block(unit_index, ent, 6, 4);       // [B] 4 frames (di=1..4)
        ++hit;                                             // var_C++
        int r = apply_hit(1);                              // damage 1
        if (r == 0) break;
        if (r == 2) { battle_fx_37fa4_dash_and_lightning(unit_index, false); continue; }
        sfx(0x14);                                        // 4F4CD(14h)
        fx_37fa4_hit_block(unit_index, ent, 7, 1);       // [C] di=7
        fx_37fa4_hit_block(unit_index, ent, 8, 1);       // [C] di=8
        sfx(0x01);                                        // 4F4CD(1)
        fx_37fa4_hit_block(unit_index, ent, 9, 4);       // [D] 4 frames (di=1..4)
        // Shake (loc_385C0..loc_385DE): shift the target [+65h]/[+66h] by +/-1 along the
        // caster facing.
        if (ti >= 0 && (size_t)ti < units_.size()) {
            auto& T = units_[(size_t)ti];
            switch (units_[(size_t)unit_index].facing & 3) {
                case 0: T.walk_off_y += 1; break;         // inc [66h]
                case 1: T.walk_off_x -= 1; break;         // dec [65h]
                case 2: T.walk_off_y -= 1; break;         // dec [66h]
                default: T.walk_off_x += 1; break;        // inc [65h]
            }
        }
        ++hit;                                            // var_C++
        r = apply_hit(2);                                  // damage 2
        if (r == 0) break;
        if (r == 2) battle_fx_37fa4_dash_and_lightning(unit_index, false);
    }
    // Tail (54199..54220): 44D75, 44D6E(0), 5F9AE (master palette restore), 12124, 1FFCD.
    battle_highlight_clear();                           // 44D75
    battle_dim_row0_ = false;                           // 44D6E(0, 100h)
    wait_retrace(1);                                    // 5F9AE waits before writing the DAC
    pal_load_range(0, 256, &battle_master_palette_[0][0]); // 5F9AE(unk_12824C)
    reset_unit_pose(units_[(size_t)unit_index]);        // 12124 (caster)
    if (ti >= 0 && (size_t)ti < units_.size()) reset_unit_pose(units_[(size_t)ti]); // 12124 (F0648)
    game_timer_set(6);
    battle_nsp_release();       // 1FFCD
    return 0; // the normal elect path returns 0 (4C98A skips 301BB and the cost)
}

// sub_39A49 (edi 11, fire+effect2+f-wave+rain.nsp): diamond collection + [1E] |= 1 /
// [1F] = 5Ah + 2CAF7(2,7000).
//   F14D8 == 1 scores the six front-ray tiles with sub_398F3's cumulative radius-2 diamonds.
//   F14D8 == 0 collects the radius-2 1AC08 diamond around the 4A483 cursor tile with
//   1AC59/1A1F8; an empty collection keeps the cursor open (ASM 56113..56200).
// battle_fx_39a49_anim owns the whole gameplay and presentation of sub_39A49 (a direct
// transcription of the routine).
int CombatII::battle_weapon_39a49(int unit_index) {
    return battle_fx_39a49_anim(unit_index);
}

// sub_3AEE8 (edi 12, f-blast+io.nsp): screen sweep + [1E] |= 2 / [1F] = 90 + 197AD +
// 2CAF7(3,7000).
int CombatII::battle_weapon_3aee8(int unit_index) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    // sub_3AEE8 sweeps camX..camX+11 (the call's x is the pre-increment EAX).
    const int n = battle_weapon_collect_screen(unit_index, 0);
    if (n <= 0) {
        if (battle_trace_) fprintf(stderr, "COMBAT: 3aee8 unit=%d empty -> -1\n", units_[(size_t)unit_index].id);
        return -1;
    }
    // The status ([1E] |= 2 / [1F] = 5Ah), 197AD and 2CAF7(3,1B58h) all live in the 3AEE8 tail.
    battle_fx_3aee8_anim(unit_index);
    return 1;
}

// sub_302E6 (V-leader dispatch over 13 routines, si == 0 with edi = 4BC3C result). Each case
// is an SSP (4F460, presentation only) plus the matching routine (308EE..3AEE8). All 13 are
// ported: dx > 0x0C returns -1, edi == 10 (elect + 37FA4) returns 0 on the normal path, and
// the other 12 return 1 normally or -1 with no target.
// 4C98A runs 301BB and the cost only for ax == 1, so 0/-1 returns to the ring without
// spending. The SSPs above are staged for the routine's sfx calls.
int CombatII::battle_weapon_302e6(int unit_index, int edi) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return -1;
    const int id = units_[(size_t)unit_index].id;
    static constexpr const char* kCases[13] = {
        "fire.ssp+308EE", "kang+f-blast+slash+31283", "chang+slash+32589",
        "i-star2+slash+ice+32BCB", "thunder1+f-blast+thunder3+boom+341C7",
        "ju+34C48", "f-arrow+growl+356DB", "i-fist+m-wind+35FC2",
        "shoot+f-arrow+bomb1+367EE", "pazizik+f-blast+377A6",
        "elect+37FA4", "fire+effect2+f-wave+39A49", "f-blast+3AEE8"};
    if (edi < 0 || edi > 12) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: 302e6 unit=%d edi=%d out of range -> -1 (Tripwire)\n", id, edi);
        return -1;
    }
    // ASM loc_30300..loc_30501: each branch stages MAGICSPR\<name>.ssp with 4F460
    //   (32h/33h/34h/35h are the sound slots); the routine's sfx calls play them.
    static const char* const kSsp[13][5] = {
        {"fire.ssp", nullptr, nullptr, nullptr, nullptr},                             // 0
        {"kang.ssp", "f-blast.ssp", "slash.ssp", nullptr, nullptr},                    // 1
        {"chang.ssp", "slash.ssp", nullptr, nullptr, nullptr},                          // 2
        {"i-star2.ssp", "slash.ssp", "ice.ssp", nullptr, nullptr},                     // 3
        {"thunder1.ssp", "f-blast.ssp", "thunder3.ssp", "boom.ssp", nullptr},          // 4
        {"ju.ssp", nullptr, nullptr, nullptr, nullptr},                                  // 5
        {"f-arrow.ssp", "growl.ssp", nullptr, nullptr, nullptr},                        // 6
        {"i-fist.ssp", "m-wind.ssp", nullptr, nullptr, nullptr},                        // 7
        {"shoot.ssp", "f-arrow.ssp", "bomb1.ssp", nullptr, nullptr},                    // 8
        {"pazizik.ssp", "f-blast.ssp", nullptr, nullptr, nullptr},                      // 9
        {"elect.ssp", nullptr, nullptr, nullptr, nullptr},                               // 10
        {"fire.ssp", "effect2.ssp", "f-wave.ssp", nullptr, nullptr},                    // 11
        {"f-blast.ssp", nullptr, nullptr, nullptr, nullptr},                             // 12
    };
    // The id is the edx at each 4F460 site in loc_30300..loc_30501 (case 1 starts at 33h).
    static constexpr int kSspId[13][5] = {
        {0x32, 0, 0, 0, 0},
        {0x33, 0x34, 0x35, 0, 0},
        {0x32, 0x33, 0, 0, 0},
        {0x32, 0x33, 0x34, 0, 0},
        {0x32, 0x33, 0x34, 0x35, 0},
        {0x32, 0, 0, 0, 0},
        {0x32, 0x33, 0, 0, 0},
        {0x32, 0x33, 0, 0, 0},
        {0x32, 0x33, 0x34, 0, 0},
        {0x32, 0x33, 0, 0, 0},
        {0x32, 0, 0, 0, 0},
        {0x32, 0x33, 0x34, 0, 0},
        {0x32, 0, 0, 0, 0},
    };
    for (int si = 0; si < 5; ++si)
        if (kSsp[edi][si]) battle_ssp_play(kSsp[edi][si], kSspId[edi][si]); // sub_4F460
    if (battle_trace_) fprintf(stderr, "COMBAT: 302e6 unit=%d edi=%d %s begin\n",
                                id, edi, kCases[edi]);
    int ret = -1;
    switch (edi) {
        case 0: ret = battle_weapon_308ee(unit_index); break;
        case 1: ret = battle_weapon_31283(unit_index); break;
        case 2: ret = battle_weapon_32589(unit_index); break;
        case 3: ret = battle_weapon_32bcb(unit_index); break;
        case 4: ret = battle_weapon_341c7(unit_index); break;
        case 5: ret = battle_weapon_34c48(unit_index); break;
        case 6: ret = battle_weapon_356db(unit_index); break;
        case 7: ret = battle_weapon_35fc2(unit_index); break;
        case 8: ret = battle_weapon_367ee(unit_index); break;
        case 9: ret = battle_weapon_377a6(unit_index); break;
        case 10: ret = battle_weapon_37fa4(unit_index); break;
        case 11: ret = battle_weapon_39a49(unit_index); break;
        case 12: ret = battle_weapon_3aee8(unit_index); break;
        default: ret = -1; break;
    }
    if (battle_trace_) fprintf(stderr, "COMBAT: 302e6 unit=%d edi=%d %s -> %d\n",
                                id, edi, kCases[edi], ret);
    return ret;
}

// sub_4C98A: runs a V weapon. si = list position (0 = leader, 1+ = regular). The 4D442
// caller ignores the return value and always yields -2 (stay in the ring), so the port also
// returns 0 and leaves the caller in the ring. The leader position always takes the 4BC3C
// path regardless of a match (4BC3C only looks at the ID, so the gate is well defined even
// for an unmatched ID like 18; only an ID with no mapping at all is a tripwire).
//   si == 0: edi = 4BC3C(id) match -> gate = 75426[edi] vs TP+[57h] -> run 302E6.
//          ax == 1 runs 301BB(bx=1, edx=edi) + consume(gate-[57h]) and sets [57h] = 0.
//          ax != 1 returns to the ring without spending ([57h] kept).
//   si != 0: i = si-1, gate = 753C2[i] vs TP+[57h] -> 2CA40(dx=1..3) + F1474[i](edx=dx).
//          ax == -1 returns to the ring without spending ([57h] kept).
//          class == 0x32 skips 301BB and only consumes, otherwise 301BB(bx=0, edx=i) +
//          consume. The cost is gate-[57h]; when negative it skips 45B4E and only clears
//          [57h].
//   All 13 sub_302E6 routines are ported: 12 return 1 (301BB runs) or -1 with no target,
//   elect (edi 10) returns 0 on the normal path (301BB and the cost are skipped) or -1 with
//   no target. The 2CC3A family (idx0/8/19) is implemented in battle_weapon_2cc3a and
//   returns 1 after the hit sequence. The small F1474 cases (idx2/4/12) return 1, so 301BB
//   and the cost run there.
int CombatII::battle_use_weapon(int unit_index, int si) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    auto& u = units_[(size_t)unit_index];
    const int tp = battle_tp(), acc = (int)u.combat_acc57;
    if (si == 0) {
        const int edi = battle_weapon_match_4bc3c(u.id);
        if (edi < 0 || edi > 12) {
            if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=0 no 4BC3C match (Tripwire)\n", u.id);
                return 0;
        }
        const int gate = (int)battle_weapon_tp75426(edi);
        if (tp + acc < gate) {
            battle_unit_label(unit_index, "No TP!");   // sub_4C98A -> sub_48612
            if (battle_trace_) fprintf(stderr, "COMBAT: weapon No TP! unit=%d si=0 gate=%d\n", u.id, gate);
            return 0;
        }
            // 308EE/356DB/39A49 open the 4A483 cursor on the player path (TP not spent yet).
        if (battle_pick_tx_ < 0 && battle_weapon_cursor_kind(unit_index, 0) != 0) {
            battle_weapon_pending_si_ = 0;
            battle_weapon_pending_kind_ = battle_weapon_cursor_kind(unit_index, 0);
            battle_cursor_mouse_x_ = input_.get_mouse_x();   // cursor opens
            battle_cursor_mouse_y_ = input_.get_mouse_y();
            // 308EE loc_3094D and 356DB loc_357CA clear F0B9C+2 before entering the cursor;
            // 39A49 clears it per click (loc_39B8D).
            if (battle_weapon_pending_kind_ == 2 || battle_weapon_pending_kind_ == 3)
                battle_target_list_.clear();
            battle_weapon_cursor_grid_init(unit_index, 0);    // 308EE/356DB/39A49 candidate grid
            if (battle_trace_)
                fprintf(stderr, "COMBAT: weapon unit=%d si=0 entry=%d -> 4A483 cursor kind=%d (no consume)\n",
                        u.id, edi, battle_weapon_pending_kind_);
            return 0;
        }
        const int w302e6 = battle_weapon_302e6(unit_index, edi);
        if (w302e6 == 0) {
            // Normal elect (37FA4): the routine already handled damage and death, so return to
            // the ring without 301BB and the cost.
            if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=0 entry=%d gate=%d 302e6=0 elect done (no consume, ring)\n",
                                        u.id, edi, gate);
            return 0;
        }
        if (w302e6 != 1) {
            if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=0 entry=%d gate=%d 302e6=%d -> no consume (ring)\n",
                                        u.id, edi, gate, w302e6);
            return 0;
        }
        battle_weapon_301bb(unit_index, edi, 1);
        if (should_exit_) return 0;
        const int amount = gate - acc;
        if (amount < 0) {
            u.combat_acc57 = 0;
            if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=0 consume skipped (amount=%d<0, acc cleared)\n",
                                        u.id, amount);
        } else {
            battle_consume_tp(unit_index, amount);
        }
        u.combat_acc57 = 0; // mov [ecx+57h],0 (45B4E clears it too, as does the jl path)
        if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=0 entry=%d gate=%d 302e6=1 301bb done consume=%d\n",
                                    u.id, edi, gate, amount);
        return 0;
    }
    const int i = si - 1;
    if (i < 0 || i > 24) {
        if (battle_trace_) fprintf(stderr, "COMBAT: warning: weapon unit=%d si=%d out of range\n", u.id, si);
        return 0;
    }
    const int gate = (int)battle_weapon_tp_any(i); // 753C2[i] = word_753C4[i] (0..24)
    if (tp + acc < gate) {
        battle_unit_label(unit_index, "No TP!");   // sub_4C98A -> sub_48612
        if (battle_trace_) fprintf(stderr, "COMBAT: weapon No TP! unit=%d si=%d gate=%d\n", u.id, si, gate);
        return 0;
    }
    // sub_4C98A calls 2CA40 once and passes the result to F1474. With F14D8 == 0 the cursor is
    // split over two entries, so a use resumed from a picked tile reuses the opening call's
    // value instead of advancing the pattern a second time.
    int w2340;
    if (battle_pick_tx_ >= 0 && battle_weapon_pending_2ca40_ >= 0) {
        w2340 = battle_weapon_pending_2ca40_;
        battle_weapon_pending_2ca40_ = -1;                 // consumed by this resolution
        if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=%d cursor resume 2ca40=%d (cached)\n",
                                    u.id, si, w2340);
    } else {
        w2340 = battle_weapon_2ca40(unit_index);
    }
    battle_f14d8_ = 0;                                     // player ring path (sub_4C98A)
    // With F14D8 == 0 the original picks a target with the 4A483 cursor. While no tile is
    // picked it spends no TP and waits on the cursor (battle_player_input takes the click and
    // calls this function again).
    if (battle_weapon_needs_cursor(i) && battle_pick_tx_ < 0) {
        const int kind = battle_weapon_cursor_kind(unit_index, si);
        if (kind == 1) {
            // sub_2EB61 start: sub_200DE(unit, 3) moves the camera before the 4A483 cursor opens.
            const int facing = (int)(uint8_t)u.facing;
            if (facing <= 3) {
                int ccx = (int)(int8_t)u.x, ccy = (int)(int8_t)u.y;
                switch (facing) {
                    case 0: ccy += 3; break;
                    case 1: ccx -= 3; break;
                    case 2: ccy -= 3; break;
                    default: ccx += 3; break;
                }
                camera_center_on(ccx, ccy);                  // sub_200DE(unit, 3)
                if (should_exit_) return 0;
            }
        }
        battle_weapon_pending_si_ = si;
        battle_weapon_pending_kind_ = kind;
        battle_weapon_pending_2ca40_ = w2340;
        battle_cursor_mouse_x_ = input_.get_mouse_x();   // cursor opens
        battle_cursor_mouse_y_ = input_.get_mouse_y();
        if (kind >= 1 && kind <= 5) {
            battle_target_list_.clear();                 // F0B9C+2 = 0 before the cursor
            battle_weapon_cursor_grid_init(unit_index, si); // 2EB61/2E25B candidate grid
        } else if (kind == 6) {
            // sub_2FD03: sub_13F08(2,2,W-4,H-4,1) then sub_1F19C(edx=1).
            battle_weapon_cursor_grid_init(unit_index, si);
            battle_1f19c_cursor_enter(unit_index, 1, true);
            if (should_exit_) return 0;
        }
        if (battle_trace_)
            fprintf(stderr, "COMBAT: weapon unit=%d si=%d -> %s target cursor (no consume)\n",
                    u.id, si, kind == 6 ? "1F19C" : "4A483");
        return 0;
    }
    const int w1474 = battle_weapon_f1474(unit_index, i, w2340);
    if (w1474 == -1) {
        if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=%d gate=%d 2ca40=%d f1474=-1 -> no consume (ring)\n",
                                    u.id, si, gate, w2340);
        return 0;
    }
    if (u.combat_class != 0x32) {
        battle_weapon_301bb(unit_index, i, 0);
        if (should_exit_) return 0;
    } else if (battle_trace_) {
        fprintf(stderr, "COMBAT: weapon unit=%d si=%d class=0x32 skip 301bb (consume only)\n", u.id, si);
    }
    const int amount = gate - acc;
    if (amount < 0) {
        u.combat_acc57 = 0;
        if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=%d consume skipped (amount=%d<0, acc cleared)\n",
                                    u.id, si, amount);
    } else {
        battle_consume_tp(unit_index, amount);
    }
    u.combat_acc57 = 0;
    if (battle_trace_) fprintf(stderr, "COMBAT: weapon unit=%d si=%d gate=%d 2ca40=%d f1474=%d 301bb done consume=%d\n",
                                u.id, si, gate, w2340, w1474, amount);
    return 0;
}

// sub_4CB5E: dispatches on dx and returns si (0 = continue, -2 = recompute budget,
// -3/-4 = finish). Only the reachable cases 1-7 are implemented; the rest trip a warning.
int CombatII::battle_use_item(int unit_index, int dx, int tx, int ty) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    auto& u = units_[(size_t)unit_index];
    if (battle_trace_) fprintf(stderr, "COMBAT: item unit=%d dx=%d\n", u.id, dx);
    switch (dx) {
        case 0: { // sub_3C7D1: warp item (5% HP self-damage + sub_3C769 relocation + sub_5401B).
            //   Returns -2 on success.
            if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return 3;
            // The E8F46 candidate grid is built by the prologue (battle_warp_prepare: 169D7 +
            // front 7-tile ray marking through 13D02). Clicking anything whose 13CBD value is
            // negative goes back to sub_4A483 (port: 3 = repick).
            if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_)
                battle_warp_prepare(unit_index);
            if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return 3;
            if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return 3; // sub_13CBD
            // 44D67(1) stays on from the accepted click until after 46359: sub_3C769's
            // camera frames (sub_46DF1 -> sub_1124A) and sub_46359 both redraw with the
            // candidate grid shaded. 44D67(0) is called after 46359.
            battle_e8_shade_force_ = true;
            const int ux = (int)(int8_t)u.x, uy = (int)(int8_t)u.y;
            // sub_3C769: sub_46DF1 (camera on the midpoint; sar 1) -> sub_11EE4 (release the old
            // tile) -> swap coordinates -> sub_11E04. No label and no rotation.
            camera_center_on(ux + ((tx - ux) >> 1), uy + ((ty - uy) >> 1));
            u.x = tx; u.y = ty;
            battle_wc1_occupancy_preserve_or_close("warp item (3C769)");
            int cost = 0;
            {
                const int max_raw = battle_max_hp_raw(u);
                // idiv 14h (5%), then movsx edx, ax: the quotient is truncated to a signed
                // 16-bit value before it is subtracted from [48h].
                cost = (int)(int16_t)(max_raw / 20);
                const int new_raw = battle_hp_raw(u) - cost;
                const int new_hp = new_raw <= 0 ? 0 : (new_raw + 99) / 100;
                u.hp_deficit = new_hp > 0 ? new_hp * 100 - new_raw : -new_raw;
                u.hp = new_hp;                                   // [48h] -= cost
            }
            battle_terrain_damage_46359(unit_index, cost);
            battle_e8_shade_force_ = false;                      // 44D67(0), after 46359
            if (should_exit_) return 0;
            if ((size_t)unit_index >= units_.size() || !units_[(size_t)unit_index].active) return 0;
            battle_after_move(unit_index); // sub_5401B
            if (should_exit_) return 0;
            battle_consume_tp(unit_index, 0x28); // loc_4CB8B: edx=28h
            return -2;
        }
        case 5: { // sub_3B7CE/3B614: mount when [5Ch] == 0 (3B7CE), dismount otherwise (3B614).
            // Both are sub_4A483 cursor loops. A failed click returns 3 (repick); success (a
            // returned pointer) spends 40 TP and returns -2 (recompute budget) like the caller.
            // 4CB5E writes the returned pointer back into [ecx], but the caster index is
            // unchanged in the port.
            const int uid = u.id;
            const bool mounted = u.code_b != 0;
            const int r = mounted ? battle_item_3b614(unit_index, tx, ty)
                                  : battle_item_3b7ce(unit_index, tx, ty);
            if (r == 3) return 3;
            if (r == 0) {
                if (battle_trace_) fprintf(stderr, "COMBAT: item %s canceled unit=%d\n",
                                            mounted ? "dismount" : "mount", uid);
                return 0;                              // loc_4CDB7 (no cost)
            }
            battle_consume_tp(unit_index, 0x28);       // loc_4CBB4: sub_45B4E(28h)
            if (should_exit_) return 0;
            if (battle_trace_) fprintf(stderr, "COMBAT: item %s unit=%d done (sub_%s)\n",
                                        mounted ? "dismount" : "mount", uid,
                                        mounted ? "3B614" : "3B7CE");
            return -2;                                 // mov eax, 0FFFFFFFEh
        }
        case 6: { // sub_18D36: search. Scans F0382 with the type gate, then camera and marker
            //   (no cost).
            // Original: cl = FF, bx = (class >= 0x0C), si = lap count. dx starts at F040E and
            //   advances one tile at a time, 10 tiles per lap, 2 laps.
            //   ch = F0382; == 0 or == cl is skipped. (F0388+1) == 0 passes, == 3 only when
            //   bx > 0, else skipped.
            //   A hit sets F040E = dx then
            //   1124A/4A321/49E4E/44D6E/454B3 + marker + 49EEE/5E9E8/44D6E/499EF.
            //   A miss shows "Search Failed" + 499EF(0x1F4). The port replaces the
            //   presentation with the camera plus logging.
            const int cls_ge0c = (u.combat_class >= 0x0C) ? 1 : 0; // setnb al
            int si = 0, cur = battle_search_cursor_;
            int found_idx = -1;
            for (int wrap = 0; wrap < 2 && found_idx < 0; ++wrap) {
                for (int k = 0; k < 10; ++k) {
                    cur = (cur + 1) % 10;
                    uint8_t ch = 0, type = 0;
                    if ((size_t)cur < battle_tile_events_.size()) {
                        ch = battle_tile_events_[(size_t)cur].state;
                        type = battle_tile_events_[(size_t)cur].type;
                    } else {
                        ch = (cur >= 0 && cur < 10) ? battle_search_slots_[cur] : 0;
                    }
                    if (ch == 0) continue; // test ch,ch; jz
                    if (ch == 0xFF) continue; // cmp cl(FF),ch; jz (already used)
                    if (type == 0) { found_idx = cur; break; }
                    if (type == 3 && cls_ge0c > 0) { found_idx = cur; break; }
                    // Types 1/2 and so on cannot be searched (the original accepts only 0/3;
                    // 1-7 [0] skips type 1 and [1] hits type 0).
                    continue;
                }
                if (found_idx < 0) si++;
            }
            battle_search_cursor_ = cur; // update word_F040E (kept on failure; the original can also store -1)
            if (found_idx < 0) {
                // Si == 2 shows Search Failed (original 48083 + 499EF 0x1F4); F040E = -1 maps
                // to the cursor only.
                if (si >= 2) battle_search_cursor_ = -1;
                battle_text_band("Search Failed");        // sub_48083("Search Failed")
                wait_info_dismiss(0x1F4);                 // sub_499EF(1F4h)
                if (battle_trace_) fprintf(stderr, "COMBAT: warning: search failed unit=%d cursor=%d (sub_18D36)\n",
                                           u.id, battle_search_cursor_);
                return 0; // no cost (45B4E is not called)
            }
            // Success: move the camera to the event tile (1124A) and draw the marker. No cost.
            {
                const auto& e = battle_tile_events_[(size_t)found_idx];
                camera_center_on((int)e.x, (int)e.y); // sub_1124A(F037D/F037E>>24)
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: search hit unit=%d event[%d] (%u,%u) item=%u type=%u (sub_18D36)\n",
                            u.id, found_idx, (unsigned)e.x, (unsigned)e.y,
                            (unsigned)e.state, (unsigned)e.type);
                // sub_18D36 loc_18DCF: 1124A -> 4A321 -> 49E4E(unit, 5) -> 44D6E(1) -> 454B3 ->
                //   (dim row 0xA rectangle) -> 49EEE (tile marker) -> 5E9E8 -> 44D6E(0) ->
                //   499EF(1F4h). No text.
                //   Dim row 0xA is outside the table (sub_6102C(4) = 4 rows x 256 bytes), so the
                //   original reads uninitialised heap there; the port does not reproduce it and
                //   only draws the tile marker.
                battle_search_marker(unit_index, (int)e.x, (int)e.y);
            }
            return 0;
        }
        case 1: { // sub_3B5B4 (jump table index 1): toggles [14h]&1 - sprite type +/-1 plus
                   //   image slot reallocation. Costs 40, returns -2.
            //   Both branches release the old [60h] (sub_119B6), inc/dec [61h], then take the
            //   slot of the new type (sub_1198D) into [60h] (ASM 57928-57963). [60h] itself is
            //   part of the saved 0x88 record, so it must follow the new type.
            // ASM 57928-57934 / 57946-57952: sub_119B6([+60h]) before the [+61h] step and the
            // sub_1198D allocation for the new type.
            battle_image_slot_release(u.slot_hint);
            if (u.combat_flags_14 & 1) {
                u.sprite_type = (int)(uint16_t)(u.sprite_type - 1);   // dec word [+61h]
                u.combat_flags_14 = (uint8_t)(u.combat_flags_14 & 0xFE);
            } else {
                u.sprite_type = (int)(uint16_t)(u.sprite_type + 1);   // inc word [+61h]
                u.combat_flags_14 = (uint8_t)(u.combat_flags_14 | 1);
            }
            u.slot_hint = battle_image_slot((int16_t)(uint16_t)u.sprite_type); // mov [edx+60h],al
            reset_unit_pose(u);                                       // equivalent of the 45559 redraw
            present_cutscene_frame();
            if (battle_trace_)
                fprintf(stderr, "COMBAT: item toggle unit=%d type=%d flags14=%02X (sub_3B5B4)\n",
                        u.id, u.sprite_type, (unsigned)u.combat_flags_14);
            battle_consume_tp(unit_index, 0x28);                       // sub_45B4E(0x28)
            return -2;
        }
        case 9: { // sub_3BFAC: teleport - click-move to an E8F46-marked tile inside the diamond
                   //   of radius 5 (class guard kind 1) or 7. Costs 40, returns -2.
            if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) return 3;
            // sub_169D7 + the empty-cell marking (sub_13D02) of the diamond. Clicking outside
            // the diamond leaves the cell at -1/-2, so sub_13CBD rejects it and the cursor
            // keeps waiting (sub_3BFAC loc_3C03C).
            battle_teleport_prepare(unit_index);
            if (battle_e8_grid_.size() != (size_t)map_w_ * (size_t)map_h_) return 3;
            if (battle_ai_wc5_diff_read(battle_e8_grid_, tx, ty) < 0) return 3; // sub_13CBD
            if (!battle_ai_165c2_ok(tx, ty, unit_index, battle_e8_grid_, (int)u.facing & 3)) return 3; // sub_165C2
            if (!battle_warp_unit(unit_index, tx, ty)) return 3;         // sub_3BF00
            if (should_exit_) return 0;
            battle_consume_tp(unit_index, 0x28);                         // 4CB8B: sub_45B4E(0x28)
            return -2;
        }
        case 3: { // sub_3BB05 (4CB5E jump table index 3): Poison - [1Eh] |= 80h and [27h] = C8h
                   //   on the front hostile. A success (1) spends 40 TP.
            int x = (int)(int8_t)u.x, y = (int)(int8_t)u.y;
            switch ((uint8_t)u.facing) { case 0: ++y; break; case 1: --x; break; case 2: --y; break; case 3: ++x; break; default: break; }
            const int t = battle_ai_hostile_unit_at(x, y, unit_index);
            if (t < 0 || (int16_t)units_[(size_t)t].sprite_type >= 0x12C) return 0;
            battle_unit_label(unit_index, "Poison");   // sub_3BB05: sub_48612(caster, "Poison")
            if (should_exit_ || (size_t)t >= units_.size()) return 0;
            units_[(size_t)t].combat_flags_1e = (uint8_t)(units_[(size_t)t].combat_flags_1e | 0x80);
            units_[(size_t)t].ail_27 = 0xC8;
            game_timer_set(0x40);                      // sub_1033B(40h)
            wait_game_tick();                          // sub_499E4
            battle_consume_tp(unit_index, 0x28);
            return 0;
        }
        case 2: { // sub_3B9E1: whirlpool (tiles with terrain attribute 2/3). A success (1) spends
                   //   40 TP.
            if (battle_ai_3b9e1(unit_index) == 1) battle_consume_tp(unit_index, 0x28);
            return 0;
        }
        case 4: { // sub_3BBA7: [1Eh] |= 10h and [23h] = C8h on the front unit with [0Eh] == 4 and
                   //   [0Dh] != 2 (no TP cost).
            int x = (int)(int8_t)u.x, y = (int)(int8_t)u.y;
            switch ((uint8_t)u.facing) { case 0: ++y; break; case 1: --x; break; case 2: --y; break; case 3: ++x; break; default: break; }
            if (x < 2 || x >= (int)map_w_ - 2 || y < 4 || y >= (int)map_h_ - 4) return 0;
            const int t = battle_unit_index_at(x, y);
            if (t < 0 || (size_t)t >= units_.size()) return 0;
            auto& o = units_[(size_t)t];
            if (battle_effective_army(o) != 4 || o.unit_kind_0d == 2) return 0;
            o.combat_flags_1e = (uint8_t)(o.combat_flags_1e | 0x10);
            o.ail_23 = 0xC8;
            return 0;
        }
        case 10: { // sub_3BC67 + 4CC53: clone, then [84h] |= 2, cost 40.
            battle_clone_3bc67(unit_index);
            if (should_exit_ || unit_index >= (int)units_.size()) return 0;
            units_[(size_t)unit_index].flags_84 = (uint8_t)(units_[(size_t)unit_index].flags_84 | 2); // 4CC53
            battle_consume_tp(unit_index, 0x28);
            return 0;
        }
        case 13: { // sub_3C30A: curse. A success (1) spends 40 TP.
            if (battle_ai_3c30a(unit_index) == 1) battle_consume_tp(unit_index, 0x28);
            return 0;
        }
        case 7: { // sub_3BC17: Berserk - puts the unit into auto-battle (berserk) state. 4CB5E
                   //   returns -1 (end of the player turn).
            battle_berserk_3bc17(unit_index);
            return -1;
        }
        case 11: { // sub_3C09F: Morale Down (both sides -2, floor 50). Costs 60 (edx=3Ch ->
                   //   loc_4CBF9).
            battle_item_3c09f(unit_index);             // shared routine (same as VM 09 sub 2)
            if (should_exit_ || unit_index >= (int)units_.size()) return 0;
            battle_consume_tp(unit_index, 0x3C);
            return 0;
        }
        case 14: { // sub_3C3A5: Ice Dragon (13x12 camera-area hostile sweep + 28728 + 2A500 +
                   //   freeze + 2A5BE + 1ED90).
            battle_item_3c3a5(unit_index);             // shared routine (same as VM 09 sub 4)
            if (should_exit_ || unit_index >= (int)units_.size()) return 0;
            units_[(size_t)unit_index].flags_84 = (uint8_t)(units_[(size_t)unit_index].flags_84 | 4);  // 4CC96: [84h] |= 4 (after the call)
            battle_consume_tp(unit_index, battle_tp());   // loc_4CC3D: sub_1A0E9 -> sub_45B4E (all TP)
            return 0;
        }
        case 15: { // sub_3C4C1: Defense (only for [5Ah] col0 == 6; 18 fails with col0 = 0).
            if (!battle_defense_3c4c1(unit_index)) {   // loc_4CCA8: ax != 1 -> loc_4CDB7 without cost
                if (battle_trace_) fprintf(stderr, "COMBAT: defense rejected unit=%d (no guard item/already guarded)\n", u.id);
                return 0;
            }
            battle_consume_tp(unit_index, 0x28);   // loc_4CBF4: 45B4E(28h)
            return 0;
        }
        case 8: { // sub_3BDC7: heal / sun light / MP+20 (chance based). 4CC36 -> loc_4CC3D:
                   //   spends all TP (sub_1A0E9 -> sub_45B4E), returns 0.
            battle_item_3bdc7(unit_index);
            if (should_exit_ || unit_index >= (int)units_.size()) return 0;
            battle_consume_tp(unit_index, battle_tp());
            return 0;
        }
        case 12: { // sub_3C12D: Wish to Win!!! (the caster leaves the field). 4CC73: sub_1A0BF(0)
                   //   sets TP to 0 and returns -4 (finish).
            battle_item_3c12d(unit_index);
            battle_tp_set(0);                          // xor eax,eax; call sub_1A0BF
            return -4;
        }
        case 16: { // loc_4CCB4: transform / revert. With [77h] != 0 it runs sub_3C70C (revert) and
                   //   spends 40 TP (loc_4CB8B); otherwise it summons per id with sub_3C548.
            if (u.stored_77 || u.linked_class >= 0) {
                battle_item_3c70c(unit_index);
                if (should_exit_ || unit_index >= (int)units_.size()) return 0;
                battle_consume_tp(unit_index, 0x28);
                return -2;
            }
            // [0Fh] = unit id: 2 -> form 0x10 (word_FD8BC), 0x16 -> form 0x14 (word_FD8BE),
            //   0x1D -> form 0x0F (word_FD8C0). Only a success (ax == 1) sets the matching
            //   one-shot flag, and either way no TP is spent and the case returns -2 (loc_4CB97).
            if (u.id == 2) { if (battle_item_3c548(unit_index, 0x10) == 1) battle_fd8bc_ = 1; }
            else if (u.id == 0x16) { if (battle_item_3c548(unit_index, 0x14) == 1) battle_fd8be_ = 1; }
            else if (u.id == 0x1D) { if (battle_item_3c548(unit_index, 0x0F) == 1) battle_fd8c0_ = 1; }
            return -2;
        }
        case 17: { // Morale Up: adds 2 to word F0BA0 while it is < 0x96 (2 more when [5Dh] == 4Eh),
                   //   with no upper re-clamp. Always the low word of F0BA0 regardless of legion.
            if (morale_lo_ < 0x96) {                                  // cmp dx,96h; jge
                morale_lo_ = (int16_t)(morale_lo_ + 2);
                if (u.combat_type_5d == 0x4E) morale_lo_ = (int16_t)(morale_lo_ + 2);
            }
            // 4CD67: sub_1033B(10h); [64h]=8; sub_45559; sub_499E4; sub_48612(unit, "Morale Up!");
            //   sub_12124; sub_45559; sub_44DF3; 45B4E (all TP); sub_53E0F.
            game_timer_set(0x10);
            u.anim_frame = 8;
            present_cutscene_frame();
            wait_game_tick();
            battle_unit_label(unit_index, "Morale Up!");
            if (should_exit_) return 0;
            reset_unit_pose(u);
            present_cutscene_frame();
            battle_consume_tp(unit_index, battle_tp());
            run_morale_trigger();                                     // sub_53E0F (last call at 4CD39)
            if (should_exit_) return 0;
            if (battle_trace_) fprintf(stderr, "COMBAT: morale up unit=%d lo=%d hi=%d\n",
                                        u.id, (int)morale_lo_, (int)morale_hi_);
            return 0;
        }
        default: {
            // sub_4CB5E has exactly 18 cases (dx 0..17); anything else has no dispatch entry.
            if (battle_trace_) fprintf(stderr, "COMBAT: item dx=%d outside the 0..17 dispatch table\n", dx);
            return 0;
        }
    }
}

void CombatII::render_player_move_range() {
    if (battle_deploy_active_) { render_attack_range(); return; }   // deploy phase: paint the zone grid (E8F46) directly (sub_1547F)
    if (battle_state_ != 1) return;
    if (battle_free_wait_) return; // free wait (5580F) draws no shading (only 49FE1+4A106)
    // sub_44D67(1) shares one grid: reach in the attack target phase, movement range in the
    // move phase, and reach again in the ring phase - the ring phase shows 1CC09 reach, the
    // opposite of what the name suggests. The original 4D674 does
    // 1CC09 -> 44D67(1) -> 4B767 and the 4D7EA loop re-lays 1CC09; 1547F paints E8 as-is.
    if (battle_atk_phase_ != 0) { render_attack_range(); return; }
    if (battle_move_phase_ != 0) {
        if (battle_player_unit_ < 0 || (size_t)battle_player_unit_ >= units_.size()) return;
        // Move phase: shade the diffusion-reachable tiles (1547F).
    } else {
        // Ring phase (move_phase == 0): shade reach (1CC09); the move diffusion is not drawn.
        if (battle_player_unit_ >= 0 && (size_t)battle_player_unit_ < units_.size())
            render_attack_range();
        return;
    }
    if (!battle_player_diffusion_valid_) return;
    if (map_w_ == 0 || map_h_ == 0) return;
    if (battle_player_diffusion_.size() != (size_t)map_w_ * (size_t)map_h_) return;
    uint8_t* bb = video_.get_backbuffer();
    if (!bb) return;
    const uint8_t* lut = battle_move_shade_lut(); // sub_6104A(1)
    // sub_1547F: 13 rows x 13 columns starting at cam_tile (same as sub_10AEB).
    for (int r = 0; r < 13; ++r) {
        for (int c = 0; c < 13; ++c) {
            const int tx = cam_tile_x_ + c, ty = cam_tile_y_ + r;
            if (tx < 0 || ty < 0 || tx >= (int)map_w_ || ty >= (int)map_h_) continue;
            // `cmp word ptr [ebx],0; jl skip` - a remaining budget of 0 still counts as reached.
            if (battle_player_diffusion_[(size_t)ty * map_w_ + (size_t)tx] < 0) continue;
            const int sx = c * TOWN_TILE_W + cam_fine_x_ + TILE_ANCHOR_X;
            const int sy = r * TOWN_TILE_H + cam_fine_y_ + TILE_ANCHOR_Y;
            // sub_10130: 24 bytes x 16 rows (ecx=18h, dx=10h); pixels off screen are skipped.
            for (int y = 0; y < TOWN_TILE_H; ++y) {
                const int py = sy + y;
                if (py < 0 || py >= SCREEN_H) continue;
                uint8_t* line = bb + (size_t)py * SCREEN_W;
                for (int x = 0; x < TOWN_TILE_W; ++x) {
                    const int px = sx + x;
                    if (px < 0 || px >= SCREEN_W) continue;
                    line[px] = lut[line[px]];
                }
            }
        }
    }
}

// sub_19D53 (sub_19D53..loc_19F56). Ported here: the head (loc_19D7C..loc_19DEE) and the
// F042E gate/return code.
//   Returns 1 (paused, waiting or idle), 2 (player turn start - P2), 3 (AI acts - P2/P6).
int CombatII::battle_update() {
    // sub_19D53: `cmp byte_F042E,2; jnz; mov byte_F042E,3` - turn a pause request into paused.
    if (battle_state_ == 2) battle_state_ = 3;
    // loc_19D69: with F042E != 0, `mov eax,1; jmp loc_196C9` (no tick is counted).
    if (battle_state_ != 0) return 1;

    battle_overlay_mode_ = 0;                          // `xor eax,eax; call sub_44DEC`

    // `cmp word_F0422,0; jnz loc_19E02` - when a group walk was interrupted, skip the tick
    // increment and triggers and resume the walk.
    if (battle_scan_active_ == 0) {
        // sub_53523's tick 1 runs inside execute_cutscene (the port plays the opening script
        // there), and the original's sub_19D53 call that ran it falls straight through to
        // sub_51211 / sub_19AEF. That leaves only the rest of tick 1 to run here.
        const bool tail_only = battle_tick_tail_pending_;
        battle_tick_tail_pending_ = false;
        if (!tail_only) {
            battle_time_ += 1;                         // inc dword_F0418
            if (battle_trace_) fprintf(stderr, "COMBAT: tick %u seq=%d\n", battle_time_, (int)script_seq_);
            // sub_44EB0: the time dot in the bottom HUD - render_hud_frame draws it from
            // battle_time_ % byte_74138.

            // byte_BA84E == 4/5 -> sub_197CA every 30 ticks, otherwise every 0x384 (900) ticks.
            const uint32_t tod_period = (sce_map_kind_ == 4 || sce_map_kind_ == 5) ? 0x1Eu : 0x384u;
            if (battle_time_ % tod_period == 0) battle_time_of_day_step();

            // loc_19DD7: `mov ebx,dword_74134; test ebx,ebx; jl loc_19DEE` -> sequence trigger, then
            // `inc dword_74134`.
            if (script_loaded_ && script_seq_ >= 0) {
                VmResult r;
                const bool f = run_seq_trigger((uint32_t)script_seq_, r);   // sub_5358F
                if (battle_trace_)
                    fprintf(stderr, "COMBAT: seq trigger(%d) fired=%d events=%zu\n", (int)script_seq_, f ? 1 : 0, r.events.size());
                if (f && !r.events.empty()) {
                    fprintf(stderr, "COMBAT: battle update %u -> seq trigger(%d) %zu event(s)\n",
                            battle_time_, (int)script_seq_, r.events.size());
                    play_vm_result(r);
                    if (should_exit_) return 1;
                }
                // When the trigger ran VM 0x0E (sub_5283D) dword_74134 is already 0 and the
                // original still does `inc` afterwards.
                script_seq_ += 1;
            }
        }

        // sub_51211: consume the reinforcement queue (byte_110694); a unit whose spawn tile is
        // blocked is retried next tick. The cutscene tick runs it in execute_cutscene before
        // sub_53523, so the tail does not repeat it.
        if (!tail_only) {
            battle_spawn_queue_step();
            if (should_exit_) return 1;
        }

        // sub_53523(dword_F0418): time triggers. The t=1 trigger already ran in
        // execute_cutscene (tail_only).
        if (script_loaded_ && !tail_only) {
            VmResult r;
            const bool f = run_time_trigger(battle_time_, r);
            if (battle_trace_)
                fprintf(stderr, "COMBAT: time trigger(%u) fired=%d events=%zu\n", battle_time_, f ? 1 : 0, r.events.size());
            if (f && !r.events.empty()) {
                fprintf(stderr, "COMBAT: battle update %u -> time trigger %zu event(s)\n",
                        battle_time_, r.events.size());
                play_vm_result(r);
                if (should_exit_) return 1;
            }
        }

        battle_atb_step();               // sub_19AEF: gauge growth and the ready queue
    }

    return battle_turn_scheduler();
}

// sub_5580F calls sub_19D53 on every loop iteration with no waiting (ASM 94275-94351), so an
// idle window - the consecutive calls that fill the ATB gauges until a unit is ready - always
// finishes inside one drawn frame (sub_1031D, 15 game ticks). Running a single tick per
// battle_tick_due() gate stretched that fill to 1-3 seconds, which is what delayed the battle
// start after the opening cutscene: sub_19D53 played the t=1 script and then kept ticking.
// The gate decides only when a window starts; the window then runs to completion here.
int CombatII::battle_update_window() {
    auto gauge_sum = [this]() {
        uint32_t sum = 0;
        for (const CombatUnitPlacement& u : units_) sum = sum * 131u + u.battle_gauge;
        return sum;
    };
    // loc_19F56: a queued player unit starts only when `(dword_F0418 + 1) % byte_74138 == 0`
    // and dword_F0426 (the queue size) is non-zero; until then sub_19D53 returns 1 and the
    // original's following iterations keep ticking, so this window has to continue as well.
    auto player_turn_pending = [this]() {
        if (battle_ready_queue_.empty() || hud_time_divisor_ == 0) return false;
        const int qi = battle_ready_queue_.back();          // sub_1979F(F0426 - 1)
        return qi >= 0 && (size_t)qi < units_.size() && units_[(size_t)qi].active &&
               units_[(size_t)qi].battle_gauge == 0xFF;
    };
    uint32_t gauges_before = gauge_sum();
    int ret = battle_update();
    // byte_74138 is user-settable (game.cfg / system menu, up to 255), so allow the gate to
    // reach its next multiple of byte_74138 in one window; the cap only bounds stuck states.
    const int max_passes = std::min(0x100, std::max(0x40, hud_time_divisor_ + 1));
    for (int pass = 0; ret == 1 && battle_state_ == 0 && !should_exit_ && pass < max_passes; ++pass) {
        if (!player_turn_pending()) {
            // No gauge moved and nobody waits for loc_19F56: nothing can advance (all units
            // are 0xA2, asleep with the gauge reset every tick, the interrupted-walk tick
            // `cmp word_F0422,0`, or an empty list). The original would keep spinning; the
            // port returns to the loop so input, pause and exit are still serviced.
            const uint32_t now = gauge_sum();
            if (now == gauges_before) break;
            gauges_before = now;
        }
        ret = battle_update();
    }
    return ret;
}

bool CombatII::load_etc_icons() {
    etc_icons_tried_ = true;
    etc_icons_loaded_ = false;
    std::string cand = game_path("ETC.ICO");
    if (!file_exists(cand.c_str())) cand = file_find_case_insensitive(GAME_DATA_DIR, "ETC.ICO");
    if (cand.empty() || !file_exists(cand.c_str())) {
        fprintf(stderr, "COMBAT: warning: ETC.ICO not found (A.I/status icons skipped)\n");
        return false;
    }
    if (!etc_icons_.load(cand) || etc_icons_.count() <= 10) {
        fprintf(stderr, "COMBAT: warning: ETC.ICO load failed or too few sprites (%d)\n", etc_icons_.count());
        return false;
    }
    etc_icons_loaded_ = true;
    return true;
}

// sub_12161: draw ETC.ICO #0..#7 at each occupied tile whose ATB gauge is ready.
void CombatII::render_ai_ready_markers() {
    if (std::none_of(units_.begin(), units_.end(), [](const CombatUnitPlacement& u) {
            return u.active && u.battle_gauge == 0xFF;
        })) return;
    if (!etc_icons_tried_) load_etc_icons();
    if (!etc_icons_loaded_) return;

    const int first_visible_x = (cam_fine_x_ < 6) ? 1 : 0;
    const int first_visible_y = (cam_fine_y_ + 6 < -4) ? 1 : 0;
    for (const CombatUnitPlacement& u : units_) {
        // sub_12161 scans CC998; sub_11EE4 removed hidden units from that grid.
        if (!u.active || u.fx_sprite_hidden || u.fx_base_cell_cleared || u.battle_gauge != 0xFF) continue;

        const int tile_x = u.x - cam_tile_x_;
        const int tile_y = u.y - cam_tile_y_;
        // The original scans a 12x12 tile window, skipping an edge tile when its
        // icon would start outside the visible viewport.
        if (tile_x < first_visible_x || tile_x >= first_visible_x + 12 ||
            tile_y < first_visible_y || tile_y >= first_visible_y + 12) continue;

        // sub_12161 passes (fineX + tileX*24, fineY + tileY*16 + 6)
        // directly to sub_5EB00, placing the icon at the unit tile's lower-left.
        const int sx = tile_x * TOWN_TILE_W + cam_fine_x_;
        const int sy = tile_y * TOWN_TILE_H + cam_fine_y_ + 6;
        // Use the modeled effective army; unknown group-0/VM Faction paths use the helper's raw+1
        // fallback.
        const int effective_army = battle_effective_army(u);
        const bool first_variant = u.auto_battle == 0 && effective_army == 1;
        const int frame = (first_variant ? 0 : 4) + ai_marker_phase_;
        const SpriteEntry* sp = etc_icons_.get(frame);
        if (sp && sp->pixel_data) blit_sprite_rle(sx, sy, sp->pixel_data);
    }
}

void CombatII::render_battle_state_overlay() {
    if (battle_overlay_mode_ != 1) return;
    // sub_454D5 tail (loc_45472) + sub_45BBF head:
    //   F042E==1 -> sub_45BBF: ETC #8 (dword_D6630) at (0x28,0xAA) + gauge/time.
    //   F042E==2 -> ETC #9 (dword_D663C) at the same spot, F042E==3 -> ETC #10 (dword_D6648).
    int idx = -1;
    if (battle_state_ == 1) idx = 8;   // Player Phase (sub_45BBF head)
    else if (battle_state_ == 2) idx = 9;
    else if (battle_state_ == 3) idx = 10;
    else return;
    if (!etc_icons_tried_) load_etc_icons();
    if (etc_icons_loaded_) {
        const SpriteEntry* sp = etc_icons_.get(idx);
        if (sp && sp->pixel_data) blit_sprite_rle(0x28, 0xAA, sp->pixel_data);
    }
    // sub_45BBF tail: gauge/clock only when F042E == 1; states 2/3 show the banner only.
    //   F042F == 1 -> sub_45844 clock (tod_phase_), otherwise sub_45686 TP gauge (battle_tp()).
    if (battle_state_ != 1) return;
    if (battle_flag_420f_ == 1) render_battle_clock(); // sub_197C2 -> 45844
    else render_tp_gauge();                            // sub_1A0E9 -> 45686
}

bool CombatII::load_time_gra() {
    time_gra_tried_ = true;
    time_gra_loaded_ = false;
    std::string cand = game_path("TIME_GRA.SYB");
    if (!file_exists(cand.c_str())) cand = file_find_case_insensitive(GAME_DATA_DIR, "TIME_GRA.SYB");
    if (cand.empty() || !file_exists(cand.c_str())) {
        cand = game_path("TIME_GRA.SYF");
        if (!file_exists(cand.c_str())) cand = file_find_case_insensitive(GAME_DATA_DIR, "TIME_GRA.SYF");
    }
    if (cand.empty() || !file_exists(cand.c_str())) {
        fprintf(stderr, "COMBAT: warning: TIME_GRA.SYB/SYF not found (clock dial/hands skipped)\n");
        return false;
    }
    if (!time_gra_.load(cand) || time_gra_.count() < 13) {
        fprintf(stderr, "COMBAT: warning: TIME_GRA load failed or too few sprites (%d, %s)\n",
                time_gra_.count(), cand.c_str());
        return false;
    }
    time_gra_loaded_ = true;
    fprintf(stderr, "COMBAT: TIME_GRA loaded %d sprites (%s, flat 5EE51: #0 gauge tail, #4 dial, #5..12 hands)\n",
            time_gra_.count(), cand.c_str());
    return true;
}

// sub_45686 (dasm 71899-72052): TP gauge disc.
//   Skipped when word_7500E == 0. Centre = (75008>>16, 7500C-6) =
//   (battle_gauge_x_, battle_gauge_y_-6).
//   Over the r=22 shaded background ellipse (6104A(0)+5ECC7(1)+6075A) it paints the TP band
//   (base: >300 -> 0x20, >200 -> 0x50, >100 -> 0x30, else 0x10) and then the core circle
//   (r=n, colour base+shade) driven by the charge amount (n = ceil((TP%100)/5), 20 when 0)
//   plus the outer rings (3-shade of them, r = 26-(shade+1)*8-8k, colours
//   base+shade+1..base+3) with solid fills, and finally blits TIME_GRA #0 flat through 5EE51
//   (72039-72050: X+xo0, Y+yo0).
//   shade: 1..2 -> 3, <=10 -> 2, <=18 -> 1, else 0. TIME_GRA.SYB is flat, not RLE.
void CombatII::render_tp_gauge() {
    if (!battle_gauge_visible_) return; // cmp word_7500E,0; jz
    const int cx = battle_gauge_x_;
    const int cy = battle_gauge_y_ - 6; // sub eax,6
    // Background: shade mode r=22 (dialog_shade_lut row 0, used inside ellipse_shade_fill).
    ellipse_shade_fill(cx, cy, 0x16, 0x16);
    // TP band (71928-71943: a jle chain, so boundary values fall into the lower band).
    const int tp = (int)(int16_t)battle_tp(); // sub_1A0E9 (dword_F0426+2)
    const int16_t si = (int16_t)tp;
    int base;
    if (si > 0x12C) base = 0x20;
    else if (si > 0xC8) base = 0x50;
    else if (si > 0x64) base = 0x30;
    else base = 0x10;
    // Charge amount (71946-71969: rem = TP%100, n = ceil(rem/5), 20 when 0).
    int rem = si % 100; // idiv truncates toward zero; TP is non-negative here
    if (rem < 0) rem = -rem;
    int q = rem / 5, r = rem % 5;
    int n = q + (r != 0 ? 1 : 0);
    if (n == 0) n = 0x14;
    int shade;
    if (n >= 1 && n <= 2) shade = 3;
    else if (n <= 0x0A) shade = 2;
    else if (n <= 0x12) shade = 1;
    else shade = 0;
    // Core circle (71993-72005: rx=ry=n, colour base+shade).
    ellipse_solid_fill(cx, cy, n, n, (uint8_t)(base + shade));
    // Outer rings (72006-72038: start = shade+1..3, r = 0x1A-start*8-8k).
    int start = shade + 1;
    int si_c = base + start;
    int di_r = 0x1A - start * 8;
    const int end = base + 4;
    while (si_c < end) {
        ellipse_solid_fill(cx, cy, di_r, di_r, (uint8_t)si_c);
        si_c++;
        di_r -= 8;
    }
    // Trailing flat (72039-72050: dword_FA6EC/FA6EA/FA6F0 = TIME_GRA #0 xo/yo/ptr).
    // X = 75008>>16+xo0, Y = 75008+2>>16+yo0 - relative to the gauge, not the ellipse centre
    // (Y-6). SPRParser puts the header xo/yo in x_offset/y_offset and the w/h+flat payload at
    // the head of pixel_data (the 5EE51 convention).
    if (!time_gra_tried_) load_time_gra();
    if (time_gra_loaded_) {
        if (const SpriteEntry* tail = time_gra_.get(0))
            blit_flat_transparent(battle_gauge_x_ + (int)tail->x_offset,
                                  battle_gauge_y_ + (int)tail->y_offset, tail->pixel_data);
        else if (battle_trace_)
            fprintf(stderr, "COMBAT: warning: sub_45686 tail entry 0 missing (count=%d)\n", time_gra_.count());
    }
    if (battle_trace_) {
        static int last_tp = -1;
        if (tp != last_tp) {
            last_tp = tp;
            fprintf(stderr, "COMBAT: sub_45686 TP=%d base=0x%02X n=%d shade=%d at (%d,%d)\n",
                    tp, base, n, shade, cx, cy);
        }
    }
}

// sub_45844 (dasm 72053-72233): clock dial, hands and date/time text.
//   Skipped when word_7500E == 0. Input si = tod_phase_ (0..15, byte_FDF84).
//   Divides F0418 (battle_time_) by BA84E (map kind) to build the hour:minute (ecx:edi) and
//   draws the dial (entry 4), hand (entry 5+phase/2), date ("%04d %02d") and time
//   ("%02d:%02d") at offsets from (75008>>16, 75008+2>>16).
//   Dial offsets (FA71A/FA71C/FA720 = TIME_GRA #4 xo/yo/ptr) and hand offsets
//   (FA6EA/FA6EC/FA6F0[eax*4], eax = (phase/2+5)*3 -> #5+phase/2) are blitted flat through
//   5EE51 at X+xo, Y+yo. TIME_GRA is flat, not RLE.
//   Text position and colour follow the original:
//   date at (X-0x15, Y-1) colour 1, time at (X-0x0F, Y+0x0A) colour 0x18 (60944 -> 608E6).
void CombatII::render_battle_clock() {
    if (!battle_gauge_visible_) return; // cmp word_7500E,0; jz
    const int phase = (int)tod_phase_ & 0x0F; // sub_197C2 (byte_FDF84)
    const uint32_t F = battle_time_;          // sub_19D47 (dword_F0418)
    const int kind = (int)sce_map_kind_;      // byte_BA84E
    int edi, ecx;
    if (kind == 4 || kind == 5) {
        edi = (int)(F % 0x0A); // div 0x0A
        int q = edi / 10; (void)q;
        ecx = edi / 10; // (F%10)/10 == 0, as in the original
    } else {
        edi = (int)(F % 0x384); // div 0x384 (900)
        ecx = edi / 0x258;      // /0x258 (600) -> 0..1
    }
    // Si < 8 / >= 8 branch (72089-72112): (phase/2)*3 +/- 0x0C.
    int half = phase / 2; // same as the sar trick (phase >= 0)
    if (phase < 8) ecx += half * 3 + 0x0C;
    else ecx += half * 3 - 0x0C;
    if (kind == 4 || kind == 5) edi *= 6; // imul 6
    else {
        int r1 = edi % 0x258;
        edi = (r1 % 0x258) / 0x0A; // ((F%900)%600)/10 -> 0..59
    }
    edi += (phase % 2) * 30; // (si%2)*15*2
    if (edi > 0x3C) { ecx++; edi -= 0x3C; } // 60 carry
    const int base_x = battle_gauge_x_; // dword_75008>>16
    const int base_y = battle_gauge_y_; // dword_75008+2>>16 (word_7500C)
    // Dial and hand (TIME_GRA flat 5EE51: #4 dial, #5..12 hands for 8 directions, X+xo/Y+yo).
    if (!time_gra_tried_) load_time_gra();
    if (time_gra_loaded_) {
        if (const SpriteEntry* dial = time_gra_.get(4)) {
            blit_flat_transparent(base_x + (int)dial->x_offset, base_y + (int)dial->y_offset,
                                  dial->pixel_data);
        } else if (battle_trace_) {
            fprintf(stderr, "COMBAT: warning: sub_45844 dial entry 4 missing (count=%d)\n", time_gra_.count());
        }
        int e = phase / 2 + 5; // 5..12
        if (const SpriteEntry* hand = time_gra_.get(e)) {
            blit_flat_transparent(base_x + (int)hand->x_offset, base_y + (int)hand->y_offset,
                                  hand->pixel_data);
        } else if (battle_trace_) {
            fprintf(stderr, "COMBAT: warning: sub_45844 hand entry %d missing (count=%d)\n", e, time_gra_.count());
        }
    }
    // Date: FDF82 (tod_day_) -> YYYY = FDF82/0xDC+0x4B7, DD = FDF82%0xDC+1.
    int yyyy = (int)tod_day_ / 0xDC + 0x4B7;
    int dd = (int)tod_day_ % 0xDC + 1;
    char date[32], hm[32];
    // sub_45844's format string is "%04d %02d": the data definition (COMBATII.ASM 156973)
    // and the EXE bytes both hold 0x20 (the code listing's comment shows a raw tab byte from
    // the comment text, not the format data).
    snprintf(date, sizeof(date), "%04d %02d", yyyy, dd);
    snprintf(hm, sizeof(hm), "%02d:%02d", ecx, edi);
    if (!small_font_tried_) load_small_font();
    if (small_font_loaded_) {
        draw_small_text(base_x - 0x15, base_y - 1, date, 1, 1);      // 60944 (1,1)
        draw_small_text(base_x - 0x0F, base_y + 0x0A, hm, 0x18, 1);  // 60944 (1,0x18)
    } else {
        uint8_t* dest = video_.get_backbuffer();
        if (dest && font_.is_loaded()) {
            font_.set_text_mode(4, 0x1100, 0xFF);   // sub_55B59 default (sub_45844 uses no text mode)
            font_.draw_string(dest, SCREEN_W, SCREEN_H, base_x - 0x15, base_y - 1, date);
            font_.draw_string(dest, SCREEN_W, SCREEN_H, base_x - 0x0F, base_y + 0x0A, hm);
            font_.set_text_mode(4, 0x1100, 0xFF);
        }
    }
    if (battle_trace_) {
        static int last_phase = -1;
        static uint32_t last_F = 0xFFFFFFFFu;
        if (phase != last_phase || F != last_F) {
            last_phase = phase; last_F = F;
            fprintf(stderr, "COMBAT: sub_45844 phase=%d time=%u kind=%d %s %s at (%d,%d)\n",
                    phase, F, kind, date, hm, base_x, base_y);
        }
    }
}
