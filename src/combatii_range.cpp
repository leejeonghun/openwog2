#include "combatii_range.h"

#include <cstdlib>

namespace g2range {

namespace {
inline int16_t w16(int v) { return (int16_t)(uint16_t)(v & 0xFFFF); }
inline int abs16(int v) { return v < 0 ? -v : v; }
}  // namespace

// ---- Grid (E8F46) ----

void Range::clear_grid() {  // sub_13F8A: fill every tile with 0xFFFF
    const size_t want = (size_t)env_.width * (size_t)env_.height;
    if (e8.size() != want) e8.resize(want, (int16_t)-1);
    // `mov bx, word ptr dword_BA842+2; imul bx, word_BA840` keeps only the low 16 bits and the
    // loop tests `cmp dx, bx; jl` (signed). A product of 0x8000..0xFFFF (or 0) therefore
    // writes nothing and the previous grid contents stay, exactly like the original.
    const int n = (int)(int16_t)(uint16_t)(want & 0xFFFF);
    for (int i = 0; i < n; ++i) e8[(size_t)i] = (int16_t)-1;
}

int Range::grid_read(int x, int y) const {  // sub_13CBD
    if ((uint16_t)x >= (uint16_t)env_.width || (uint16_t)y >= (uint16_t)env_.height) return -128;
    const size_t idx = (size_t)(int16_t)y * (size_t)env_.width + (size_t)(int16_t)x;
    if (idx >= e8.size()) return -128;
    return (int16_t)e8[idx];
}

void Range::grid_write(int x, int y, int v) {  // sub_13D02: x-2 < W-4, y-4 < H-8
    if (!((int)(uint16_t)(x - 2) < env_.width - 4)) return;
    if (!((int)(uint16_t)(y - 4) < env_.height - 8)) return;
    const long idx = (long)(int16_t)y * env_.width + (int16_t)x;
    if (idx < 0 || (size_t)idx >= e8.size()) return;
    e8[(size_t)idx] = (int16_t)v;
}

int Range::tile_attr(int x, int y) const {  // sub_1093D
    // The original computes width*(int16)y + (int16)x and reads unk_88BD4 without a per-axis
    // bounds test, so x=-1 reads the previous row's last tile. Only the buffer end is guarded
    // here (the original would read whatever follows the array).
    const long idx = (long)(int16_t)y * env_.width + (int16_t)x;
    if (!env_.attr || idx < 0 || idx >= (long)env_.width * env_.height) return 0;
    return env_.attr[idx];
}

int Range::occupant(int x, int y) const {  // sub_11DB2 guard + CC998
    if (!((int)(uint16_t)(x - 2) < env_.width - 4)) return -1;
    if (!((int)(uint16_t)(y - 4) < env_.height - 8)) return -1;
    return env_.occupant_raw ? env_.occupant_raw(x, y) : -1;
}

void Range::step(int16_t& x, int16_t& y, int dir) {  // sub_49ABC (dir > 3 does nothing)
    switch (dir & 0xFF) {
        case 0: y = w16(y + 1); break;
        case 1: x = w16(x - 1); break;
        case 2: y = w16(y - 1); break;
        case 3: x = w16(x + 1); break;
        default: break;
    }
}

// ---- sub_1A146 ----
// Unit position -> front starting tile for a facing. The footprint w/h comes from the
// descriptor's [0]/[1] of the facing argument, matching the original's unk_D66A8 index
// (the unit's own [+63h] is not used here).
Range::Pt Range::front_tile(const Unit& u, int facing) const {
    int fw = u.foot_w, fh = u.foot_h;
    if (u.sprite_type >= 0 && env_.footprint) {
        int w = 1, h = 1;
        env_.footprint(u.sprite_type, facing & 3, &w, &h);
        fw = w > 0 ? w : 1;
        fh = h > 0 ? h : 1;
    }
    int16_t x = w16(u.x), y = w16(u.y);
    switch (facing & 0xFFFF) {
        case 0: y = w16(y + 1); break;
        case 1: x = w16(x - 1); y = w16(y - (fh - 1)); break;
        case 2: x = w16(x + (fw - 1)); y = w16(y - fh); break;
        case 3: x = w16(x + fw); break;
        default: break;
    }
    return {x, y};
}

// ---- sub_1A31D / sub_1A3AE ----
// Snapshot of the iterator globals (F0B92/F0B94/F0B7C(+2)/F0B78(+2)/F0B9A/F0B96/F0B9C/
// F0B98/F0B90). The original also saves F0B80, but the port has no matching field and
// 1A452/1A552/1AC08/1AC59 never read it. The LOS globals (b88/b84hi/b8e/ba4) are outside
// the original snapshot range and are not saved.
Range::IterState Range::save_iter() const {
    return {b92_, b94_, b7c_lo_, b7c_hi_, b78_lo_, b78_hi_,
            b96_, b98_, b9a_, b9c_, b90_};
}

void Range::restore_iter(const IterState& st) {
    b92_ = st.b92; b94_ = st.b94;
    b7c_lo_ = st.b7c_lo; b7c_hi_ = st.b7c_hi;
    b78_lo_ = st.b78_lo; b78_hi_ = st.b78_hi;
    b96_ = st.b96; b98_ = st.b98;
    b9a_ = st.b9a; b9c_ = st.b9c;
    b90_ = st.b90;
}

// ---- sub_1A452 / 1A552 ----
void Range::rect_init(int x, int y, int count, int facing, int range) {
    b92_ = w16(x);
    b94_ = w16(y);
    b7c_lo_ = w16(count);
    int16_t si = w16(range);
    int dir;
    if (si > 0) dir = 1;
    else { dir = -1; si = w16(-si); }
    b7c_hi_ = si;
    b78_hi_ = 0;
    b78_lo_ = 0;
    const int cm1 = w16(count - 1);
    if ((uint16_t)facing <= 3) {
        switch (facing) {
            case 0: b98_ = w16(dir); b9a_ = 1; b96_ = 0; b9c_ = w16(-cm1); break;
            case 1: b9a_ = 0; b96_ = 1; b9c_ = w16(-dir); b98_ = w16(-cm1); break;
            case 2: b9c_ = w16(cm1); b9a_ = -1; b96_ = 0; b98_ = w16(-dir); break;
            case 3: b9c_ = w16(dir); b9a_ = 0; b98_ = w16(cm1); b96_ = -1; break;
        }
    }
    b90_ = 0;
}

bool Range::rect_next(int& x, int& y) {
    if (b90_ != 0) return false;
    x = b92_;
    y = b94_;
    b78_lo_ = w16(b78_lo_ + 1);
    if (b78_lo_ != b7c_lo_) {
        b92_ = w16(b92_ + b9a_);
        b94_ = w16(b94_ + b96_);
        return true;
    }
    b78_lo_ = 0;
    b92_ = w16(b92_ + b9c_);
    b94_ = w16(b94_ + b98_);
    b78_hi_ = w16(b78_hi_ + 1);
    if (b78_hi_ == b7c_hi_) b90_ = 1;
    return true;
}

// ---- sub_1AD62 / 1AE48 ----
void Range::tri3_init(int x, int y, int facing) {
    b94_ = w16(y);
    b92_ = w16(x);
    b78_lo_ = 0;
    if ((uint16_t)facing <= 3) {
        switch (facing) {
            case 0: b98_ = 0; b9a_ = -1; b96_ = -1; b9c_ = 2; break;
            case 1: b9a_ = 1; b96_ = -1; b9c_ = 0; b98_ = 2; break;
            case 2: b98_ = 0; b9a_ = 1; b96_ = 1; b9c_ = -2; break;
            case 3: b9c_ = 0; b9a_ = -1; b96_ = 1; b98_ = -2; break;
        }
    }
    b90_ = 0;
}

bool Range::tri3_next(int& x, int& y) {
    if (b90_ != 0) return false;
    x = b92_;
    y = b94_;
    if (b78_lo_ == 0) {
        b92_ = w16(b92_ + b9a_);
        b94_ = w16(b94_ + b96_);
    } else if (b78_lo_ == 1) {
        b92_ = w16(b92_ + b9c_);
        b94_ = w16(b94_ + b98_);
    } else {
        b90_ = 1;
    }
    b78_lo_ = w16(b78_lo_ + 1);
    return true;
}

// ---- sub_1AC08 / 1AC59 ----
void Range::dia_init(int x, int y, int r) {
    b92_ = w16(x);
    b7c_hi_ = w16(r);
    b90_ = 0;
    b94_ = w16(y - r);
    b7c_lo_ = 1;
    b78_lo_ = 0;
    b78_hi_ = (r != 0 && (int16_t)w16(r) != 0) ? 2 : (int16_t)-2;
}

bool Range::dia_next(int& x, int& y) {
    if (b90_ != 0) return false;
    x = b92_;
    y = b94_;
    b78_lo_ = w16(b78_lo_ + 1);
    if (b7c_lo_ != b78_lo_) {
        b92_ = w16(b92_ + 1);
        return true;
    }
    if (b78_hi_ > 0) b92_ = w16(b92_ - b7c_lo_);
    b94_ = w16(b94_ + 1);
    const int16_t ax = b78_hi_;
    b78_lo_ = 0;
    b7c_lo_ = w16(b7c_lo_ + ax);
    if (ax < 0) b92_ = w16(b92_ - b7c_lo_);
    b7c_hi_ = w16(b7c_hi_ - 1);
    if (b7c_hi_ == 0) b78_hi_ = -2;
    if (b7c_lo_ < 0) b90_ = 1;
    return true;
}

// ---- sub_1AF22 / 1B00D ----
void Range::cone_init(int x, int y, int cx, int facing, int range) {
    b92_ = w16(x);
    b94_ = w16(y);
    b7c_lo_ = w16(cx);
    b7c_hi_ = w16(range);
    b78_lo_ = 0;
    b78_hi_ = 0;
    if ((uint16_t)facing <= 3) {
        switch (facing) {
            case 0: b96_ = 0; b9a_ = 1; b9c_ = w16(-cx); b98_ = 1; break;
            case 1: b9a_ = 0; b96_ = 1; b98_ = w16(-cx); b9c_ = -1; break;
            case 2: b96_ = 0; b9c_ = w16(cx); b9a_ = -1; b98_ = -1; break;
            case 3: b9a_ = 0; b98_ = w16(cx); b96_ = -1; b9c_ = 1; break;
        }
    }
    b90_ = 0;
}

bool Range::cone_next(int& x, int& y) {
    if (b90_ != 0) return false;
    x = b92_;
    y = b94_;
    b78_lo_ = w16(b78_lo_ + 1);
    if (b78_lo_ != b7c_lo_) {
        b92_ = w16(b92_ + b9a_);
        b94_ = w16(b94_ + b96_);
        return true;
    }
    b78_hi_ = w16(b78_hi_ + 1);
    if (b78_hi_ == b7c_hi_) {
        b90_ = 1;
        b78_lo_ = 0;
        return true;
    }
    const int ebx = b7c_hi_ - b78_hi_;          // signed word difference
    const int dx2 = w16(b96_ + b96_);
    const int ax2 = w16(b9a_ + b9a_);
    if (ebx == 1) {
        b7c_lo_ = w16(b7c_lo_ - 2);
        if (b9a_ == 0) b98_ = w16(b98_ + dx2);
        else b9c_ = w16(b9c_ + ax2);
        b92_ = w16(b92_ + b9c_);
        b94_ = w16(b94_ + b98_);
    } else {
        b7c_lo_ = w16(b7c_lo_ + 2);
        b92_ = w16(b92_ + b9c_);
        b94_ = w16(b94_ + b98_);
        if (b9a_ != 0) b9c_ = w16(b9c_ - ax2);
        else b98_ = w16(b98_ - dx2);
    }
    b78_lo_ = 0;
    return true;
}

// ---- List insertion ----
// sub_1A1F8(x, y, army): add the occupant when it is hostile to army and not listed yet.
bool Range::add_by_army(int x, int y, int army) {
    const int occ = occupant(x, y);
    if (occ < 0) return false;
    if (!env_.hostile((int8_t)army, (int8_t)env_.unit_army(occ))) return false;
    for (int v : list) if (v == occ) return false;
    list.push_back(occ);
    return true;
}

// sub_1A25F(x, y, actor): when the occupant has [+14h]&1 set, the actor must have it too.
// The hostility and duplicate checks follow.
bool Range::add_by_actor(int x, int y, const Unit& actor) {
    const int occ = occupant(x, y);
    if (occ < 0) return false;
    if ((env_.unit_flags14(occ) & 1) && !(actor.flags14 & 1)) return false;
    if (!env_.hostile((int8_t)actor.army, (int8_t)env_.unit_army(occ))) return false;
    for (int v : list) if (v == occ) return false;
    list.push_back(occ);
    return true;
}

// sub_1A2D7: F0BA4 = (attr >= 0x64 ? attr - 0x64 : attr) & 0xF0
void Range::bucket_base(int x, int y) {
    uint8_t al = (uint8_t)tile_attr(x, y);
    if (al >= 0x64) al = (uint8_t)(al - 0x64);
    ba4_ = (uint8_t)(al & 0xF0);
}

// sub_1A2FE: (uint8)(cand' - F0BA4) < 0x10
bool Range::bucket_ok(int x, int y) const {
    uint8_t al = (uint8_t)tile_attr(x, y);
    if (al >= 0x64) al = (uint8_t)(al - 0x64);
    return (uint8_t)(al - ba4_) < 0x10;
}

void Range::set_los_mode(int army, int expect, int mode) {  // sub_1B7BF
    b88_ = w16(army);
    b84hi_ = w16(expect);
    b8e_ = w16(mode);
}

int Range::los_range(const Unit& u) const {  // sub_1AEF3
    return (u.cls == 0x15 || u.cls == 0x16) ? 5 : 7;
}

// ---- Line of sight: shadow casting ----
// sub_1B61E: straight-ahead shadow; the cone widens by one tile every two rows.
void Range::shadow_rows(int x0, int y0, int facing, int n) {
    int16_t X = w16(x0), Y = w16(y0);
    int ecx = 1;
    const int16_t nn = w16(n);
    switch (facing & 0xFFFF) {
        case 0:
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sx = X;
                for (int i = 0; (int16_t)i < (int16_t)ecx; ++i) { grid_write(sx, Y, -2); sx = w16(sx + 1); }
                Y = w16(Y + 1);
                if (k & 1) { X = w16(X - 1); ecx += 2; }
            }
            break;
        case 1:
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sy = Y;
                for (int i = 0; (int16_t)i < (int16_t)ecx; ++i) { grid_write(X, sy, -2); sy = w16(sy + 1); }
                X = w16(X - 1);
                if (k & 1) { Y = w16(Y - 1); ecx += 2; }
            }
            break;
        case 2:
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sx = X;
                for (int i = 0; (int16_t)i < (int16_t)ecx; ++i) { grid_write(sx, Y, -2); sx = w16(sx + 1); }
                Y = w16(Y - 1);
                if (k & 1) { X = w16(X - 1); ecx += 2; }
            }
            break;
        case 3:
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sy = Y;
                for (int i = 0; (int16_t)i < (int16_t)ecx; ++i) { grid_write(X, sy, -2); sy = w16(sy + 1); }
                X = w16(X + 1);
                if (k & 1) { Y = w16(Y - 1); ecx += 2; }
            }
            break;
        default: break;
    }
}

