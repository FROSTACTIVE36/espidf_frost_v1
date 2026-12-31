#include "aura_face.hpp"
#include "aura_live.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "frost_tune.hpp"

/*
 * FROST Aura eyes and reminder cards.
 *
 * Port of the canvas renderer in the "FROST Aura - Eyes & Reminder
 * Expression Flow" design spec. Poses, keyframe tracks, easing, card
 * illustrations and card text templates follow the spec values. LovyanGFX
 * has no path clipping or canvas transforms, so:
 *   - eyelids are painted over with the background instead of clipped,
 *   - a face rotation moves the eye centres and the lid angle; the eye
 *     shapes themselves stay axis-aligned,
 *   - rotated ellipses in the card art are drawn unrotated.
 */

namespace
{

/* ---------------------------------------------------------------- colour */

struct RGB
{
    uint8_t r, g, b;
};

constexpr RGB hex_rgb(uint32_t h)
{
    return RGB{static_cast<uint8_t>(h >> 16), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
}

constexpr RGB NAVY = hex_rgb(0x041828);
constexpr RGB BODY = hex_rgb(0x0F3A4F);
constexpr RGB MINT = hex_rgb(0x5DCAA5);
constexpr RGB WHITE = hex_rgb(0xFFFFFF);
constexpr RGB PUPIL = hex_rgb(0x041828);
constexpr RGB TEXT_MAIN = hex_rgb(0xEAF7F3);
constexpr RGB TEXT_MUTE = hex_rgb(0x8FB0B8);
constexpr RGB TEXT_DIM = hex_rgb(0x6F8F98);
constexpr RGB SKY = hex_rgb(0x29ABE2);
constexpr RGB ICE = hex_rgb(0x8FD8F5);
constexpr RGB LAVENDER = hex_rgb(0xB49CF2);
constexpr RGB ORANGE = hex_rgb(0xF2A65A);
constexpr RGB YELLOW = hex_rgb(0xF2CF6B);
constexpr RGB INK = hex_rgb(0x0B2234);

uint16_t c565(RGB c)
{
    return static_cast<uint16_t>(((c.r & 0xF8) << 8) | ((c.g & 0xFC) << 3) | (c.b >> 3));
}

RGB mix(RGB a, RGB b, float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return RGB{
        static_cast<uint8_t>(a.r + (b.r - a.r) * t + 0.5f),
        static_cast<uint8_t>(a.g + (b.g - a.g) * t + 0.5f),
        static_cast<uint8_t>(a.b + (b.b - a.b) * t + 0.5f)};
}

/* Colour c at the given alpha over the navy background. */
uint16_t over_bg(RGB c, float alpha)
{
    return c565(mix(NAVY, c, alpha));
}

/* ------------------------------------------------------------ primitives */

struct Pt
{
    float x, y;
};

struct Path
{
    static constexpr int MAX = 128;
    Pt p[MAX];
    int n = 0;

    void move(float x, float y)
    {
        n = 0;
        line(x, y);
    }
    void line(float x, float y)
    {
        if (n < MAX) p[n++] = Pt{x, y};
    }
    void quad(float cx, float cy, float x, float y, int seg = 8)
    {
        const Pt a = p[n - 1];
        for (int i = 1; i <= seg; ++i)
        {
            const float u = static_cast<float>(i) / seg, v = 1.0f - u;
            line(v * v * a.x + 2 * v * u * cx + u * u * x, v * v * a.y + 2 * v * u * cy + u * u * y);
        }
    }
    void cubic(float c1x, float c1y, float c2x, float c2y, float x, float y, int seg = 14)
    {
        const Pt a = p[n - 1];
        for (int i = 1; i <= seg; ++i)
        {
            const float u = static_cast<float>(i) / seg, v = 1.0f - u;
            line(v * v * v * a.x + 3 * v * v * u * c1x + 3 * v * u * u * c2x + u * u * u * x,
                 v * v * v * a.y + 3 * v * v * u * c1y + 3 * v * u * u * c2y + u * u * u * y);
        }
    }
};

/* Even-odd scanline fill of a polygon. */
void fill_poly(lgfx::LovyanGFX& g, const Pt* p, int n, uint16_t col)
{
    if (n < 3) return;
    float ymin = p[0].y, ymax = p[0].y;
    for (int i = 1; i < n; ++i)
    {
        ymin = std::min(ymin, p[i].y);
        ymax = std::max(ymax, p[i].y);
    }
    const int y0 = std::max(0, static_cast<int>(std::floor(ymin)));
    const int y1 = std::min(239, static_cast<int>(std::ceil(ymax)));
    float xs[64];
    for (int y = y0; y <= y1; ++y)
    {
        const float yc = y + 0.5f;
        int k = 0;
        for (int i = 0; i < n; ++i)
        {
            const Pt& a = p[i];
            const Pt& b = p[(i + 1) % n];
            if ((a.y <= yc && b.y > yc) || (b.y <= yc && a.y > yc))
            {
                if (k < 64) xs[k++] = a.x + (yc - a.y) * (b.x - a.x) / (b.y - a.y);
            }
        }
        std::sort(xs, xs + k);
        for (int j = 0; j + 1 < k; j += 2)
        {
            const int xa = static_cast<int>(std::lround(xs[j]));
            const int xb = static_cast<int>(std::lround(xs[j + 1]));
            if (xb > xa) g.drawFastHLine(xa, y, xb - xa, col);
        }
    }
}

void fill_path(lgfx::LovyanGFX& g, const Path& path, uint16_t col)
{
    fill_poly(g, path.p, path.n, col);
}

void stroke_path(lgfx::LovyanGFX& g, const Path& path, bool closed, float width, uint16_t col)
{
    const int segs = closed ? path.n : path.n - 1;
    for (int i = 0; i < segs; ++i)
    {
        const Pt& a = path.p[i];
        const Pt& b = path.p[(i + 1) % path.n];
        g.drawWideLine(std::lround(a.x), std::lround(a.y), std::lround(b.x), std::lround(b.y), width / 2.0f, col);
    }
}

void line_w(lgfx::LovyanGFX& g, float x0, float y0, float x1, float y1, float width, uint16_t col)
{
    g.drawWideLine(std::lround(x0), std::lround(y0), std::lround(x1), std::lround(y1), width / 2.0f, col);
}

void circle(lgfx::LovyanGFX& g, float x, float y, float r, uint16_t col)
{
    if (r < 0.5f)
    {
        g.drawPixel(std::lround(x), std::lround(y), col);
        return;
    }
    g.fillSmoothCircle(std::lround(x), std::lround(y), std::lround(r), col);
}

void ring(lgfx::LovyanGFX& g, float x, float y, float r, float width, uint16_t col)
{
    const int ro = std::lround(r + width / 2.0f);
    const int ri = std::max(0L, std::lround(r - width / 2.0f));
    g.fillArc(std::lround(x), std::lround(y), ro, ri, 0.0f, 360.0f, col);
}

/* Stroked circular arc, canvas angles (0 = 3 o'clock, clockwise), round caps. */
void arc_stroke(lgfx::LovyanGFX& g, float cx, float cy, float r, float width, float a0, float a1, uint16_t col, bool caps = true)
{
    if (a1 <= a0) return;
    while (a0 < 0)
    {
        a0 += 360.0f;
        a1 += 360.0f;
    }
    const int ro = std::lround(r + width / 2.0f);
    const int ri = std::max(0L, std::lround(r - width / 2.0f));
    const int x = std::lround(cx), y = std::lround(cy);
    float s = a0, e = a1;
    while (s < e)
    {
        const float base = std::floor(s / 360.0f) * 360.0f;
        const float seg_end = std::min(e, base + 360.0f);
        g.fillArc(x, y, ro, ri, s - base, seg_end - base, col);
        s = seg_end;
    }
    if (caps)
    {
        const float d2r = 3.14159265f / 180.0f;
        circle(g, cx + std::cos(a0 * d2r) * r, cy + std::sin(a0 * d2r) * r, width / 2.0f, col);
        circle(g, cx + std::cos(a1 * d2r) * r, cy + std::sin(a1 * d2r) * r, width / 2.0f, col);
    }
}

void round_rect(lgfx::LovyanGFX& g, float x, float y, float w, float h, float r, uint16_t col)
{
    r = std::min({r, w / 2.0f, h / 2.0f});
    g.fillSmoothRoundRect(std::lround(x), std::lround(y), std::lround(w), std::lround(h), std::lround(r), col);
}

/* Rounded rect with a stroke of width ~2.5 (outer colour, then inner fill). */
void round_rect_stroked(lgfx::LovyanGFX& g, float x, float y, float w, float h, float r, float sw, uint16_t fill, uint16_t stroke)
{
    const float o = sw / 2.0f;
    round_rect(g, x - o, y - o, w + sw, h + sw, r + o, stroke);
    round_rect(g, x + o, y + o, w - sw, h - sw, std::max(0.0f, r - o), fill);
}

void star(lgfx::LovyanGFX& g, float x, float y, float r, uint16_t col, float inner = 0.28f)
{
    const Pt pts[8] = {
        {x, y - r}, {x + r * inner, y - r * inner}, {x + r, y}, {x + r * inner, y + r * inner},
        {x, y + r}, {x - r * inner, y + r * inner}, {x - r, y}, {x - r * inner, y - r * inner}};
    fill_poly(g, pts, 8, col);
}

void plus(lgfx::LovyanGFX& g, float x, float y, float r, uint16_t col)
{
    line_w(g, x - r, y, x + r, y, 3, col);
    line_w(g, x, y - r, x, y + r, 3, col);
}

void body(lgfx::LovyanGFX& g, float x, float y, float w, float h, RGB stroke = MINT)
{
    round_rect_stroked(g, x, y, w, h, 15, 2.5f, c565(BODY), c565(stroke));
}

/* ------------------------------------------------------------------ text */

void text_at(lgfx::LovyanGFX& g, const char* s, float x, float y, const lgfx::IFont* font, uint16_t col,
             lgfx::textdatum_t datum = lgfx::textdatum_t::baseline_center, float size = 1.0f)
{
    g.setFont(font);
    g.setTextSize(size);
    g.setTextColor(col);
    g.setTextDatum(datum);
    g.drawString(s, std::lround(x), std::lround(y));
    g.setTextSize(1.0f);
}

/* Draw text, stepping down through the fonts until it fits max_w. */
void fit_text(lgfx::LovyanGFX& g, const char* s, float x, float y, float max_w, const lgfx::IFont* const* fonts, int count, uint16_t col)
{
    for (int i = 0; i < count; ++i)
    {
        g.setFont(fonts[i]);
        g.setTextSize(1.0f);
        if (g.textWidth(s) <= max_w || i == count - 1)
        {
            text_at(g, s, x, y, fonts[i], col);
            return;
        }
    }
}

/* A card's own title (medicine or custom label): like fit_text, in the box and colour the config asks
 * for. A label too long for the smallest font is cut with "..", so it never runs off the round screen. */
void title_text(lgfx::LovyanGFX& g, const char* s, float y, const AuraTitleStyle& style,
                const lgfx::IFont* const* fonts, int count)
{
    const bool centred = style.align != 0 && style.align != 2;
    const float limit = centred ? 160.0f : 150.0f;   // a side-aligned line reaches the edge of its box
    const float max_w = style.width == 0 ? limit : std::min(limit, std::max(40.0f, static_cast<float>(style.width)));
    char text[64];
    std::snprintf(text, sizeof(text), "%s", s);
    g.setTextSize(1.0f);
    int font = 0;
    for (; font < count - 1; ++font)
    {
        g.setFont(fonts[font]);
        if (g.textWidth(text) <= max_w) break;
    }
    g.setFont(fonts[font]);
    for (std::size_t len = std::strlen(text); g.textWidth(text) > max_w && len > 1;)
    {
        --len;
        while (len > 1 && (static_cast<uint8_t>(s[len]) & 0xC0) == 0x80) --len;   // whole UTF-8 characters
        std::snprintf(text, sizeof(text), "%.*s..", static_cast<int>(std::min<std::size_t>(len, 60)), s);
    }
    const float w = g.textWidth(text);
    float x = 120.0f;
    if (style.align == 0) x = 120.0f - (max_w - w) / 2.0f;
    else if (style.align == 2) x = 120.0f + (max_w - w) / 2.0f;
    text_at(g, text, x, y, fonts[font], style.color == 0xFFFF ? c565(TEXT_MAIN) : style.color);
}

/* Small caps tag with ~1.5 px letter spacing, drawn twice for weight. */
void tag_text(lgfx::LovyanGFX& g, const char* s, float cx, float y, uint16_t col, float max_w)
{
    g.setFont(&lgfx::fonts::DejaVu9);
    g.setTextSize(1.0f);
    const int len = static_cast<int>(std::strlen(s));
    float spacing = 1.5f;
    float width = g.textWidth(s) + spacing * std::max(0, len - 1);
    if (width > max_w)
    {
        spacing = 0.5f;
        width = g.textWidth(s) + spacing * std::max(0, len - 1);
    }
    g.setTextColor(col);
    g.setTextDatum(lgfx::textdatum_t::baseline_left);
    float x = cx - width / 2.0f;
    char one[2] = {0, 0};
    for (int i = 0; i < len; ++i)
    {
        one[0] = s[i];
        g.drawString(one, std::lround(x), std::lround(y));
        g.drawString(one, std::lround(x) + 1, std::lround(y));
        x += g.textWidth(one) + spacing;
    }
}

/* ------------------------------------------------------------- keyframes */

enum Param : uint8_t
{
    P_OPEN, P_TILT, P_LOW, P_PUPIL, P_GX, P_GY, P_ROT, P_DX, P_DY, P_SPARKLE, P_DRIP, P_SX, P_SY, P_BLINK, P_COUNT
};

enum Ease : uint8_t
{
    E_LIN, E_IN, E_OUT, E_IO, E_BACK
};

struct Key
{
    uint16_t t;
    float v;
    uint8_t e;
};

struct Track
{
    uint8_t param;
    const Key* keys;
    uint8_t count;
};

struct Anim
{
    uint16_t dur;
    bool loop;
    const Track* tracks;
    uint8_t count;
};

#define K(t, v, e) Key{t, v, E_##e}
#define TRK(p, arr) Track{P_##p, arr, static_cast<uint8_t>(sizeof(arr) / sizeof(arr[0]))}
#define ANIM(dur, loop, arr) Anim{dur, loop, arr, static_cast<uint8_t>(sizeof(arr) / sizeof(arr[0]))}

/* settled: content, slow breathing, glances around, natural blinks */
const Key settled_dy[] = {K(0, 0, LIN), K(1600, -1.5f, IO), K(3200, 0, IO), K(4800, -1.5f, IO), K(6400, 0, IO)};
const Key settled_gx[] = {K(0, 0, LIN), K(1200, 0, LIN), K(1500, .35f, OUT), K(3000, .35f, LIN), K(3300, -.3f, OUT), K(4500, -.3f, LIN), K(4800, 0, OUT)};
const Key settled_gy[] = {K(0, 0, LIN), K(4500, 0, LIN), K(4800, .1f, OUT), K(6000, .1f, LIN), K(6400, 0, IO)};
const Key settled_bl[] = {K(0, 1, LIN), K(2200, 1, LIN), K(2260, .05f, IN), K(2350, 1, OUT), K(5300, 1, LIN), K(5360, .05f, IN), K(5450, 1, OUT), K(5550, 1, LIN), K(5610, .05f, IN), K(5700, 1, OUT)};
const Track settled_t[] = {TRK(DY, settled_dy), TRK(GX, settled_gx), TRK(GY, settled_gy), TRK(BLINK, settled_bl)};

/* refrosted: delighted hops with squash on landing, sparkle bursts */
const Key refr_dy[] = {K(0, 0, LIN), K(300, -6, OUT), K(600, 0, IN), K(800, -3, OUT), K(1000, 0, IN), K(2400, 0, LIN)};
const Key refr_sy[] = {K(0, 1, LIN), K(580, 1, LIN), K(640, .9f, OUT), K(760, 1.04f, OUT), K(900, 1, IO)};
const Key refr_sx[] = {K(0, 1, LIN), K(580, 1, LIN), K(640, 1.08f, OUT), K(760, .98f, OUT), K(900, 1, IO)};
const Key refr_low[] = {K(0, 0, LIN), K(300, .12f, OUT), K(1000, 0, IO), K(2400, 0, LIN)};
const Key refr_sp[] = {K(0, 0, LIN), K(300, .4f, OUT), K(700, 0, IO), K(1400, .3f, IO), K(2400, 0, IO)};
const Key refr_gx[] = {K(0, 0, LIN), K(1400, 0, LIN), K(1600, .25f, OUT), K(2100, .25f, LIN), K(2400, 0, IO)};
const Key refr_bl[] = {K(0, 1, LIN), K(1800, 1, LIN), K(1860, .05f, IN), K(1950, 1, OUT)};
const Track refr_t[] = {TRK(DY, refr_dy), TRK(SY, refr_sy), TRK(SX, refr_sx), TRK(LOW, refr_low), TRK(SPARKLE, refr_sp), TRK(GX, refr_gx), TRK(BLINK, refr_bl)};

/* sleepy: lids sink, head nods off, then jolts awake */
const Key sleepy_open[] = {K(0, 0, LIN), K(2600, -.28f, IO), K(3200, -.36f, IN), K(3350, .25f, BACK), K(3800, .05f, IO), K(7000, 0, IO)};
const Key sleepy_dy[] = {K(0, 0, LIN), K(3200, 6, IN), K(3350, -3, OUT), K(3900, 0, IO), K(7000, 0, LIN)};
const Key sleepy_rot[] = {K(0, 0, LIN), K(3200, -4, IN), K(3400, 0, OUT)};
const Key sleepy_gy[] = {K(0, 0, LIN), K(3200, .3f, IN), K(3350, -.2f, OUT), K(4200, 0, IO)};
const Key sleepy_bl[] = {K(0, 1, LIN), K(5600, 1, LIN), K(5768, .05f, IN), K(6020, 1, OUT)};
const Track sleepy_t[] = {TRK(OPEN, sleepy_open), TRK(DY, sleepy_dy), TRK(ROT, sleepy_rot), TRK(GY, sleepy_gy), TRK(BLINK, sleepy_bl)};

/* slushy: sad but hopeful, slow sway, a sniffle, a glance up */
const Key slushy_dy[] = {K(0, 0, LIN), K(1400, 3, IO), K(2800, 0, IO), K(4200, 0, LIN)};
const Key slushy_tilt[] = {K(0, 0, LIN), K(1000, 3, IO), K(2000, 0, IO), K(3000, 3, IO), K(4200, 0, IO)};
const Key slushy_open[] = {K(0, 0, LIN), K(1400, -.08f, IO), K(2800, 0, IO)};
const Key slushy_gy[] = {K(0, 0, LIN), K(1400, .2f, IO), K(2800, 0, IO)};
const Key slushy_gx[] = {K(0, 0, LIN), K(2900, 0, LIN), K(3100, -.25f, OUT), K(3700, .15f, IO), K(4200, 0, IO)};
const Key slushy_pu[] = {K(0, 0, LIN), K(1400, .1f, IO), K(2800, 0, IO)};
const Key slushy_sy[] = {K(0, 1, LIN), K(3000, 1, LIN), K(3060, .97f, OUT), K(3120, 1, OUT), K(3180, .97f, OUT), K(3240, 1, OUT)};
const Key slushy_bl[] = {K(0, 1, LIN), K(2200, 1, LIN), K(2344, .05f, IN), K(2560, 1, OUT)};
const Track slushy_t[] = {TRK(DY, slushy_dy), TRK(TILT, slushy_tilt), TRK(OPEN, slushy_open), TRK(GY, slushy_gy), TRK(GX, slushy_gx), TRK(PUPIL, slushy_pu), TRK(SY, slushy_sy), TRK(BLINK, slushy_bl)};

/* asleep: slow breathing, zZ drifting up */
const Key asleep_dy[] = {K(0, 0, LIN), K(2000, 3, IO), K(4000, 0, IO)};
const Key asleep_sx[] = {K(0, 1, LIN), K(2000, 1.04f, IO), K(4000, 1, IO)};
const Key asleep_rot[] = {K(0, 0, LIN), K(2000, 1.5f, IO), K(4000, 0, IO)};
const Track asleep_t[] = {TRK(DY, asleep_dy), TRK(SX, asleep_sx), TRK(ROT, asleep_rot)};

/* alert: pops up with overshoot and looks up */
const Key alert_sx[] = {K(0, .8f, LIN), K(260, 1.12f, BACK), K(520, 1, IO)};
const Key alert_sy[] = {K(0, .7f, LIN), K(260, 1.18f, BACK), K(520, 1, IO)};
const Key alert_dy[] = {K(0, 6, LIN), K(260, -6, OUT), K(520, -2, IO)};
const Key alert_gy[] = {K(0, .5f, LIN), K(300, 0, OUT)};
const Key alert_pu[] = {K(0, .3f, LIN), K(260, -.1f, OUT), K(600, 0, IO)};
const Key alert_sp[] = {K(0, 0, LIN), K(200, .8f, OUT), K(700, 0, IO)};
const Track alert_t[] = {TRK(SX, alert_sx), TRK(SY, alert_sy), TRK(DY, alert_dy), TRK(GY, alert_gy), TRK(PUPIL, alert_pu), TRK(SPARKLE, alert_sp)};

/* ask: eager, leans in, brows lift, reads the message with you */
const Key ask_s[] = {K(0, 1, LIN), K(400, 1.04f, IO), K(800, 1, IO), K(2600, 1, LIN)};
const Key ask_tilt[] = {K(0, 0, LIN), K(400, 4, IO), K(900, 0, IO), K(2600, 0, LIN)};
const Key ask_dy[] = {K(0, 0, LIN), K(400, -3, IO), K(900, 0, IO), K(2600, 0, LIN)};
const Key ask_gy[] = {K(0, 0, LIN), K(1500, 0, LIN), K(1700, .45f, OUT), K(2100, .45f, LIN), K(2300, 0, OUT)};
const Key ask_bl[] = {K(0, 1, LIN), K(1200, 1, LIN), K(1260, .05f, IN), K(1350, 1, OUT)};
const Track ask_t[] = {TRK(SX, ask_s), TRK(SY, ask_s), TRK(TILT, ask_tilt), TRK(DY, ask_dy), TRK(GY, ask_gy), TRK(BLINK, ask_bl)};

/* nudge: puppy-eye sway, pupils swell, a hopeful hop */
const Key nudge_rot[] = {K(0, 0, LIN), K(600, -6, IO), K(1200, 0, IO), K(1800, -6, IO), K(2400, 0, IO)};
const Key nudge_pu[] = {K(0, 0, LIN), K(600, .15f, IO), K(1200, 0, IO), K(1800, .15f, IO), K(2400, 0, IO)};
const Key nudge_dy[] = {K(0, 0, LIN), K(300, -4, OUT), K(600, 0, IN), K(900, -3, OUT), K(1200, 0, IN), K(2400, 0, LIN)};
const Key nudge_tilt[] = {K(0, 0, LIN), K(600, 3, IO), K(1200, 0, IO)};
const Key nudge_bl[] = {K(0, 1, LIN), K(1600, 1, LIN), K(1660, .05f, IN), K(1750, 1, OUT)};
const Track nudge_t[] = {TRK(ROT, nudge_rot), TRK(PUPIL, nudge_pu), TRK(DY, nudge_dy), TRK(TILT, nudge_tilt), TRK(BLINK, nudge_bl)};

/* joy: double bounce, happy wiggle, sparkle burst */
const Key joy_dy[] = {K(0, 4, LIN), K(200, -10, OUT), K(420, 0, IN), K(600, -6, OUT), K(800, 0, IN), K(1600, 0, LIN)};
const Key joy_sy[] = {K(0, .8f, LIN), K(200, 1.12f, OUT), K(420, .88f, IN), K(520, 1.05f, OUT), K(800, .94f, IN), K(950, 1, OUT)};
const Key joy_sx[] = {K(0, 1.15f, LIN), K(200, .92f, OUT), K(420, 1.1f, IN), K(520, .97f, OUT), K(800, 1.05f, IN), K(950, 1, OUT)};
const Key joy_sp[] = {K(0, 0, LIN), K(200, 1, OUT), K(1400, 0, IO)};
const Key joy_rot[] = {K(0, 0, LIN), K(600, 0, LIN), K(900, -5, IO), K(1200, 5, IO), K(1500, 0, IO)};
const Track joy_t[] = {TRK(DY, joy_dy), TRK(SY, joy_sy), TRK(SX, joy_sx), TRK(SPARKLE, joy_sp), TRK(ROT, joy_rot)};

/* wink: a cheeky lean, hold, and back */
const Key wink_rot[] = {K(0, 0, LIN), K(250, -8, BACK), K(900, -8, LIN), K(1200, 0, IO)};
const Key wink_dx[] = {K(0, 0, LIN), K(250, -4, OUT), K(900, -4, LIN), K(1200, 0, IO)};
const Key wink_dy[] = {K(0, 0, LIN), K(250, -4, OUT), K(500, 0, IO)};
const Key wink_low[] = {K(0, 0, LIN), K(250, .15f, OUT), K(1000, .15f, LIN), K(1200, 0, IO)};
const Track wink_t[] = {TRK(ROT, wink_rot), TRK(DX, wink_dx), TRK(DY, wink_dy), TRK(LOW, wink_low)};

/* droop (missed): a sigh, deflates and looks down, then lifts a little */
const Key droop_open[] = {K(0, .35f, LIN), K(900, 0, IO), K(2200, -.1f, IO), K(3000, 0, IO)};
const Key droop_dy[] = {K(0, -4, LIN), K(900, 8, IO), K(2200, 10, IO), K(3000, 4, IO)};
const Key droop_gy[] = {K(0, -.6f, LIN), K(900, 0, IO)};
const Key droop_sx[] = {K(0, 1, LIN), K(900, 1.04f, IO), K(2200, 1.04f, LIN), K(3000, 1, IO)};
const Key droop_sy[] = {K(0, 1, LIN), K(900, .92f, IO), K(2200, .9f, LIN), K(3000, 1, IO)};
const Key droop_rot[] = {K(0, 0, LIN), K(1500, -3, IO), K(3000, 0, IO)};
const Key droop_bl[] = {K(0, 1, LIN), K(2400, 1, LIN), K(2552, .05f, IN), K(2780, 1, OUT)};
const Track droop_t[] = {TRK(OPEN, droop_open), TRK(DY, droop_dy), TRK(GY, droop_gy), TRK(SX, droop_sx), TRK(SY, droop_sy), TRK(ROT, droop_rot), TRK(BLINK, droop_bl)};

/* gulp: two gulps with squash and stretch, a contented blink */
const Key gulp_sy[] = {K(0, 1, LIN), K(150, .78f, IN), K(330, 1.12f, OUT), K(500, 1, IO), K(650, .82f, IN), K(830, 1.08f, OUT), K(1000, 1, IO)};
const Key gulp_sx[] = {K(0, 1, LIN), K(150, 1.15f, IN), K(330, .92f, OUT), K(500, 1, IO), K(650, 1.12f, IN), K(830, .95f, OUT), K(1000, 1, IO)};
const Key gulp_dy[] = {K(0, 0, LIN), K(150, 5, IN), K(330, -4, OUT), K(500, 0, IO), K(650, 4, IN), K(830, -3, OUT), K(1000, 0, IO)};
const Key gulp_low[] = {K(0, 0, LIN), K(900, .15f, OUT), K(1300, .15f, LIN)};
const Key gulp_bl[] = {K(0, 1, LIN), K(1050, 1, LIN), K(1130, .05f, IN), K(1250, 1, OUT)};
const Track gulp_t[] = {TRK(SY, gulp_sy), TRK(SX, gulp_sx), TRK(DY, gulp_dy), TRK(LOW, gulp_low), TRK(BLINK, gulp_bl)};

/* look-up: snaps up to the bottle and follows it */
const Key look_gy[] = {K(0, .9f, LIN), K(220, 0, OUT), K(1500, 0, LIN)};
const Key look_gx[] = {K(0, 0, LIN), K(220, 0, LIN), K(600, .2f, IO), K(1000, -.15f, IO), K(1400, 0, IO)};
const Key look_sy[] = {K(0, 1, LIN), K(220, 1.1f, BACK), K(500, 1, IO)};
const Key look_open[] = {K(0, -.1f, LIN), K(220, 0, OUT)};
const Key look_dy[] = {K(0, 2, LIN), K(220, -4, OUT), K(600, -2, IO)};
const Track look_t[] = {TRK(GY, look_gy), TRK(GX, look_gx), TRK(SY, look_sy), TRK(OPEN, look_open), TRK(DY, look_dy)};

/* focus: very still, one glance at the timer, one slow blink */
const Key focus_dy[] = {K(0, 0, LIN), K(4000, -1, IO), K(8000, 0, IO)};
const Key focus_gy[] = {K(0, 0, LIN), K(5200, 0, LIN), K(5500, .45f, IO), K(6300, .45f, LIN), K(6600, 0, IO)};
const Key focus_open[] = {K(0, 0, LIN), K(3000, -.05f, IO), K(5200, 0, IO)};
const Key focus_bl[] = {K(0, 1, LIN), K(7200, 1, LIN), K(7320, .05f, IN), K(7500, 1, OUT)};
const Track focus_t[] = {TRK(DY, focus_dy), TRK(GY, focus_gy), TRK(OPEN, focus_open), TRK(BLINK, focus_bl)};

/* peek: pops in, double blink, warm smile */
const Key peek_sy[] = {K(0, .85f, LIN), K(220, 1.08f, BACK), K(420, 1, IO)};
const Key peek_sx[] = {K(0, .95f, LIN), K(220, 1.03f, BACK), K(420, 1, IO)};
const Key peek_rot[] = {K(0, 0, LIN), K(500, 0, LIN), K(800, 5, IO), K(1600, 5, LIN), K(2000, 0, IO)};
const Key peek_low[] = {K(0, 0, LIN), K(500, 0, LIN), K(800, .12f, IO), K(2000, .12f, LIN)};
const Key peek_bl[] = {K(0, 1, LIN), K(450, 1, LIN), K(502, .05f, IN), K(580, 1, OUT), K(650, 1, LIN), K(702, .05f, IN), K(780, 1, OUT)};
const Track peek_t[] = {TRK(SY, peek_sy), TRK(SX, peek_sx), TRK(ROT, peek_rot), TRK(LOW, peek_low), TRK(BLINK, peek_bl)};

/* curious: tilts side to side, pupils widen */
const Key cur_rot[] = {K(0, 0, LIN), K(750, 16, IO), K(1500, 16, LIN), K(2250, 0, IO), K(3000, 0, LIN)};
const Key cur_gx[] = {K(0, 0, LIN), K(750, -.9f, IO), K(1500, -.9f, LIN), K(2250, 0, IO)};
const Key cur_pu[] = {K(0, 0, LIN), K(400, .2f, OUT), K(1200, 0, IO), K(1900, .2f, OUT), K(2700, 0, IO)};
const Key cur_dy[] = {K(0, 0, LIN), K(750, -3, IO), K(1500, 0, IO), K(2250, -3, IO), K(3000, 0, IO)};
const Key cur_bl[] = {K(0, 1, LIN), K(1550, 1, LIN), K(1610, .05f, IN), K(1700, 1, OUT)};
const Track cur_t[] = {TRK(ROT, cur_rot), TRK(GX, cur_gx), TRK(PUPIL, cur_pu), TRK(DY, cur_dy), TRK(BLINK, cur_bl)};

/* wake: yawn-squint, opens in two stages, looks around */
const Key wake_open[] = {K(0, -.55f, LIN), K(300, -.25f, OUT), K(500, -.35f, IN), K(850, .35f, OUT), K(1300, .3f, IO)};
const Key wake_sy[] = {K(0, .9f, LIN), K(850, 1.08f, OUT), K(1100, 1, IO)};
const Key wake_dy[] = {K(0, 4, LIN), K(850, -2, OUT), K(1300, 0, IO)};
const Key wake_gx[] = {K(0, 0, LIN), K(1000, 0, LIN), K(1150, .2f, OUT), K(1300, .2f, LIN)};
const Key wake_bl[] = {K(0, 1, LIN), K(1000, 1, LIN), K(1056, .05f, IN), K(1140, 1, OUT)};
const Track wake_t[] = {TRK(OPEN, wake_open), TRK(SY, wake_sy), TRK(DY, wake_dy), TRK(GX, wake_gx), TRK(BLINK, wake_bl)};

/* Indexed by AuraExpr. */
const Anim ANIMS[] = {
    ANIM(6400, true, settled_t),
    ANIM(2400, true, refr_t),
    ANIM(7000, true, sleepy_t),
    ANIM(4200, true, slushy_t),
    ANIM(4000, true, asleep_t),
    ANIM(800, false, alert_t),
    ANIM(2600, true, ask_t),
    ANIM(2400, true, nudge_t),
    ANIM(1600, false, joy_t),
    ANIM(1200, false, wink_t),
    ANIM(3000, false, droop_t),
    ANIM(1300, false, gulp_t),
    ANIM(1500, false, look_t),
    ANIM(8000, true, focus_t),
    ANIM(2000, false, peek_t),
    ANIM(3000, true, cur_t),
    ANIM(1300, false, wake_t),
};
static_assert(sizeof(ANIMS) / sizeof(ANIMS[0]) == static_cast<size_t>(AuraExpr::COUNT), "one animation per expression");

const char* const LABELS[] = {
    "Settled", "Re-frosted", "Sleepy", "Slushy", "Asleep", "Alert", "Ask", "Nudge", "Joy",
    "Wink", "Droop", "Gulp", "Look-up", "Focus", "Peek", "Curious", "Wake"};

float ease(uint8_t e, float u)
{
    switch (e)
    {
        case E_LIN: return u;
        case E_IN: return u * u * u;
        case E_OUT: return 1.0f - std::pow(1.0f - u, 3.0f);
        case E_BACK:
        {
            const float c = 1.70158f, v = u - 1.0f;
            return 1.0f + (c + 1.0f) * v * v * v + c * v * v;
        }
        case E_IO:
        default: return u < 0.5f ? 4.0f * u * u * u : 1.0f - 4.0f * std::pow(1.0f - u, 3.0f);
    }
}

float eval_track(const Track& tr, float t)
{
    if (t <= tr.keys[0].t) return tr.keys[0].v;
    for (uint8_t i = 1; i < tr.count; ++i)
    {
        if (t <= tr.keys[i].t)
        {
            const Key& a = tr.keys[i - 1];
            const Key& b = tr.keys[i];
            const float u = (t - a.t) / static_cast<float>(b.t - a.t);
            return a.v + (b.v - a.v) * ease(b.e, u);
        }
    }
    return tr.keys[tr.count - 1].v;
}

void anim_at(AuraExpr expr, uint32_t t_ms, float out[P_COUNT])
{
    for (int i = 0; i < P_COUNT; ++i) out[i] = 0.0f;
    out[P_SX] = out[P_SY] = out[P_BLINK] = 1.0f;
    const Anim& a = ANIMS[static_cast<size_t>(expr)];
    const float t = a.loop ? static_cast<float>(t_ms % a.dur) : static_cast<float>(std::min<uint32_t>(t_ms, a.dur));
    for (uint8_t i = 0; i < a.count; ++i) out[a.tracks[i].param] = eval_track(a.tracks[i], t);
}

/* ------------------------------------------------------------------ poses */

enum Shape : uint8_t
{
    SH_EYE, SH_CLOSED, SH_ARC, SH_WINK
};

struct Pose
{
    float open = .86f, w = 58, h = 70, tilt = 0, low = 0, pupil = 1, gx = 0, gy = 0, rot = 0;
    RGB col = MINT;
    uint8_t shape = SH_EYE;
    float drip = 0, sparkle = 0, zz = 0, dim = 1;
};

Pose POSES[static_cast<size_t>(AuraExpr::COUNT)];
bool poses_ready = false;

void init_poses()
{
    if (poses_ready) return;
    auto P = [](AuraExpr e) -> Pose& { return POSES[static_cast<size_t>(e)]; };
    for (auto& p : POSES) p = Pose{};

    { Pose& p = P(AuraExpr::REFROSTED); p.open = 1; p.w = 62; p.h = 74; p.low = .38f; p.pupil = 1.15f; p.col = hex_rgb(0x8FF5D6); p.sparkle = 1; }
    { Pose& p = P(AuraExpr::SLEEPY); p.open = .4f; p.tilt = 4; p.gy = .35f; p.pupil = .9f; p.col = hex_rgb(0x47A88B); }
    { Pose& p = P(AuraExpr::SLUSHY); p.open = .72f; p.w = 56; p.h = 66; p.tilt = 16; p.gy = .3f; p.pupil = 1.3f; p.col = hex_rgb(0x6FB3D6); p.drip = 1; }
    { Pose& p = P(AuraExpr::ASLEEP); p.shape = SH_CLOSED; p.col = hex_rgb(0x3E8C77); p.zz = 1; p.dim = .6f; }
    { Pose& p = P(AuraExpr::ALERT); p.open = 1; p.w = 64; p.h = 80; p.gy = -.55f; p.pupil = .7f; p.col = hex_rgb(0x9FF7DD); }
    { Pose& p = P(AuraExpr::ASK); p.open = 1; p.tilt = 9; p.pupil = 1.12f; }
    { Pose& p = P(AuraExpr::NUDGE); p.open = .95f; p.tilt = 17; p.gy = -.1f; p.pupil = 1.35f; p.rot = 8; p.col = hex_rgb(0x7CC8E8); }
    { Pose& p = P(AuraExpr::JOY); p.shape = SH_ARC; p.col = hex_rgb(0x8FF5D6); p.sparkle = .6f; }
    { Pose& p = P(AuraExpr::WINK); p.shape = SH_WINK; p.low = .25f; p.gx = .3f; }
    { Pose& p = P(AuraExpr::DROOP); p.open = .48f; p.tilt = 12; p.gy = .85f; p.pupil = .9f; p.col = hex_rgb(0x4E9C86); }
    { Pose& p = P(AuraExpr::GULP); p.open = 1; p.w = 70; p.h = 56; p.low = .3f; p.pupil = 1.1f; p.col = hex_rgb(0x8FD8F5); }
    { Pose& p = P(AuraExpr::LOOKUP); p.open = 1; p.w = 60; p.h = 76; p.gy = -.85f; p.pupil = .9f; }
    { Pose& p = P(AuraExpr::FOCUS); p.open = .55f; p.tilt = -9; p.pupil = .85f; }
    { Pose& p = P(AuraExpr::WAKE); p.open = .6f; p.pupil = .9f; }
    { Pose& p = P(AuraExpr::PEEK); p.open = 1; p.low = .15f; p.pupil = 1.1f; }
    { Pose& p = P(AuraExpr::CURIOUS); p.open = 1; p.gx = .45f; p.gy = -.2f; p.rot = -10; p.tilt = -4; p.pupil = 1.15f; }
    poses_ready = true;
}

/* ------------------------------------------------------------------- eyes */

struct EyeState
{
    float w, h, open, tilt, rot, low, pupil, gx, gy, drip, sparkle;
    RGB col;
    uint8_t shape;
};

void draw_eye(lgfx::LovyanGFX& g, float ex, float ey, const EyeState& s, int side, float open_mul, float t)
{
    const uint16_t col = c565(s.col);
    const float w = s.w, h = s.h;

    if (s.shape == SH_ARC)
    {
        arc_stroke(g, ex, ey + h * 0.2f, w * 0.36f, 11, 201.6f, 338.4f, col);
        return;
    }
    if (s.shape == SH_CLOSED || (s.shape == SH_WINK && side == -1))
    {
        arc_stroke(g, ex, ey - h * 0.06f, w * 0.34f, 6, 21.6f, 158.4f, col);
        return;
    }

    const float open = std::clamp(s.open * open_mul, 0.0f, 1.0f);
    if (open < 0.07f)
    {
        line_w(g, ex - w * 0.42f, ey + h * 0.12f, ex + w * 0.42f, ey + h * 0.12f, 5, col);
        return;
    }

    const float left = ex - w / 2.0f, top = ey - h / 2.0f;
    round_rect(g, left, top, w, h, std::min(w, h) * 0.42f, col);

    // Pupil and highlight, kept inside the eye.
    g.setClipRect(std::lround(left), std::lround(top), std::lround(w), std::lround(h));
    const float px = ex + s.gx * w * 0.22f, py = ey + s.gy * h * 0.22f, pr = 12.0f * s.pupil;
    const RGB pupil_rgb = mix(s.col, PUPIL, 0.88f);
    circle(g, px, py, pr, c565(pupil_rgb));
    circle(g, px - pr * 0.35f, py - pr * 0.4f, std::max(2.0f, pr * 0.3f), c565(mix(pupil_rgb, WHITE, 0.92f)));
    g.clearClipRect();

    // Upper lid: paint the background above the (tilted) lid line.
    const float angle = (s.tilt * side + s.rot) * 3.14159265f / 180.0f;
    const float slope = std::tan(angle);
    const float lid_y = top + (1.0f - open) * h + std::fabs(slope) * w * 0.3f - 2.0f;
    const float xl = ex - w / 2.0f - 3.0f, xr = ex + w / 2.0f + 3.0f;
    const float yl = lid_y + slope * (xl - ex), yr = lid_y + slope * (xr - ex);
    const uint16_t bg = c565(NAVY);
    const Pt lid[4] = {{xl, top - 14.0f}, {xr, top - 14.0f}, {xr, yr}, {xl, yl}};
    fill_poly(g, lid, 4, bg);

    // Lower lid (smiling cheek).
    if (s.low > 0.01f)
    {
        g.setClipRect(std::lround(xl), std::lround(top - 10), std::lround(xr - xl), std::lround(h * 2 + 20));
        g.fillEllipse(std::lround(ex), std::lround(ey + h / 2 + h * 0.62f - s.low * h * 0.75f),
                      std::lround(w * 0.95f), std::lround(h * 0.62f), bg);
        g.clearClipRect();
    }

    if (s.drip > 0.02f)
    {
        for (int i = 0; i < 2; ++i)
        {
            const float f = std::fmod(t * 0.55f + i * 0.5f + (side > 0 ? 0.25f : 0.0f), 1.0f);
            circle(g, ex + side * w * 0.18f - side * i * 8, ey + h / 2 + 4 + f * 26, 3.4f * (1 - f * 0.5f),
                   over_bg(s.col, s.drip * (1 - f)));
        }
    }

    if (s.sparkle > 0.02f)
    {
        const float k = 0.6f + 0.4f * std::sin(t * 5 + side);
        star(g, ex + w * 0.46f * side, ey - h * 0.56f, 8 * k, over_bg(WHITE, s.sparkle * k), 0.25f);
    }
}

/* ------------------------------------------------------------ mini eyes */

enum MiniMode : uint8_t
{
    MINI_OPEN, MINI_HAPPY, MINI_CALM, MINI_FOCUS
};

struct MiniOpt
{
    RGB col = MINT;
    float gx = 0, gy = 0;
    bool dark = false;
};

void mini_eyes(lgfx::LovyanGFX& g, float cx, float cy, float s, MiniMode mode, MiniOpt opt = MiniOpt{})
{
    const float w = 13 * s, h = 16 * s, gap = 6 * s;
    const uint16_t col = c565(opt.col);
    for (int side = -1; side <= 1; side += 2)
    {
        const float ex = cx + side * (w / 2 + gap / 2), ey = cy;
        if (mode == MINI_HAPPY)
        {
            arc_stroke(g, ex, ey + h * 0.28f, w * 0.42f, 3 * s, 207, 333, col);
            continue;
        }
        if (mode == MINI_CALM)
        {
            arc_stroke(g, ex, ey - h * 0.12f, w * 0.4f, 2.6f * s, 27, 153, col);
            continue;
        }
        const float hh = mode == MINI_FOCUS ? h * 0.58f : h;
        const float top = mode == MINI_FOCUS ? ey - h / 2 + h * 0.42f : ey - h / 2;
        round_rect(g, ex - w / 2, top, w, hh, std::min(w, hh) * 0.4f, col);
        if (opt.dark)
        {
            circle(g, ex - w * 0.16f + opt.gx * w * 0.15f, top + hh * 0.32f + opt.gy * hh * 0.1f, w * 0.17f, c565(mix(opt.col, WHITE, 0.95f)));
            continue;
        }
        const float pr = w * 0.27f, px = ex + opt.gx * w * 0.2f, py = top + hh / 2 + opt.gy * hh * 0.2f;
        circle(g, px, py, pr, c565(mix(opt.col, PUPIL, 0.9f)));
        circle(g, px - pr * 0.35f, py - pr * 0.4f, pr * 0.33f, c565(WHITE));
    }
}

/* -------------------------------------------------------- card artwork */

struct CardNumbers
{
    char big[24];
    char unit[32];
    char line2[48];
    uint16_t done, plan;
    float frac;
    float level;
};

void ill_hydration(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers& c)
{
    const float top = cy - 36, bot = cy + 36;
    const float lvl = std::clamp(c.level, 0.0f, 100.0f);
    const float wy = bot - 3 - (bot - top - 8) * lvl / 100.0f;

    // Glass interior: per-column bottom limited by the tapered sides and rounded base.
    const uint16_t tint = over_bg(SKY, 0.10f);
    const uint16_t water = over_bg(SKY, 0.9f);
    for (int x = static_cast<int>(cx - 29); x <= static_cast<int>(cx + 29); ++x)
    {
        const float d = std::fabs(x + 0.5f - cx);
        float ymax;
        if (d <= 14) ymax = bot;
        else if (d <= 22) ymax = bot - 7.0f * ((d - 14) / 8.0f) * ((d - 14) / 8.0f);
        else ymax = top + (29.0f - d) * (bot - 7 - top) / 7.0f;
        if (ymax <= top) continue;
        g.drawFastVLine(x, std::lround(top), std::lround(ymax - top), tint);
        if (lvl > 0)
        {
            const float wave = wy + std::sin((x - cx) / 6.0f) * 2.0f;
            const float ys = std::max(top, wave);
            if (ymax > ys) g.drawFastVLine(x, std::lround(ys), std::lround(ymax - ys), water);
        }
    }
    if (lvl > 0)
    {
        const float hh = std::max(0.0f, bot - wy - 14);
        if (hh > 0) g.fillRect(std::lround(cx - 18), std::lround(wy + 6), 4, std::lround(hh), c565(mix(mix(NAVY, SKY, 0.9f), WHITE, 0.18f)));
    }

    Path glass;
    glass.move(cx - 29, top);
    glass.line(cx - 22, bot - 7);
    glass.quad(cx - 21, bot, cx - 14, bot);
    glass.line(cx + 14, bot);
    glass.quad(cx + 21, bot, cx + 22, bot - 7);
    glass.line(cx + 29, top);
    stroke_path(g, glass, false, 3, c565(ICE));

    MiniOpt o;
    o.gy = -0.7f;
    mini_eyes(g, cx, cy - 6, 1.05f, MINI_OPEN, o);

    Path drop;
    drop.move(cx + 42, top - 6);
    drop.quad(cx + 50, top + 6, cx + 42, top + 10);
    drop.quad(cx + 34, top + 6, cx + 42, top - 6);
    fill_path(g, drop, c565(SKY));
}

void ill_medication(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    const float ox = cx - 6, oy = cy + 6, a = -0.5f, ca = std::cos(a), sa = std::sin(a);
    auto R = [&](float lx, float ly) { return Pt{ox + lx * ca - ly * sa, oy + lx * sa + ly * ca}; };

    const RGB cream = hex_rgb(0xFBE7CF);
    const Pt l = R(-21, 0), r = R(21, 0), m = R(0, 0);
    // Outline + left (orange) half in one capsule, then the cream right half.
    g.drawWideLine(std::lround(l.x), std::lround(l.y), std::lround(r.x), std::lround(r.y), 16.25f, c565(ORANGE));
    const Pt half[4] = {R(0, -13.75f), R(21, -13.75f), R(21, 13.75f), R(0, 13.75f)};
    fill_poly(g, half, 4, c565(cream));
    circle(g, r.x, r.y, 13.75f, c565(cream));
    (void)m;
    // Highlight bar across both halves.
    const Pt hl_left[4] = {R(-30, -10), R(0, -10), R(0, -6), R(-30, -6)};
    const Pt hl_right[4] = {R(0, -10), R(26, -10), R(26, -6), R(0, -6)};
    fill_poly(g, hl_left, 4, c565(mix(ORANGE, WHITE, 0.35f)));
    fill_poly(g, hl_right, 4, c565(mix(cream, WHITE, 0.35f)));

    const Pt me = R(17, 1);
    MiniOpt o;
    o.col = INK;
    o.dark = true;
    mini_eyes(g, me.x, me.y, 0.72f, MINI_OPEN, o);

    // Little clock.
    ring(g, cx + 32, cy - 26, 11, 2.5f, c565(ORANGE));
    line_w(g, cx + 32, cy - 26, cx + 32, cy - 33, 2.5f, c565(ORANGE));
    line_w(g, cx + 32, cy - 26, cx + 37, cy - 23, 2.5f, c565(ORANGE));
}

void ill_eye(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    // Dashed gaze line (3 on, 5 off) along a quadratic curve.
    Path gaze;
    gaze.move(cx - 2, cy - 6);
    gaze.quad(cx + 14, cy - 30, cx + 34, cy - 14, 40);
    const uint16_t dash = over_bg(MINT, 0.5f);
    float dist = 0;
    for (int i = 0; i + 1 < gaze.n; ++i)
    {
        const Pt& a = gaze.p[i];
        const Pt& b = gaze.p[i + 1];
        const float seg = std::hypot(b.x - a.x, b.y - a.y);
        if (std::fmod(dist, 8.0f) < 3.0f) line_w(g, a.x, a.y, b.x, b.y, 2, dash);
        dist += seg;
    }

    g.fillTriangle(std::lround(cx + 18), std::lround(cy + 20), std::lround(cx + 36), std::lround(cy - 8), std::lround(cx + 54), std::lround(cy + 20), c565(hex_rgb(0x2F7F6C)));
    g.fillTriangle(std::lround(cx + 36), std::lround(cy + 20), std::lround(cx + 52), std::lround(cy), std::lround(cx + 66), std::lround(cy + 20), over_bg(MINT, 0.75f));
    circle(g, cx + 52, cy - 22, 6, c565(YELLOW));
    line_w(g, cx + 12, cy + 22, cx + 70, cy + 22, 2, over_bg(MINT, 0.35f));

    MiniOpt o;
    o.gx = 0.8f;
    o.gy = -0.5f;
    mini_eyes(g, cx - 26, cy + 4, 1.55f, MINI_OPEN, o);
}

void ill_stretch(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    const uint16_t mint = c565(MINT);
    line_w(g, cx - 18, cy - 4, cx - 34, cy - 32, 5, mint);
    line_w(g, cx + 18, cy - 4, cx + 34, cy - 32, 5, mint);
    circle(g, cx - 35, cy - 34, 5, mint);
    circle(g, cx + 35, cy - 34, 5, mint);
    arc_stroke(g, cx - 35, cy - 34, 11, 2, 162, 252, over_bg(MINT, 0.45f), false);
    arc_stroke(g, cx + 35, cy - 34, 11, 2, 288, 378, over_bg(MINT, 0.45f), false);
    body(g, cx - 24, cy - 10, 48, 44);
    mini_eyes(g, cx, cy + 10, 1, MINI_HAPPY);
    star(g, cx, cy - 34, 5, over_bg(WHITE, 0.8f));
}

void ill_walk(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    const uint16_t print = over_bg(MINT, 0.3f);
    const float prints[3][2] = {{-54, 32}, {-42, 24}, {-30, 32}};
    for (const auto& p : prints) g.fillEllipse(std::lround(cx + p[0]), std::lround(cy + p[1]), 4, 3, print);

    const uint16_t speed = over_bg(MINT, 0.4f);
    const float lines[3][3] = {{-34, -22, 12}, {-38, -12, 16}, {-34, -2, 10}};
    for (const auto& l : lines) line_w(g, cx + l[0], cy + l[1], cx + l[0] - l[2], cy + l[1], 2, speed);

    const uint16_t mint = c565(MINT);
    line_w(g, cx - 6, cy + 12, cx - 18, cy + 32, 5, mint);
    line_w(g, cx - 18, cy + 32, cx - 24, cy + 32, 5, mint);
    line_w(g, cx + 8, cy + 12, cx + 20, cy + 30, 5, mint);
    line_w(g, cx + 20, cy + 30, cx + 27, cy + 28, 5, mint);

    body(g, cx - 20, cy - 30, 44, 40);
    MiniOpt o;
    o.gx = 0.8f;
    mini_eyes(g, cx + 4, cy - 11, 0.95f, MINI_OPEN, o);
}

void ill_meditation(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    circle(g, cx, cy - 4, 40, over_bg(LAVENDER, 0.10f));
    ring(g, cx, cy - 4, 40, 2, over_bg(LAVENDER, 0.45f));
    g.fillEllipse(std::lround(cx), std::lround(cy + 25), 34, 9, c565(LAVENDER));
    body(g, cx - 22, cy - 22, 44, 40, LAVENDER);
    circle(g, cx - 28, cy + 16, 4.5f, c565(LAVENDER));
    circle(g, cx + 28, cy + 16, 4.5f, c565(LAVENDER));
    MiniOpt o;
    o.col = hex_rgb(0xCBB8FF);
    mini_eyes(g, cx, cy - 4, 1, MINI_CALM, o);
    const uint16_t bub = over_bg(hex_rgb(0xCBB8FF), 0.6f);
    circle(g, cx + 32, cy - 30, 2, bub);
    circle(g, cx + 39, cy - 37, 2.6f, bub);
    circle(g, cx + 47, cy - 43, 3.2f, bub);
}

void ill_bottle(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    const uint16_t ice = c565(ICE), fill = over_bg(SKY, 0.15f);
    round_rect_stroked(g, cx - 20, cy - 22, 40, 58, 12, 3, fill, ice);
    g.fillRect(std::lround(cx - 10.5f), std::lround(cy - 33.5f), 21, 13, ice);
    g.fillRect(std::lround(cx - 7.5f), std::lround(cy - 30.5f), 15, 7, fill);
    round_rect(g, cx - 12, cy - 43, 24, 11, 3, c565(SKY));
    MiniOpt o;
    o.gy = -0.3f;
    mini_eyes(g, cx, cy + 6, 0.9f, MINI_OPEN, o);
    const float bubbles[5][3] = {{-36, 14, 6}, {-42, -6, 4}, {34, -14, 5}, {40, 10, 3.5f}, {-30, -26, 3}};
    for (const auto& b : bubbles) ring(g, cx + b[0], cy + b[1], b[2], 2, ice);
    star(g, cx + 30, cy - 34, 6, c565(WHITE));
}

void ill_healing(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    Path heart;
    heart.move(cx, cy + 30);
    heart.cubic(cx - 50, cy, cx - 30, cy - 40, cx, cy - 16);
    heart.cubic(cx + 30, cy - 40, cx + 50, cy, cx, cy + 30);
    fill_path(g, heart, c565(LAVENDER));
    g.fillEllipse(std::lround(cx - 18), std::lround(cy - 14), 6, 4, c565(mix(LAVENDER, WHITE, 0.25f)));
    MiniOpt o;
    o.col = hex_rgb(0x2A1F4D);
    mini_eyes(g, cx, cy - 2, 0.95f, MINI_HAPPY, o);
    plus(g, cx - 42, cy - 24, 5, c565(hex_rgb(0xE6DCFF)));
    plus(g, cx + 44, cy - 28, 4, c565(hex_rgb(0xE6DCFF)));
    star(g, cx + 38, cy + 18, 5, c565(WHITE));
}

void ill_pomodoro(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers& c)
{
    ring(g, cx, cy + 4, 40, 5, over_bg(YELLOW, 0.18f));
    arc_stroke(g, cx, cy + 4, 40, 5, -90, -90 + std::max(0.04f, c.frac) * 360.0f, c565(YELLOW));
    circle(g, cx, cy + 4, 32.25f, c565(YELLOW));
    circle(g, cx, cy + 4, 29.75f, c565(BODY));
    for (int i = 0; i < 4; ++i)
    {
        const float an = i * 3.14159265f / 2;
        line_w(g, cx + std::cos(an) * 25, cy + 4 + std::sin(an) * 25, cx + std::cos(an) * 29, cy + 4 + std::sin(an) * 29, 2, c565(YELLOW));
    }
    g.fillEllipse(std::lround(cx - 6), std::lround(cy - 30), 7, 4, c565(MINT));
    g.fillEllipse(std::lround(cx + 6), std::lround(cy - 30), 7, 4, c565(MINT));
    round_rect(g, cx - 3, cy - 37, 6, 7, 2, c565(MINT));
    mini_eyes(g, cx, cy + 4, 1, MINI_FOCUS);
}

void ill_custom(lgfx::LovyanGFX& g, float cx, float cy, const CardNumbers&)
{
    const uint16_t faint = over_bg(MINT, 0.5f), mint = c565(MINT);
    arc_stroke(g, cx, cy - 2, 40, 2.5f, 198, 234, faint);
    arc_stroke(g, cx, cy - 2, 40, 2.5f, 306, 342, faint);
    circle(g, cx, cy - 34, 4.5f, mint);
    Path bell;
    bell.move(cx - 30, cy + 20);
    bell.cubic(cx - 24, cy + 6, cx - 28, cy - 30, cx, cy - 30);
    bell.cubic(cx + 28, cy - 30, cx + 24, cy + 6, cx + 30, cy + 20);
    fill_path(g, bell, mint);
    circle(g, cx, cy + 27, 6, mint);
    MiniOpt o;
    o.col = INK;
    o.dark = true;
    mini_eyes(g, cx, cy - 4, 0.9f, MINI_OPEN, o);
}

/* ------------------------------------------------------- card text data */

struct CardDef
{
    const char* name;
    const char* tag;
    RGB col;
    const char* msg;      // "due" line from the spec (corporate profile)
    void (*ill)(lgfx::LovyanGFX&, float, float, const CardNumbers&);
};

const CardDef CARDS[] = {
    {"Hydration", "HYDRATION", SKY, "Sip time", ill_hydration},
    {"Medication", "MEDICATION", ORANGE, "Medicine time", ill_medication},
    {"Eye break", "EYE BREAK", MINT, "Look away", ill_eye},
    {"Stretch", "STRETCH", MINT, "Stretch break", ill_stretch},
    {"Walk", "WALK", MINT, "Quick walk?", ill_walk},
    {"Meditation", "MEDITATION", LAVENDER, "Breathe", ill_meditation},
    {"Bottle clean", "BOTTLE CLEAN", SKY, "Rinse bottle", ill_bottle},
    {"Healing", "HEALING", LAVENDER, "Self-care time", ill_healing},
    {"Pomodoro", "POMODORO", YELLOW, "Focus block?", ill_pomodoro},
    {"Custom", "REMINDER", MINT, "Time for you", ill_custom},
};
static_assert(sizeof(CARDS) / sizeof(CARDS[0]) == static_cast<size_t>(AuraCard::COUNT), "one definition per card");

/* Card numbers from the spec's text templates (Reminder text tab). */
CardNumbers card_numbers(AuraCard card, const AuraCardStats& st)
{
    CardNumbers c{};
    const uint16_t plan = st.plan;
    const uint16_t done = std::min(st.done, plan);
    const uint16_t next = std::min<uint16_t>(plan, done + 1);
    const uint32_t pct = st.goal_ml ? std::min<uint32_t>(100, (st.ml * 100 + st.goal_ml / 2) / st.goal_ml) : 0;
    c.done = done;
    c.plan = plan;
    c.level = static_cast<float>(pct);
    c.frac = plan ? static_cast<float>(done) / plan : 0.0f;

    switch (card)
    {
        case AuraCard::HYDRATION:
            snprintf(c.big, sizeof(c.big), "%u%%", static_cast<unsigned>(pct));
            snprintf(c.unit, sizeof(c.unit), "%.1f / %.1f L", st.ml / 1000.0, st.goal_ml / 1000.0);
            snprintf(c.line2, sizeof(c.line2), "Sip reminder %u of %u", next, plan);
            c.frac = pct / 100.0f;
            break;
        case AuraCard::MEDICATION:
            snprintf(c.big, sizeof(c.big), "%u/%u", done, plan);
            snprintf(c.unit, sizeof(c.unit), "doses logged");
            snprintf(c.line2, sizeof(c.line2), "As advised - tap when taken");
            break;
        case AuraCard::EYE:
            snprintf(c.big, sizeof(c.big), "%u/%u", done, plan);
            snprintf(c.unit, sizeof(c.unit), "breaks today");
            snprintf(c.line2, sizeof(c.line2), "20 ft away - 20 sec");
            break;
        case AuraCard::STRETCH:
            snprintf(c.big, sizeof(c.big), "%u/%u", done, plan);
            snprintf(c.unit, sizeof(c.unit), "stretches");
            if (st.streak) snprintf(c.line2, sizeof(c.line2), "%u-day streak", st.streak);
            else snprintf(c.line2, sizeof(c.line2), "Tap when done");
            break;
        case AuraCard::WALK:
            snprintf(c.big, sizeof(c.big), "%u/%u", done, plan);
            snprintf(c.unit, sizeof(c.unit), "walks today");
            if (st.streak) snprintf(c.line2, sizeof(c.line2), "%u-day streak", st.streak);
            else snprintf(c.line2, sizeof(c.line2), "Tap when done");
            break;
        case AuraCard::MEDITATION:
            snprintf(c.big, sizeof(c.big), "%u min", st.week_min);
            snprintf(c.unit, sizeof(c.unit), "this week");
            snprintf(c.line2, sizeof(c.line2), "Session %u of %u today", next, plan);
            break;
        case AuraCard::BOTTLE:
            snprintf(c.big, sizeof(c.big), "%u %s", st.rinse_days, st.rinse_days == 1 ? "day" : "days");
            snprintf(c.unit, sizeof(c.unit), "since last rinse");
            snprintf(c.line2, sizeof(c.line2), "Fresh water after");
            c.frac = std::min(1.0f, st.rinse_days / 3.0f);
            break;
        case AuraCard::HEALING:
            snprintf(c.big, sizeof(c.big), "%u/%u", done, plan);
            snprintf(c.unit, sizeof(c.unit), "moments today");
            if (st.streak) snprintf(c.line2, sizeof(c.line2), "%u-day streak", st.streak);
            else snprintf(c.line2, sizeof(c.line2), "Tap when done");
            break;
        case AuraCard::POMODORO:
            snprintf(c.big, sizeof(c.big), "%u min", st.focus_min);
            snprintf(c.unit, sizeof(c.unit), "focused today");
            snprintf(c.line2, sizeof(c.line2), "Block %u of %u - tap to start", next, plan);
            break;
        case AuraCard::CUSTOM:
        default:
            snprintf(c.big, sizeof(c.big), "%u/%u", done, plan);
            snprintf(c.unit, sizeof(c.unit), "done today");
            if (st.streak) snprintf(c.line2, sizeof(c.line2), "%u-day streak", st.streak);
            else snprintf(c.line2, sizeof(c.line2), "Tap when done");
            break;
    }
    return c;
}

} // namespace

/* ================================================================ public */

const char* aura_expr_label(AuraExpr expr)
{
    const size_t i = static_cast<size_t>(expr);
    return i < static_cast<size_t>(AuraExpr::COUNT) ? LABELS[i] : "";
}

const char* aura_expr_kind(AuraExpr expr)
{
    return static_cast<uint8_t>(expr) <= static_cast<uint8_t>(AuraExpr::ASLEEP) ? "MOOD" : "REACTION";
}

uint32_t aura_expr_duration_ms(AuraExpr expr)
{
    const size_t i = static_cast<size_t>(expr);
    return i < static_cast<size_t>(AuraExpr::COUNT) ? ANIMS[i].dur : 0;
}

bool aura_expr_loops(AuraExpr expr)
{
    const size_t i = static_cast<size_t>(expr);
    return i < static_cast<size_t>(AuraExpr::COUNT) && ANIMS[i].loop;
}

const char* aura_card_name(AuraCard card)
{
    const size_t i = static_cast<size_t>(card);
    return i < static_cast<size_t>(AuraCard::COUNT) ? CARDS[i].name : "";
}

namespace
{
/* Draws the eyes for a pose plus animated offsets; kind/label may be nullptr. */
void draw_face_core(lgfx::LovyanGFX& g, const Pose& base, const float o[P_COUNT], uint32_t t_ms,
                    const char* kind, const char* label)
{
    const float t = t_ms / 1000.0f;

    g.fillScreen(c565(NAVY));

    EyeState s{};
    s.w = base.w * o[P_SX];
    s.h = base.h * o[P_SY];
    s.open = base.open + o[P_OPEN];
    s.tilt = base.tilt + o[P_TILT];
    s.rot = base.rot + o[P_ROT];
    s.low = base.low + o[P_LOW];
    s.pupil = base.pupil + o[P_PUPIL];
    s.gx = base.gx + o[P_GX];
    s.gy = base.gy + o[P_GY];
    s.drip = base.drip + o[P_DRIP];
    s.sparkle = base.sparkle + o[P_SPARKLE];
    s.col = mix(NAVY, base.col, base.dim);
    s.shape = base.shape;

    // Face transform: translate to (120 + dx, 106 + dy), rotate, eyes at +/-44 * sx.
    const float fx = 120.0f + o[P_DX], fy = 106.0f + o[P_DY];
    const float rr = s.rot * 3.14159265f / 180.0f;
    for (int side = -1; side <= 1; side += 2)
    {
        const float lx = side * 44.0f * o[P_SX];
        const float ex = fx + lx * std::cos(rr);
        const float ey = fy + lx * std::sin(rr);
        draw_eye(g, ex, ey, s, side, o[P_BLINK], t);
    }

    if (base.zz > 0.02f)
    {
        for (int i = 0; i < 3; ++i)
        {
            const float f = std::fmod(t * 0.35f + i / 3.0f, 1.0f);
            text_at(g, "z", 150 + f * 34, 76 - f * 34, &lgfx::fonts::FreeSansBold9pt7b,
                    over_bg(s.col, base.zz * (1 - f) * 0.9f), lgfx::textdatum_t::baseline_center, (10 + f * 9) / 13.0f);
        }
    }

    if (kind && label)
    {
        tag_text(g, kind, 120, 46, c565(MINT), 140);
        text_at(g, label, 120, 200, &lgfx::fonts::FreeSansBold12pt7b, c565(TEXT_MAIN));
    }
}

static_assert(static_cast<int>(P_COUNT) == static_cast<int>(AL_PARAM_COUNT), "live params follow Param");
static_assert(+P_BLINK == +AL_BLINK && +P_SX == +AL_SX && +P_DRIP == +AL_DRIP, "live params follow Param");
static_assert(+E_BACK == +AL_BACK && +SH_WINK == +AL_WINK, "live ease and shape follow aura_face");

struct LiveDraw
{
    lgfx::LovyanGFX* g;
    uint32_t t_ms;
    bool show_label;
    bool drawn;
};

void draw_live_locked(const AuraLiveExpr* e, void* ctx)
{
    LiveDraw& d = *static_cast<LiveDraw*>(ctx);
    if (!e) return;
    Pose base{};
    const AuraLivePose& p = e->pose;
    base.open = p.open; base.w = p.w; base.h = p.h; base.tilt = p.tilt; base.low = p.low; base.pupil = p.pupil;
    base.gx = p.gx; base.gy = p.gy; base.rot = p.rot; base.drip = p.drip; base.sparkle = p.sparkle;
    base.zz = p.zz; base.dim = p.dim; base.col = hex_rgb(p.col); base.shape = p.shape;
    float o[P_COUNT];
    aura_live_eval(*e, d.t_ms, o);
    draw_face_core(*d.g, base, o, d.t_ms, d.show_label ? (e->reaction ? "LIVE REACTION" : "LIVE MOOD") : nullptr,
                   d.show_label ? e->label : nullptr);
    d.drawn = true;
}
} // namespace

void aura_draw_face(lgfx::LovyanGFX& g, AuraExpr expr, uint32_t t_ms, bool show_label)
{
    if (static_cast<size_t>(expr) >= static_cast<size_t>(AuraExpr::COUNT)) return;
    init_poses();
    float o[P_COUNT];
    anim_at(expr, t_ms, o);
    draw_face_core(g, POSES[static_cast<size_t>(expr)], o, t_ms, show_label ? aura_expr_kind(expr) : nullptr,
                   show_label ? aura_expr_label(expr) : nullptr);
}

bool aura_draw_live(lgfx::LovyanGFX& g, int index, uint32_t t_ms, bool show_label)
{
    LiveDraw d{&g, t_ms, show_label, false};
    aura_live_with(index, draw_live_locked, &d);
    return d.drawn;
}

namespace
{
/* Previous card layout (small drawn icon + number + detail). Used only if a card picture fails to decode. */
void draw_card_classic(lgfx::LovyanGFX& g, AuraCard card, const AuraCardStats& stats, const char* time_text,
                       const char* message)
{
    const size_t idx = static_cast<size_t>(card);
    if (idx >= static_cast<size_t>(AuraCard::COUNT)) return;
    const CardDef& def = CARDS[idx];
    const CardNumbers c = card_numbers(card, stats);
    const uint16_t col = c565(def.col);

    g.fillScreen(c565(NAVY));

    // Progress ring.
    ring(g, 120, 120, 113, 5, over_bg(WHITE, 0.08f));
    if (c.frac > 0.005f) arc_stroke(g, 120, 120, 113, 5, -90, -90 + std::min(1.0f, c.frac) * 360.0f, col);

    // "HABIT  hh:mm" tag.
    char tag[40];
    if (time_text && time_text[0]) snprintf(tag, sizeof(tag), "%s  %s", def.tag, time_text);
    else snprintf(tag, sizeof(tag), "%s", def.tag);
    tag_text(g, tag, 120, 36, col, 140);

    def.ill(g, 120, 92, c);

    static const lgfx::IFont* const MSG_FONTS[] = {&lgfx::fonts::FreeSansBold12pt7b, &lgfx::fonts::FreeSansBold9pt7b};
    static const lgfx::IFont* const MSG_FONTS_LONG[] = {&lgfx::fonts::FreeSansBold12pt7b, &lgfx::fonts::FreeSansBold9pt7b, &lgfx::fonts::DejaVu12};
    if (message && message[0]) fit_text(g, message, 120, 152, 180, MSG_FONTS_LONG, 3, c565(TEXT_MAIN));
    else fit_text(g, def.msg, 120, 152, 180, MSG_FONTS, 2, c565(TEXT_MAIN));

    // Big number + unit, centred together on one baseline.
    // Step down font pairs until the line fits inside the ring at this height
    // (round panel: chord at y~165 is ~208 px, minus the ring and a margin).
    static constexpr int BIG_MAX_W = 172;
    static const lgfx::IFont* const BIG_FONTS[] = {&lgfx::fonts::FreeSansBold18pt7b, &lgfx::fonts::FreeSansBold12pt7b, &lgfx::fonts::FreeSansBold12pt7b};
    static const lgfx::IFont* const UNIT_FONTS[] = {&lgfx::fonts::FreeSans9pt7b, &lgfx::fonts::FreeSans9pt7b, &lgfx::fonts::DejaVu9};
    g.setTextSize(1.0f);
    int w1 = 0, w2 = 0, pick = 0;
    for (; pick < 3; ++pick)
    {
        g.setFont(BIG_FONTS[pick]);
        w1 = g.textWidth(c.big);
        g.setFont(UNIT_FONTS[pick]);
        w2 = g.textWidth(c.unit);
        if (w1 + 6 + w2 <= BIG_MAX_W || pick == 2) break;
    }
    const float x0 = 120.0f - (w1 + 6 + w2) / 2.0f;
    text_at(g, c.big, x0, 180, BIG_FONTS[pick], col, lgfx::textdatum_t::baseline_left);
    text_at(g, c.unit, x0 + w1 + 6, 180, UNIT_FONTS[pick], c565(TEXT_MUTE), lgfx::textdatum_t::baseline_left);

    if (c.line2[0])
    {
        static const lgfx::IFont* const L2_FONTS[] = {&lgfx::fonts::DejaVu12, &lgfx::fonts::DejaVu9};
        fit_text(g, c.line2, 120, 197, 146, L2_FONTS, 2, c565(TEXT_DIM));
    }

    // Dots: one per planned reminder (max 10), filled when done.
    if (c.plan > 1)
    {
        const int n = std::min<int>(10, c.plan);
        const float sp = 11, x = 120 - (n - 1) * sp / 2;
        for (int i = 0; i < n; ++i) circle(g, x + i * sp, 211, 3.2f, i < c.done ? col : over_bg(WHITE, 0.18f));
    }
}
} // namespace

/* ---------------------------------------------------------------- bold cards
 * Bold reminder cards from the FROST Aura portal: one big flat picture per
 * reminder (240x240 PNG, exported with the portal's "art only" option), with
 * the firmware drawing the progress ring, the title and the progress dots on
 * top, at the positions the portal uses (title baseline y=203, dots on an arc
 * r=104 centred at y=224, r=3.8, 12.5 px apart; status ring r=113, 3 px, green /
 * orange / red as on the home screen). Hydration has five pictures for the
 * glass's water level. */
#define CARD_PNG(n) extern const uint8_t card_##n##_start[] asm("_binary_card_" #n "_png_start");                     extern const uint8_t card_##n##_end[] asm("_binary_card_" #n "_png_end");
CARD_PNG(hydration_0) CARD_PNG(hydration_25) CARD_PNG(hydration_50) CARD_PNG(hydration_75) CARD_PNG(hydration_100)
CARD_PNG(medication) CARD_PNG(eye) CARD_PNG(stretch) CARD_PNG(walk) CARD_PNG(meditation)
CARD_PNG(bottle) CARD_PNG(healing) CARD_PNG(pomodoro) CARD_PNG(custom)
#undef CARD_PNG

namespace
{
struct CardPng
{
    const uint8_t* start;
    const uint8_t* end;
};
#define CP(n) {card_##n##_start, card_##n##_end}
const CardPng CARD_ART[] = {
    CP(hydration_50), CP(medication), CP(eye), CP(stretch), CP(walk),
    CP(meditation), CP(bottle), CP(healing), CP(pomodoro), CP(custom),
};
const CardPng HYDRATION_ART[] = {CP(hydration_0), CP(hydration_25), CP(hydration_50), CP(hydration_75), CP(hydration_100)};
#undef CP
static_assert(sizeof(CARD_ART) / sizeof(CARD_ART[0]) == static_cast<size_t>(AuraCard::COUNT), "one picture per card");
} // namespace

void aura_draw_card(lgfx::LovyanGFX& g, AuraCard card, const AuraCardStats& stats, const char* time_text,
                    const char* message, const AuraTitleStyle& title)
{
    const size_t idx = static_cast<size_t>(card);
    if (idx >= static_cast<size_t>(AuraCard::COUNT)) return;
    const CardDef& def = CARDS[idx];
    const CardNumbers c = card_numbers(card, stats);
    const uint16_t col = c565(def.col);

    CardPng art = CARD_ART[idx];
    if (card == AuraCard::HYDRATION)
    {
        const int step = std::min(4, std::max(0, static_cast<int>((c.level + 12.5f) / 25.0f)));
        art = HYDRATION_ART[step];
    }

    g.fillScreen(c565(NAVY));
    if (!g.drawPng(art.start, static_cast<uint32_t>(art.end - art.start), 0, 0))
    {
        draw_card_classic(g, card, stats, time_text, message);
        return;
    }

    // Status ring on top of the picture (portal cardStatus): red / orange by missed reminders of this
    // habit since its last acknowledge (water also by hours since the last drink), green once one is done.
    ring(g, 120, 120, 113, 3, over_bg(WHITE, 0.08f));
    {
        const unsigned miss = stats.missed;
        const bool water = card == AuraCard::HYDRATION && stats.hours_since >= 0;
        const float h = water ? static_cast<float>(stats.hours_since) : 0.0f;
        uint32_t sc = 0;  // 0 = no status yet (track only)
        if (miss >= tune_u(TuneId::DISPLAY_RING_BAD_MISSED) || (water && h >= tune_f(TuneId::DISPLAY_RING_BAD_H))) sc = 0xE5484D;
        else if (miss >= tune_u(TuneId::DISPLAY_RING_WARN_MISSED) || (water && h >= tune_f(TuneId::DISPLAY_RING_WARN_H))) sc = 0xF2A65A;
        else if (c.done > 0 || water) sc = 0x5DCAA5;
        if (sc) ring(g, 120, 120, 113, 3, c565(hex_rgb(sc)));
    }

    // Title: the medicine / custom label when given, else the reminder's line.
    static const lgfx::IFont* const TITLE_FONTS[] = {&lgfx::fonts::FreeSansBold12pt7b, &lgfx::fonts::FreeSansBold9pt7b, &lgfx::fonts::DejaVu12};
    const float title_y = c.plan >= 1 ? 203 : 213;
    if (message && message[0]) title_text(g, message, title_y, title, TITLE_FONTS, 3);
    else fit_text(g, def.msg, 120, title_y, 160, TITLE_FONTS, 3, c565(TEXT_MAIN));

    // Dots: one per planned reminder (max 10), filled when done, on an arc that follows the ring.
    if (c.plan >= 1)
    {
        const int n = std::min<int>(10, c.plan);
        constexpr float ARC_R = 104.0f, CY = 224.0f - ARC_R, STEP = 12.5f / ARC_R;
        for (int i = 0; i < n; ++i)
        {
            const float a = static_cast<float>(M_PI) / 2.0f + ((n - 1) / 2.0f - i) * STEP;
            circle(g, 120 + ARC_R * std::cos(a), CY + ARC_R * std::sin(a), 3.8f, i < c.done ? col : over_bg(WHITE, 0.16f));
        }
    }
}
