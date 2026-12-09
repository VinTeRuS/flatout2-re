// On-screen touch controls drawn with the game's own art. The textures (menu_bars, pc_buttons, ingame_menuitems,
// a font) are read at run time from the player's archives (bfs.h) and uploaded as DXT3 textures; nothing of the
// game is stored in the repo or the APK. Java (TouchControls) owns the layout and sends a list of control
// descriptors (TouchControls.nativeOverlay); this file draws them in the last step before Present, between a
// state-block capture and apply so the game's device state is untouched. If any asset is missing the state is
// "failed" and Java keeps drawing the controls itself.
//
// Descriptor (8 floats): kind, id, cx, cy, hw, hh, pressed, alpha; the list starts with the view width and height.
//   kind 0 pill button (id: label), 1 key icon (id 0 Enter, 1 Esc), 2 arrow key (id 1 up 2 down 3 left 4 right),
//   3 steering pad (id 0 left, 1 right).
// FO2RE_OVERLAY_TEST=1 feeds a test layout (desktop, no Java).
#include <SDL2/SDL.h>
#include <d3d9.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#ifdef __ANDROID__
#include <jni.h>
#endif

#include "bfs.h"
#include "guest.h"

namespace native {
bool PresentRect(int* x, int* y, int* w, int* h);  // user32.cpp

namespace {

constexpr int kMaxCtl = 32, kStride = 8;
struct Ctl {
    float kind, id, cx, cy, hw, hh, pressed, alpha;
};
std::mutex g_mu;
Ctl g_ctl[kMaxCtl];
int g_count = 0;
float g_view_w = 0, g_view_h = 0;
std::atomic<int> g_state{-1};  // -1 not tried, 0 failed, 1 ready

struct Tex {
    IDirect3DTexture9* t = nullptr;
    float w = 1, h = 1;
};
struct Glyph {
    float u0, v0, u1, v1;
    int16_t a, w, adv, d;
};
struct Font {
    Tex tex;
    uint16_t map[577];
    std::vector<Glyph> glyphs;
    float line = 50;
};
struct R {
    float x = 0, y = 0, w = 0, h = 0;  // in texture pixels
};

Tex g_bars, g_keys, g_items;
Font g_font;
R r_bar_band, r_pill, r_window, r_enter, r_esc, r_left, r_right;
IDirect3DStateBlock9* g_sb = nullptr;

struct Vtx {
    float x, y, z, rhw;
    DWORD col;
    float u, v;
};
constexpr int kMaxVtx = 6 * 700;
Vtx g_v[kMaxVtx];
int g_nv = 0;
Tex* g_cur = nullptr;
IDirect3DDevice9* g_dev = nullptr;

// ---- loading ----
bool LoadDds(IDirect3DDevice9* dev, const char* path, Tex& out, std::string* bed = nullptr) {
    std::vector<uint8_t> d;
    if (!BfsRead(path, d) || d.size() < 128 || memcmp(d.data(), "DDS ", 4) != 0) return false;
    uint32_t h, w, fourcc;
    memcpy(&h, &d[12], 4);
    memcpy(&w, &d[16], 4);
    memcpy(&fourcc, &d[84], 4);
    D3DFORMAT fmt;
    uint32_t block;
    if (fourcc == MAKEFOURCC('D', 'X', 'T', '3')) fmt = D3DFMT_DXT3, block = 16;
    else if (fourcc == MAKEFOURCC('D', 'X', 'T', '5')) fmt = D3DFMT_DXT5, block = 16;
    else if (fourcc == MAKEFOURCC('D', 'X', 'T', '1')) fmt = D3DFMT_DXT1, block = 8;
    else return false;
    const size_t size = size_t(w / 4) * (h / 4) * block;
    if (w < 4 || h < 4 || d.size() < 128 + size) return false;
    IDirect3DTexture9* t = nullptr;
    if (FAILED(dev->CreateTexture(w, h, 1, 0, fmt, D3DPOOL_MANAGED, &t, nullptr)) || !t) return false;
    D3DLOCKED_RECT lr;
    if (FAILED(t->LockRect(0, &lr, nullptr, 0))) {
        t->Release();
        return false;
    }
    const size_t row = size_t(w / 4) * block;
    for (uint32_t y = 0; y < h / 4; ++y) memcpy(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch, &d[128 + y * row], row);
    t->UnlockRect(0);
    out.t = t;
    out.w = float(w);
    out.h = float(h);
    (void)bed;
    return true;
}

bool LoadText(const char* path, std::string& out) {
    std::vector<uint8_t> d;
    if (!BfsRead(path, d)) return false;
    out.assign(d.begin(), d.end());
    return true;
}

// `name = { a, b, c, d }` in a .bed table (whole-word name), n numbers.
bool BedNums(const std::string& s, const char* name, float* v, int n) {
    size_t len = strlen(name);
    for (size_t p = s.find(name); p != std::string::npos; p = s.find(name, p + 1)) {
        if (p > 0 && (isalnum(uint8_t(s[p - 1])) || s[p - 1] == '_')) continue;
        size_t q = p + len;
        while (q < s.size() && (s[q] == ' ' || s[q] == '\t')) ++q;
        if (q >= s.size() || s[q] != '=') continue;
        ++q;
        while (q < s.size() && isspace(uint8_t(s[q]))) ++q;
        if (q >= s.size() || s[q] != '{') continue;
        ++q;
        const char* c = s.c_str() + q;
        for (int i = 0; i < n; ++i) {
            char* e;
            v[i] = strtof(c, &e);
            if (e == c) return false;
            c = e;
            while (*c == ',' || *c == ' ' || *c == '\t') ++c;
        }
        return true;
    }
    return false;
}

// A named rect of a .bed, scaled from the table's size to the texture.
bool BedRect(const std::string& bed, const char* sizename, const Tex& tex, const char* name, R& r) {
    float sz[2], v[4];
    if (!BedNums(bed, sizename, sz, 2) || !BedNums(bed, name, v, 4) || sz[0] <= 0) return false;
    float s = tex.w / sz[0];
    r = {v[0] * s, v[1] * s, v[2] * s, v[3] * s};
    return true;
}

bool LoadFont(IDirect3DDevice9* dev, const char* base, Font& f) {
    std::vector<uint8_t> d;
    std::string abc = std::string(base) + ".abc", dds = std::string(base) + ".dds";
    if (!BfsRead(abc.c_str(), d) || d.size() < 24 + 577 * 2 + 4) return false;
    uint32_t ver, count, cells;
    memcpy(&ver, &d[0], 4);
    memcpy(&f.line, &d[4], 4);
    memcpy(&count, &d[20], 4);
    if (count != 577) return false;
    memcpy(f.map, &d[24], 577 * 2);
    const size_t o = 24 + 577 * 2;
    memcpy(&cells, &d[o], 4);
    if (cells == 0 || d.size() < o + 4 + size_t(cells) * 24) return false;
    f.glyphs.resize(cells);
    for (uint32_t i = 0; i < cells; ++i) {
        const uint8_t* p = &d[o + 4 + size_t(i) * 24];
        memcpy(&f.glyphs[i].u0, p, 16);
        memcpy(&f.glyphs[i].a, p + 16, 8);
    }
    return LoadDds(dev, dds.c_str(), f.tex);
}

bool LoadAll(IDirect3DDevice9* dev) {
    std::string bed_bars, bed_keys, bed_items;
    if (!LoadText("data/menu/menu_bars.bed", bed_bars) || !LoadText("data/menu/pc_buttons.bed", bed_keys) ||
        !LoadText("data/menu/ingame_menuitems.bed", bed_items))
        return false;
    if (!LoadDds(dev, "data/menu/menu_bars.dds", g_bars) || !LoadDds(dev, "data/menu/pc_buttons.dds", g_keys) ||
        !LoadDds(dev, "data/menu/ingame_menuitems.dds", g_items))
        return false;
    if (!BedRect(bed_keys, "pc_buttons_size", g_keys, "enter_btn", r_enter) ||
        !BedRect(bed_keys, "pc_buttons_size", g_keys, "esc_btn", r_esc) ||
        !BedRect(bed_keys, "pc_buttons_size", g_keys, "l_arrow_btn", r_left) ||
        !BedRect(bed_keys, "pc_buttons_size", g_keys, "r_arrow_btn", r_right) ||
        !BedRect(bed_items, "ingame_menuitems_size", g_items, "balk", r_pill) ||
        !BedRect(bed_items, "ingame_menuitems_size", g_items, "ingame_window", r_window) ||
        !BedRect(bed_bars, "menu_bars_size", g_bars, "menu_bar_bottom", r_bar_band))
        return false;
    if (!LoadFont(dev, "data/global/fonts/tradegothic_lt_bugbear_20", g_font)) return false;
    return SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &g_sb)) && g_sb;
}