// sub_1B1AE: side shadow for the front of the cone (B78_lo <= 1). The start tile is marked
// -2 first.
void Range::shadow_side_a(int x0, int y0, int facing, int n, int side) {
    int16_t X = w16(x0), Y = w16(y0);
    const int16_t nn = w16(n);
    grid_write(X, Y, -2);
    int16_t ecx = 2;
    switch (facing & 0xFFFF) {
        case 0: {
            const int d = side ? -1 : 1;
            int16_t y = w16(Y + 1), x = X;
            for (int16_t k = 1; k < nn; ++k) {
                int16_t sx = x;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(sx, y, -2); sx = w16(sx + d); }
                y = w16(y + 1);
                if (k & 1) x = w16(x + d); else ++ecx;
            }
            break;
        }
        case 1: {
            const int d = side ? -1 : 1;
            int16_t x = w16(X - 1), y = Y;
            for (int16_t k = 1; k < nn; ++k) {
                int16_t sy = y;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(x, sy, -2); sy = w16(sy + d); }
                x = w16(x - 1);
                if (k & 1) y = w16(y + d); else ++ecx;
            }
            break;
        }
        case 2: {
            const int d = side ? 1 : -1;
            int16_t y = w16(Y - 1), x = X;
            for (int16_t k = 1; k < nn; ++k) {
                int16_t sx = x;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(sx, y, -2); sx = w16(sx + d); }
                y = w16(y - 1);
                if (k & 1) x = w16(x + d); else ++ecx;
            }
            break;
        }
        case 3: {
            const int d = side ? 1 : -1;
            int16_t x = w16(X + 1), y = Y;
            for (int16_t k = 1; k < nn; ++k) {
                int16_t sy = y;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(x, sy, -2); sy = w16(sy + d); }
                x = w16(x + 1);
                if (k & 1) y = w16(y + d); else ++ecx;
            }
            break;
        }
        default: break;
    }
}

