// Draws the glass over a picture, to look at it: preview.exe in.png out.png scale tint [x y w h]...
// (pills in DIP). Also checks the lens. From a Visual Studio prompt, in tap/:
//   cl /std:c++20 /EHsc /O2 /MT /DUNICODE preview.cpp /link d2d1.lib d3d11.lib dxguid.lib windowscodecs.lib ole32.lib WindowsApp.lib
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <cstdio>
#include <cstdlib>
#include "liquid.h"
using winrt::check_hresult;
using winrt::com_ptr;

static void check(bool ok, const char* what) {
    if (!ok) fprintf(stderr, "lens check failed: %s\n", what), exit(1);
}

static void check_lens() {
    Shape s = shape_lenses(200, 60, {{10, 5, 180, 50, 14}}, 1);
    auto at = [&](int x, int y, int c) { return (int)s.map[(y * 200 + x) * 4 + c]; };
    check(at(100, 30, 1) == 128 && at(100, 30, 2) == 128, "the middle looks straight through");
    check(at(100, 6, 1) > 180 && at(100, 53, 1) < 75, "top and bottom edges look inward");
    check(at(11, 30, 2) > 180 && at(188, 30, 2) < 75, "left and right ends look inward");
    check(at(2, 30, 2) == 128 && s.light[(30 * 200 + 2) * 4 + 3] == 0, "nothing bends outside the pill");
}

int wmain(int argc, wchar_t** argv) {
    check_lens();
    if (argc < 9) return puts("lens ok"), 0;
    winrt::init_apartment();
    float scale = (float)_wtof(argv[3]), tint = (float)_wtof(argv[4]) / 100;
    std::vector<Lens> lenses;
    for (int i = 5; i + 3 < argc; i += 4) {
        float v[4];
        for (int k = 0; k < 4; k++) v[k] = (float)_wtof(argv[i + k]) * scale;
        lenses.push_back({v[0], v[1], v[2], v[3], std::min<float>(v[2], v[3]) * 2 / 7});
    }
    auto wic = winrt::create_instance<IWICImagingFactory>(CLSID_WICImagingFactory);
    com_ptr<IWICBitmapDecoder> dec;
    com_ptr<IWICBitmapFrameDecode> frame;
    com_ptr<IWICFormatConverter> conv;
    check_hresult(wic->CreateDecoderFromFilename(argv[1], nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, dec.put()));
    check_hresult(dec->GetFrame(0, frame.put()));
    check_hresult(wic->CreateFormatConverter(conv.put()));
    check_hresult(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
    UINT w, h;
    conv->GetSize(&w, &h);
    std::vector<BYTE> px((size_t)w * h * 4);
    check_hresult(conv->CopyPixels(nullptr, w * 4, (UINT)px.size(), px.data()));

    com_ptr<ID3D11Device> dev;
    com_ptr<ID2D1Factory1> fac;
    com_ptr<ID2D1Device> d2;
    com_ptr<ID2D1DeviceContext> dc;
    check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr));
    check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, fac.put()));
    check_hresult(fac->CreateDevice(dev.as<IDXGIDevice>().get(), d2.put()));
    check_hresult(d2->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.put()));
    auto fmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    com_ptr<ID2D1Bitmap1> glassy, out, read;
    check_hresult(dc->CreateBitmap({w, h}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmt), glassy.put()));
    check_hresult(dc->CreateBitmap({w, h}, px.data(), w * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmt), out.put()));
    check_hresult(dc->CreateBitmap({w, h}, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt), read.put()));
    Liquid glass;
    check_hresult(glass.make(dc.get(), w, h, scale));
    check_hresult(glass.shape(w, h, lenses, scale));
    check_hresult(glass.draw(dc.get(), glassy.get(), px.data(), w, true));

    // The tint, as Pill draws it on dark glass: short of the edge.
    dc->SetTarget(out.get());
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    for (auto& l : lenses) {
        D2D1_RECT_F r{l.x, l.y, l.x + l.w, l.y + l.h};
        com_ptr<ID2D1BitmapBrush> fill;
        com_ptr<ID2D1SolidColorBrush> grey;
        check_hresult(dc->CreateBitmapBrush(glassy.get(), fill.put()));
        check_hresult(dc->CreateSolidColorBrush(D2D1::ColorF(30 / 255.f, 30 / 255.f, 34 / 255.f, tint), grey.put()));
        dc->FillRoundedRectangle({r, l.r, l.r}, fill.get());
        float e = scale;
        dc->FillRoundedRectangle({{r.left + e, r.top + e, r.right - e, r.bottom - e}, l.r - e, l.r - e}, grey.get());
    }
    check_hresult(dc->EndDraw());
    check_hresult(read->CopyFromBitmap(nullptr, out.get(), nullptr));
    D2D1_MAPPED_RECT m;
    check_hresult(read->Map(D2D1_MAP_OPTIONS_READ, &m));
    com_ptr<IWICStream> file;
    com_ptr<IWICBitmapEncoder> enc;
    com_ptr<IWICBitmapFrameEncode> fr;
    check_hresult(wic->CreateStream(file.put()));
    check_hresult(file->InitializeFromFilename(argv[2], GENERIC_WRITE));
    check_hresult(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.put()));
    check_hresult(enc->Initialize(file.get(), WICBitmapEncoderNoCache));
    check_hresult(enc->CreateNewFrame(fr.put(), nullptr));
    check_hresult(fr->Initialize(nullptr));
    check_hresult(fr->SetSize(w, h));
    auto pf = GUID_WICPixelFormat32bppBGRA;
    check_hresult(fr->SetPixelFormat(&pf));
    check_hresult(fr->WritePixels(h, m.pitch, m.pitch * h, m.bits));
    check_hresult(fr->Commit());
    check_hresult(enc->Commit());
    return 0;
}