// ---- drawing ----
void Flush() {
    if (g_nv == 0 || !g_cur) return;
    g_dev->SetTexture(0, g_cur->t);
    g_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, g_nv / 3, g_v, sizeof(Vtx));
    g_nv = 0;
}

inline DWORD Col(float r, float g, float b, float a) {
    auto c = [](float v) { return DWORD(std::lround(std::fmax(0.f, std::fmin(1.f, v)) * 255.f)); };
    return c(a) << 24 | c(r) << 16 | c(g) << 8 | c(b);
}

// A textured quad: destination corners (TL, TR, BR, BL) and a source rect in texture pixels, the source rotated by
// `rot` quarter turns clockwise.
void Quad(Tex& t, const float (*p)[2], float sx, float sy, float sw, float sh, int rot, DWORD col) {
    if (g_cur != &t) {
        Flush();
        g_cur = &t;
    }
    if (g_nv + 6 > kMaxVtx) Flush();
    float us[4] = {sx / t.w, (sx + sw) / t.w, (sx + sw) / t.w, sx / t.w};
    float vs[4] = {sy / t.h, sy / t.h, (sy + sh) / t.h, (sy + sh) / t.h};
    Vtx q[4];
    for (int k = 0; k < 4; ++k) {
        int s = (k - rot + 4) & 3;
        q[k] = {p[k][0] - 0.5f, p[k][1] - 0.5f, 0.f, 1.f, col, us[s], vs[s]};
    }
    static const int idx[6] = {0, 1, 2, 0, 2, 3};
    for (int i : idx) g_v[g_nv++] = q[i];
}

