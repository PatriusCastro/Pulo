// The liquid glass: what is behind the taskbar, blurred, bent at each pill's edge as by a thick
// rounded slab, and lit. Worked out on the processor, for the pills' own pixels only: as Direct2D
// effects, on the graphics device Explorer draws with too, it held the taskbar up for 50-170 ms.
// Apart from tap.cpp so preview.cpp can draw it to a file and check it.
#pragma once
#include <windows.h>
#include <emmintrin.h>
#include <algorithm>
#include <cmath>
#include <vector>

// A pill's place in the strip, in its pixels.
struct Lens {
    float x = 0, y = 0, w = 0, h = 0, r = 0;
    bool operator==(const Lens&) const = default;
};

// Lengths in DIP.
struct Look {
    float blur = 12;          // sigma: how far shapes behind melt into each other
    float edge_blur = 8;      // the curved edge is clearer, so its bending shows
    float saturation = 1.5f;  // blurring greys colours out
    float dim = 0.66f;        // dark glass: how much white behind is darkened, so white icons and the clock stay readable
    float lift = 0.07f;       // dark glass: white added all over, so it reads as glass over black too
    float bezel = 14;         // how far in from the edge the glass curves
    float bend = 24;          // how far inward the very edge looks: past the bezel, so it mirrors the inside
    float rim = 0.6f;         // the lit edge, in the colours behind it
    float glint = 0.55f;      // white light at the corners facing it
};

class Liquid {
    // Blue, green, red and nothing, worked on together (SSE2: every x64 processor has it).
    struct Rgb {
        __m128 v = _mm_setzero_ps();
        Rgb() = default;
        Rgb(__m128 x) : v(x) {}
        Rgb(float x) : v(_mm_set1_ps(x)) {}
        friend Rgb operator+(Rgb a, Rgb b) { return _mm_add_ps(a.v, b.v); }
        friend Rgb operator-(Rgb a, Rgb b) { return _mm_sub_ps(a.v, b.v); }
        friend Rgb operator*(Rgb a, Rgb b) { return _mm_mul_ps(a.v, b.v); }
        Rgb held() const { return _mm_min_ps(_mm_max_ps(v, _mm_setzero_ps()), _mm_set1_ps(1)); }  // within 0-1
        float b() const { return _mm_cvtss_f32(v); }
        float g() const { return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 1)); }
        float r() const { return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 2)); }
        float luma() const { return b() * 0.0722f + g() * 0.7152f + r() * 0.2126f; }
    };
    static Rgb mix(Rgb a, Rgb b, float t) { return a + (b - a) * t; }
    struct Cell {  // one pixel of the curved edge
        float dx = 0, dy = 0;  // where it looks instead, pixels
        float clear = 0, rim = 0, glint = 0;
    };
    struct Pill {
        int x0, y0, x1, y1;       // its pixels in the strip
        std::vector<Cell> cells;
    };
    // Half the size: the blur hides it, and it is four times less work.
    struct Half {
        int x0 = 0, w = 0, h = 0;
        std::vector<Rgb> px;
        Rgb at(float x, float y) const {  // strip pixels
            float fx = std::clamp((x - x0) / 2 - 0.25f, 0.f, w - 1.001f), fy = std::clamp(y / 2 - 0.25f, 0.f, h - 1.001f);
            int ix = (int)fx, iy = (int)fy;
            float u = fx - ix, v = fy - iy;
            const Rgb *a = &px[(size_t)iy * w + ix], *b = a + w;
            return mix(mix(a[0], a[1], u), mix(b[0], b[1], u), v);
        }
    };

    Look look;
    float scale = 1;
    int W = 0, H = 0;
    std::vector<Pill> pills;
    std::vector<Rgb> line;

    // One line of a box blur, its ends held: three in a row are close to a Gaussian.
    void box(Rgb* p, int n, int step, int r) {
        if (r < 1) return;
        line.resize(n);
        for (int i = 0; i < n; i++) line[i] = p[(size_t)i * step];
        Rgb sum{};
        for (int i = -r; i <= r; i++) sum = sum + line[std::clamp<int>(i, 0, n - 1)];
        Rgb f = 1.f / (2 * r + 1);
        for (int i = 0; i < n; i++) {
            p[(size_t)i * step] = sum * f;
            sum = sum + line[std::min<int>(i + r + 1, n - 1)] - line[std::max<int>(i - r, 0)];
        }
    }
    void blur(Half& a, float sigma) {  // sigma: strip pixels
        int r = (int)std::lround((std::sqrt(4 * sigma * sigma / 4 + 1) - 1) / 2);
        for (int pass = 0; pass < 3; pass++) {
            for (int y = 0; y < a.h; y++) box(&a.px[(size_t)y * a.w], a.w, 1, r);
            for (int x = 0; x < a.w; x++) box(&a.px[x], a.h, a.w, r);
        }
    }

