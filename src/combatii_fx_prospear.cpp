// Spell effect drivers: Meteor 3rd stage (sub_570A1), spear fall (sub_2DA5E), summon (sub_21944)
//
// These three NSP/SSP effects follow the conventions of combatii_fx_support.cpp and
// combatii_fx_fire.cpp:
//   sub_1FEA4           -> battle_nsp_load("<file>.nsp"); appending uses the local lambda here
//   sub_1FFFE / sub_5EE51 -> battle_fx_blit(frame, x + frame.xo, y + frame.yo)
//   sub_56217 / sub_5F3FD -> blit_sprite_480(x + frame.xo, y + frame.yo, chunk stream)
//   sub_5F305 / sub_5F29D -> battle_fx_blit_tinted / battle_fx_blit_tinted_unclipped
//   sub_454B3           -> battle_fx_454b3() (world + fall-through sub_454D5)
//   sub_454B3 + sub_5E9E8 -> battle_fx_present_454b3()
//   sub_454D5 + sub_5E9E8 -> battle_fx_present_454d5()
//   sub_499E4           -> wait_game_tick()
//   sub_1033B           -> game_timer_set()
//   sub_499BD / rand_    -> combat_rand()
//   sub_4F4CD           -> sfx()
//   sub_4F460           -> battle_ssp_play()
//   sub_1FFCD           -> battle_nsp_release()
//   sub_1124A / sub_135EB -> camera_center_on(tx, ty) / unit_screen_center(units_[i], x, y)
//
// ---- Approximations ----
//  - pro.nsp frames 0x00..0x59 are compressed 5F3FD chunk streams; the loader keeps their
//    bytes verbatim regardless of the size field (measured: all 90 frames have size < 4+w*h),
//    so 56217 draws them with blit_sprite_480. explosio.nsp frames 0x5A..0x66 are raw
//    [w][h]+pixels and keep the 5EE51 path through battle_fx_blit.
//  - sub_5F093 (solid silhouette blit) is battle_fx_blit_silhouette; the trail colours are the
//    three bytes at loc_2CA21+1 (0x11/0x13/0x15), indexed by trail slot.
//  - sub_2D4EB (480-stride canvas offset) has no equivalent because the port renders straight
//    into the backbuffer; its two pose frames are kept.
//  - sub_44D6E / sub_44D67 / sub_44D75 (effect-unit highlight toggles) are handled by the port's
//    render pass.
//  - sub_21944: IDA splits var_20/var_24/var_2E into overlapping dwords, but the real
//    displacements resolve to the F0DAA table entry plus its per-frame xo/yo, which
//    battle_fx_blit / the tinted blit already add; no manual offset is needed. The row loop
//    order is 454B3 -> 5F29D main -> 5F4AF body (immediate) -> 5F29D secondary -> 5F29D
//    plumes x8 -> 5E9E8, so the body is drawn after the world pass that would erase it.
//    Constants: 9 rise frames, h rows, frames 9+(r%5) / 0x0E+(r%5) / 0x13+(r%5), 16px plume
//    spacing, game_timer_set(7)/(0x1E), sfx(0x32)/(0x33), D66A8 [0]=tile width / [3]=height.
#include "combatii.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

// ---- Effect particle table (original dword_112160: 100 slots x 26 bytes, sub_56129/56178/561E5)
// ----
// Field offsets match the original: +0 x, +2 y, +4 state, +6 age, +8 base frame,
// +0A cycle, +0C frame.
struct ProParticle {
    int16_t x = 0, y = 0;
    int16_t state = 0;
    int16_t age = 0;
    int16_t base = 0;
    int16_t cycle = 0;
    int16_t frame = 0;
    int16_t pad = 0;
};
constexpr int kProSlots = 100;      // 0x64
ProParticle g_pro[kProSlots];

// sub_56129: clear all 100 slots.
void pro_particles_init() {
    for (int i = 0; i < kProSlots; ++i) g_pro[i] = ProParticle{};
}