void Rect(Tex& t, float x0, float y0, float x1, float y1, float sx, float sy, float sw, float sh, DWORD col,
        int rot = 0) {
    const float p[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    Quad(t, p, sx, sy, sw, sh, rot, col);
}

// The game's rounded orange-bordered bar (ingame_menuitems "balk") as a pill of any width: two round caps and a
// stretched middle.
void Pill(float cx, float cy, float hw, float hh, DWORD col) {
    const R& r = r_pill;
    float cap = std::fmin(hh, hw);  // a cap is as wide as half the height
    float x0 = cx - hw, x1 = cx + hw, y0 = cy - hh, y1 = cy + hh;
    float cs = r.h / 2;  // cap width in the texture
    Rect(g_items, x0, y0, x0 + cap, y1, r.x, r.y, cs, r.h, col);
    Rect(g_items, x0 + cap, y0, x1 - cap, y1, r.x + cs, r.y, r.w - 2 * cs, r.h, col);
    Rect(g_items, x1 - cap, y0, x1, y1, r.x + r.w - cs, r.y, cs, r.h, col);
}

// The game's window frame (gold border, flat body) as a 9-slice.
void Panel(float x0, float y0, float x1, float y1, float corner, DWORD col, DWORD ring) {
    // The window's body without its title pill (the texture is 512 wide, the rect measured on it).
    const float k = g_items.w / 512;
    const R r = {r_window.x + 16 * k, r_window.y + 54 * k, 488 * k, 266 * k};
    const float cs = 24 * k;  // corner size in the texture
    float xs[4] = {x0, x0 + corner, x1 - corner, x1}, ys[4] = {y0, y0 + corner, y1 - corner, y1};
    float us[4] = {r.x, r.x + cs, r.x + r.w - cs, r.x + r.w}, vs[4] = {r.y, r.y + cs, r.y + r.h - cs, r.y + r.h};
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i)
            Rect(g_items, xs[i], ys[j], xs[i + 1], ys[j + 1], us[i], vs[j], us[i + 1] - us[i], vs[j + 1] - vs[j], i == 1 && j == 1 ? col : ring);
}