// sub_1B43A: side shadow for the back of the cone (B78_lo > 1). No start-tile mark, and the
// width grows by one on every odd row.
void Range::shadow_side_b(int x0, int y0, int facing, int n, int side) {
    int16_t X = w16(x0), Y = w16(y0);
    const int16_t nn = w16(n);
    int16_t ecx = 1;
    switch (facing & 0xFFFF) {
        case 0: {
            const int d = side ? -1 : 1;
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sx = X;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(sx, Y, -2); sx = w16(sx + d); }
                Y = w16(Y + 1);
                if (k & 1) ++ecx;
            }
            break;
        }
        case 1: {
            const int d = side ? -1 : 1;
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sy = Y;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(X, sy, -2); sy = w16(sy + d); }
                X = w16(X - 1);
                if (k & 1) ++ecx;
            }
            break;
        }
        case 2: {
            const int d = side ? 1 : -1;
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sx = X;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(sx, Y, -2); sx = w16(sx + d); }
                Y = w16(Y - 1);
                if (k & 1) ++ecx;
            }
            break;
        }
        case 3: {
            const int d = side ? 1 : -1;
            for (int16_t k = 0; k < nn; ++k) {
                int16_t sy = Y;
                for (int16_t i = 0; i < ecx; ++i) { grid_write(X, sy, -2); sy = w16(sy + d); }
                X = w16(X + 1);
                if (k & 1) ++ecx;
            }
            break;
        }
        default: break;
    }
}

