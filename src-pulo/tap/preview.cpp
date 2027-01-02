// Draws the glass over a picture, and checks it: preview.exe strip.bgra width height out.bgra scale [x y w h]...
// (pills in DIP). From a Visual Studio prompt, in tap/: cl /std:c++20 /EHsc /O2 preview.cpp
#include "liquid.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>

static void check(bool ok, const char* what) {
    if (!ok) fprintf(stderr, "glass check failed: %s\n", what), exit(1);
}

static void check_glass() {
    // Left half red, right half blue, under one pill.
    const int w = 400, h = 72;
    std::vector<BYTE> in(w * h * 4, 255), out(w * h * 4, 7);
    for (int i = 0; i < w * h; i++) in[i * 4] = i % w < w / 2 ? 0 : 255, in[i * 4 + 1] = 0, in[i * 4 + 2] = i % w < w / 2 ? 255 : 0;
    Liquid l;
    l.shape(w, h, {{20, 5, 360, 62, 18}}, 1.5f, {});
    l.draw(in.data(), out.data(), true);
    auto at = [&](int x, int y, int k) { return (int)out[(y * w + x) * 4 + k]; };
    check(at(60, 36, 2) > 180 && at(60, 36, 0) < 60, "red stays red far from the blue");
    check(at(340, 36, 0) > 180 && at(340, 36, 2) < 60, "blue stays blue");
    check(at(200, 36, 0) > 60 && at(200, 36, 2) > 60, "they melt where they meet");
    check(at(5, 36, 3) == 7, "nothing is drawn outside the pill");
    std::fill(in.begin(), in.end(), (BYTE)255);
    l.draw(in.data(), out.data(), true);
    check(at(200, 36, 1) < 130, "dark glass over white is dark enough for white text");
    l.draw(in.data(), out.data(), false);
    check(at(200, 36, 1) > 250, "light glass over white stays white");
    l.shape(w, h, {{-30, -4, 50, 90, 12}, {390, 0, 40, 72, 12}}, 1.5f, {});  // partly outside: must not write there
    l.draw(in.data(), out.data(), true);
}

int main(int argc, char** argv) {
    check_glass();
    puts("glass ok");
    if (argc < 10) return 0;
    int w = atoi(argv[2]), h = atoi(argv[3]);
    float scale = (float)atof(argv[5]);
    std::vector<BYTE> in((size_t)w * h * 4);
    FILE* f = nullptr;
    if (fopen_s(&f, argv[1], "rb") || fread(in.data(), 1, in.size(), f) != in.size()) return puts("cannot read the picture"), 1;
    fclose(f);
    std::vector<Lens> lenses;
    for (int i = 6; i + 3 < argc; i += 4) {
        float v[4];
        for (int k = 0; k < 4; k++) v[k] = (float)atof(argv[i + k]) * scale;
        lenses.push_back({v[0], v[1], v[2], v[3], std::min<float>(v[2], v[3]) * 2 / 7});
    }
    Liquid l;
    l.shape(w, h, lenses, scale, {});
    auto out = in, px = in;
    auto t = std::chrono::steady_clock::now();
    for (int i = 0; i < 50; i++) l.draw(in.data(), px.data(), true);
    printf("%.2f ms a picture\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count() / 50);
    l.draw(in.data(), out.data(), true);
    if (fopen_s(&f, argv[4], "wb")) return 1;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
}
