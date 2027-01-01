// The liquid glass drawing: what is behind the taskbar, softly blurred, bent at each pill's edge as
// by a thick rounded slab, and lit. Apart from tap.cpp so preview.cpp can draw it to a file: the
// taskbar is kept out of screen capture, so no screenshot shows it.
#pragma once
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <d2d1effects.h>
#include <winrt/base.h>
#include <algorithm>
#include <cmath>
#include <vector>

// A pill's place in the strip, in its pixels.
struct Lens {
    float x = 0, y = 0, w = 0, h = 0, r = 0;
    bool operator==(const Lens&) const = default;
};

// DIP, and strengths
constexpr float BLUR_SIGMA = 7;     // shapes behind melt, their colours stay apart
constexpr float EDGE_SIGMA = 1.5f;  // the curved edge is clearer, so its bending shows
constexpr float SATURATION = 1.4f;  // blurring greys colours out
constexpr float DIM = 1.1f, DIM_FROM = 0.41f;  // dark glass darkens what is brighter than DIM_FROM behind it, white by 65%, so white icons and the clock stay readable
constexpr float WARM = 0.25f;       // and gives back red where it was yellow or orange, which black alone turns olive
constexpr float BEZEL = 14;         // how far in from the edge the glass curves
constexpr float BEND = 26;          // how far inward the very edge looks: past the bezel, so it mirrors the inside
constexpr float RIM_W = 1.1f;       // the lit edge's width

// What shape_lenses works out for each pixel of the strip.
struct Shape {
    std::vector<BYTE> map;    // where the glass looks instead: red across, green down, 128 is straight through (D2D's displacement map)
    std::vector<BYTE> clear;  // alpha: how much of the clearer picture shows
    std::vector<BYTE> rim;    // alpha: how much the edge glows in the colours behind it
    std::vector<BYTE> light;  // premultiplied: white glints and the shade inside the edge
};

inline Shape shape_lenses(UINT w, UINT h, const std::vector<Lens>& lenses, float scale) {
    size_t n = (size_t)w * h * 4;
    Shape s{std::vector<BYTE>(n, 128), std::vector<BYTE>(n), std::vector<BYTE>(n), std::vector<BYTE>(n)};
    for (size_t i = 3; i < n; i += 4) s.map[i] = 255;
    auto byte = [](float v) { return (BYTE)std::lround(255 * std::clamp(v, 0.f, 1.f)); };
    for (auto& l : lenses) {
        float cx = l.x + l.w / 2, cy = l.y + l.h / 2;
        int x0 = std::max<int>(0, (int)l.x - 2), x1 = std::min<int>((int)w, (int)(l.x + l.w) + 3);
        int y0 = std::max<int>(0, (int)l.y - 2), y1 = std::min<int>((int)h, (int)(l.y + l.h) + 3);
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                // Distance to a rounded rectangle's edge, and the way out (nx, ny).
                float px = x + 0.5f - cx, py = y + 0.5f - cy;
                float qx = std::fabs(px) - l.w / 2 + l.r, qy = std::fabs(py) - l.h / 2 + l.r;
                float ox = std::max<float>(qx, 0.f), oy = std::max<float>(qy, 0.f), len = std::hypot(ox, oy);
                float in = (l.r - len - std::min<float>(std::max<float>(qx, qy), 0.f)) / scale;  // DIP inside the edge
                if (in >= BEZEL) continue;
                float nx = len > 0 ? ox / len : qx > qy ? 1.f : 0.f, ny = len > 0 ? oy / len : qx > qy ? 0.f : 1.f;
                if (px < 0) nx = -nx;
                if (py < 0) ny = -ny;
                size_t at = ((size_t)y * w + x) * 4;
                float t = std::clamp(1 - in / BEZEL, 0.f, 1.f);
                float bend = 1 - std::sqrt(1 - t * t);  // a quarter circle's curve: gentle, then steep at the edge
                s.map[at + 2] = (BYTE)std::lround(127.5f - 127 * bend * nx);
                s.map[at + 1] = (BYTE)std::lround(127.5f - 127 * bend * ny);
                s.clear[at + 3] = byte(t * t * 1.3f);

                // Light from the top left, and its echo leaving by the bottom right. Leaning the way out
                // with the place along the pill gathers it near those corners: a long side lit evenly is only a line.
                float lx = nx + 0.9f * px / (l.w / 2), ly = ny + 0.35f * py / (l.h / 2), ll = std::max<float>(std::hypot(lx, ly), 0.01f);
                float facing = -(lx * 0.64f + ly * 0.77f) / ll;
                float lit = facing > 0 ? facing * facing * facing : -0.6f * facing * facing * facing;
                float edge = std::clamp(1 - (in - RIM_W) * scale, 0.f, 1.f);  // the lit edge, its inner side smooth
                float inner = std::exp(-in / 2.5f);
                s.rim[at + 3] = byte(edge * (0.45f + 0.55f * lit) + 0.25f * inner * lit);
                float glint = 0.75f * edge * lit * lit + 0.10f * inner * lit;
                // The darker line just inside the edge, where a thick slab turns light away.
                float d = (in - 3) / 2.2f, shade = (0.24f * std::exp(-d * d) + 0.10f * t) * (1 - glint) * (1 - edge);
                s.light[at] = s.light[at + 1] = s.light[at + 2] = byte(glint);
                s.light[at + 3] = byte(glint + shade);
            }
    }
    return s;
}