// sub_1B7BF + sub_13F8A + sub_1B7FA: the nine call sites (sub_1CC09/1D124/28540/41715/...)
// always run these three steps in this order, so they are combined here. The base tile is the
// actor's front tile (sub_1A1DE).
void Range::los_from_actor(const Unit& u, int expect, int mode, int range) {
    set_los_mode(u.army, expect, mode);
    clear_grid();
    const Pt f = front_tile(u, u.facing);
    los(f.x, f.y, u.facing, 1, range);
}

// sub_1B7FA(x, y, facing, cx, range)
void Range::los(int x_in, int y_in, int facing, int cx, int range) {
    const int16_t xorig = w16(x_in), yorig = w16(y_in);
    int16_t X = xorig, Y = yorig;
    step(X, Y, (facing + 2) % 4);                           // step back to the base tile
    int a = tile_attr(X, Y);
    if (a > 0x64) a -= 0x64;
    uint8_t T = (uint8_t)(a & 0xF0);

    cone_init(xorig, yorig, cx, facing, range);
    int cxx, cyy;
    cone_next(cxx, cyy);                                    // first tile = front tile
    X = w16(cxx);
    Y = w16(cyy);
    a = tile_attr(X, Y);
    T = (uint8_t)(T + 0x10);
    if (a > 0x64) a -= 0x64;
    if ((uint8_t)a == 0) return;
    if ((uint8_t)a > T) return;

    while (cone_next(cxx, cyy)) {
        X = w16(cxx);
        Y = w16(cyy);
        if ((int16_t)grid_read(X, Y) == -2) continue;       // already shadowed
        a = tile_attr(X, Y);
        if (a > 0x64) a -= 0x64;
        if ((uint8_t)a > T && ((uint8_t)a & 0x0F) == 8) a = 0;
        if ((uint8_t)a != 0) {                              // open tile: mark or collect
            if (b8e_ == 0) {
                grid_write(X, Y, 1);
            } else if (b8e_ == 1) {
                const int occ = occupant(X, Y);
                // 1B8B7..1B8E4 compares the sub_1201D AX against the raw F0B86 word
                // (`cmp ax, word ptr dword_F0B84+2; jnz`), not against a boolean.
                if (occ >= 0 && (int)env_.hostile((int8_t)b88_, (int8_t)env_.unit_army(occ)) == (int)b84hi_)
                    list.push_back(occ);
            }
            continue;
        }
        // Blocked tile: cast the shadow for the remaining row count n.
        int n = w16((int)b7c_hi_ - (int)b78_hi_);
        if (b78_lo_ == 0) n = w16(n + 1);
        if (facing == 0 || facing == 2) {
            if (X == xorig) {
                shadow_rows(X, Y, facing, n);
            } else {
                const int side = (facing == 0) ? (X < xorig) : (X > xorig);
                if (b78_lo_ > 1) shadow_side_b(X, Y, facing, n, side);
                else shadow_side_a(X, Y, facing, n, side);
            }
        } else if (facing == 1 || facing == 3) {
            if (Y == yorig) {
                shadow_rows(X, Y, facing, n);
            } else {
                const int side = (facing == 1) ? (yorig > Y) : (yorig < Y);
                if (b78_lo_ > 1) shadow_side_b(X, Y, facing, n, side);
                else shadow_side_a(X, Y, facing, n, side);
            }
        }
    }
}

