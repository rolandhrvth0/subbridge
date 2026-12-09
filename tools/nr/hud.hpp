// The Game View's on-picture HUD and toasts: drawn on the CPU with FreeType (the app's own Inter font) into
// premultiplied RGBA8, only when their text changes (a few times a second at most); post.comp blends them in.
#pragma once
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace hud {

struct Col { float r, g, b, a; };
constexpr Col BG{0.055f, 0.063f, 0.082f, 0.86f};
constexpr Col EDGE{1, 1, 1, 0.10f};
constexpr Col TITLE{1, 1, 1, 1};
constexpr Col LABEL{0.62f, 0.66f, 0.73f, 1};
constexpr Col VALUE{0.93f, 0.95f, 0.98f, 1};
constexpr Col ON{0.36f, 0.86f, 0.56f, 1};
constexpr Col WARN{0.98f, 0.76f, 0.33f, 1};
constexpr Col DIM{0.45f, 0.49f, 0.56f, 1};
constexpr Col ACCENT{0.42f, 0.62f, 1.0f, 1};

struct Canvas {
    int w = 0, h = 0;
    std::vector<float> px;      // premultiplied r g b a
    void reset(int W, int H) { w = W; h = H; px.assign(size_t(w) * h * 4, 0.0f); }
    void over(int x, int y, Col c, float cov) {
        if (x < 0 || y < 0 || x >= w || y >= h || cov <= 0) return;
        const float a = c.a * std::min(cov, 1.0f);
        float* d = &px[(size_t(y) * w + x) * 4];
        d[0] = c.r * a + d[0] * (1 - a); d[1] = c.g * a + d[1] * (1 - a);
        d[2] = c.b * a + d[2] * (1 - a); d[3] = a + d[3] * (1 - a);
    }
    // rounded rectangle, anti-aliased edge
    void rrect(float x, float y, float W, float H, float r, Col c) {
        for (int j = int(y); j < int(std::ceil(y + H)); ++j)
            for (int i = int(x); i < int(std::ceil(x + W)); ++i) {
                const float px_ = i + 0.5f, py = j + 0.5f;
                const float qx = std::max(std::abs(px_ - (x + W / 2)) - (W / 2 - r), 0.0f);
                const float qy = std::max(std::abs(py - (y + H / 2)) - (H / 2 - r), 0.0f);
                const float dist = std::sqrt(qx * qx + qy * qy) - r;
                over(i, j, c, std::clamp(0.5f - dist, 0.0f, 1.0f));
            }
    }
    void pack(uint32_t* out) const {
        for (size_t i = 0, n = size_t(w) * h; i < n; ++i) {
            auto b = [&](int k) { return uint32_t(std::lround(std::clamp(px[i * 4 + k], 0.0f, 1.0f) * 255)); };
            out[i] = b(0) | b(1) << 8 | b(2) << 16 | b(3) << 24;
        }
    }
};

class Text {
public:
    bool ok = false;
    bool init(const std::string& font, int px) {
        if (FT_Init_FreeType(&lib)) return false;
        for (int k = 0; k < 2; ++k) {
            if (FT_New_Face(lib, font.c_str(), 0, &face[k])) return false;
            FT_Set_Pixel_Sizes(face[k], 0, k ? px : px);
            FT_MM_Var* mm = nullptr;                     // variable font: regular / semibold
            if (FT_Get_MM_Var(face[k], &mm) == 0 && mm) {
                std::vector<FT_Fixed> co(mm->num_axis);
                for (FT_UInt a = 0; a < mm->num_axis; ++a) {
                    co[a] = mm->axis[a].def;
                    if (mm->axis[a].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) co[a] = (k ? 620 : 430) * 65536;
                }
                FT_Set_Var_Design_Coordinates(face[k], mm->num_axis, co.data());
                FT_Done_MM_Var(lib, mm);
            }
        }
        size = px; ok = true; return true;
    }
    void resize(int px) { for (auto f : face) if (f) FT_Set_Pixel_Sizes(f, 0, px); size = px; }
    ~Text() { for (auto f : face) if (f) FT_Done_Face(f); if (lib) FT_Done_FreeType(lib); }
    int size = 16;
    // UTF-8 -> code points
    static std::vector<uint32_t> cps(const std::string& s) {
        std::vector<uint32_t> o;
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = s[i];
            uint32_t cp; int n;
            if (c < 0x80) { cp = c; n = 1; } else if ((c >> 5) == 6) { cp = c & 31; n = 2; }
            else if ((c >> 4) == 14) { cp = c & 15; n = 3; } else { cp = c & 7; n = 4; }
            for (int k = 1; k < n && i + k < s.size(); ++k) cp = cp << 6 | (s[i + k] & 63);
            o.push_back(cp); i += n;
        }
        return o;
    }
    int width(const std::string& s, bool bold = false) {
        int x = 0;
        for (uint32_t cp : cps(s))
            if (!FT_Load_Char(face[bold], cp, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT)) x += face[bold]->glyph->advance.x >> 6;
        return x;
    }
    int draw(Canvas& cv, int x, int base, const std::string& s, Col c, bool bold = false) {
        for (uint32_t cp : cps(s)) {
            if (FT_Load_Char(face[bold], cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)) continue;
            const FT_GlyphSlot g = face[bold]->glyph;
            const FT_Bitmap& bm = g->bitmap;
            for (unsigned j = 0; j < bm.rows; ++j)
                for (unsigned i = 0; i < bm.width; ++i)
                    cv.over(x + g->bitmap_left + int(i), base - g->bitmap_top + int(j), c,
                            bm.buffer[j * bm.pitch + i] / 255.0f);
            x += g->advance.x >> 6;
        }
        return x;
    }
    int ascent(bool bold = false) const { return face[bold]->size->metrics.ascender >> 6; }
private:
    FT_Library lib{};
    FT_Face face[2]{};
};