// sub_56178(slot, x, y, base frame, cycle, state): spawn one particle.
void pro_spawn(int idx, int x, int y, int base, int cycle, int state) {
    if (idx < 0 || idx >= kProSlots) return;
    ProParticle& p = g_pro[idx];
    p.x = (int16_t)x;
    p.y = (int16_t)y;
    p.state = (int16_t)state;
    p.age = 0;
    p.base = (int16_t)base;
    p.cycle = (int16_t)cycle;
    p.frame = 0;
    p.pad = 0;
}

// sub_561E5: switch a slot off.
void pro_kill(int idx) {
    if (idx < 0 || idx >= kProSlots) return;
    g_pro[idx].state = 0;
}

}  // namespace

// ---- sub_21944 (dasm 25067..25288): shared summon/appear effect ----
// eax = screen x, edx = screen y, ebx = unit image slot ([unit+0x60]).
// Reads [0] = tile width, [3] = height h, [4]/[5] = sprite offsets and [9] = the unit's
// span stream from the D66A8 entry:
//   (1) game_timer_set(7), then for 9 frames raise table frames 0..8 at
//       (x + (tile_w > 1 ? 0x0C : 0), y)
//   (2) sfx(0x32), then an h-row loop on the same 7-tick period (no second 1033B): per row
//       present (sub_454B3), blit the main frame
//       (last row = entry 7 = unk_F0DFE), draw the summon body with sub_5F4AF (ecx = r+1 rows),
//       and only when this is not the last row the secondary frame and the 8-fold plume.
//   (3) game_timer_set(0x1E), one wait, sfx(0x33), sub_284A3 (white palette flash: 49A3E
//       step 2 in, 100h back = one hold frame), then 44D6E(0). The caller releases the table.
// Coordinates: sub_10971/10988 already include the +4 tile anchor and the callers add 0Ch to
// both axes, so the port uses those raw values instead of unit_screen_center's sprite centre.
int CombatII::battle_fx_21944(int unit_index, int tx, int ty, int k) {
    (void)tx; (void)ty; (void)k;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    auto& u = units_[(size_t)unit_index];
    uint8_t raw[13] = {};
    if (!battle_d66a8_raw(u.sprite_type, (int)u.facing & 3, 0, raw)) return 0;
    const int tile_w = raw[0];                       // [edx]
    const int h = raw[3];                            // [edx+3]
    // sub_21944 never loads an NSP itself: the caller (299DA/3C548/4426D) has already loaded
    // the table (unk_F0DAA), so the port reuses the current magic_frames_.
    if (magic_frames_.empty()) return 0;
    // The raised frames use the D66A8 sprite stream directly (sub_5F4AF).
    const NC2Frame* body = nc2_frame_for_slot(u.sprite_type, (int)u.facing & 3, 0, u.slot_hint);
    // sub_21944+1B..+2B: sub_44D6E(1, [60h]); the matching sub_44D6E(0) is at the tail.
    struct DimGuard {
        bool& dim;
        explicit DimGuard(bool& d) : dim(d) { dim = true; }
        ~DimGuard() { dim = false; }
    } dim_guard(battle_dim_row0_);

    // 1134F puts the unit in the army list before 21944, but the occupancy registration
    // (11E04) runs after it. The unit is therefore not visible during the effect.
    const bool was_active = u.active;
    u.active = false;
    struct ActiveGuard {
        bool& a; bool v;
        ActiveGuard(bool& a_, bool v_) : a(a_), v(v_) {}
        ~ActiveGuard() { a = v; }
    } active_guard(u.active, was_active);

    // sub_21944 has no sub_1124A: 299DA/3C548/4426D centre the camera before the call.
    // sub_10971: (x - camX) * 18h + camFineX + 4; sub_10988: (y - camY) * 10h + camFineY + 4.
    const int raw_x = ((int)(int8_t)u.x - cam_tile_x_) * 24 + cam_fine_x_ + 4 + 0x0C;
    const int raw_y = ((int)(int8_t)u.y - cam_tile_y_) * 16 + cam_fine_y_ + 4 + 0x0C;
    const int dx0 = (tile_w > 1) ? 0x0C : 0;         // `cmp dl,1; jbe` -> var_18 = 0Ch
    const int X = raw_x + dx0;
    const int Y = raw_y;

    game_timer_set(7);                               // sub_1033B(7)
    for (int f = 0; f < 9 && !should_exit_; ++f) {   // `cmp cx,9; jl`
        if (f < (int)magic_frames_.size()) {
            const MagicFxFrame& fr = magic_frames_[(size_t)f];
            battle_fx_blit(f, X + fr.xo, Y + fr.yo);   // sub_1FFFE
        }
        battle_fx_present_454b3();                   // 454B3 + 5E9E8
        wait_game_tick();                            // 499E4
    }
    if (should_exit_) return 1;

    sfx(0x32);                                       // sub_4F4CD(32h)
    const int nframes = (int)magic_frames_.size();
    auto blit_t = [&](int f, int x, int y, int pct) { // sub_5F29D (tinted blit)
        if (f < 0 || f >= nframes) return;
        const MagicFxFrame& fr = magic_frames_[(size_t)f];
        // 611AA(1 colour, shade = 1Eh): only palette entry 1 gets a LUT.
        battle_fx_blit_tinted_unclipped(f, x + fr.xo, y + fr.yo, pct, {0x01});
    };
    // Tint: 611AA(1 colour, shade = 1Eh) -> effect-colour weight 30, destination 70.
    // The shared tinter only allocates a LUT for palette entry 1.
    // 1033B(7) above also sets the period for this loop: the original has no second 1033B
    // here (the next one is 1033B(1Eh) after the rows), so the rows run at period 7.
    for (int r = 0; r < h && !should_exit_; ++r) {   // loc_21BAC: var_14 < [edx+3]
        const int p = r % 5;                         // remainder of `idiv 5`
        const bool last = (r == h - 1);
        // loc_21A12: 454B3 draws map + 454D5 first, then the main tint, then the body (5F4AF
        // draws immediately), then the secondary frame and plumes. The body must land after
        // the world pass or the next 454B3 would erase it.
        battle_fx_454b3();                           // sub_454B3 (world + fall-through 454D5)
        // Main frame = 9 + (r%5); the last row uses unk_F0DFE = F0DAA + 0x54 = entry 7.
        blit_t(last ? 7 : 9 + p, X, Y, 0x1E);
        battle_fx_flush();                           // sub_12E01 (main tinted frame)
        // sub_5F4AF: body rising from the ground, drawing only the first r+1 scanlines.
        if (body)
            blit_nc2_frame_clipped(raw_x + (int)(int8_t)raw[4],
                                   (int)(int8_t)raw[5] + (raw_y - 0x0C) + h - (r + 1),
                                   *body, r + 1);
        if (!last) {
            blit_t(0x0E + p, X, Y, 0x1E);            // secondary frame
            // Plume start = Y + secondary frame's yo - 8, then each sprite adds its own yo
            // and -16 per step (loc_21B3B). blit_t adds the per-frame yo.
            const int sec = 0x0E + p;
            const int plume_y = (sec < nframes) ? (Y + magic_frames_[(size_t)sec].yo - 8)
                                                : (Y - 8);
            for (int c = 0; c < 8; ++c)
                blit_t(0x13 + p, X, plume_y - c * 0x10, 0x1E);
        }
        battle_fx_flush();                           // sub_12E01 (secondary + plumes)
        battle_fx_commit();                          // sub_5E9E8
        wait_game_tick();                            // 499E4
    }
    game_timer_set(0x1E);                            // sub_1033B(1Eh)
    wait_game_tick();                                // 499E4
    sfx(0x33);                                       // sub_4F4CD(33h)
    if (!should_exit_) battle_fx_white_flash(2, 0x100);// sub_284A3
    // The caller releases the table (sub_1FFCD): 4426D does `call sub_21944; call sub_1FFCD`.
    return 1;
}