// ---- sub_1A625: straight scan ----
void Range::line_scan(int x_in, int y_in, int facing, int count, int range) {
    int16_t X = w16(x_in), Y = w16(y_in);
    step(X, Y, (facing + 2) % 4);
    int a = tile_attr(X, Y);
    if (a > 0x64) a -= 0x64;
    const uint8_t var4 = (uint8_t)((a & 0xF0) + 0x18);
    // The second sub_49ABC call moves the saved original (x, y) (var_10/var_14) one more
    // tile forward.
    int16_t sx = w16(x_in), sy = w16(y_in);
    step(sx, sy, facing);
    rect_init(sx, sy, count, facing, range - 1);
    int cx, cy;
    while (rect_next(cx, cy)) {
        a = tile_attr(cx, cy);
        if (a > 0x64) a -= 0x64;
        if ((uint8_t)a == 0 || (uint8_t)a == var4) return;
        if (b8e_ == 0) {
            grid_write(cx, cy, 1);
        } else {
            const int occ = occupant(cx, cy);
            if (occ < 0) continue;
            if ((int)env_.hostile((int8_t)b88_, (int8_t)env_.unit_army(occ)) != (int)b84hi_) continue;
            list.push_back(occ);                            // no duplicate check
        }
    }
}

// ---- AI target collectors of sub_40BFA ----