// Hazard stripes (the menu bars' yellow and black band), tiled along x.
void Stripes(float x0, float y0, float x1, float y1, DWORD col) {
    const R& r = r_bar_band;
    // A seamless run of the band: columns 20..20+158*4 (the stripe period is 158 texels), rows inside the border.
    (void)r;
    const float period = 158, srcx = 20, srcy = 154, srch = 94;
    float sc = (y1 - y0) / srch, tile = period * sc;
    for (float x = x0; x < x1; x += tile) {
        float w = std::fmin(tile, x1 - x);
        Rect(g_bars, x, y0, x + w, y1, srcx, srcy, w / sc, srch, col);
    }
}

float TextWidth(const char* s, float sc) {
    float w = 0;
    for (; *s; ++s) w += g_font.glyphs[g_font.map[uint8_t(*s)] - 1].adv * sc;
    return w;
}

void Text(const char* s, float cx, float cy, float height, DWORD col) {
    const float sc = height / g_font.line;
    float pen = cx - TextWidth(s, sc) / 2;
    for (; *s; ++s) {
        const Glyph& g = g_font.glyphs[g_font.map[uint8_t(*s)] - 1];
        float w = (g.u1 - g.u0) * g_font.tex.w, h = (g.v1 - g.v0) * g_font.tex.h;
        float x = pen - g.a * sc, y = cy - height / 2 + g.d * sc;
        if (*s != ' ') Rect(g_font.tex, x, y, x + w * sc, y + h * sc, g.u0 * g_font.tex.w, g.v0 * g_font.tex.h, w, h, col);
        pen += g.adv * sc;
    }
}

const char* kLabels[] = {"GAS", "BRAKE", "NITRO", "HAND", "PAUSE", "RESET", "CAM", "LOOK"};

void DrawCtl(const Ctl& c, float sx, float ox, float oy) {
    const float cx = ox + c.cx * sx, cy = oy + c.cy * sx, hw = c.hw * sx, hh = c.hh * sx;
    const bool down = c.pressed > 0.5f;
    const float a = c.alpha;
    const int kind = int(c.kind), id = int(c.id);
    if (kind == 0) {  // pill button
        float h = hh * 0.62f, w = hw * 1.0f;
        if (down) Pill(cx, cy, w * 1.08f, h * 1.14f, Col(1.0f, 0.5f, 0.05f, 0.45f * a));
        Pill(cx, cy, w, h, down ? Col(1.0f, 0.62f, 0.2f, a) : Col(0.72f, 0.72f, 0.72f, 0.92f * a));
        const char* label = kLabels[id & 7];
        float th = h * 1.05f;
        float maxw = w * 1.45f, tw = TextWidth(label, th / g_font.line);
        if (tw > maxw) th *= maxw / tw;
        Text(label, cx, cy, th, down ? Col(1, 1, 0.85f, a) : Col(1, 1, 1, a));
    } else if (kind == 1) {  // key icon
        const R& r = id == 0 ? r_enter : r_esc;
        float s = hw * 1.7f / r.w;
        DWORD col = down ? Col(1.0f, 0.62f, 0.2f, a) : Col(1, 1, 1, a);
        float w = r.w * s / 2, h = r.h * s / 2;
        if (down) Rect(g_keys, cx - w * 1.15f, cy - h * 1.15f, cx + w * 1.15f, cy + h * 1.15f, r.x, r.y, r.w, r.h, Col(1.0f, 0.5f, 0.05f, 0.5f * a));
        Rect(g_keys, cx - w, cy - h, cx + w, cy + h, r.x, r.y, r.w, r.h, col);
    } else if (kind == 2) {  // arrow key
        const R& r = id == 3 ? r_left : r_right;
        int rot = id == 2 ? 1 : id == 1 ? 3 : 0;
        float half = hw * 0.95f;
        DWORD col = down ? Col(1.0f, 0.62f, 0.2f, a) : Col(1, 1, 1, a);
        if (down) Rect(g_keys, cx - half * 1.15f, cy - half * 1.15f, cx + half * 1.15f, cy + half * 1.15f, r.x, r.y, r.w, r.h, Col(1.0f, 0.5f, 0.05f, 0.5f * a), rot);
        Rect(g_keys, cx - half, cy - half, cx + half, cy + half, r.x, r.y, r.w, r.h, col, rot);
    } else {  // steering pad
        const float x0 = cx - hw, x1 = cx + hw, y0 = cy - hh, y1 = cy + hh, corner = std::fmin(hw, hh) * 0.2f;
        Panel(x0, y0, x1, y1, corner, down ? Col(0.9f, 0.4f, 0.05f, 0.55f * a) : Col(0.1f, 0.1f, 0.1f, 0.4f * a),
                down ? Col(1.0f, 0.62f, 0.2f, a) : Col(1, 1, 1, 0.9f * a));
        float bw = corner * 0.55f, sh = std::fmin(hh * 0.12f, 34 * sx / 2);
        Stripes(x0 + bw, y0 + bw, x1 - bw, y0 + bw + sh, Col(1, 1, 1, (down ? 1.0f : 0.8f) * a));
        Stripes(x0 + bw, y1 - bw - sh, x1 - bw, y1 - bw, Col(1, 1, 1, (down ? 1.0f : 0.8f) * a));
        const R& r = id == 0 ? r_left : r_right;
        float half = std::fmin(hw, hh) * 0.5f;
        Rect(g_keys, cx - half, cy - half, cx + half, cy + half, r.x, r.y, r.w, r.h, down ? Col(1.0f, 0.62f, 0.2f, a) : Col(1, 1, 1, 0.9f * a));
    }
}