// ---- sub_2DA5E (dasm 40898..41164): spear fall (f-fall.ssp + slight/spearfly/fistlv3.nsp) ----
// eax = unit, edx = sub_49ADF(caster, target tile) (the original uses 2*edx+1),
// ebx = variant (0 slight / 1 spearfly / otherwise fistlv3).
//   (1) sub_4F460("f-fall.ssp") starts the fall sound, sub_1FEA4 loads the table, sub_135EB
//       takes the unit centre.
//   (2) sub_2D4EB: 1033B(19h), then poses 7 and 8, each presented once.
//   (3) game_timer_set(5), [unit+0x64] = 9 (pose locked), frame count = 2*edx+1.
//   (4) For variant 1 the start position shifts by y+8 / x-0Ch / y-8 / x+0Ch according to
//       facing [0x63] (off_2DA3E; 135EB stores x in [var_14] and y in [var_10]).
//   (5) sfx(0x32), then the frame loop: sub_454B3 -> draw the existing trail through sub_5F093
//       (solid silhouette, colours 0x11/0x13/0x15 at loc_2CA21+1; frame = facing*4 +
//       (counter+3-slot)%4) -> shift the four dword entries -> main frame through sub_1FFFE
//       (frame = facing*4 + counter%4) -> sub_5E9E8 -> sub_499E4 -> count up to 3, store the
//       current point at slot 0, counter++, advance by facing (off_2DA4E).
//   (6) While a trail remains (var_C > 0) keep presenting sub_454B3 plus the trail, then restore
//       the pose with sub_12124 and release the table with sub_1FFCD.
// The port takes the variant as k (0 slight / 1 spearfly / 2 fistlv3). 2EB61 passes
// edx = sub_49ADF(caster, target tile) (ASM 42493..42496), so the frame count is exactly
// 2*Manhattan(caster, target)+1.
int CombatII::battle_fx_2da5e(int unit_index, int tx, int ty, int k) {
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    auto& u = units_[(size_t)unit_index];
    const char* nsp = (k == 0) ? "slight.nsp" : (k == 1 ? "spearfly.nsp" : "fistlv3.nsp");
    battle_ssp_play("f-fall.ssp", 0x32);             // sub_4F460("f-fall.ssp",32h)
    if (!battle_nsp_load(nsp) || magic_frames_.empty()) return 0;
    const int nframes = (int)magic_frames_.size();

    // The camera move (sub_200DE(unit, 3)) belongs to the caller 2EB61, not to this driver.
    int cx = 0, cy = 0;
    unit_screen_center(u, cx, cy);                   // sub_135EB
    const bool variant1 = (k == 1);
    const int facing = (int)u.facing & 3;

    // (2) sub_2D4EB: two pose frames (7, 8) on the 19h timer.
    game_timer_set(0x19);                            // sub_1033B(19h)
    for (int i = 0; i < 2 && !should_exit_; ++i) {
        u.anim_frame = 7 + i;                        // `add al,7`
        battle_fx_present_454b3();                   // sub_454B3 + sub_5E9E8
        wait_game_tick();                            // sub_499E4
    }
    if (should_exit_) { reset_unit_pose(u); battle_nsp_release(); return 1; }

    // edx = sub_49ADF(caster, target tile); the loop bound is 2*edx+1 (ASM 42506..42510).
    const int dist = std::abs(tx - (int)u.x) + std::abs(ty - (int)u.y);
    const int frames = 2 * dist + 1;
    u.anim_frame = 9;                                // `mov byte [ebp+64h],9`
    game_timer_set(5);                               // sub_1033B(5)

    // Variant 1 start offset per facing (off_2DA3E: +8 / -0x0C / -8 / +0x0C).
    int wx = cx, wy = cy;
    if (variant1) {
        switch (facing) {
            case 0: wy += 8; break;                  // loc_2DB0A ([var_10] = y)
            case 1: wx -= 0x0C; break;               // loc_2DB12 ([var_14] = x)
            case 2: wy -= 8; break;                  // loc_2DB1A
            default: wx += 0x0C; break;              // loc_2DB22
        }
    }

    sfx(0x32);                                       // sub_4F4CD(32h)
    // Four dword trail entries (x + (y << 16) in the original stack array).
    struct TrailPoint { int x = 0; int y = 0; };
    TrailPoint trail[4] = {{wx, wy}, {wx, wy}, {wx, wy}, {wx, wy}};
    int trail_n = 0;                                 // var_C (0..3)
    int counter = 0;                                 // var_4 (frame counter)
    static const uint8_t kTrailColor[3] = {0x11, 0x13, 0x15};   // loc_2CA21+1
    auto draw_trail = [&](int n) {                   // loc_2DB3E / loc_2DCB3
        for (int s = n - 1; s >= 0; --s) {
            const int f = ((counter + 3 - s) % 4) + facing * 4;   // idiv 4 -> remainder (edx)
            if (f < 0 || f >= nframes) continue;
            const MagicFxFrame& fr = magic_frames_[(size_t)f];
            battle_fx_blit_silhouette(f, trail[s].x + fr.xo, trail[s].y + fr.yo,
                                      kTrailColor[s < 3 ? s : 2]); // sub_5F093
        }
    };
    auto step_offsets = [&]() {                      // off_2DA4E
        switch (facing) {
            case 0: wy += 8; break;                  // off_2DA4E: [var_10] = y
            case 1: wx -= 0x0C; break;               // off_2DA4E: [var_14] = x
            case 2: wy -= 8; break;
            default: wx += 0x0C; break;
        }
    };
    for (int t = 0; t < frames && !should_exit_; ++t) {      // loc_2DC69
        battle_fx_world_dim();                               // 454B3 + sub_454D5
        draw_trail(trail_n);                                  // twice: 454B3 then the trail
        for (int s = trail_n; s > 0; --s) trail[s] = trail[s - 1];  // loc_2DBAF
        // Main frame: facing*4 + counter%4 through 1FFFE.
        const int f = (counter % 4) + facing * 4;              // idiv 4 -> remainder (edx)
        if (f >= 0 && f < nframes) {
            const MagicFxFrame& fr = magic_frames_[(size_t)f];
            battle_fx_blit(f, wx + fr.xo, wy + fr.yo);        // sub_1FFFE
        }
        battle_fx_flush();                                    // sub_5F093/1FFFE above the dim
        battle_fx_commit();                                   // sub_5E9E8
        wait_game_tick();                                     // sub_499E4
        if (trail_n < 3) ++trail_n;                           // `cmp bx,3; jge`
        trail[0] = TrailPoint{wx, wy};                        // loc_2DC21
        ++counter;                                            // var_4
        step_offsets();                                       // off_2DA4E
    }
    // Tail: only the trail remains (loc_2DC98).
    while (trail_n > 0 && !should_exit_) {                    // `test cx,cx; jg`
        battle_fx_world_dim();                               // 454B3 + sub_454D5
        draw_trail(trail_n);
        battle_fx_flush();                                    // trail above the dim
        battle_fx_commit();                                   // 5E9E8
        wait_game_tick();                                     // 499E4
        --trail_n;
    }
    reset_unit_pose(u);                                       // sub_12124
    battle_nsp_release();                                     // sub_1FFCD
    return 1;
}