// sub_1AAC4(x*, y*, facing, unit, radius): wc 0Bh/0Ch fan-centre search used by sub_4088C.
// sub_1A625 paints the 2-wide corridor into E8F46 (LOS mode 0), then the 1-wide rect from
// the front tile is walked and the 2x2 block at every painted cell is scored by direct
// occupancy (sub_11DB2) + hostility (sub_1201D). The rect's first cell is consumed before
// the loop (ASM 1AB2C), and sub_1A31D/sub_1A3AE save/restore the outer iterator around the
// inner rect. Strict maximum, first centre wins ties.
int Range::fan_center_1aac4(const Unit& u, int& x, int& y, int facing, int radius) {
    clear_grid();                                 // sub_13F8A
    set_los_mode(1, 1, 0);                        // sub_1B7BF(ax=1, dx=1, bx=0)
    const int16_t fx = w16(x), fy = w16(y);
    line_scan(fx, fy, facing, 2, radius);         // sub_1A625(x, y, facing, 2, radius)
    rect_init(fx, fy, 1, facing, radius);         // sub_1A452(x, y, 1, facing, radius)
    int cx, cy;
    rect_next(cx, cy);                            // the front tile itself is not scored
    int best = 0;
    int guard = 0;
    while (guard++ < 0x10000 && rect_next(cx, cy)) {   // loc_1AB3F
        const IterState saved = save_iter();      // sub_1A31D
        if (grid_read(cx, cy) != 1) break;        // sub_13CBD; unpainted -> leave the loop
        rect_init(cx, cy, 2, facing, 2);          // sub_1A452(x, y, 2, facing, 2)
        int n = 0;
        int px, py;
        while (rect_next(px, py)) {               // loc_1AB9A
            const int occ = occupant(px, py);     // sub_11DB2
            // 1ABA8..1ABB3 reads [eax+0Bh] from the sub_11DB2 result without a null test, so an
            // empty cell reads linear address 0x0E (outside the game data) as its army. The
            // port cannot reproduce that value, so it skips the empty cell.
            if (occ < 0) continue;
            if (!env_.hostile((int8_t)u.army, (int8_t)env_.unit_army(occ))) continue; // sub_1201D
            ++n;
        }
        if (n > best) {                           // loc_1ABD8 (jg, i.e. strictly greater)
            best = n;
            x = (int)(int16_t)cx;
            y = (int)(int16_t)cy;
        }
        restore_iter(saved);                      // sub_1A3AE
    }
    return best;
}

// sub_4088C(unit): wc 0Bh radius 9 / wc 0Ch radius 7 fan collection. The effect point and
// the camera midpoint use the adjusted best centre; sub_46E19 stores the effect point and
// sub_46DF1(x1=front, x2=effect, y1=front, y2=effect) centres the camera.
void Range::collect_fan_4088c(const Unit& u, int& x, int& y, int& front_x, int& front_y) {
    const Pt front = front_tile(u, u.facing);    // sub_1A1DE + sub_1A146
    front_x = (int)(int16_t)front.x;
    front_y = (int)(int16_t)front.y;
    int cx = front_x, cy = front_y;
    const int radius = (u.weapon_class == 0x0B) ? 9 : 7;   // cmp ax, 0Bh
    const int best = fan_center_1aac4(u, cx, cy, u.facing, radius);   // sub_1AAC4
    if (best > 0) {
        list.clear();                            // mov word ptr dword_F0B9C+2, 0
        rect_init(cx, cy, 2, u.facing, 2);       // sub_1A452(centre, 2, facing, 2)
        int px, py;
        while (rect_next(px, py)) add_by_army(px, py, u.army);   // sub_1A552 + sub_1A1F8
    }
    // loc_4092C..loc_4095E: facing 0 -> y+1, 1 -> x-1/y+1, 2 -> x-1, 3 -> unchanged.
    int ex = cx, ey = cy;
    switch (u.facing & 3) {
        case 0: ey += 1; break;
        case 1: ex -= 1; ey += 1; break;
        case 2: ex -= 1; break;
        default: break;
    }
    x = ex;
    y = ey;
}

// sub_409AD(unit, target, wc): wc 11h count 6 / wc 12h count 3. The target's radius-1
// diamond is painted, the candidate line starts at the actor (two steps before the first
// scored cell) and the first painted candidate with a strictly larger collected count is
// kept. The final F0648 list is the radius-1 diamond at that centre.
void Range::collect_dir_409ad(const Unit& u, int tx, int ty, int wc,
                              int& out_x, int& out_y, bool& have) {
    clear_grid();                                // sub_13F8A
    int x, y;
    dia_init(tx, ty, 1);                         // sub_1AC08(target, 1)
    while (dia_next(x, y)) grid_write(x, y, 1);  // sub_1AC59 + sub_13D02
    int cx = u.x, cy = u.y;                      // loc_409FD: the actor tile
    const int count = (wc == 0x11) ? 6 : 3;      // var_C
    int dir;
    if (wc == 0x11) {
        dir = u.facing;                          // var_8 = [+63h]
    } else if ((u.facing & 1) == 0) {
        dir = (u.x < tx) ? 3 : 1;                // loc_40A50: compare x
    } else {
        dir = (u.y < ty) ? 0 : 2;                // loc_40A68: compare y
    }
    auto step_dir = [&](int& px, int& py) {      // sub_49ABC
        switch (dir & 3) {
            case 0: py += 1; break;
            case 1: px -= 1; break;
            case 2: py -= 1; break;
            default: px += 1; break;
        }
    };
    // loc_40A80: wc 12h steps once at 40A91 and again at 40AA0; wc 11h jumps straight to
    // 40AA0, so it takes a single step before the loop.
    if (wc != 0x11) step_dir(cx, cy);            // 40A91
    step_dir(cx, cy);                            // 40AA0
    int best = -1;
    int bx = 0, by = 0;
    bool found = false;
    for (int i = 0; i < count; ++i) {            // loc_40B8F
        step_dir(cx, cy);                        // loc_40AAC (sub_49ABC)
        if (grid_read(cx, cy) != 1) continue;    // sub_13CBD; skip unpainted cells
        list.clear();                            // mov word ptr dword_F0B9C+2, 0
        dia_init(cx, cy, 1);
        while (dia_next(x, y)) add_by_army(x, y, u.army);
        if (best >= (int)list.size()) continue;  // cmp di, dword_F0B9C+2 / jge
        best = (int)list.size();
        bx = cx;
        by = cy;
        found = true;
        // 40B32..40B87 clears and re-walks the same diamond; sub_1A1F8 dedupes by unit, so
        // the second pass cannot change the list.
    }
    list.clear();
    if (found) {
        dia_init(bx, by, 1);                     // 40BC1: final collection at the kept centre
        while (dia_next(x, y)) add_by_army(x, y, u.army);
    }
    out_x = bx;
    out_y = by;
    have = found;
}