public:
    void shape(int w, int h, const std::vector<Lens>& lenses, float dip, const Look& l) {
        W = w, H = h, scale = dip, look = l;
        pills.clear();
        for (auto& p : lenses) {
            Pill q{std::max<int>(0, (int)p.x - 1), std::max<int>(0, (int)p.y - 1), std::min<int>(w, (int)std::ceil(p.x + p.w) + 1), std::min<int>(h, (int)std::ceil(p.y + p.h) + 1), {}};
            if (q.x1 <= q.x0 || q.y1 <= q.y0) continue;
            q.cells.resize((size_t)(q.x1 - q.x0) * (q.y1 - q.y0));
            float cx = p.x + p.w / 2, cy = p.y + p.h / 2, bezel = std::min<float>(look.bezel, p.h / 2 / scale);
            for (int y = q.y0; y < q.y1; y++)
                for (int x = q.x0; x < q.x1; x++) {
                    // Distance to a rounded rectangle's edge, and the way out (nx, ny).
                    float px = x + 0.5f - cx, py = y + 0.5f - cy;
                    float qx = std::fabs(px) - p.w / 2 + p.r, qy = std::fabs(py) - p.h / 2 + p.r;
                    float ox = std::max<float>(qx, 0.f), oy = std::max<float>(qy, 0.f), len = std::hypot(ox, oy);
                    float in = (p.r - len - std::min<float>(std::max<float>(qx, qy), 0.f)) / scale;  // DIP inside the edge
                    if (in >= bezel) continue;
                    float nx = len > 0 ? ox / len : qx > qy ? 1.f : 0.f, ny = len > 0 ? oy / len : qx > qy ? 0.f : 1.f;
                    if (px < 0) nx = -nx;
                    if (py < 0) ny = -ny;
                    auto& c = q.cells[(size_t)(y - q.y0) * (q.x1 - q.x0) + (x - q.x0)];
                    float t = std::clamp(1 - in / bezel, 0.f, 1.f);
                    float bend = (1 - std::sqrt(1 - t * t)) * look.bend * scale;  // a quarter circle's curve: gentle, then steep at the edge
                    c.dx = -bend * nx, c.dy = -bend * ny;
                    c.clear = t * t;
                    // Light from the top left, and its echo leaving by the bottom right. Leaning the way out
                    // with the place along the pill gathers it near those corners: a long side lit evenly is only a line.
                    float lx = nx + 0.9f * px / (p.w / 2), ly = ny + 0.35f * py / (p.h / 2), ll = std::max<float>(std::hypot(lx, ly), 0.01f);
                    float facing = -(lx * 0.64f + ly * 0.77f) / ll;
                    float lit = facing > 0 ? facing * facing * facing : -0.6f * facing * facing * facing;
                    float edge = std::clamp(1 - (in - 0.8f) / 0.8f, 0.f, 1.f), inner = std::exp(-in / 3.5f);
                    c.rim = std::min<float>(look.rim * (edge * (0.6f + 0.8f * lit) + 0.35f * inner * lit), 1.f);
                    c.glint = std::min<float>(look.glint * (edge * lit * lit + 0.18f * inner * lit), 1.f);
                }
            pills.push_back(std::move(q));
        }
    }

    // in: the strip, BGRA. out: the same size; only the pills' pixels are written.
    void draw(const BYTE* in, BYTE* out, bool dark) {
        for (auto& p : pills) {
            int reach = (int)((look.blur * 3 + look.bend) * scale);
            Half a;
            a.x0 = std::max<int>(0, p.x0 - reach) & ~1;
            int x1 = std::min<int>(W, p.x1 + reach);
            a.w = std::max<int>(2, (x1 - a.x0 + 1) / 2), a.h = std::max<int>(2, (H + 1) / 2);
            a.px.resize((size_t)a.w * a.h);
            for (int y = 0; y < a.h; y++)
                for (int x = 0; x < a.w; x++) {
                    int s[3]{};
                    for (int j = 0; j < 4; j++) {
                        const BYTE* q = in + ((size_t)std::min<int>(2 * y + j / 2, H - 1) * W + std::min<int>(a.x0 + 2 * x + j % 2, W - 1)) * 4;
                        for (int k = 0; k < 3; k++) s[k] += q[k];
                    }
                    a.px[(size_t)y * a.w + x] = Rgb(_mm_setr_ps((float)s[0], (float)s[1], (float)s[2], 0)) * (1 / 1020.f);
                }
            Half b = a;
            blur(a, look.blur * scale);
            blur(b, look.edge_blur * scale);
            for (int y = p.y0; y < p.y1; y++)
                for (int x = p.x0; x < p.x1; x++) {
                    auto& c = p.cells[(size_t)(y - p.y0) * (p.x1 - p.x0) + (x - p.x0)];
                    float X = x + 0.5f, Y = y + 0.5f;
                    Rgb smooth = a.at(X + c.dx, Y + c.dy), v = smooth;
                    if (c.clear > 0.01f) v = mix(v, b.at(X + c.dx, Y + c.dy), c.clear);
                    auto vivid = [&](Rgb q) { return mix(q.luma(), q, look.saturation).held(); };
                    v = vivid(v);
                    if (dark) {
                        // By the darkest channel: white and grey go dark, a strong yellow or pink stays.
                        float white = std::min<float>(std::min<float>(v.b(), v.g()), v.r());
                        v = mix(v * (1 - look.dim * std::clamp(0.75f * white + 0.55f * v.luma() - 0.2f, 0.f, 1.f)), 1.f, look.lift);
                    }
                    if (c.rim > 0) v = mix(v, (vivid(smooth) * 1.5f + 0.16f).held(), c.rim);  // from the smooth picture, or the edge comes out in bits
                    v = mix(v, 1.f, c.glint);
                    // Ordered noise of under one level: the wide gradients showed steps.
                    static constexpr float D[4][4]{{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
                    BYTE* o = out + ((size_t)y * W + x) * 4;
                    __m128i n = _mm_cvttps_epi32((v.held() * 255 + D[y & 3][x & 3] / 16).v);
                    n = _mm_packus_epi16(_mm_packs_epi32(n, n), n);
                    int bgr = _mm_cvtsi128_si32(n);
                    memcpy(o, &bgr, 4);
                    o[3] = 255;
                }
        }
    }
};