// Test layout (desktop): the two layouts of TouchControls at a 1280x720 window, dp = h / 360.
int TestLayout(Ctl* out, float w, float h, bool menu) {
    const float u = h / 360.f;
    int n = 0;
    auto add = [&](int kind, int id, float cx, float cy, float hw, float hh, bool p) {
        out[n++] = {float(kind), float(id), cx, cy, hw, hh, p ? 1.f : 0.f, 0.85f};
    };
    static const bool press = getenv("FO2RE_OVERLAY_PRESS") != nullptr;
    if (menu) {
        add(2, 1, 130 * u, h - 182 * u, 34 * u, 34 * u, false);
        add(2, 2, 130 * u, h - 38 * u, 34 * u, 34 * u, press);
        add(2, 3, 58 * u, h - 110 * u, 34 * u, 34 * u, false);
        add(2, 4, 202 * u, h - 110 * u, 34 * u, 34 * u, false);
        add(1, 0, w - 100 * u, h - 110 * u, 60 * u, 60 * u, false);
        add(1, 1, w - 230 * u, h - 80 * u, 44 * u, 44 * u, press);
    } else {
        const float zw = w * 0.42f, dead = zw * 0.06f, top = h * 0.18f + 6 * u, bot = h - 6 * u;
        add(3, 0, (6 * u + zw / 2 - dead) / 2, (top + bot) / 2, (zw / 2 - dead - 6 * u) / 2, (bot - top) / 2, press);
        add(3, 1, (zw / 2 + dead + zw - 6 * u) / 2, (top + bot) / 2, (zw - 6 * u - zw / 2 - dead) / 2, (bot - top) / 2, false);
        add(0, 0, w - 80 * u, h - 80 * u, 70 * u, 70 * u, press);
        add(0, 1, w - 205 * u, h - 62 * u, 56 * u, 56 * u, false);
        add(0, 2, w - 80 * u, h - 196 * u, 44 * u, 44 * u, false);
        add(0, 3, w - 205 * u, h - 168 * u, 44 * u, 44 * u, false);
        add(0, 4, w - 100 * u, 33 * u, 24 * u, 24 * u, false);
        add(0, 5, w - 160 * u, 33 * u, 24 * u, 24 * u, false);
        add(0, 6, w - 220 * u, 33 * u, 24 * u, 24 * u, false);
        add(0, 7, w - 280 * u, 33 * u, 24 * u, 24 * u, false);
    }
    return n;
}

void SetupState(IDirect3DDevice9* d, float w, float h) {
    D3DVIEWPORT9 vp{0, 0, DWORD(w), DWORD(h), 0.f, 1.f};
    d->SetViewport(&vp);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    d->SetSamplerState(0, D3DSAMP_MAXANISOTROPY, 1);
}

}  // namespace

int OverlayState() { return g_state.load(std::memory_order_relaxed); }