// sub_40BFA wc 10h: sub_1AC08(actor, r) + sub_1AC59/sub_1A1F8 on every cell. Unlike the
// player sub_1D124 wc10 arm there is no sub_49B01 distance filter, so adjacent hostiles are
// included.
void Range::collect_diamond_40bfa(const Unit& u, int r) {
    int x, y;
    dia_init(u.x, u.y, r);                       // sub_1AC08
    while (dia_next(x, y)) add_by_army(x, y, u.army);   // sub_1AC59 + sub_1A1F8
}

// ---- sub_1D124 ----
int Range::collect_targets(const Unit& u) {
    return collect_targets_impl(u, u.facing, u.facing);
}

// sub_3EE2B: 1D124(actor, x, y, dir) with only the facing argument replaced. The kind-6
// adjustment reads the unit's [+63h] as in the original, so kind6_facing is passed apart.
int Range::collect_targets_dir(const Unit& u, int dir) {
    return collect_targets_impl(u, dir & 3, u.facing);
}

int Range::collect_targets_impl(const Unit& u, int facing_arg, int kind6_facing) {
    list.clear();
    int facing2;
    if (env_.map_kind == 6) {
        facing2 = (kind6_facing == 0 || kind6_facing == 2) ? (uint8_t)(facing_arg + 1) : facing_arg;
    } else {
        facing2 = facing_arg;
    }
    const Pt ft = front_tile(u, facing2);
    int16_t x = (int16_t)ft.x, y = (int16_t)ft.y;
    const int bl = u.weapon_class & 0xFF;
    bucket_base(u.x, u.y);                                  // sub_1A2D7(unit position)

    int cx_, cy_;
    auto fin = [&]() { return (int)list.size(); };

    switch (bl) {
        case 0: case 1: case 2:
            rect_init(x, y, 1, facing2, 1);
            rect_next(cx_, cy_);
            add_by_actor(cx_, cy_, u);
            return fin();
        case 3:
            rect_init(x, y, 1, facing2, 2);
            while (rect_next(cx_, cy_)) {
                if (!bucket_ok(cx_, cy_)) continue;
                add_by_actor(cx_, cy_, u);
            }
            return fin();
        case 4:
            tri3_init(x, y, facing2);
            while (tri3_next(cx_, cy_)) add_by_actor(cx_, cy_, u);
            return fin();
        case 5:
            set_los_mode(u.army, 1, 1);
            clear_grid();
            los(x, y, facing_arg, 1, los_range(u));
            return fin();
        case 6: case 7: case 8: case 9: case 0x0D:
            rect_init(x, y, 2, facing_arg, (bl == 8 || bl == 0x0D) ? 3 : 2);
            while (rect_next(cx_, cy_)) add_by_army(cx_, cy_, u.army);
            return fin();
        case 0x0B: case 0x0C:
            set_los_mode(u.army, 1, 1);
            line_scan(x, y, facing_arg, 2, bl == 0x0B ? 9 : 7);
            return fin();
        case 0x0E:
            rect_init(x, y, 2, u.facing, 2);
            while (rect_next(cx_, cy_)) add_by_army(cx_, cy_, u.army);
            return fin();
        case 0x0F: case 0x10: {
            int cxp, cyp, r;
            if (bl == 0x10) { cxp = u.x; cyp = u.y; r = 3; }
            else if (u.cls == 0x8C || u.cls == 0x8D) { cxp = x; cyp = y; r = 4; }
            else { cxp = u.x; cyp = u.y; r = 4; }
            dia_init(cxp, cyp, r);
            while (dia_next(cx_, cy_)) {
                const int d = abs16((int16_t)w16(u.x - cx_)) + abs16((int16_t)w16(u.y - cy_));  // sub_49B01
                if (d <= 1) continue;
                add_by_army(cx_, cy_, u.army);
            }
            return fin();
        }
        case 0x11: {
            int16_t px = x, py = y;
            step(px, py, u.facing);
            rect_init(px, py, 3, u.facing, 7);
            while (rect_next(cx_, cy_)) add_by_army(cx_, cy_, u.army);
            return fin();
        }
        case 0x12: {
            for (int pass = 0; pass < 2; ++pass) {
                int16_t px = w16(u.x), py = w16(u.y);
                const int dir = (pass == 0) ? ((u.facing + 1) & 3) : ((u.facing + 3) & 3);
                step(px, py, dir);
                rect_init(px, py, 1, dir, 5);
                rect_next(cx_, cy_);                        // skip the first two tiles
                rect_next(cx_, cy_);
                while (rect_next(cx_, cy_)) add_by_army(cx_, cy_, u.army);
            }
            return fin();
        }
        case 0x13: {
            int16_t px = w16(u.x), py = w16(u.y);
            step(px, py, facing2);
            rect_init(px, py, 1, facing2, 5);
            while (rect_next(cx_, cy_)) add_by_army(cx_, cy_, u.army);
            return fin();
        }
        default:
            return fin();                                    // 0Ah and 14h+: no targets
    }
}