// One row of the panel: label on the left, value in the middle, an optional key hint chip on the right.
struct Row { std::string label, value; Col vcol = VALUE; std::string key; bool rule_before = false; };

// The panel: title + rows. Returns the canvas (premultiplied).
inline void panel(Text& t, Canvas& cv, const std::string& title, const std::string& title_key,
                  const std::vector<Row>& rows, float s) {
    const int pad = int(18 * s), rowh = int(t.size * 1.75f), w = int(440 * s);
    const int keyw = int(t.size * 1.9f);
    int h = pad * 2 + int(t.size * 2.1f);
    for (auto& r : rows) h += rowh + (r.rule_before ? int(12 * s) : 0);
    cv.reset(w, h);
    cv.rrect(0, 0, float(w), float(h), 12 * s, BG);
    int y = pad + t.ascent(true);
    t.draw(cv, pad, y, title, TITLE, true);
    if (!title_key.empty()) {
        const int kx = w - pad - keyw;
        cv.rrect(float(kx), float(y - t.ascent() + 1), float(keyw), float(t.size * 1.25f), 5 * s, {1, 1, 1, 0.10f});
        const int tw = t.width(title_key, true);
        t.draw(cv, kx + (keyw - tw) / 2, y, title_key, LABEL, true);
    }
    y += int(t.size * 2.1f) - t.ascent(true) + t.ascent();
    const int vx = pad + int(170 * s);
    for (auto& r : rows) {
        if (r.rule_before) {      // halfway between the last row's descenders and this row's capitals
            const int g = int(12 * s);
            const int ry = y - rowh + int(t.size * 0.3f) + (rowh + g - int(t.size * 0.3f) - t.ascent()) / 2;
            for (int i = pad; i < w - pad; ++i) cv.over(i, ry, EDGE, 1.0f);
            y += g;
        }
        t.draw(cv, pad, y, r.label, LABEL);
        t.draw(cv, vx, y, r.value, r.vcol, true);
        if (!r.key.empty()) {
            const int kx = w - pad - keyw;
            cv.rrect(float(kx), float(y - t.ascent() + 1), float(keyw), float(t.size * 1.25f), 5 * s, {1, 1, 1, 0.10f});
            const int tw = t.width(r.key, true);
            t.draw(cv, kx + (keyw - tw) / 2, y, r.key, LABEL, true);
        }
        y += rowh;
    }
}

// A toast: "Label  Value" centred in a pill.
inline void toast(Text& t, Canvas& cv, const std::string& label, const std::string& value, Col vcol, float s) {
    const int pad = int(22 * s), gap = int(12 * s);
    const int lw = t.width(label), vw = t.width(value, true);
    const int w = pad * 2 + lw + gap + vw, h = int(t.size * 2.6f);
    cv.reset(w, h);
    cv.rrect(0, 0, float(w), float(h), h / 2.0f, BG);
    const int base = (h + t.ascent()) / 2 - int(2 * s);
    int x = t.draw(cv, pad, base, label, LABEL);
    t.draw(cv, x + gap, base, value, vcol, true);
}

}  // namespace hud