// Called once per frame just before Present.
void OverlayPresent(IDirect3DDevice9* dev) {
    static const bool test = getenv("FO2RE_OVERLAY_TEST") != nullptr;
    int st = g_state.load(std::memory_order_relaxed);
    if (st < 0) {
        g_dev = dev;
        const bool disabled = getenv("FO2RE_OVERLAY_OFF") != nullptr;
        st = !disabled && LoadAll(dev) ? 1 : 0;
        g_state.store(st);
        Log("overlay: %s", st ? "touch controls drawn natively with the game's art"
                              : "game art not available, Java draws the touch controls");
    }
    if (st != 1) return;
    Ctl local[kMaxCtl];
    int n;
    float vw, vh;
    {
        std::lock_guard<std::mutex> l(g_mu);
        n = g_count;
        memcpy(local, g_ctl, sizeof(Ctl) * size_t(n));
        vw = g_view_w;
        vh = g_view_h;
    }
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC desc;
    bb->GetDesc(&desc);
    if (test) {
        vw = float(desc.Width);
        vh = float(desc.Height);
        const char* mode = getenv("FO2RE_OVERLAY_TEST");  // "race" / "menu" force a layout, else follow the game
        n = TestLayout(local, vw, vh, !strcmp(mode, "race") ? false : !strcmp(mode, "menu") ? true : *Ptr<volatile uint32_t>(0x8e5df4) != 0);
    }
    if (n <= 0 || vw <= 0 || vh <= 0) {
        bb->Release();
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    // View pixels -> backbuffer pixels: the frame may be centred in a wider window (user32.cpp PresentRect).
    float ox = 0, oy = 0, sx = float(desc.Width) / vw;
    int bx, by, bw, bh;
    if (!test && PresentRect(&bx, &by, &bw, &bh)) {
        sx = float(desc.Width) / float(bw);
        ox = -float(bx) * sx;
        oy = -float(by) * sx;
    }
    IDirect3DSurface9 *rt = nullptr, *ds = nullptr;
    dev->GetRenderTarget(0, &rt);
    dev->GetDepthStencilSurface(&ds);
    g_sb->Capture();
    if (rt != bb) dev->SetRenderTarget(0, bb);
    SetupState(dev, float(desc.Width), float(desc.Height));
    g_nv = 0;
    g_cur = nullptr;
    for (int i = 0; i < n; ++i) DrawCtl(local[i], sx, ox, oy);
    Flush();
    if (rt && rt != bb) dev->SetRenderTarget(0, rt);
    g_sb->Apply();
    if (rt) rt->Release();
    if (ds) ds->Release();
    bb->Release();
    // Cost, logged every 600 frames.
    static double acc = 0;
    static int frames = 0;
    acc += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (++frames == 600) {
        Log("perf: overlay %.3f ms a frame CPU (%d controls)", acc / frames, n);
        acc = 0;
        frames = 0;
    }
}

}  // namespace native

#ifdef __ANDROID__
extern "C" JNIEXPORT jint JNICALL Java_com_flatout2re_game_TouchControls_nativeOverlayState(JNIEnv*, jclass) {
    return native::OverlayState();
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_flatout2re_game_TouchControls_nativePresentRect(JNIEnv* env, jclass,
        jintArray out) {
    int x, y, w, h;
    if (!native::PresentRect(&x, &y, &w, &h)) return JNI_FALSE;
    jint v[4] = {x, y, w, h};
    env->SetIntArrayRegion(out, 0, 4, v);
    return JNI_TRUE;
}
// data: view width, view height, then n descriptors of 8 floats.
extern "C" JNIEXPORT void JNICALL Java_com_flatout2re_game_TouchControls_nativeOverlay(JNIEnv* env, jclass,
        jfloatArray data, jint count) {
    using namespace native;
    if (count < 0) count = 0;
    if (count > kMaxCtl) count = kMaxCtl;
    float buf[2 + kMaxCtl * kStride];
    if (count > 0) env->GetFloatArrayRegion(data, 0, 2 + count * kStride, buf);
    std::lock_guard<std::mutex> l(g_mu);
    g_count = count;
    if (count > 0) {
        g_view_w = buf[0];
        g_view_h = buf[1];
        memcpy(g_ctl, buf + 2, sizeof(Ctl) * size_t(count));
    }
}
#endif