// ---- sub_1CC09 ----
void Range::mark_range(const Unit& u) {
    const int facing_arg = u.facing;
    int facing2;
    if (env_.map_kind == 6) facing2 = (u.facing == 0 || u.facing == 2) ? (uint8_t)(facing_arg + 1) : facing_arg;
    else facing2 = facing_arg;
    const Pt ft = front_tile(u, facing2);
    int16_t x = (int16_t)ft.x, y = (int16_t)ft.y;
    const int dl = u.weapon_class & 0xFF;
    clear_grid();
    int cx_, cy_;
    auto mark_all_rect = [&]() { while (rect_next(cx_, cy_)) grid_write(cx_, cy_, 1); };

    if (dl >= 0x14) return;
    if (dl <= 3) {
        rect_init(x, y, 1, facing2, dl == 3 ? 2 : 1);
        mark_all_rect();
    } else if (dl == 4) {
        tri3_init(x, y, facing2);
        while (tri3_next(cx_, cy_)) grid_write(cx_, cy_, 1);
    } else if (dl == 5) {
        clear_grid();
        set_los_mode(u.army, 1, 0);
        los(x, y, facing_arg, 1, los_range(u));
    } else if (dl <= 9 || dl == 0x0D) {
        rect_init(x, y, 2, facing_arg, (dl == 8 || dl == 0x0D) ? 3 : 2);
        mark_all_rect();
    } else if (dl == 0x0A) {
        // Nothing to paint
    } else if (dl == 0x0B || dl == 0x0C) {
        clear_grid();
        set_los_mode(u.army, 1, 0);
        line_scan(x, y, facing_arg, 2, dl == 0x0B ? 9 : 7);
    } else if (dl == 0x0E) {
        rect_init(x, y, 2, facing_arg, 2);
        mark_all_rect();
    } else if (dl == 0x0F || dl == 0x10) {
        int cxp, cyp, r;
        if (dl == 0x10) { cxp = u.x; cyp = u.y; r = 3; }
        else if (u.cls == 0x8C || u.cls == 0x8D) { cxp = x; cyp = y; r = 4; }
        else { cxp = u.x; cyp = u.y; r = 4; }
        dia_init(cxp, cyp, r);
        while (dia_next(cx_, cy_)) grid_write(cx_, cy_, 1);
        if (dl != 0x10) {
            dia_init(u.x, u.y, 1);
            while (dia_next(cx_, cy_)) grid_write(cx_, cy_, -1);
        }
    } else if (dl == 0x11) {
        int16_t px = x, py = y;
        step(px, py, u.facing);
        rect_init(px, py, 1, u.facing, 7);
        mark_all_rect();
    } else if (dl == 0x12) {
        for (int pass = 0; pass < 2; ++pass) {
            int16_t px = w16(u.x), py = w16(u.y);
            const int dir = (pass == 0) ? ((u.facing + 1) & 3) : ((u.facing + 3) & 3);
            step(px, py, dir);
            rect_init(px, py, 1, dir, 5);
            rect_next(cx_, cy_);
            rect_next(cx_, cy_);
            mark_all_rect();
        }
    } else if (dl == 0x13) {
        int16_t px = w16(u.x), py = w16(u.y);
        step(px, py, facing2);
        rect_init(px, py, 1, facing2, 5);
        mark_all_rect();
    }
}

}  // namespace g2range

namespace g2range {

void Range::area_diamond(const Unit& u, int x, int y, int r) {
    clear_grid();
    list.clear();
    dia_init(x, y, r);
    int cx, cy;
    while (dia_next(cx, cy)) {
        grid_write(cx, cy, r);
        add_by_army(cx, cy, u.army);
    }
}

void Range::collect_block2x2(const Unit& u, int cx, int cy) {
    list.clear();
    rect_init(cx, cy, 2, 0, -2);
    int x, y;
    while (rect_next(x, y)) add_by_army(x, y, u.army);
}

std::vector<Range::Pt> Range::tri3_tiles(int x, int y, int facing) {
    std::vector<Pt> out;
    tri3_init(x, y, facing);
    int cx, cy;
    for (int i = 0; i < 3 && tri3_next(cx, cy); ++i) out.push_back({cx, cy});
    return out;
}

}  // namespace g2range