// ---- sub_570A1 (dasm 96212..96730): Meteor k=2 (pro.nsp + explosio.nsp) ----
// eax = screen x, edx = screen y.
//   (0) sub_1FEA4("pro.nsp") + sub_1FEA4("explosio.nsp"), sub_1124A, sub_56129, sub_135EB.
//   (1) sub_56178(0x4E, x=0,     y=0x64, base=0x53, cycle=7, state=1)
//       sub_56178(0x4F, x=0x140, y=0x64, base=0x4C, cycle=7, state=1), game_timer_set(0x0A),
//       sfx(0x32). Horizontal sweep: step var_C by -4 until cx == 4, blitting two frames
//       (0x53+ and 0x4C+ (i/2)%7) at (x, 0x64) through sub_56217.
//   (2) game_timer_set(0x14), sub_5623E(0x14), sfx(0x33), then until the sub_562C1(0x4B,0x32)
//       ramp ends: shake camera fine y by rand%3-1; slots 0..0x4D spawn with rand%4 as
//       0x5A (cycle 5) / 0x5F (cycle 8) particles; slots 0x50..0x59 use rand%12&3 for base
//       0/9/12/15; slots 0x5A..0x5E use rand%12 for base 0x24/0x2E/0x38/0x42; slots
//       0x4E..0x4F always draw (frame resets to 0 at cycle end). sfx(0x33) every 6 frames.
//   (3) Finally draw sub_10AEB + sub_12BEE plus slots 0x4E..0x4F until sub_562C1 returns 0,
//       then run the horizontal sweep once more in the opposite direction (cx 0 -> -0x4C by 4).
// The port keeps the (2) slot table in ProParticle, waits on the ramp with pal_ramp_step and
// shakes the camera through cam_fine_y_. sub_1FEA4 does not clear the table, so the explosio
// frames are appended after the pro frames (see the append lambda below).
int CombatII::battle_fx_570a1(int unit_index, int tx, int ty, int k) {
    (void)k;
    if (unit_index < 0 || (size_t)unit_index >= units_.size()) return 0;
    const CombatUnitPlacement& u = units_[(size_t)unit_index];

    // (0) Append both tables: the original sub_1FEA4 does not clear the table.
    battle_nsp_release();
    auto append_nsp = [&](const char* name, bool force_compressed) -> int {
        const std::string path = game_path((std::string("MAGICSPR/") + name).c_str());
        FILE* fp = fopen(path.c_str(), "rb");
        if (!fp) return 0;
        uint16_t count = 0;
        if (fseek(fp, 0x42, SEEK_SET) != 0 || fread(&count, 2, 1, fp) != 1 ||
            count == 0 || count > 512 || fseek(fp, 0x80, SEEK_SET) != 0) {
            fclose(fp);
            return 0;
        }
        int added = 0;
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
            std::vector<uint8_t> buf(size);
            if (fread(buf.data(), 1, size, fp) != size) break;
            MagicFxFrame fr;
            fr.w = w; fr.h = h; fr.xo = xo; fr.yo = yo; fr.xo0 = xo; fr.yo0 = yo;
            // pro.nsp frames are always 5F3FD chunk streams, whatever the size field says, so
            // keep the whole payload. Raw frames still drop the 4-byte [w][h] header and keep
            // exactly w*h pixels.
            if (!force_compressed && size >= 4 && size >= 4u + (uint32_t)w * h) {
                fr.flat.assign(buf.begin() + 4, buf.begin() + 4 + (size_t)w * h);
            } else {
                fr.flat = std::move(buf);
                if (fr.flat.size() < (size_t)w * h) fr.flat.resize((size_t)w * h, 0xFF);
            }
            magic_frames_.push_back(std::move(fr));
            ++added;
        }
        fclose(fp);
        return added;
    };
    if (append_nsp("pro.nsp", true) <= 0) return 0;
    append_nsp("explosio.nsp", false);               // sub_1FEA4("explosio.nsp") appends to the tail
    const int nframes = (int)magic_frames_.size();

    camera_center_on(tx, ty);                        // sub_1124A
    pro_particles_init();                            // sub_56129
    int cx = 0, cy = 0;
    unit_screen_center(u, cx, cy);                   // sub_135EB

    // fx_blit_f: raw [w][h]+pixels blitter (sub_5EE51). Used for the EXPLOSIO spark
    // frames (0x5A..0x66); their data is a plain 4-byte [w][h] header plus pixels.
    auto fx_blit_f = [&](int f, int x, int y) {
        if (f < 0 || f >= nframes) return;
        const MagicFxFrame& fr = magic_frames_[(size_t)f];
        battle_fx_blit(f, x + fr.xo, y + fr.yo);
    };

    // fx_blit_rle: sub_56217/sub_5F3FD 480-stride chunk blitter for the PRO frames
    // (0x00..0x59).  Every PRO frame is a compressed chunk stream (the loader keeps it
    // verbatim regardless of the size field), so it must not go through the raw 5EE51 path.
    auto fx_blit_rle = [&](int f, int x, int y) {
        if (f < 0 || f >= nframes) return;
        const MagicFxFrame& fr = magic_frames_[(size_t)f];
        blit_sprite_480(x + fr.xo, y + fr.yo, fr.flat.data());
    };

    // (1) Place the two frames at (0..0x140, 0x64) and sweep right.
    pro_spawn(0x4E, 0x000, 0x64, 0x53, 7, 1);
    pro_spawn(0x4F, 0x140, 0x64, 0x4C, 7, 1);
    game_timer_set(0x0A);                            // sub_1033B(0Ah)
    sfx(0x32);                                       // sub_4F4CD(32h)
    // Cx starts at -0x48 and steps by +4 until cx == 4; the body runs 19 times (last blit at
    // cx == 0). The second blit uses the separate local initialised to 0x188 and decremented by
    // 4 each frame (0x5713E/0x571B3/0x571C4), i.e. 0x188 -> 0x140. The last sweep opens the same
    // right-hand sprite from 0x140 upwards.
    int sweep_i = 0;                                 // di (frame counter)
    int back_x = 0x188;                              // var_C ([esp+0Ch])
    for (int x = -0x48; x != 4; x += 4) {             // loc_57143 (`cmp cx,4; jnz`)
        if (should_exit_) break;
        battle_fx_454b3();                           // sub_454B3 (world + fall-through sub_454D5)
        const int p = ((sweep_i++ / 2) % 7);         // `sub eax,edx; sar 1; idiv 7`
        fx_blit_rle(0x53 + p, x, 0x64);              // sub_56217
        fx_blit_rle(0x4C + p, back_x, 0x64);         // sub_56217 (second x)
        back_x -= 4;                                 // sub ebx,4
        battle_fx_present_454d5();                   // sub_454D5 + sub_5E9E8 (second overlay)
        wait_game_tick();                            // 499E4
    }
    if (should_exit_) { battle_nsp_release(); return 1; }

    // (2) Palette ramp plus the particle fountain.
    game_timer_set(0x14);                            // sub_1033B(14h)
    pal_ramp_set_width(0x14);                        // sub_5623E(14h)
    sfx(0x33);                                       // sub_4F4CD(33h)
    // The original walks three independent slot passes each frame; only 0..0x4D increments
    // var_4 (the 0x1F4 kill counter), and 0x4E/0x4F are drawn last of all (loc_57591).
    int kills = 0;                                   // var_4
    bool done = false;
    for (int guard = 0; guard < 0x400 && !should_exit_ && !done; ++guard) {
        // sub_10AEB + sub_12BEE, then shake camera fine y by rand%3-1.
        render_battle_map();                                 // sub_10AEB + sub_12BEE
        cam_fine_y_ = (int16_t)(combat_rand(3) - 1);         // word dword_BA838
        wait_retrace(1);                                     // sub_562C1 -> sub_5FD1C -> sub_5E943
        pal_ramp_step(0x4B, 0x32);                           // sub_562C1(4Bh,32h); the result is unused
        // loc_5724A: slots 0..0x4D, the only pass that counts kills.
        for (int i = 0; i < 0x4E && !should_exit_; ++i) {
            ProParticle& p = g_pro[i];
            if (p.state == 0) {                          // explosio sparks
                const int r = combat_rand(4);
                if (r == 0) {
                    const int y = combat_rand(200);          // first rand: %0C8h
                    const int x = combat_rand(320);          // second rand: %140h
                    pro_spawn(i, x, y, 0x5A, 5, 1);
                } else if (r == 1) {
                    const int y = combat_rand(200);
                    const int x = combat_rand(320);
                    pro_spawn(i, x, y, 0x5F, 8, 1);
                }
                continue;
            }
            fx_blit_f(p.base + p.frame, p.x, p.y);       // EXPLOSIO raw frame (5EE51)
            ++p.frame;
            if (p.frame == p.cycle) {                    // cycle end: switch off and count
                pro_kill(i);
                if (++kills > 0x1F4) {                   // `cmp si,1F4h; jg`
                    done = true;
                    break;
                }
            }
        }
        // The explosio sparks are queued by battle_fx_blit; flush them here so the PRO
        // trails drawn below cover them, matching loc_57422 (56217) before loc_57361.
        battle_fx_flush();
        if (kills > 0x1F4) done = true;                  // loc_5734F
        if (!done) {
            // loc_57361: slots 0x50..0x59, four-direction columns (no kill count).
            for (int i = 0x50; i < 0x5A && !should_exit_; ++i) {
                ProParticle& p = g_pro[i];
                if (p.state == 0) {
                    // Only rand%12 == 0..3 spawn (`cmp edx,3; ja loc_57468`).
                    const int r = combat_rand(12);
                    if (r < 4) {
                        static const int base[4] = {0x00, 0x09, 0x12, 0x1B};
                        static const int px[4] = {0x1E, 0x1E, 0x122, 0x122};
                        pro_spawn(i, px[r], combat_rand(200), base[r], 9, 1);
                    }
                    continue;
                }
                fx_blit_rle(p.base + p.frame, p.x, p.y); // sub_56217
                ++p.frame;
                if (p.frame == p.cycle) pro_kill(i);     // no count
            }
            // loc_57478: slots 0x5A..0x5E, two rising side rows (no kill count).
            for (int i = 0x5A; i < 0x5F && !should_exit_; ++i) {
                ProParticle& p = g_pro[i];
                if (p.state == 0) {
                    // Only rand%12 == 1..4 spawn; 0 and 5..11 create nothing.
                    const int r = combat_rand(12) - 1;
                    if (r >= 0 && r < 4) {
                        static const int base[4] = {0x24, 0x2E, 0x38, 0x42};
                        static const int px[4] = {0xDC, 0xDC, 0x6E, 0x6E};
                        int y = combat_rand(100);        // rand%64h
                        if (r == 1 || r == 2) y += 0x64; // `add edx,64h`
                        pro_spawn(i, px[r], y, base[r], 10, 1);
                    }
                    continue;
                }
                fx_blit_rle(p.base + p.frame, p.x, p.y); // sub_56217
                ++p.frame;
                if (p.frame == p.cycle) pro_kill(i);     // no count
            }
            // loc_57591: the two fixed sprites are drawn last, over every particle.
            for (int i = 0x4E; i < 0x50 && !should_exit_; ++i) {
                ProParticle& p = g_pro[i];
                fx_blit_rle(p.base + p.frame, p.x, p.y); // sub_56217
                ++p.frame;
                if (p.frame >= p.cycle) p.frame = 0;
            }
        }
        if (done) break;
        battle_fx_present_454d5();                       // sub_454D5 + sub_5E9E8
        wait_game_tick();                                // 499E4
        if (guard % 6 == 5) sfx(0x33);                   // every 6 frames (var_10 == 5)
    }
    if (should_exit_) { battle_nsp_release(); return 1; }

    battle_fx_flush();                                   // the break path leaves its last draws queued
    // (3) Keep only 0x4E/0x4F until the ramp reaches 0 (loc_57630).
    cam_fine_y_ = 0;                                     // loc_57620: mov word ptr dword_BA838, 0
    for (int guard = 0; guard < 0x100 && !should_exit_; ++guard) {
        render_battle_map();                                 // sub_10AEB + sub_12BEE
        for (int i = 0x4E; i < 0x50; ++i) {
            ProParticle& p = g_pro[i];
            fx_blit_rle(p.base + p.frame, p.x, p.y);
            ++p.frame;
            if (p.frame >= p.cycle) p.frame = 0;
        }
        battle_fx_present_454d5();                       // sub_454D5 + sub_5E9E8
        wait_game_tick();
        wait_retrace(1);                                 // sub_562C1 -> sub_5FD1C -> sub_5E943
        if (pal_ramp_step(0x4B, 0) == 0) {
            video_.present();
            break;                                       // `test ax,ax; jnz`: exit when it returns 0
        }
        video_.present();
    }

    // (4) Final horizontal sweep: cx 0 -> -0x4C by 4, frames 0x53+ / 0x4C+ (cx/2)%7.
    // cx steps 0, -4, ... and the loop exits when it reaches -0x4C, so the body runs 19 times
    // (last blit at -0x48). The frame counter di starts at 0x140, +4 each frame, and is the
    // second blit's x (loc_576D1).
    int back_i = 0;                                      // var_14 (frame counter)
    for (int x = 0; x != -0x4C; x -= 4) {                // loc_576D1 (`cmp cx,0FFB4h`)
        if (should_exit_) break;
        battle_fx_454b3();                               // sub_454B3 (world + fall-through sub_454D5)
        const int i = back_i++;
        const int p = ((i / 2) % 7);
        fx_blit_rle(0x53 + p, x, 0x64);
        fx_blit_rle(0x4C + p, 0x140 + i * 4, 0x64);      // di: 0x140, 0x144, ...
        battle_fx_present_454d5();                       // sub_454D5 + sub_5E9E8 (second overlay)
        wait_game_tick();                                // 499E4
    }
    battle_nsp_release();                                // sub_1FFCD
    return 1;
}