struct Liquid {
    winrt::com_ptr<ID2D1Bitmap1> behind, map, clear, rim, light;
    winrt::com_ptr<ID2D1Effect> body, dim, glow, all;
    std::vector<winrt::com_ptr<ID2D1Effect>> parts;  // the effects between them

    // The whole picture is one effect graph, so what its layers share (the blurs) is drawn once.
    HRESULT make(ID2D1DeviceContext* dc, UINT w, UINT h, float scale) try {
        using winrt::check_hresult;
        auto bitmap = [&](D2D1_ALPHA_MODE alpha) {
            winrt::com_ptr<ID2D1Bitmap1> b;
            check_hresult(dc->CreateBitmap({w, h}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha)), b.put()));
            return b;
        };
        behind = bitmap(D2D1_ALPHA_MODE_IGNORE), map = bitmap(D2D1_ALPHA_MODE_IGNORE);
        clear = bitmap(D2D1_ALPHA_MODE_PREMULTIPLIED), rim = bitmap(D2D1_ALPHA_MODE_PREMULTIPLIED), light = bitmap(D2D1_ALPHA_MODE_PREMULTIPLIED);
        auto effect = [&](const CLSID& id) {
            winrt::com_ptr<ID2D1Effect> e;
            check_hresult(dc->CreateEffect(id, e.put()));
            parts.push_back(e);
            return e;
        };
        // What is behind, blurred, bent, its colours brought back.
        auto seen = [&](float sigma) {
            auto blur = effect(CLSID_D2D1GaussianBlur), bend = effect(CLSID_D2D1DisplacementMap), vivid = effect(CLSID_D2D1Saturation);
            blur->SetInput(0, behind.get());
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma * scale);
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);  // no dark fringe at the edges
            bend->SetInputEffect(0, blur.get());
            bend->SetInput(1, map.get());
            bend->SetValue(D2D1_DISPLACEMENTMAP_PROP_SCALE, 2 * BEND * scale);
            bend->SetValue(D2D1_DISPLACEMENTMAP_PROP_X_CHANNEL_SELECT, D2D1_CHANNEL_SELECTOR_R);
            bend->SetValue(D2D1_DISPLACEMENTMAP_PROP_Y_CHANNEL_SELECT, D2D1_CHANNEL_SELECTOR_G);
            vivid->SetInputEffect(0, bend.get());
            vivid->SetValue(D2D1_SATURATION_PROP_SATURATION, SATURATION);
            return vivid;
        };
        auto masked = [&](ID2D1Effect* picture, ID2D1Bitmap1* by) {
            auto e = effect(CLSID_D2D1Composite);
            e->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_IN);
            e->SetInputEffect(0, picture);
            e->SetInput(1, by);
            return e;
        };
        body = effect(CLSID_D2D1Composite);
        body->SetInputEffect(0, seen(BLUR_SIGMA).get());
        body->SetInputEffect(1, masked(seen(EDGE_SIGMA).get(), clear.get()).get());
        // Black, more opaque the brighter the picture: white turns grey, and a strong blue or magenta stays.
        dim = effect(CLSID_D2D1ColorMatrix);
        dim->SetInputEffect(0, body.get());
        dim->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT);  // what we give is premultiplied already
        dim->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(WARM, 0, 0, DIM * 0.2126f, 0, 0, 0, DIM * 0.7152f, -WARM, 0, 0, DIM * 0.0722f, 0, 0, 0, 0, 0, 0, 0, -DIM * DIM_FROM));
        dim->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT, TRUE);  // or dark parts would come out lighter
        // The edge's own colour: what is behind, much brighter.
        auto bright = effect(CLSID_D2D1ColorMatrix);
        bright->SetInputEffect(0, body.get());
        bright->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, D2D1::Matrix5x4F(1.5f, 0, 0, 0, 0, 1.5f, 0, 0, 0, 0, 1.5f, 0, 0, 0, 0, 1, 0.16f, 0.16f, 0.16f, 0));
        bright->SetValue(D2D1_COLORMATRIX_PROP_CLAMP_OUTPUT, TRUE);
        glow = masked(bright.get(), rim.get());
        all = effect(CLSID_D2D1Composite);
        return S_OK;
    } catch (...) {
        return winrt::to_hresult();
    }

    HRESULT shape(UINT w, UINT h, const std::vector<Lens>& lenses, float scale) {
        Shape s = shape_lenses(w, h, lenses, scale);
        for (auto [to, from] : {std::pair{&map, &s.map}, {&clear, &s.clear}, {&rim, &s.rim}, {&light, &s.light}})
            if (HRESULT hr = (*to)->CopyFromMemory(nullptr, from->data(), w * 4); FAILED(hr)) return hr;
        return S_OK;
    }

    // pixels: the strip, BGRA. to: a target of the same size.
    HRESULT draw(ID2D1DeviceContext* dc, ID2D1Bitmap1* to, const BYTE* pixels, UINT w, bool dark) {
        if (HRESULT hr = behind->CopyFromMemory(nullptr, pixels, w * 4); FAILED(hr)) return hr;
        UINT32 n = 0;
        all->SetInputCount(dark ? 4 : 3);
        all->SetInputEffect(n++, body.get());
        if (dark) all->SetInputEffect(n++, dim.get());
        all->SetInputEffect(n++, glow.get());
        all->SetInput(n, light.get());
        dc->SetTarget(to);
        dc->SetDpi(96, 96);  // pixels, like the capture
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0, 0));
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->DrawImage(all.get(), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        HRESULT hr = dc->EndDraw();
        dc->SetTarget(nullptr);
        return hr;
    }
};
