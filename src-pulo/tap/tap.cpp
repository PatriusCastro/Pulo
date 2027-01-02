// pulo_tap.dll: loaded into explorer.exe to restyle the Windows 11 taskbar from inside its XAML,
// the way WinGlass, TranslucentTB and Windhawk do. Pulo loads it with a WH_GETMESSAGE hook on the
// taskbar's thread; the hook asks XAML's diagnostics (InitializeXamlDiagnosticsEx) to load it again
// as a "TAP", which hands us the live visual tree.
//
// The look: the taskbar's own fill is hidden, and glass pills (the desktop seen through liquid glass, a sheen and a
// rim) sit behind the app buttons and behind the tray. Icons grow under the mouse, like a dock.
// Settings come from HKCU\Software\Pulo\Taskbar, read again on WM_TAP_APPLY.
//
// Everything here runs inside Explorer: an exception that escapes would take the taskbar down, so
// every entry point catches all.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef GetCurrentTime // clashes with a XAML method name
#include <dwmapi.h>
#include <commctrl.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <unknwn.h>
#include <ocidl.h>
#include <xamlom.h>
#include <windows.ui.composition.interop.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <share.h>
#include <string>
#include <thread>
#include <vector>
#include "liquid.h"

using namespace winrt;
namespace wf = winrt::Windows::Foundation;
namespace wfn = winrt::Windows::Foundation::Numerics;
namespace wuc = winrt::Windows::UI::Composition;
namespace wux = winrt::Windows::UI::Xaml;
using wux::FrameworkElement;
using wux::UIElement;
using wux::Media::VisualTreeHelper;

// {6E1C8A5B-3F0D-4C1E-9B7A-2D5F8E4C1A93}
static constexpr CLSID CLSID_PuloTap = {0x6e1c8a5b, 0x3f0d, 0x4c1e, {0x9b, 0x7a, 0x2d, 0x5f, 0x8e, 0x4c, 0x1a, 0x93}};

static HMODULE g_module;
static bool g_started;
static std::atomic<bool> g_dead;  // told to stop by a newer copy: do nothing more

static void log(const wchar_t* fmt, ...) {
    static FILE* f = [] {
        // Next to the DLL, shared so it can be read while Explorer holds it.
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(g_module, path, MAX_PATH);
        wcscat_s(path, L".log");
        return _wfsopen(path, L"a, ccs=UTF-8", _SH_DENYNO);
    }();
    if (!f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);  // lines up with what the user saw, and with outside measurements
    fwprintf(f, L"%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfwprintf(f, fmt, a);
    va_end(a);
    fflush(f);
}

// ---- settings ---------------------------------------------------------------------------------

static std::atomic<bool> g_on;
static std::atomic<int> g_magnify{35};  // % the icon under the mouse grows
static std::atomic<bool> g_blur{true};  // the desktop behind, blurred (hides the taskbar from capture)
static std::atomic<bool> g_glide{true};  // hover: a tile glides from icon to icon; off: icons magnify
static std::atomic<bool> g_dark{true};   // glass: dark, as a terminal's acrylic; off: frosted white
static std::atomic<bool> g_smart{false};  // with Windows' auto-hide on: stay until a window covers the dock
static std::atomic<int> g_tint{15};      // % the glass's colour covers what is behind
constexpr int SIZE_MAX_PCT = 125;  // above it there is no room for the marks and INSET in a 48 DIP bar
static std::atomic<int> g_size{100};     // % of Windows' icon size; set by dragging the handle, saved by us
static std::atomic<int> g_edge{3};      // the screen edge the taskbar is on: 0 left, 1 top, 2 right, 3 bottom
static std::atomic<bool> g_magnifier{true};  // false once reading behind the taskbar failed (see Without)
static std::atomic<int> g_hovering;      // taskbars with the mouse on them: the glass waits meanwhile

static DWORD reg(const wchar_t* name, DWORD fallback) {
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Pulo\\Taskbar", name, RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS ? v : fallback;
}

// How far this copy got, for Pulo's Settings to explain a taskbar that stays as it was (skin.rs explain):
// 1 loaded, 2 XAML diagnostics connected, 3 found the taskbar, 4 styled it. It only goes up.
static void reached(DWORD step) {
    static std::mutex lock;
    static DWORD best = 0;
    std::lock_guard l(lock);
    if (step <= best) return;
    best = step;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Pulo\\Taskbar", L"Step", REG_DWORD, &step, sizeof step);
}

// The style holds only while Pulo (the Owner pid) runs, so a crash or a kill gives the taskbar back.
static HWND g_tap_wnd;  // ours, on the taskbar thread
static HANDLE g_owner, g_owner_wait;
static DWORD g_owner_pid;

static VOID CALLBACK owner_gone(PVOID, BOOLEAN) {
    PostMessageW(g_tap_wnd, WM_APP + 1, 0, 0);  // WM_TAP_APPLY: read the settings again
}

static bool owner_alive() {
    DWORD pid = reg(L"Owner", 0);
    if (pid != g_owner_pid) {
        if (g_owner_wait) UnregisterWaitEx(std::exchange(g_owner_wait, nullptr), INVALID_HANDLE_VALUE);
        if (g_owner) CloseHandle(std::exchange(g_owner, nullptr));
        g_owner_pid = pid;
        if (pid && (g_owner = OpenProcess(SYNCHRONIZE, FALSE, pid)))
            RegisterWaitForSingleObject(&g_owner_wait, g_owner, owner_gone, nullptr, INFINITE, WT_EXECUTEONLYONCE);
    }
    return g_owner && WaitForSingleObject(g_owner, 0) == WAIT_TIMEOUT;
}

static void read_settings() {
    DWORD edge = 3, n = sizeof edge;  // Windows' taskbar position: 0 left, 1 top, 2 right, 3 bottom
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"TaskbarLocation", RRF_RT_REG_DWORD, nullptr, &edge, &n);
    g_edge = edge > 3 ? 3 : (int)edge;
    g_on = reg(L"On", 0) != 0 && owner_alive();
    g_magnify = (int)min(reg(L"Magnify", 35), 60u);
    g_blur = reg(L"Blur", 1) != 0;
    g_magnifier = true;  // Pulo may have started again
    g_glide = reg(L"Glide", 1) != 0;
    g_dark = reg(L"Dark", 1) != 0;
    g_smart = reg(L"Smart", 0) != 0;
    g_tint = (int)std::clamp(reg(L"Tint", 15), g_blur ? 0ul : 30ul, 95ul);  // with nothing blurring what is behind, text needs some
    g_size = (int)std::clamp(reg(L"Size", 100), 75ul, (unsigned long)SIZE_MAX_PCT);
}

// ---- the look ---------------------------------------------------------------------------------

constexpr float INSET = 4;     // room above and below a tile, inside the glass, DIP
constexpr float PAD_X = 9;     // between the outer tiles and the glass's ends: 14 to the icon, as in the tray
constexpr float GAP = 10;      // between tiles
constexpr float RADIUS = 2 / 7.f;  // of the height: 12 at 42, so a tile INSET inside it has corners of 8
constexpr float REACH = 2.5f;  // buttons either side of the mouse that grow
constexpr float TILT = 7;       // degrees glide leans the icon under the mouse, the way the mouse travels
constexpr float TRAY_GAP = 6;  // between a pill and the end of the screen, DIP
constexpr float TRAY_PAD = 3.5f;  // tray pill's reach before the tray, which has its own padding: 14 to the first icon, as after the clock
constexpr float TRAY_H = 42;   // the tray pill's thickness: the clock and tray icons do not follow the icon size, DIP
constexpr float HANDLE_W = PAD_X;  // the resize handle: the empty right end of the app pill
constexpr float HANDLE_NEAR = 32;  // it shows with the mouse this close to that end
constexpr float HOP = 7;       // how far an icon jumps when its app is launched: what the bar has room for at the largest size, DIP
constexpr float ICON = 24;     // Windows' taskbar icon, DIP
constexpr float DOT = 3.5f;      // an open app's mark, DIP; two of them for several windows
constexpr float BAR = 12, BAR_H = 3;  // the mark of the app in front
constexpr float MARK_INSET = 7;  // a mark's middle, in from the pill's outer edge, DIP
constexpr float ICON_LIFT = 2;     // icons sit this far in from the pill's middle, to leave the mark room, DIP

// The taskbar runs up and down the screen (on the left or right edge), not across.
static bool sideways() {
    return g_edge == 0 || g_edge == 2;
}

// Windows' "Animation effects" setting: off means things move without springs.
static bool motion() {
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    return on;
}

// A glass pill: the blurred desktop, a faint tint, a top sheen and a 1 px rim, clipped round.
// Its parts follow one property set (Offset, Size, Origin), so a resize springs as one piece.
struct Pill {
    wuc::ContainerVisual root{nullptr};
    wuc::SpriteVisual glass{nullptr}, tint{nullptr}, sheen{nullptr};
    wuc::CompositionRoundedRectangleGeometry clip{nullptr}, rim{nullptr}, inner{nullptr};
    wuc::ShapeVisual rimVisual{nullptr};
    wuc::CompositionPropertySet box{nullptr};
    wuc::CompositionColorBrush tintBrush{nullptr};
    wuc::CompositionLinearGradientBrush sheenBrush{nullptr}, rimBrush{nullptr};
    wuc::CompositionColorGradientStop rimTop{nullptr}, rimMid{nullptr}, rimBottom{nullptr}, sheenTop{nullptr};
    wuc::CompositionClip short_of_rim{nullptr};
    wf::Rect at{};
    ULONGLONG moved = 0;  // when place() last changed it

    // Dark: smoky grey, so what is behind still shows. Light: frosted white, as the macOS dock.
    // cover: % the colour covers what is behind; more is more contrast for the icons and the clock.
    // lit: the glass drawing lights the edge itself (liquid.h), in the colours behind it. A hairline stays, for when the pill resizes ahead of it.
    void shade(bool dark, int cover, bool lit) {
        bool faint = dark && lit;
        auto a = (uint8_t)(cover * 255 / 100);
        tintBrush.Color(dark ? winrt::Windows::UI::Color{a, 30, 30, 34} : winrt::Windows::UI::Color{a, 236, 236, 240});
        sheenTop.Color({(uint8_t)(faint ? 0 : 14), 255, 255, 255});
        // Light catches the top left corner and leaves by the bottom right, as on the edge of real glass.
        rimTop.Color({(uint8_t)(faint ? 20 : dark ? 200 : 255), 255, 255, 255});
        rimMid.Color({(uint8_t)(faint ? 20 : dark ? 34 : 110), 255, 255, 255});
        rimBottom.Color({(uint8_t)(faint ? 20 : dark ? 140 : 210), 255, 255, 255});
        // Dark tint stops short of the edge: what is behind colours the outline, which over the tint was only grey.
        // Light tint goes all the way, or the desktop would draw a dark line inside a white edge.
        tint.Clip(dark ? short_of_rim : nullptr);
    }

    explicit Pill(const wuc::Compositor& c) {
        root = c.CreateContainerVisual();
        clip = c.CreateRoundedRectangleGeometry();
        root.Clip(c.CreateGeometricClip(clip));

        glass = c.CreateSpriteVisual();
        // glass gets the blurred desktop once the capture runs; until then the tint carries it.
        tint = c.CreateSpriteVisual();
        tintBrush = c.CreateColorBrush();  // coloured by shade()
        tint.Brush(tintBrush);
        sheen = c.CreateSpriteVisual();
        sheenBrush = c.CreateLinearGradientBrush();
        sheenBrush.EndPoint({0, 1});
        sheenTop = c.CreateColorGradientStop(0, {});  // coloured by shade()
        sheenBrush.ColorStops().Append(sheenTop);
        sheenBrush.ColorStops().Append(c.CreateColorGradientStop(0.55f, {0, 255, 255, 255}));
        sheen.Brush(sheenBrush);

        rim = c.CreateRoundedRectangleGeometry();
        auto shape = c.CreateSpriteShape(rim);
        rimBrush = c.CreateLinearGradientBrush();
        rimTop = c.CreateColorGradientStop(0, {});  // coloured by shade()
        rimMid = c.CreateColorGradientStop(0.5f, {});
        rimBottom = c.CreateColorGradientStop(1, {});
        rimBrush.ColorStops().Append(rimTop);
        rimBrush.ColorStops().Append(rimMid);
        rimBrush.ColorStops().Append(rimBottom);
        shape.StrokeBrush(rimBrush);
        shape.StrokeThickness(1);
        rimVisual = c.CreateShapeVisual();
        rimVisual.Shapes().Append(shape);

        inner = c.CreateRoundedRectangleGeometry();
        inner.Offset({1, 1});
        short_of_rim = c.CreateGeometricClip(inner);

        for (auto v : {wuc::Visual(glass), wuc::Visual(tint), wuc::Visual(sheen), wuc::Visual(rimVisual)}) root.Children().InsertAtTop(v);

        box = c.CreatePropertySet();
        box.InsertVector3(L"Offset", {});
        box.InsertVector2(L"Size", {});
        box.InsertVector2(L"Origin", {});
        box.InsertScalar(L"R", RADIUS);
        auto bind = [&](const wuc::CompositionObject& o, const wchar_t* prop, const wchar_t* expr) {
            auto e = c.CreateExpressionAnimation(expr);
            e.SetReferenceParameter(L"b", box);
            o.StartAnimation(prop, e);
        };
        bind(root, L"Offset", L"b.Offset");
        for (auto v : {wuc::Visual(root), wuc::Visual(tint), wuc::Visual(sheen), wuc::Visual(rimVisual)}) bind(v, L"Size", L"b.Size");
        bind(clip, L"Size", L"b.Size");
        bind(rim, L"Size", L"b.Size - Vector2(1, 1)");
        bind(inner, L"Size", L"b.Size - Vector2(2, 2)");
        // corners follow the size as it springs
        bind(clip, L"CornerRadius", L"Vector2(Min(b.Size.X, b.Size.Y) * b.R, Min(b.Size.X, b.Size.Y) * b.R)");  // of the thickness, so upright pills too
        bind(rim, L"CornerRadius", L"Vector2(Min(b.Size.X, b.Size.Y) * b.R - 0.5, Min(b.Size.X, b.Size.Y) * b.R - 0.5)");
        bind(inner, L"CornerRadius", L"Vector2(Min(b.Size.X, b.Size.Y) * b.R - 1, Min(b.Size.X, b.Size.Y) * b.R - 1)");
        bind(glass, L"Offset", L"Vector3(-b.Origin.X - b.Offset.X, -b.Origin.Y - b.Offset.Y, 0)");  // the desktop stays put
        rim.Offset({0.5f, 0.5f});
    }

    // The blurred strip behind the whole taskbar, shifted so this pill shows the part behind it.
    // origin: where the taskbar background sits in its window, DIP.
    void backdrop(const wuc::CompositionBrush& b, wfn::float2 origin, wfn::float2 strip) {
        glass.Brush(b);
        box.InsertVector2(L"Origin", origin);
        glass.Size(strip);
    }

    // jump: go straight there, no spring.
    void place(wf::Rect r, bool jump = false) {
        if (r.X == at.X && r.Y == at.Y && r.Width == at.Width && r.Height == at.Height) return;
        // A lone change springs (an app comes or goes). Changes every frame mean Windows is animating
        // its buttons, or the size handle drags: follow those directly, a spring restarted each frame trails.
        ULONGLONG now = GetTickCount64();
        bool spring = at.Width > 0 && r.Width > 0 && !jump && motion() && now - moved > 100;
        moved = now;
        at = r;
        root.IsVisible(r.Width > 0 && r.Height > 0);
        // The sheen falls over the pill's thickness: on an upright pill, only its top end.
        float lit = r.Height > 0 ? min(1.f, min(r.Width, r.Height) / r.Height) : 1.f;
        sheenBrush.EndPoint({0, lit});
        // From corner to corner, with the other two halfway: a plain {1, 1} ran along a long pill and lit its whole ends.
        if (float w = r.Width * r.Width, h = r.Height * r.Height; w + h > 0) rimBrush.EndPoint({2 * h / (w + h), 2 * w / (w + h)});
        wfn::float3 o{r.X, r.Y, 0};
        wfn::float2 s{r.Width, r.Height};
        if (spring) {
            auto c = box.Compositor();
            auto so = c.CreateSpringVector3Animation();
            auto ss = c.CreateSpringVector2Animation();
            so.DampingRatio(1), ss.DampingRatio(1);  // no overshoot: the icons beside it don't bounce
            so.Period(std::chrono::milliseconds(70)), ss.Period(std::chrono::milliseconds(70));
            so.FinalValue(o), ss.FinalValue(s);
            box.StartAnimation(L"Offset", so);
            box.StartAnimation(L"Size", ss);
        } else {
            // An animation too, of no length: a plain value set just after a spring started was lost, and the pill stayed where the spring went.
            auto c = box.Compositor();
            auto so = c.CreateVector3KeyFrameAnimation();
            auto ss = c.CreateVector2KeyFrameAnimation();
            so.InsertKeyFrame(1, o), ss.InsertKeyFrame(1, s);
            so.Duration(std::chrono::milliseconds(1)), ss.Duration(std::chrono::milliseconds(1));
            box.StartAnimation(L"Offset", so);
            box.StartAnimation(L"Size", ss);
        }
    }
};

// ---- glass: the desktop behind the taskbar, blurred --------------------------------------------
//
// Desktop duplication tells when the taskbar's strip of the screen changes. What is behind the taskbar
// then comes from the Magnifier API, which can leave one window out, so screenshots still show the
// taskbar. Where that can't be used (see alone), the taskbar is kept out of all screen capture, and the
// duplication itself shows what is behind. A thread reads that strip (only when it changed, at most 30 times a
// second), makes liquid glass of it (liquid.h) and puts that into a
// composition surface on the GPU DWM composes on, and the pills show that surface. Drawing at capture, not per frame, keeps hover animations cheap.

constexpr ULONGLONG QUIET_MS = 120;  // the glass then lags what is behind by at most this
constexpr DWORD MIN_FRAME_MS = 33;  // 30 updates a second: at 10, scrolling behind the glass moved in steps

struct Glass {
    RECT strip{};  // the taskbar window, screen pixels
    wuc::CompositionBrush brush{nullptr};
    float scale = 1;
    bool alone = false;  // read with the Magnifier API: screenshots may show the taskbar
    std::mutex lock;
    std::vector<Lens> lenses;  // where the pills are, guarded by lock: the glass bends at their edges
    bool dark = true;          // guarded by lock
    std::atomic<bool> moved{false};  // lenses or dark changed: draw again
    std::atomic<bool> quit{false};  // its thread then ends by itself: a draw can take seconds, and the taskbar must not wait for it
};

// The Magnifier API is known to crash now and then with more than one screen (Chrome's capturer
// stays off it then, too).
static bool alone() {
    return g_magnifier && GetSystemMetrics(SM_CMONITORS) == 1;
}

// Reads a part of the screen as it would be without one window. Pulo does it (behind.rs): the
// Magnifier API in Explorer itself froze the taskbar for 50-1300 ms as windows opened and closed.
struct Without {
    struct Ask {  // as in behind.rs; the pixels follow
        RECT part;
        UINT64 without;
        UINT32 ok, pad;
    };
    static constexpr size_t ROOM = 8192 * 256 * 4;
    handle map, ask, done;
    Ask* head = nullptr;
    RECT part{};
    HWND window = nullptr;

    bool open(HWND w, const RECT& r) {
        window = w, part = r;
        auto name = [](const wchar_t* what) { return L"Local\\PuloBehind" + std::wstring(what) + L"-" + std::to_wstring(reg(L"Owner", 0)); };
        map.attach(OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name(L"").c_str()));
        ask.attach(OpenEventW(EVENT_MODIFY_STATE, FALSE, name(L"Ask").c_str()));
        done.attach(OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name(L"Done").c_str()));
        if (map) head = (Ask*)MapViewOfFile(map.get(), FILE_MAP_ALL_ACCESS, 0, 0, 0);
        return head && ask && done && bytes() <= ROOM;
    }
    size_t bytes() const { return (size_t)(part.right - part.left) * 4 * (part.bottom - part.top); }

    // False when it gave nothing in time.
    bool read(std::vector<BYTE>& into) {
        ResetEvent(done.get());  // an answer that came too late
        head->part = part, head->without = (UINT64)window, head->ok = 0;
        SetEvent(ask.get());
        if (WaitForSingleObject(done.get(), 300) != WAIT_OBJECT_0 || !head->ok) return false;
        auto px = (const BYTE*)(head + 1);
        into.assign(px, px + bytes());
        return true;
    }

    ~Without() {
        if (head) UnmapViewOfFile(head);
    }
};

static com_ptr<IDXGIOutput1> output_for(HMONITOR mon, com_ptr<IDXGIAdapter1>& adapter_out) {
    com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) return nullptr;
    com_ptr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, adapter.put()) == S_OK; a++, adapter = nullptr) {
        com_ptr<IDXGIOutput> out;
        for (UINT o = 0; adapter->EnumOutputs(o, out.put()) == S_OK; o++, out = nullptr) {
            DXGI_OUTPUT_DESC d;
            if (SUCCEEDED(out->GetDesc(&d)) && d.Monitor == mon) {
                adapter_out = adapter;
                return out.try_as<IDXGIOutput1>();
            }
        }
    }
    return nullptr;
}

// Whether anything that changed on screen in this frame lies in the strip. Most frames are
// elsewhere (a video, a cursor blink in some window): skipping those keeps Explorer near idle.
static bool touches(IDXGIOutputDuplication* dup, const DXGI_OUTDUPL_FRAME_INFO& info, const D3D11_BOX& box, std::vector<BYTE>& meta) {
    if (info.TotalMetadataBufferSize == 0) return true;  // no detail given: assume it does
    meta.resize(info.TotalMetadataBufferSize);
    auto hit = [&](const RECT& r) { return r.left < (LONG)box.right && r.right > (LONG)box.left && r.top < (LONG)box.bottom && r.bottom > (LONG)box.top; };
    UINT n = 0;
    if (SUCCEEDED(dup->GetFrameMoveRects((UINT)meta.size(), reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(meta.data()), &n))) {
        auto m = reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(meta.data());
        for (UINT i = 0; i < n / sizeof *m; i++)
            if (hit(m[i].DestinationRect)) return true;
    } else return true;
    if (SUCCEEDED(dup->GetFrameDirtyRects((UINT)meta.size(), reinterpret_cast<RECT*>(meta.data()), &n))) {
        auto d = reinterpret_cast<RECT*>(meta.data());
        for (UINT i = 0; i < n / sizeof *d; i++)
            if (hit(d[i])) return true;
        return false;
    }
    return true;
}

// Logs a failed drawing call, the first few times. True when it worked.
static bool failed(const wchar_t* what, HRESULT hr) {
    static std::atomic<int> told;
    if (FAILED(hr) && told++ < 10) log(L"glass %s failed 0x%08X\n", what, hr);
    return SUCCEEDED(hr);
}

// Draws the strip as glass whenever it changes. Runs until quit; gets a new duplication when Windows
// takes it away (a mode change, the secure desktop).
// dev captures (the screen's own GPU); show is on the GPU DWM composes on.
static void copy_loop(std::shared_ptr<Glass> g, HWND bar, com_ptr<ID3D11Device> dev, com_ptr<IDXGIOutput1> out, com_ptr<IDXGISwapChain1> show) {
    try {
        DXGI_OUTPUT_DESC od;
        out->GetDesc(&od);
        // shortcut: rotated screens are not handled (the strip would come out sideways); rotate it when someone needs that
        D3D11_BOX box{(UINT)max(0L, g->strip.left - od.DesktopCoordinates.left), (UINT)max(0L, g->strip.top - od.DesktopCoordinates.top), 0,
                      (UINT)max(0L, min(g->strip.right, od.DesktopCoordinates.right) - od.DesktopCoordinates.left),
                      (UINT)max(0L, min(g->strip.bottom, od.DesktopCoordinates.bottom) - od.DesktopCoordinates.top), 1};
        if (box.right <= box.left || box.bottom <= box.top) return;
        com_ptr<ID3D11DeviceContext> ctx;
        dev->GetImmediateContext(ctx.put());
        com_ptr<IDXGIOutputDuplication> dup;
        std::vector<BYTE> meta, prev, cur;
        com_ptr<ID3D11Texture2D> staging;  // the strip read back, to tell real changes from our own redraws
        Liquid liquid;
        std::vector<BYTE> glass;
        D3D11_TEXTURE2D_DESC sd{box.right - box.left, box.bottom - box.top, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        ULONGLONG last = 0;
        bool first = true, stale = false;
        int misses = 0;
        ULONGLONG quietUntil = 0;  // after a check that found no change, the next waits till then
        auto draw = [&] {
            if (prev.size() != (size_t)sd.Width * sd.Height * 4) return;  // prev: the strip last read back
            ULONGLONG t1 = GetTickCount64();
            std::vector<Lens> lenses;
            bool dark, shape = g->moved.exchange(false);
            {
                std::lock_guard l(g->lock);
                lenses = g->lenses, dark = g->dark;
            }
            if (shape || glass.empty()) {
                liquid.shape(sd.Width, sd.Height, lenses, g->scale, {});
                glass.assign(prev.size(), 0);
            }
            liquid.draw(prev.data(), glass.data(), dark);
            com_ptr<ID3D11Texture2D> back;
            com_ptr<ID3D11Device> on;
            com_ptr<ID3D11DeviceContext> up;
            if (!failed(L"buffer", show->GetBuffer(0, IID_PPV_ARGS(back.put())))) return;
            back->GetDevice(on.put());
            on->GetImmediateContext(up.put());
            up->UpdateSubresource(back.get(), 0, nullptr, glass.data(), sd.Width * 4, 0);
            failed(L"present", show->Present(0, 0));
            // A draw on the external screen once took 12 s and it is not known why: keep a trace.
            if (static std::atomic<int> told; GetTickCount64() - t1 > 1000 && told++ < 20) log(L"slow glass draw: %llu ms at %ld,%ld\n", GetTickCount64() - t1, g->strip.left, g->strip.top);
        };
        Without without;
        if (g->alone) {
            LONG x = od.DesktopCoordinates.left, y = od.DesktopCoordinates.top;
            if (!without.open(bar, {x + (LONG)box.left, y + (LONG)box.top, x + (LONG)box.right, y + (LONG)box.bottom})) {
                log(L"nobody to read behind the taskbar, error %lu\n", GetLastError());
                g_magnifier = false;  // the taskbar starts the glass again, without it
                return;
            }
        }
        while (!g->quit) {
            if (g->alone && !alone()) return;  // a second screen came: the same
            if (g->moved) draw();
            if (!dup && FAILED(out->DuplicateOutput(dev.get(), dup.put()))) {
                for (int i = 0; i < 5 && !g->quit; i++) Sleep(50);  // the thread before this one may still hold it: try again soon
                continue;
            }
            DXGI_OUTDUPL_FRAME_INFO info;
            com_ptr<IDXGIResource> res;
            HRESULT hr = dup->AcquireNextFrame(50, &info, res.put());
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (FAILED(hr)) {
                dup = nullptr;  // access lost: start over
                first = true;
                continue;
            }
            // While the mouse magnifies icons the taskbar redraws every frame; checking the strip then
            // would read it back 30 times a second on the device the taskbar draws with. Wait.
            bool strip = info.LastPresentTime.QuadPart != 0 && touches(dup.get(), info, box, meta);
            // Something keeps redrawing near some taskbars, and each check reads the strip back: 16 a
            // second, nearly all unchanged, was most of the glass's cost. After a quiet check, wait.
            if (g_hovering > 0 || (strip && GetTickCount64() < quietUntil)) stale |= strip, strip = false;
            else if (stale) strip = true, stale = false;
            // The first frames after duplicating come before anything was presented, and are black.
            if ((first && info.LastPresentTime.QuadPart != 0) || strip) {
                first = false;
                // Each glass update redraws the taskbar, which DWM reports as a change in the strip
                // even when the capture leaves the taskbar out. Only a real change is drawn.
                bool changed = true;
                auto compare = [&] {
                    changed = cur != prev;
                    if (changed) std::swap(cur, prev);
                    quietUntil = changed ? 0 : GetTickCount64() + QUIET_MS;
                };
                auto tex = res.try_as<ID3D11Texture2D>();
                if (g->alone) {
                    if (without.read(cur)) misses = 0, compare();
                    else if (changed = false; ++misses > 20) {
                        log(L"the magnifier gives nothing\n");
                        g_magnifier = false;
                        return;
                    }
                } else if (tex && (staging || SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, staging.put())))) {
                    ctx->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, tex.get(), 0, &box);
                    D3D11_MAPPED_SUBRESOURCE m;
                    if (SUCCEEDED(ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &m))) {
                        size_t row = sd.Width * 4;
                        cur.resize(row * sd.Height);
                        for (UINT y = 0; y < sd.Height; y++) memcpy(cur.data() + y * row, (BYTE*)m.pData + y * m.RowPitch, row);
                        ctx->Unmap(staging.get(), 0);
                        compare();
                    }
                }
                if (tex && changed) draw();
            }
            dup->ReleaseFrame();
            ULONGLONG now = GetTickCount64();
            if (now - last < MIN_FRAME_MS) Sleep((DWORD)(MIN_FRAME_MS - (now - last)));
            last = GetTickCount64();
        }
    } catch (...) {
        log(L"glass copy threw\n");
    }
}

// Where the taskbar sits when shown. An auto-hiding one slides off its edge of the screen; the
// glass keeps the shown place, so sliding in and out does not count as moving.
static bool shown_rect(HWND bar, RECT* r) {
    if (!GetWindowRect(bar, r)) return false;
    MONITORINFO mi{sizeof mi};
    if (GetMonitorInfoW(MonitorFromWindow(bar, MONITOR_DEFAULTTONEAREST), &mi)) {
        LONG w = r->right - r->left, h = r->bottom - r->top;
        auto& m = mi.rcMonitor;
        switch (g_edge.load()) {
        case 0: r->left = m.left, r->right = m.left + w; break;
        case 1: r->top = m.top, r->bottom = m.top + h; break;
        case 2: r->right = m.right, r->left = m.right - w; break;
        default: r->bottom = m.bottom, r->top = m.bottom - h;
        }
    }
    return true;
}

// Making a GPU device takes up to 400 ms, and the taskbar waits meanwhile: keep one per GPU.
// shortcut: leaked on purpose (releasing devices while the DLL unloads can hang); a few MB in Explorer until it restarts.
static com_ptr<ID3D11Device> device_for(IDXGIAdapter1* adapter) {
    struct Made {
        LUID gpu;
        com_ptr<ID3D11Device> dev;
    };
    static auto& made = *new std::vector<Made>;
    static std::mutex lock;
    DXGI_ADAPTER_DESC1 ad;
    if (FAILED(adapter->GetDesc1(&ad))) return nullptr;
    std::lock_guard l(lock);
    for (auto& m : made)
        if (m.gpu.LowPart == ad.AdapterLuid.LowPart && m.gpu.HighPart == ad.AdapterLuid.HighPart && m.dev->GetDeviceRemovedReason() == S_OK) return m.dev;
    com_ptr<ID3D11Device> dev;
    if (FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, dev.put(), nullptr, nullptr)))
        return nullptr;
    if (auto mt = dev.try_as<ID3D10Multithread>()) mt->SetMultithreadProtected(TRUE);  // each screen's thread uses it
    made.push_back({ad.AdapterLuid, dev});
    return dev;
}

static std::shared_ptr<Glass> make_glass(HWND bar, const wuc::Compositor& c, float scale) {
    auto g = std::make_shared<Glass>();
    shown_rect(bar, &g->strip);
    g->scale = scale;
    g->alone = alone();
    com_ptr<IDXGIAdapter1> adapter;
    auto out = output_for(MonitorFromWindow(bar, MONITOR_DEFAULTTONEAREST), adapter);
    if (!out) return nullptr;
    auto cap = device_for(adapter.get());
    if (!cap) return nullptr;
    // DWM composes on the main screen's GPU. Surfaces made on another one (the external screen's)
    // were copied across GPUs on each update, and the taskbar waited for that: up to a second.
    com_ptr<IDXGIAdapter1> primary;
    auto dev = output_for(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), primary) ? device_for(primary.get()) : nullptr;
    if (!dev) dev = cap;
    // A swap chain of our own, not a drawing surface of the taskbar's compositor: each update of one
    // held the taskbar up, for 50-110 ms as windows opened and closed.
    com_ptr<IDXGIAdapter> on;
    com_ptr<IDXGIFactory2> factory;
    check_hresult(dev.as<IDXGIDevice>()->GetAdapter(on.put()));
    check_hresult(on->GetParent(IID_PPV_ARGS(factory.put())));
    DXGI_SWAP_CHAIN_DESC1 sc{(UINT)(g->strip.right - g->strip.left), (UINT)(g->strip.bottom - g->strip.top), DXGI_FORMAT_B8G8R8A8_UNORM, FALSE, {1, 0},
                             DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_ALPHA_MODE_PREMULTIPLIED, 0};
    com_ptr<IDXGISwapChain1> show;
    check_hresult(factory->CreateSwapChainForComposition(dev.get(), &sc, nullptr, show.put()));
    wuc::ICompositionSurface surface{nullptr};
    check_hresult(c.as<ABI::Windows::UI::Composition::ICompositorInterop>()->CreateCompositionSurfaceForSwapChain(
        show.get(), reinterpret_cast<ABI::Windows::UI::Composition::ICompositionSurface**>(put_abi(surface))));
    auto brush = c.CreateSurfaceBrush(surface);
    brush.Stretch(wuc::CompositionStretch::Fill);  // the strip's pixels over its DIP size
    g->brush = brush;
    std::thread(copy_loop, g, bar, cap, out, show).detach();  // the DLL is pinned, so its code stays
    return g;
}

static std::mutex g_lock;

// The window each taskbar lives in: the island whose XAML root is the taskbar's.
struct Island {
    weak_ref<wux::Hosting::DesktopWindowXamlSource> source;
    HWND top;
};
static std::vector<Island> g_islands;  // guarded by g_lock

static HWND window_of(const FrameworkElement& fe) {
    auto root = fe.XamlRoot();
    if (!root) return nullptr;
    std::vector<Island> all;
    {
        std::lock_guard l(g_lock);
        all = g_islands;
    }
    for (auto& i : all) try {
            if (auto s = i.source.get(); s && s.Content() && s.Content().XamlRoot() == root) return i.top;
        } catch (...) {  // another island's thread
        }
    return nullptr;
}

// One per taskbar (each screen has its own), touched only on its own thread.
struct Frame : std::enable_shared_from_this<Frame> {
    weak_ref<FrameworkElement> frame;
    Windows::System::DispatcherQueue queue{nullptr};
    weak_ref<FrameworkElement> fill, stroke, edge, back, repeater, tray;
    std::unique_ptr<Pill> tasks, trayPill;
    wuc::ContainerVisual root{nullptr};
    wuc::ImplicitAnimationCollection grow{nullptr};
    event_token layout{};
    wux::Input::PointerEventHandler moved{nullptr}, exited{nullptr}, pressed{nullptr}, released{nullptr};
    float pressedAt = NAN;  // where along the taskbar the left button went down
    bool styled = false;
    HWND bar = nullptr;
    bool excluded = false;
    std::shared_ptr<Glass> glass;
    RECT shape[3]{};  // the window region last set: the pills, and the strip auto-hide leaves on screen
    weak_ref<wux::Controls::Grid> host;  // ours, behind the buttons and the tray: holds the pills
    struct Icon {
        wuc::Visual visual{nullptr};
        float center, width;  // the button's, along the taskbar, DIP
        float start, length;  // its tile's, along the taskbar: the whole tab, name and all
        float mark;           // the icon's middle along the button, which its mark sits under
        weak_ref<FrameworkElement> button;
        bool open = false;    // has a window (draw_marks)
    };
    std::vector<Icon> icons;  // worked out on layout, so a mouse move only does arithmetic
    bool hovering = false;
    wuc::ShapeVisual tile{nullptr};  // glide's frosted square behind the icon under the mouse
    wuc::CompositionRoundedRectangleGeometry tileShape{nullptr}, activeShape{nullptr};
    float tileAt = 0, tileSize = 0;  // the tiles' start and thickness across the taskbar, host DIP
    float markAt = 0;                // the marks' middle, the same way
    float end = 0;                   // the app pill's right end, frame DIP
    ULONGLONG jump = 0;              // until then the pills don't spring: the taskbar just changed edges
    wuc::Visual tilted{nullptr};  // the icon glide leans
    float tiltedAt = NAN;         // its centre
    weak_ref<wux::Controls::Grid> handle;   // ours: drag it up or down to resize the icons, as on a Mac
    float dragFrom = NAN;                   // pointer y when the drag began
    int dragSize = 100;                     // g_size then
    float shift = 0;              // the frame's x in host coordinates
    Windows::System::DispatcherQueueTimer settle{nullptr};  // narrows the click region once a shrink has played
    Windows::System::DispatcherQueueTimer watch{nullptr};   // once a second while styled: Explorer replaces the click region
    int mode = -1;                // g_glide when last applied
    int dark = -1;                // g_blur, g_dark and g_tint when last applied
    int atEdge = -1;              // g_edge when last applied
    Windows::System::DispatcherQueueTimer late{nullptr};  // looks again once layout has been quiet: Windows slides its buttons without one
    ULONGLONG laid = 0;           // when layout last ran
    wuc::ShapeVisual active{nullptr};      // a fainter tile behind the app in front
    wuc::CompositionColorBrush tileFill{nullptr};
    weak_ref<wux::Shapes::Rectangle> line;  // the handle's line

    // Smart hide (see bar_proc)
    bool hooked = false;   // bar_proc is on the bar
    bool away = false;     // Explorer has the bar hidden, whatever we show
    bool covered = false;  // a window is over the dock
    int clear = 0;         // checks in a row that found none
    float slid = 0, from = 0;  // how far out we have the bar, 0-1, and where this slide began
    ULONGLONG slideAt = 0;
    Windows::System::DispatcherQueueTimer cover{nullptr}, slide{nullptr};

    void drop_glass() {
        if (glass) std::exchange(glass, nullptr)->quit = true;
    }
    // The taskbar went away (a screen was unplugged): its glass stops, and a hover it was in ends.
    void gone() {
        drop_glass();
        if (std::exchange(hovering, false)) g_hovering--;
    }
    ~Frame() { gone(); }
};

// Clicks outside the pills go through to what is behind, as there is no bar on a Mac. Full
// height, so magnified icons are not cut off.
static HRGN region_of(const RECT (&parts)[3]) {
    HRGN r = CreateRectRgn(0, 0, 0, 0);
    for (auto& w : parts)
        if (w.right > w.left) {
            HRGN p = CreateRectRgnIndirect(&w);
            CombineRgn(r, r, p, RGN_OR);
            DeleteObject(p);
        }
    return r;
}

// Whether the window still has the region last set: Explorer puts its own there when auto-hide goes on or off.
static bool region_kept(const Frame& f) {
    HRGN ours = region_of(f.shape), now = CreateRectRgn(0, 0, 0, 0);
    bool same = GetWindowRgn(f.bar, now) != ERROR && EqualRgn(ours, now);
    DeleteObject(ours), DeleteObject(now);
    return same;
}

static void set_shape(Frame& f, const FrameworkElement& back, bool settled = false) {
    if (!f.bar) return;
    float scale = (float)back.XamlRoot().RasterizationScale();
    auto o = back.TransformToVisual(nullptr).TransformPoint({0, 0});
    RECT wr;
    GetWindowRect(f.bar, &wr);
    // The window's 2 px nearest the screen's middle: what auto-hide leaves on screen to catch the mouse.
    // Clipped to the pills, the taskbar only came back along part of the edge.
    LONG W = wr.right - wr.left, H = wr.bottom - wr.top;
    RECT peek[4]{{W - 2, 0, W, H}, {0, H - 2, W, H}, {0, 0, 2, H}, {0, 0, W, 2}};  // by edge: left, top, right, bottom
    RECT want[3]{{}, {}, peek[max(f.atEdge, 0)]};
    Pill* pills[2] = {f.tasks.get(), f.trayPill.get()};
    for (int i = 0; i < 2; i++)
        if (pills[i] && pills[i]->at.Width > 0)
            want[i] = sideways() ? RECT{0, (LONG)std::floor((o.Y + pills[i]->at.Y) * scale), wr.right - wr.left, (LONG)std::ceil((o.Y + pills[i]->at.Y + pills[i]->at.Height) * scale)}
                                 : RECT{(LONG)std::floor((o.X + pills[i]->at.X) * scale), 0, (LONG)std::ceil((o.X + pills[i]->at.X + pills[i]->at.Width) * scale), wr.bottom - wr.top};
    // Up to the end of the screen: Show desktop is there, and flinging the mouse into the corner should reach it.
    if (want[1].right > want[1].left) (sideways() ? want[1].bottom : want[1].right) = sideways() ? H : W;
    if (!memcmp(want, f.shape, sizeof want) && region_kept(f)) return;
    bool shrinks = false;
    for (int i = 0; i < 2; i++)
        if (f.shape[i].right > f.shape[i].left && want[i].right > want[i].left) {
            shrinks |= want[i].left > f.shape[i].left || want[i].right < f.shape[i].right || want[i].top > f.shape[i].top || want[i].bottom < f.shape[i].bottom;
            if (!settled) UnionRect(&want[i], &want[i], &f.shape[i]);
        }
    if (shrinks && !settled && f.queue) {  // clipping the window now would cut the pill mid-spring
        if (!f.settle) {
            f.settle = f.queue.CreateTimer();
            f.settle.IsRepeating(false);
            f.settle.Interval(std::chrono::milliseconds(450));
            f.settle.Tick([w = f.weak_from_this()](auto&&, auto&&) {
                try {
                    if (auto p = w.lock())
                        if (auto host = p->host.get()) set_shape(*p, host, true);
                } catch (...) {
                }
            });
        }
        if (!f.settle.IsRunning()) f.settle.Start();  // layout passes come often; restarting would never let it fire
    }
    if (!memcmp(want, f.shape, sizeof want) && region_kept(f)) return;
    memcpy(f.shape, want, sizeof want);
    SetWindowRgn(f.bar, region_of(want), TRUE);  // the window owns it now
}

static void exclude(Frame& f, bool on) {
    if (f.bar && f.excluded != on && SetWindowDisplayAffinity(f.bar, on ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE)) f.excluded = on;
}

static std::vector<std::shared_ptr<Frame>> g_frames;  // guarded by g_lock

// The taskbar window's DWM accent must be "clear" for the desktop to show where the fill was.
// Explorer sets it now and then, and it can't be read back, so it is set again at most once a
// second while styled. Restoring needs nothing: Explorer's own fill covers the window again.
struct Accent {
    int state, flags;
    UINT color;
    int anim;
};
struct WcaData {
    int attr;
    void* data;
    SIZE_T size;
};

static void clear_accents() {
    static ULONGLONG last;
    if (GetTickCount64() - last < 1000) return;
    last = GetTickCount64();
    EnumWindows(
        [](HWND h, LPARAM) -> BOOL {
            using Wca = BOOL(WINAPI*)(HWND, WcaData*);
            static auto set = reinterpret_cast<Wca>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
            wchar_t c[64];
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (set && pid == GetCurrentProcessId() && GetClassNameW(h, c, 64) && (!wcscmp(c, L"Shell_TrayWnd") || !wcscmp(c, L"Shell_SecondaryTrayWnd"))) {
                Accent clear{2, 2, 0, 0};  // ACCENT_ENABLE_TRANSPARENTGRADIENT with a fully clear colour
                WcaData d{19, &clear, sizeof clear};  // WCA_ACCENT_POLICY
                set(h, &d);
            }
            return TRUE;
        },
        0);
}
static FrameworkElement find(const wux::DependencyObject& in, std::wstring_view name, int depth = 0) {
    if (depth > 12) return nullptr;
    int n = VisualTreeHelper::GetChildrenCount(in);
    for (int i = 0; i < n; i++) {
        auto c = VisualTreeHelper::GetChild(in, i);
        if (auto fe = c.try_as<FrameworkElement>(); fe && fe.Name() == name) return fe;
        if (auto r = find(c, name, depth + 1)) return r;
    }
    return nullptr;
}

static FrameworkElement sibling_of_type(const FrameworkElement& fe, std::wstring_view type) {
    auto parent = VisualTreeHelper::GetParent(fe);
    if (!parent) return nullptr;
    int n = VisualTreeHelper::GetChildrenCount(parent);
    for (int i = 0; i < n; i++) {
        auto c = VisualTreeHelper::GetChild(parent, i);
        if (get_class_name(c) == type) return c.try_as<FrameworkElement>();
    }
    return nullptr;
}

static FrameworkElement cached(weak_ref<FrameworkElement>& w, const FrameworkElement& in, std::wstring_view name) {
    if (auto e = w.get()) return e;
    auto e = find(in, name);
    if (e) w = e;
    return e;
}

static wf::Rect bounds(const FrameworkElement& e, const UIElement& to) {
    return e.TransformToVisual(to).TransformBounds({0, 0, (float)e.ActualWidth(), (float)e.ActualHeight()});
}

// What grows under the mouse: the app icon, or for Start, Search and the like, the whole content.
static UIElement icon_of(const FrameworkElement& button) {
    if (auto i = find(button, L"Icon")) return i;
    return VisualTreeHelper::GetChildrenCount(button) ? VisualTreeHelper::GetChild(button, 0).try_as<UIElement>() : nullptr;
}

// Icons follow the mouse directly (an animation restarted on every move trails behind it); they
// only animate when shrinking back as the mouse leaves.
static void magnify(Frame& f, float x /* NAN: mouse left */) {
    bool on = g_on && !std::isnan(x) && g_magnify > 0;
    if (on != f.hovering) {
        f.hovering = on;
        g_hovering += on ? 1 : -1;
        for (auto& i : f.icons) i.visual.ImplicitAnimations(on ? nullptr : f.grow);
    }
    float m = g_magnify / 100.f, base = f.styled ? g_size / 100.f : 1;
    for (auto& i : f.icons) {
        float s = base;
        if (on) {
            float d = std::fabs(x - i.center) / i.width;
            if (d < REACH) s = min(base * (1 + m * (std::cos(3.14159265f * d / REACH) + 1) / 2), 1.8f);  // 1.8: still inside the bar
        }
        i.visual.Scale({s, s, 1});
    }
}

// Puts a tile behind a button, INSET in from the glass above and below.
static wfn::float3 tile_offset(const Frame& f, const Frame::Icon& i) {
    float along = i.start + f.shift;
    return sideways() ? wfn::float3{f.tileAt, along, 0} : wfn::float3{along, f.tileAt, 0};
}
static wfn::float2 tile_extent(const Frame& f, const Frame::Icon& i) {
    return sideways() ? wfn::float2{f.tileSize, i.length} : wfn::float2{i.length, f.tileSize};
}
static void put_tile(const Frame& f, const wuc::ShapeVisual& tile, const wuc::CompositionRoundedRectangleGeometry& shape, const Frame::Icon& i) {
    auto s = tile_extent(f, i);
    float r = (f.tileSize + 2 * INSET) * RADIUS - INSET;
    tile.StopAnimation(L"Offset");
    tile.Offset(tile_offset(f, i));
    tile.Size(s);
    shape.Offset({0.5f, 0.5f});
    shape.Size({s.x - 1, s.y - 1});
    shape.CornerRadius({r, r});
}

// The icon under the mouse gets a frosted tile, which springs from icon to icon, and leans the way
// the mouse travels.
// Composition runs the springs, so a mouse move that stays on one icon costs a loop and a compare.
static void glide(Frame& f, float x /* NAN: mouse left */) {
    if (!f.tile) return;
    const Frame::Icon* at = nullptr;
    float best = 0;
    if (g_on && !std::isnan(x))
        for (auto& i : f.icons)
            if (float d = std::fabs(x - i.center); d <= i.width && (!at || d < best)) at = &i, best = d;
    wuc::Visual v = at ? at->visual : nullptr;
    if (v == f.tilted) return;
    auto c = f.tile.Compositor();
    auto spring = [&](wfn::float3 to, float damping) {
        auto s = c.CreateSpringVector3Animation();
        s.DampingRatio(damping);
        s.Period(std::chrono::milliseconds(55));
        s.FinalValue(to);
        return s;
    };
    auto lean = [&](const wuc::Visual& to, float deg, float damping) {
        auto s = c.CreateSpringScalarAnimation();
        s.DampingRatio(damping);
        s.Period(std::chrono::milliseconds(60));
        s.FinalValue(deg);
        to.StartAnimation(L"RotationAngleInDegrees", s);
    };
    bool move = motion();
    if (f.tilted && move) lean(f.tilted, 0, 0.9f);
    if (v && move) {
        bool right = std::isnan(f.tiltedAt) ? x < at->center : at->center > f.tiltedAt;  // coming from the left leans right
        lean(v, right ? TILT : -TILT, 0.7f);  // a hint of overshoot, then holds
    }
    f.tilted = v;
    f.tiltedAt = at ? at->center : NAN;
    if (v) {
        if (f.hovering && move && f.tile.Size() == tile_extent(f, *at))
            f.tile.StartAnimation(L"Offset", spring(tile_offset(f, *at), 1));  // no overshoot: it lands where the mouse is
        else  // appears in place, then glides
            put_tile(f, f.tile, f.tileShape, *at);
    }
    if (bool on = v != nullptr; on != f.hovering) {
        f.hovering = on;
        g_hovering += on ? 1 : -1;
        auto fade = c.CreateScalarKeyFrameAnimation();
        fade.InsertKeyFrame(1, on ? 1.f : 0.f);
        fade.Duration(std::chrono::milliseconds(move ? (on ? 80 : 200) : 1));
        f.tile.StartAnimation(L"Opacity", fade);
    }
}

// A button the row really shows. The repeater keeps buttons it is about to reuse among its children,
// laid out far off to the left (a desktop switch has many); counting them stretches the pill.
static bool shown(const FrameworkElement& b, const FrameworkElement& rep) {
    if (b.ActualWidth() <= 0 || b.Visibility() != wux::Visibility::Visible) return false;
    auto r = bounds(b, rep);
    return r.X >= -100 && r.X + r.Width <= (float)rep.ActualWidth() + 100 && r.Y >= -100 && r.Y + r.Height <= (float)rep.ActualHeight() + 100;  // slack: our margins at small sizes
}

static float tile_size() { return min(ICON * g_size / 100.f + 10, 38.f); }  // 38: with INSET around it, 46 of the bar's 48
// Windows' buttons are 44 long; what to add on each side for tiles GAP apart.
static float spread() { return (tile_size() + GAP - 44) / 2; }

static void find_icons(Frame& f, const FrameworkElement& fe, const FrameworkElement& rep) {
    f.icons.clear();
    int n = VisualTreeHelper::GetChildrenCount(rep);
    for (int i = 0; i < n; i++) {
        auto b = VisualTreeHelper::GetChild(rep, i).try_as<FrameworkElement>();
        if (!b || !shown(b, rep)) continue;
        auto icon = icon_of(b).try_as<FrameworkElement>();
        if (!icon) continue;
        auto v = wux::Hosting::ElementCompositionPreview::GetElementVisual(icon);
        float iw = (float)icon.ActualWidth(), ih = (float)icon.ActualHeight();
        // glide turns about the middle; magnify grows away from the screen edge
        wfn::float3 grow[4]{{0, ih / 2, 0}, {iw / 2, 0, 0}, {iw, ih / 2, 0}, {iw / 2, ih, 0}};
        v.CenterPoint(g_glide ? wfn::float3{iw / 2, ih / 2, 0} : grow[g_edge]);
        v.ImplicitAnimations(f.hovering ? nullptr : f.grow);
        if (float s = g_size / 100.f; g_glide || !f.hovering) v.Scale({s, s, 1});  // magnify sets it while hovering
        float w = (float)b.ActualWidth(), h = (float)b.ActualHeight();
        auto c = b.TransformToVisual(fe).TransformPoint({w / 2, h / 2});
        auto s = icon.TransformToVisual(b).TransformPoint({iw / 2, ih / 2});
        float mid = sideways() ? c.Y : c.X, width = sideways() ? h : w, mark = sideways() ? s.Y : s.X;
        // A tab with a name: all of it. Else square around the icon, which is off the middle of a left-aligned Start button.
        bool named = width > 66;
        float tile = named ? width + 2 * spread() - GAP : tile_size();
        f.icons.push_back({v, mid, width, (named ? mid : mid - width / 2 + mark) - tile / 2, tile, mark, make_weak(b)});
    }
}

// Plates: big, empty Borders and Rectangles behind an icon. The square, and the second one Windows
// stacks behind an app with several windows open. Dots, badges, dividers and progress stay.
static void hide_plates(const wux::DependencyObject& in, float size, bool on, int depth = 0) {
    if (depth > 8) return;
    int n = VisualTreeHelper::GetChildrenCount(in);
    for (int i = 0; i < n; i++) {
        auto c = VisualTreeHelper::GetChild(in, i);
        std::wstring cls{get_class_name(c)};
        if (cls.find(L"Progress") != cls.npos || cls.find(L"Badge") != cls.npos) continue;
        auto fe = c.try_as<FrameworkElement>();
        if (!fe) continue;
        bool plate = VisualTreeHelper::GetChildrenCount(c) == 0 && fe.Name() != L"RunningIndicator" &&
                     (cls == L"Windows.UI.Xaml.Controls.Border" || cls == L"Windows.UI.Xaml.Shapes.Rectangle") &&
                     fe.ActualWidth() >= size && fe.ActualHeight() >= size;
        if (!plate) hide_plates(c, size, on, depth + 1);
        else if (on) fe.Opacity(0);
        else fe.ClearValue(UIElement::OpacityProperty());
    }
}

static void each_label(const wux::DependencyObject& in, const std::function<void(const FrameworkElement&)>& fn, int depth = 0);

// A dock has no square behind each button, and running apps get our marks (draw_marks) rather than Windows' line.
// on: the buttons also spread apart (or close up) with the icon size, so the dock grows with them.
static void style_buttons(const FrameworkElement& rep, bool on) {
    float d = on ? spread() : 0;
    int n = VisualTreeHelper::GetChildrenCount(rep);
    for (int i = 0; i < n; i++) {
        auto b = VisualTreeHelper::GetChild(rep, i).try_as<FrameworkElement>();
        if (!b) continue;
        if (auto bg = find(b, L"BackgroundElement")) {
            if (on) bg.Opacity(0);
            else bg.ClearValue(UIElement::OpacityProperty());
        }
        hide_plates(b, (float)b.ActualWidth() / 2, on);
        if (auto multi = find(b, L"MultiWindowElement")) {  // the stacked edge Windows draws for an app with several windows
            if (on) multi.Opacity(0);
            else multi.ClearValue(UIElement::OpacityProperty());
        }
        if (on) {
            if (wux::Thickness m = sideways() ? wux::Thickness{0, d, 0, d} : wux::Thickness{d, 0, d, 0}; b.Margin() != m) b.Margin(m);
        } else {
            b.ClearValue(FrameworkElement::MarginProperty());
            if (auto e = icon_of(b).try_as<FrameworkElement>()) e.ClearValue(UIElement::RenderTransformProperty());  // align() moved it
            each_label(b, [](auto& l) {
                l.ClearValue(UIElement::RenderTransformProperty());
                l.ClearValue(UIElement::OpacityProperty());
                l.ClearValue(wux::Controls::TextBlock::TextTrimmingProperty());
                l.ClearValue(FrameworkElement::MarginProperty());
            });
            wux::Hosting::ElementCompositionPreview::SetElementChildVisual(b, nullptr);
        }
        // Scaled away, not made clear: its opacity and length still tell us what the app is doing.
        if (auto dot = find(b, L"RunningIndicator"))
            wux::Hosting::ElementCompositionPreview::GetElementVisual(dot).Scale(on ? wfn::float3{0, 0, 1} : wfn::float3{1, 1, 1});
    }
}

// Windows places icons for its own bar, so a thick pill had them touching its edge. Each is moved across the bar to where the pill wants it
// (at = its middle, in the host's DIP) by a render transform: Windows overwrote a composition Translation
// on the icons, and a margin would lay the row out again.
static void each_label(const wux::DependencyObject& in, const std::function<void(const FrameworkElement&)>& fn, int depth) {
    if (depth > 8) return;
    int n = VisualTreeHelper::GetChildrenCount(in);
    for (int i = 0; i < n; i++) {
        auto c = VisualTreeHelper::GetChild(in, i);
        std::wstring cls{get_class_name(c)};
        if (cls.find(L"Badge") != cls.npos) continue;  // a count on the icon
        if (cls == L"Windows.UI.Xaml.Controls.TextBlock") fn(c.as<FrameworkElement>());
        else each_label(c, fn, depth + 1);
    }
}

static void align(const FrameworkElement& rep, const FrameworkElement& host, bool side, float iconAt, float labelAt) {
    auto put = [&](const FrameworkElement& e, float at) {
        auto p = VisualTreeHelper::GetParent(e).try_as<UIElement>();
        if (!p || e.ActualWidth() <= 0) return;
        auto o = e.ActualOffset();  // layout only: our transform is not in it
        auto c = p.TransformToVisual(host).TransformPoint({o.x + (float)e.ActualWidth() / 2, o.y + (float)e.ActualHeight() / 2});
        double by = at - (side ? c.X : c.Y);
        auto move = e.RenderTransform().try_as<wux::Media::TranslateTransform>();
        if (!move) {
            move = wux::Media::TranslateTransform{};
            e.RenderTransform(move);
        }
        if (std::fabs((side ? move.X() : move.Y()) - by) < 0.1) return;
        side ? move.X(by) : move.Y(by);
        side ? move.Y(0) : move.X(0);
    };
    int n = VisualTreeHelper::GetChildrenCount(rep);
    for (int i = 0; i < n; i++) {
        auto b = VisualTreeHelper::GetChild(rep, i).try_as<FrameworkElement>();
        if (!b || !shown(b, rep)) continue;
        if (auto icon = icon_of(b).try_as<FrameworkElement>()) {
            put(icon, iconAt);
            if (icon.Name() == L"Icon") each_label(b, [&](auto& l) { put(l, labelAt); });  // else the label is part of what moved
        }
    }
}

// Under each open app: a dot, two for several windows, a bar for the app in front, which also gets a
// tile. Each hangs off its button, so it rides along when Windows slides the row. Windows' own line,
// hidden, says which it is, and lends its colour: the accent in front, a warning when an app wants attention.
static void draw_marks(Frame& f) {
    auto host = f.host.get();
    if (!host) return;
    bool side = sideways();
    const Frame::Icon* front = nullptr;
    for (auto& i : f.icons) {
        auto b = i.button.get();
        if (!b) continue;
        auto dot = find(b, L"RunningIndicator").try_as<wux::Shapes::Rectangle>();
        bool open = dot && dot.Opacity() > 0 && dot.Visibility() == wux::Visibility::Visible && dot.ActualWidth() > 0;
        i.open = open;
        bool ahead = open && max(dot.ActualWidth(), dot.ActualHeight()) >= 12;  // 16 long in front, 6 behind
        auto multi = find(b, L"MultiWindowElement");
        bool several = open && multi && multi.Visibility() == wux::Visibility::Visible && multi.ActualWidth() > 0;
        double strength = ahead ? 1 : g_dark ? 0.78 : 0.88;  // names of the other tabs are a little quieter
        if (auto name = find(b, L"LabelControl").try_as<wux::Controls::TextBlock>()) {
            if (name.Opacity() != strength) name.Opacity(strength);
            if (name.TextTrimming() != wux::TextTrimming::CharacterEllipsis) name.TextTrimming(wux::TextTrimming::CharacterEllipsis);
            if (wux::Thickness m{0, 0, 4, 0}; name.Margin() != m) name.Margin(m);  // it ran up to the tile's end; this leaves about 8 inside it
        }

        auto v = wux::Hosting::ElementCompositionPreview::GetElementChildVisual(b).try_as<wuc::ShapeVisual>();
        if (!open) {
            if (v) v.IsVisible(false);
            continue;
        }
        winrt::Windows::UI::Color colour{160, 255, 255, 255};
        if (auto fill = dot.Fill().try_as<wux::Media::SolidColorBrush>()) colour = fill.Color(), colour.A = (uint8_t)(colour.A * fill.Opacity());
        // An app that wants attention gets the long line too, in Windows' critical red (dark, light): not the app in front.
        bool alert = (colour.R == 0xFF && colour.G == 0x99 && colour.B == 0xA4) || (colour.R == 0xC4 && colour.G == 0x2B && colour.B == 0x1C);
        if (ahead && !alert) front = &i;
        auto at = b.TransformToVisual(host).TransformPoint({0, 0});
        float across = f.markAt - (side ? at.X : at.Y);
        if (!v) {
            auto c = f.root.Compositor();
            v = c.CreateShapeVisual();
            for (int k = 0; k < 2; k++) {
                auto s = c.CreateSpriteShape(c.CreateRoundedRectangleGeometry());
                s.FillBrush(c.CreateColorBrush());
                v.Shapes().Append(s);
            }
            wux::Hosting::ElementCompositionPreview::SetElementChildVisual(b, v);
        }
        v.IsVisible(true);
        wchar_t now[80];
        swprintf_s(now, L"%d%d%d %.1f %.1f %02x%02x%02x%02x", ahead, several, side, i.mark, across, colour.A, colour.R, colour.G, colour.B);
        if (v.Comment() == now) continue;  // drawn like this already
        v.Comment(now);
        v.Size({(float)b.ActualWidth() + 8, (float)b.ActualHeight() + 8});  // a shape visual cuts off what is outside it
        auto put = [&](int k, float middle, float length, float thick) {
            auto s = v.Shapes().GetAt(k).as<wuc::CompositionSpriteShape>();
            auto g = s.Geometry().as<wuc::CompositionRoundedRectangleGeometry>();
            float a = i.mark + middle - length / 2, z = across - thick / 2;
            g.Offset(side ? wfn::float2{z, a} : wfn::float2{a, z});
            g.Size(side ? wfn::float2{thick, length} : wfn::float2{length, thick});
            g.CornerRadius({thick / 2, thick / 2});
            s.FillBrush().as<wuc::CompositionColorBrush>().Color(colour);
        };
        ahead ? put(0, several ? -3.f : 0.f, BAR, BAR_H) : put(0, several ? -3.f : 0.f, DOT, DOT);
        several ? put(1, ahead ? 7.f : 3.f, DOT, DOT) : put(1, 0, 0, 0);
    }
    f.active.Opacity(front ? 0.5f : 0.f);
    if (front) put_tile(f, f.active, f.activeShape, *front);
}

static void remove_from_parent(const UIElement& e) {
    if (auto p = VisualTreeHelper::GetParent(e).try_as<wux::Controls::Panel>()) {
        uint32_t i;
        if (p.Children().IndexOf(e, i)) p.Children().RemoveAt(i);
    }
}

// A click on an app that is not open: its icon hops, away from the screen's edge, so the click is seen
// to have worked before the app's window comes.
static void hop(const Frame::Icon& i) {
    auto b = i.button.get();
    if (!b || i.open || get_class_name(b) != L"Taskbar.TaskListButton" || !motion()) return;  // Start, Search and the like open at once
    auto icon = icon_of(b);
    auto move = icon ? icon.RenderTransform().try_as<wux::Media::TranslateTransform>() : nullptr;  // align() put it there
    if (!move) return;
    double rest = sideways() ? move.X() : move.Y(), up = g_edge == 0 || g_edge == 1 ? HOP : -HOP;
    wux::Media::Animation::DoubleAnimationUsingKeyFrames a;
    auto key = [&](int ms, double at, wux::Media::Animation::EasingMode mode) {
        wux::Media::Animation::EasingDoubleKeyFrame k;
        wux::Media::Animation::QuadraticEase ease;
        ease.EasingMode(mode);
        k.EasingFunction(ease);
        k.KeyTime(wux::Media::Animation::KeyTimeHelper::FromTimeSpan(std::chrono::milliseconds(ms)));
        k.Value(at);
        a.KeyFrames().Append(k);
    };
    using enum wux::Media::Animation::EasingMode;
    key(150, rest + up, EaseOut), key(300, rest, EaseIn);              // up and down, as a thrown ball
    key(390, rest + up * 0.3, EaseOut), key(480, rest, EaseIn);  // and a small second one
    a.FillBehavior(wux::Media::Animation::FillBehavior::Stop);  // align()'s own value holds again after
    wux::Media::Animation::Storyboard::SetTarget(a, move);
    wux::Media::Animation::Storyboard::SetTargetProperty(a, sideways() ? L"X" : L"Y");
    wux::Media::Animation::Storyboard s;
    s.Children().Append(a);
    s.Begin();
}

// ---- smart hide -------------------------------------------------------------------------------
// Windows' auto-hide stays on, so windows get the whole screen, but the bar only leaves while a
// window covers the dock. Explorer hides the bar as always (moves it out, and hides the child window
// that draws it); we undo both and it goes on believing the bar is hidden, so the mouse at the edge,
// Start and notifications bring it in as ever. Switching auto-hide itself on and off instead holds
// the taskbar up for seconds.

// Where the bar is when slid of the way out: 1 leaves the 2 px that catch the mouse, as Explorer does.
static POINT bar_place(HWND bar, float slid) {
    RECT r{};
    shown_rect(bar, &r);
    LONG by = std::lround(((sideways() ? r.right - r.left : r.bottom - r.top) - 2) * slid);
    if (g_edge == 0 || g_edge == 1) by = -by;
    return sideways() ? POINT{r.left + by, r.top} : POINT{r.left, r.top + by};
}

// Whether a bar at pos is pushed out over the edge it is on. A bar of another size is on its way to another edge.
static bool is_out(HWND bar, POINT pos, SIZE size) {
    RECT r;
    if (!shown_rect(bar, &r) || size.cx != r.right - r.left || size.cy != r.bottom - r.top) return false;
    LONG by = sideways() ? pos.x - r.left : pos.y - r.top;
    if (g_edge == 0 || g_edge == 1) by = -by;
    return by > 0 && by <= (sideways() ? size.cx : size.cy);
}

static HWND bar_content(HWND bar) {
    return FindWindowExW(bar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr);
}

static std::shared_ptr<Frame> frame_of(HWND bar) {
    std::lock_guard l(g_lock);
    for (auto& p : g_frames)
        if (p->bar == bar) return p;
    return nullptr;
}

// We say where the hidden bar is: it stays, or is in one of our slides.
static bool ours(const Frame& f) {
    return f.away && (!f.covered || f.slide.IsRunning());
}

static LRESULT CALLBACK content_proc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    if (m == WM_NCDESTROY) RemoveWindowSubclass(h, content_proc, id);
    LRESULT res = DefSubclassProc(h, m, w, l);
    if (m == WM_WINDOWPOSCHANGED && reinterpret_cast<WINDOWPOS*>(l)->flags & SWP_HIDEWINDOW)
        if (auto f = frame_of(GetParent(h)); f && ours(*f)) ShowWindow(h, SW_SHOWNA);
    return res;
}

static LRESULT CALLBACK bar_proc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    if (m == WM_NCDESTROY) RemoveWindowSubclass(h, bar_proc, id);
    LRESULT res = DefSubclassProc(h, m, w, l);
    if (m == WM_WINDOWPOSCHANGING) {  // after Explorer, whose own handler puts a hidden bar back out
        auto p = reinterpret_cast<WINDOWPOS*>(l);
        auto f = p->flags & SWP_NOMOVE ? nullptr : frame_of(h);
        if (!f) return res;
        RECT r;
        GetWindowRect(h, &r);
        bool keep = p->flags & SWP_NOSIZE, out = is_out(h, {p->x, p->y}, {keep ? r.right - r.left : p->cx, keep ? r.bottom - r.top : p->cy});
        if (std::exchange(f->away, out) != out) f->slide.Stop(), f->slid = out && f->covered ? 1.f : 0.f;
        if (ours(*f)) {
            POINT at = bar_place(h, f->slid);
            p->x = at.x, p->y = at.y;
        }
    }
    return res;
}

// Whether an ordinary window lies over either pill, where they are when the bar is in.
static bool is_covered(const Frame& f) {
    RECT bar;
    if (!shown_rect(f.bar, &bar)) return false;
    struct Look { RECT pills[2]; bool hit; } look{{f.shape[0], f.shape[1]}, false};
    for (auto& r : look.pills) OffsetRect(&r, bar.left, bar.top);
    if (POINT at; !f.covered && GetCursorPos(&at) && (PtInRect(&look.pills[0], at) || PtInRect(&look.pills[1], at))) return false;  // in use
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto& look = *reinterpret_cast<Look*>(l);
        RECT r, x;
        auto over = [&] { return IntersectRect(&x, &r, &look.pills[0]) || IntersectRect(&x, &r, &look.pills[1]); };
        if (!IsWindowVisible(h) || IsIconic(h) || !GetWindowRect(h, &r) || !over()) return TRUE;
        if (GetWindowLongPtrW(h, GWL_EXSTYLE) & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return TRUE;  // overlays, the taskbar itself
        // The desktop, and what the shell shows over it: Start, notifications, Task View.
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        for (auto skip : {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"Windows.UI.Core.CoreWindow", L"XamlExplorerHostIslandWindow"})
            if (!wcscmp(cls, skip)) return TRUE;
        DWORD cloaked = 0;  // on another virtual desktop
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;
        // GetWindowRect counts the invisible resize borders: a window that ends above the dock would touch it.
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)) && !over()) return TRUE;
        look.hit = true;
        return FALSE;
    }, (LPARAM)&look);
    return look.hit;
}

static void put_bar(Frame& f, float slid) {
    f.slid = slid;
    POINT at = bar_place(f.bar, slid);
    // No WM_WINDOWPOSCHANGING: Explorer would put it back out.
    SetWindowPos(f.bar, nullptr, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
}

static void slide_step(Frame& f) {
    if (!f.away) return f.slide.Stop();
    float to = f.covered ? 1.f : 0.f, t = motion() ? min(1.f, (GetTickCount64() - f.slideAt) / 180.f) : 1.f;
    float ease = f.covered ? t * t : 1 - (1 - t) * (1 - t);  // leaves gathering speed, arrives slowing down
    put_bar(f, f.from + (to - f.from) * ease);
    if (t < 1) return;
    f.slide.Stop();
    if (f.covered) ShowWindow(bar_content(f.bar), SW_HIDE);  // as Explorer leaves it
}

static void look_for_cover(Frame& f) {
    if (HWND content = bar_content(f.bar); ours(f) && !IsWindowVisible(content)) ShowWindow(content, SW_SHOWNA);  // Explorer can hide it by other ways than content_proc sees
    bool on = is_covered(f);
    f.clear = on ? 0 : f.clear + 1;
    bool covered = on || (f.covered && f.clear < 2);  // back only when it stays clear: windows trade places
    if (covered == f.covered) return;
    f.covered = covered;
    if (!f.away) {  // Explorer has it in, for someone using it. If no one is, its own hide timer (2) takes it out.
        if (covered) PostMessageW(f.bar, WM_TIMER, 2, 0);
        return;
    }
    if (!covered) ShowWindow(bar_content(f.bar), SW_SHOWNA);
    f.from = f.slid, f.slideAt = GetTickCount64();
    f.slide.Start();
}

static void smart_hide(Frame& f, bool on) {
    if (on == f.hooked || !f.bar || GetWindowThreadProcessId(f.bar, nullptr) != GetCurrentThreadId()) return;
    f.hooked = on;
    HWND content = bar_content(f.bar);
    if (!on) {
        f.cover.Stop(), f.slide.Stop();
        RemoveWindowSubclass(f.bar, bar_proc, 1), RemoveWindowSubclass(content, content_proc, 1);
        if (f.away) ShowWindow(content, SW_HIDE), put_bar(f, 1);  // hidden, as Explorer believes
        return;
    }
    if (!f.cover) {
        f.cover = f.queue.CreateTimer(), f.slide = f.queue.CreateTimer();
        f.cover.Interval(std::chrono::milliseconds(250));
        f.slide.Interval(std::chrono::milliseconds(8));
        f.cover.Tick([w = f.weak_from_this()](auto&&, auto&&) {
            if (auto p = w.lock()) look_for_cover(*p);
        });
        f.slide.Tick([w = f.weak_from_this()](auto&&, auto&&) {
            if (auto p = w.lock()) slide_step(*p);
        });
    }
    RECT r;
    GetWindowRect(f.bar, &r);
    f.away = is_out(f.bar, {r.left, r.top}, {r.right - r.left, r.bottom - r.top});
    f.covered = f.away, f.slid = f.away ? 1.f : 0.f, f.clear = 1;  // a first look that finds it clear brings it in
    SetWindowSubclass(f.bar, bar_proc, 1, 0), SetWindowSubclass(content, content_proc, 1, 0);
    f.cover.Start();
}

static void restore(Frame& f) {
    auto fe = f.frame.get();
    if (!f.styled || !fe) return;
    f.styled = false;
    for (auto* w : {&f.fill, &f.stroke, &f.edge})
        if (auto e = w->get()) e.ClearValue(UIElement::OpacityProperty());
    if (auto host = f.host.get()) {
        wux::Hosting::ElementCompositionPreview::SetElementChildVisual(host, nullptr);
        remove_from_parent(host);
    }
    if (auto hd = f.handle.get()) remove_from_parent(hd);
    f.dragFrom = NAN;
    glide(f, NAN);
    if (f.settle) f.settle.Stop();
    if (f.watch) f.watch.Stop();
    if (f.late) f.late.Stop();
    f.tile = nullptr;
    f.active = nullptr;
    f.tileFill = nullptr;
    f.tileShape = nullptr;
    f.activeShape = nullptr;
    f.tiltedAt = NAN;
    for (auto& e : {fe, f.tray.get()})
        if (e) e.ClearValue(FrameworkElement::RequestedThemeProperty());
    f.mode = -1;
    f.dark = -1;
    f.atEdge = -1;
    smart_hide(f, false);
    f.drop_glass();
    exclude(f, false);
    if (f.bar) SetWindowRgn(f.bar, nullptr, TRUE);
    memset(f.shape, 0, sizeof f.shape);
    f.tasks.reset();
    f.trayPill.reset();
    f.root = nullptr;
    magnify(f, NAN);
    f.icons.clear();
    if (auto rep = f.repeater.get()) style_buttons(rep, false);
}

// Stop listening to this taskbar (after restore).
static void detach(Frame& f) {
    restore(f);
    if (f.watch) std::exchange(f.watch, nullptr).Stop();
    auto fe = f.frame.get();
    if (!fe) return;
    if (f.layout) fe.LayoutUpdated(std::exchange(f.layout, {}));
    if (f.moved) fe.RemoveHandler(UIElement::PointerMovedEvent(), box_value(std::exchange(f.moved, nullptr)));
    if (f.exited) fe.RemoveHandler(UIElement::PointerExitedEvent(), box_value(std::exchange(f.exited, nullptr)));
    if (f.pressed) fe.RemoveHandler(UIElement::PointerPressedEvent(), box_value(std::exchange(f.pressed, nullptr)));
    if (f.released) fe.RemoveHandler(UIElement::PointerReleasedEvent(), box_value(std::exchange(f.released, nullptr)));
}

static void for_each_frame(void (*fn)(Frame&));
static void apply(Frame& f);

static void show_handle(Frame& f, bool on) {
    if (auto line = f.line.get(); line && line.Opacity() != (on ? 1 : 0)) line.Opacity(on ? 1 : 0);
}

// A thin line at the app pill's right end, there when the mouse comes near. Dragging it up makes the icons bigger, down smaller; the
// size is saved when the mouse lets go, and the other screens follow.
static void make_handle(Frame& f, const wux::Controls::Panel& outer) {
    wux::Controls::Grid g;
    g.Background(wux::Media::SolidColorBrush(winrt::Windows::UI::Color{0, 0, 0, 0}));  // clear, but it takes the mouse
    g.Width(HANDLE_W);
    g.HorizontalAlignment(wux::HorizontalAlignment::Left);
    wux::Controls::Grid::SetColumnSpan(g, 64);
    wux::Controls::Grid::SetRowSpan(g, 64);
    wux::Shapes::Rectangle line;
    line.Width(1.5);
    line.Height(20);
    line.RadiusX(0.75), line.RadiusY(0.75);
    f.line = line;  // coloured with the glass, in apply
    line.HorizontalAlignment(wux::HorizontalAlignment::Right);
    line.Margin({0, 0, (PAD_X - 1.5) / 2, 0});  // in the gap after the last tile
    line.IsHitTestVisible(false);
    line.Opacity(0);
    wux::ScalarTransition fade;
    fade.Duration(std::chrono::milliseconds(120));
    line.OpacityTransition(fade);
    g.Children().Append(line);
    std::weak_ptr<Frame> self = f.weak_from_this();
    g.PointerPressed([self](const wf::IInspectable& s, const wux::Input::PointerRoutedEventArgs& e) {
        auto p = self.lock();
        if (p && s.as<UIElement>().CapturePointer(e.Pointer())) {
            p->dragFrom = e.GetCurrentPoint(nullptr).Position().Y;
            p->dragSize = g_size;
        }
        e.Handled(true);
    });
    g.PointerMoved([self](auto&&, const wux::Input::PointerRoutedEventArgs& e) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
        auto p = self.lock();
        if (p) show_handle(*p, true);
        if (!p || std::isnan(p->dragFrom)) return;
        float up = p->dragFrom - e.GetCurrentPoint(nullptr).Position().Y;
        int size = std::clamp((int)std::lround(p->dragSize + up * 1.5f), 75, SIZE_MAX_PCT);
        if (size != g_size) {
            g_size = size;
            apply(*p);  // icons, spacing and pills follow the mouse
        }
        e.Handled(true);
    });
    auto done = [self](auto&&, auto&&) {
        auto p = self.lock();
        if (!p || std::isnan(p->dragFrom)) return;
        p->dragFrom = NAN;
        show_handle(*p, false);  // the next mouse move over it brings it back
        DWORD v = g_size;
        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Pulo\\Taskbar", L"Size", REG_DWORD, &v, sizeof v);
        for_each_frame(apply);  // the tile follows the size, and the other screens
    };
    g.PointerReleased(done);
    g.PointerCaptureLost(done);
    g.PointerExited([self](auto&&, auto&&) {
        if (auto p = self.lock(); p && std::isnan(p->dragFrom)) show_handle(*p, false);
    });
    outer.Children().Append(g);  // on top, so it gets the mouse before the taskbar does
    f.handle = g;
}

// Idempotent: called on every layout pass, so it only touches what changed.
static void apply(Frame& f) {
    auto fe = f.frame.get();
    if (!fe || g_dead) return;
    if (!g_on) return restore(f);
    auto fill = cached(f.fill, fe, L"BackgroundFill");
    auto rep = cached(f.repeater, fe, L"TaskbarFrameRepeater");
    if (!fill || !rep) return;  // not built yet; the next layout pass comes back
    auto back = VisualTreeHelper::GetParent(fill).try_as<FrameworkElement>();
    if (!back) return;
    f.back = back;
    if (!f.tray.get())
        if (auto t = sibling_of_type(fe, L"SystemTray.SystemTrayFrame")) f.tray = t;

    auto outer = VisualTreeHelper::GetParent(fe).try_as<wux::Controls::Panel>();
    if (!outer) return;

    if (!f.styled) {
        f.styled = true;
        for (auto e : {fill, cached(f.stroke, fe, L"BackgroundStroke"), cached(f.edge, fe, L"ScreenEdgeStroke")})
            if (e) e.Opacity(0);
        auto c = wux::Hosting::ElementCompositionPreview::GetElementVisual(back).Compositor();
        f.root = c.CreateContainerVisual();
        f.tasks = std::make_unique<Pill>(c);
        f.trayPill = std::make_unique<Pill>(c);
        f.root.Children().InsertAtTop(f.tasks->root);
        f.root.Children().InsertAtTop(f.trayPill->root);
        f.tileShape = c.CreateRoundedRectangleGeometry();
        auto ts = c.CreateSpriteShape(f.tileShape);
        f.tileFill = c.CreateColorBrush();  // coloured with the glass, below
        ts.FillBrush(f.tileFill);
        ts.StrokeBrush(c.CreateColorBrush({36, 255, 255, 255}));
        ts.StrokeThickness(1);
        f.tile = c.CreateShapeVisual();
        f.tile.Shapes().Append(ts);
        f.tile.Opacity(0);
        f.root.Children().InsertAtTop(f.tile);
        f.activeShape = c.CreateRoundedRectangleGeometry();
        auto as = c.CreateSpriteShape(f.activeShape);
        as.FillBrush(f.tileFill);
        f.active = c.CreateShapeVisual();
        f.active.Shapes().Append(as);
        f.active.Opacity(0);
        f.root.Children().InsertBelow(f.active, f.tile);
        // The pills sit on a layer of our own at the very back, under the buttons and the tray alike.
        wux::Controls::Grid host;
        host.IsHitTestVisible(false);
        wux::Controls::Grid::SetColumnSpan(host, 64);
        wux::Controls::Grid::SetRowSpan(host, 64);
        outer.Children().InsertAt(0, host);
        f.host = host;
        wux::Hosting::ElementCompositionPreview::SetElementChildVisual(host, f.root);
        make_handle(f, outer);

        auto anim = c.CreateVector3KeyFrameAnimation();
        anim.Target(L"Scale");
        anim.InsertExpressionKeyFrame(1, L"this.FinalValue");
        anim.Duration(std::chrono::milliseconds(110));
        f.grow = c.CreateImplicitAnimationCollection();
        f.grow.Insert(L"Scale", anim);

        if (f.watch) f.watch.Start();
        reached(4);
        log(L"styled a taskbar\n");
        return;  // host is not laid out yet, so transforms to it throw; inserting it brings a layout pass
    }

    int edge = g_edge;
    bool side = edge == 0 || edge == 2;
    if (f.atEdge != edge) {  // moved to another edge: what was set for the old one goes
        glide(f, NAN), magnify(f, NAN);
        if (f.atEdge >= 0) f.jump = GetTickCount64() + 1500;
        f.atEdge = edge;
    }
    style_buttons(rep, true);
    clear_accents();
    find_icons(f, fe, rep);
    auto host = f.host.get();
    if (!host) return;
    auto s = fe.TransformToVisual(host).TransformPoint({0, 0});
    f.shift = side ? s.Y : s.X;
    if (int shade = g_blur * 10000 + g_dark * 1000 + g_tint; f.dark != shade) {
        f.tasks->shade(g_dark, g_tint, g_blur);
        f.trayPill->shade(g_dark, g_tint, g_blur);
        f.tileFill.Color({(uint8_t)(g_dark ? 56 : 140), 255, 255, 255});
        if (auto line = f.line.get()) line.Fill(wux::Media::SolidColorBrush(g_dark ? winrt::Windows::UI::Color{110, 255, 255, 255} : winrt::Windows::UI::Color{110, 0, 0, 0}));
        f.dark = shade;
    }
    // White text on light glass can't be read. Checked on each pass, as the tray may come later than the glass.
    auto theme = g_dark ? wux::ElementTheme::Dark : wux::ElementTheme::Light;
    for (auto& e : {fe, f.tray.get()})
        if (e && e.RequestedTheme() != theme) e.RequestedTheme(theme);
    if (f.mode != (int)g_glide) {  // hover style changed: undo the other one
        magnify(f, NAN);
        glide(f, NAN);
        f.mode = g_glide;
    }

    // The app pill spans the buttons; the tray pill the tray. Along: the way the buttons run (x at the
    // top and bottom, y on a side); across: the bar's thickness.
    float thick = side ? (float)host.ActualWidth() : (float)host.ActualHeight();
    float ph = min(tile_size() + 2 * INSET, thick - 2);  // the dock's thickness grows with its icons, up to the bar's
    float py = (thick - ph) / 2;
    auto pill = [&](float from, float length, float h) { return side ? wf::Rect{(thick - h) / 2, from, h, length} : wf::Rect{from, (thick - h) / 2, length, h}; };
    float from = 0, to = 0;
    bool any = !f.icons.empty();
    for (auto& i : f.icons) {
        bool first = &i == &f.icons.front();
        from = first ? i.start : min(from, i.start), to = first ? i.start + i.length : max(to, i.start + i.length);
    }
    bool jump = GetTickCount64() < f.jump;
    float start = max(from + f.shift - PAD_X, TRAY_GAP), stop = to + f.shift + PAD_X;  // left-aligned buttons begin at the screen's edge, which cut the pill's end off
    f.tasks->place(any ? pill(start, stop - start, ph) : wf::Rect{}, jump);
    f.end = stop - f.shift;
    // shortcut: no size handle on a side (it drags up and down); add a sideways drag if someone wants it there
    if (auto hd = f.handle.get()) {
        wux::Thickness m{stop - HANDLE_W, py, 0, py};
        if (hd.Margin() != m) hd.Margin(m);
        hd.Visibility(any && !side ? wux::Visibility::Visible : wux::Visibility::Collapsed);
    }
    float out = edge == 0 || edge == 1 ? -1.f : 1.f;  // across the bar, toward the screen's edge
    float iconAt = py + ph / 2 - out * ICON_LIFT;
    f.markAt = py + ph / 2 + out * (ph / 2 - MARK_INSET);
    f.tileAt = py + INSET, f.tileSize = ph - 2 * INSET;
    // Magnify scales icons from their outer end, so a resized one is laid out off its middle.
    align(rep, host, side, iconAt + (g_glide ? 0 : out * ICON / 2 * (g_size / 100.f - 1)), iconAt);
    for (auto& i : f.icons)  // the row moved under a still mouse (an app came or went): the hover tile goes with its icon
        if (f.tilted && i.visual == f.tilted && (std::fabs(i.center - f.tiltedAt) > 0.5f || f.tile.Size() != tile_extent(f, i))) {
            f.tiltedAt = i.center;
            put_tile(f, f.tile, f.tileShape, i);
        }
    draw_marks(f);
    if (auto t = f.tray.get(); t && t.ActualWidth() > 0) {
        // Ends short of the tray's own end, which is empty but for Show desktop, so its ends look even.
        auto r = bounds(t, host);
        float a = (side ? r.Y : r.X) - TRAY_PAD, z = (side ? (float)host.ActualHeight() : (float)host.ActualWidth()) - TRAY_GAP;
        f.trayPill->place(pill(a, z - a, min(TRAY_H, thick - 2)), jump);
    } else {
        f.trayPill->place({});
    }

    // Glass: started once the window is known, started again when the taskbar moves or resizes.
    if (!f.bar) f.bar = window_of(fe);
    smart_hide(f, g_smart);
    set_shape(f, host);
    RECT wr{};
    bool want = g_blur && f.bar && shown_rect(f.bar, &wr);
    if (f.glass && (!want || !EqualRect(&wr, &f.glass->strip) || f.glass->alone != alone())) {
        f.drop_glass();
        f.tasks->backdrop(nullptr, {}, {});
        f.trayPill->backdrop(nullptr, {}, {});
    }
    exclude(f, want && !alone());
    float scale = (float)fe.XamlRoot().RasterizationScale();
    if (want && !f.glass) {
        f.glass = make_glass(f.bar, f.root.Compositor(), scale);
        log(L"glass %s\n", f.glass ? L"on" : L"unavailable");
    }
    if (f.glass) {
        auto o = host.TransformToVisual(nullptr).TransformPoint({0, 0});
        wfn::float2 strip{(wr.right - wr.left) / scale, (wr.bottom - wr.top) / scale};
        f.tasks->backdrop(f.glass->brush, {o.X, o.Y}, strip);
        f.trayPill->backdrop(f.glass->brush, {o.X, o.Y}, strip);
        std::vector<Lens> lenses;
        for (auto& p : {f.tasks->at, f.trayPill->at})
            if (p.Width > 0) lenses.push_back({(o.X + p.X) * scale, (o.Y + p.Y) * scale, p.Width * scale, p.Height * scale, min(p.Width, p.Height) * RADIUS * scale});
        std::lock_guard l(f.glass->lock);
        if (f.glass->lenses != lenses || f.glass->dark != g_dark) {
            f.glass->lenses = std::move(lenses), f.glass->dark = g_dark;
            f.glass->moved = true;
        }
    }
}

// Run on each taskbar's own thread.
static void for_each_frame(void (*fn)(Frame&)) {
    std::vector<std::shared_ptr<Frame>> all;
    {
        std::lock_guard l(g_lock);
        all = g_frames;
    }
    for (auto& p : all)
        if (p->queue)
            p->queue.TryEnqueue([p, fn] {
                try {
                    fn(*p);
                } catch (...) {
                    log(L"frame call threw\n");
                }
            });
}

static void add_frame(const FrameworkElement& fe) {
    auto f = std::make_shared<Frame>();
    f->frame = fe;
    f->queue = Windows::System::DispatcherQueue::GetForCurrentThread();
    {
        std::lock_guard l(g_lock);
        std::erase_if(g_frames, [](auto& p) { return !p->frame.get(); });
        g_frames.push_back(f);
    }
    reached(3);
    log(L"taskbar frame on thread %u, queue %d\n", GetCurrentThreadId(), f->queue != nullptr);
    // Each layout pass re-checks the look: children arrive late, buttons come and go.
    std::weak_ptr<Frame> self = f;
    f->layout = fe.LayoutUpdated([self](auto&&, auto&&) {
        try {
            if (auto p = self.lock()) {
                apply(*p);
                p->laid = GetTickCount64();
                if (p->styled && p->late && !p->late.IsRunning()) p->late.Start();
            }
        } catch (...) {
        }
    });
    f->moved = [self](auto&&, const wux::Input::PointerRoutedEventArgs& e) {
        try {
            if (auto p = self.lock(); p && p->styled)
                if (auto fe = p->frame.get()) {
                    auto at = e.GetCurrentPoint(fe).Position();
                    float x = sideways() ? at.Y : at.X;  // along the bar
                    g_glide ? glide(*p, x) : magnify(*p, x);
                    show_handle(*p, !sideways() && std::fabs(x - p->end) < HANDLE_NEAR);
                }
        } catch (...) {
        }
    };
    f->exited = [self](auto&&, auto&&) {
        try {
            if (auto p = self.lock(); p && p->styled) g_glide ? glide(*p, NAN) : magnify(*p, NAN), show_handle(*p, false);
        } catch (...) {
        }
    };
    f->pressed = [self](auto&&, const wux::Input::PointerRoutedEventArgs& e) {
        try {
            auto p = self.lock();
            auto fe = p ? p->frame.get() : nullptr;
            if (!fe) return;
            auto at = e.GetCurrentPoint(fe);
            bool left = at.Properties().PointerUpdateKind() == winrt::Windows::UI::Input::PointerUpdateKind::LeftButtonPressed;
            p->pressedAt = !left ? NAN : sideways() ? at.Position().Y : at.Position().X;
        } catch (...) {
        }
    };
    f->released = [self](auto&&, const wux::Input::PointerRoutedEventArgs& e) {
        try {
            auto p = self.lock();
            auto fe = p ? p->frame.get() : nullptr;
            if (!fe || !p->styled) return;
            auto at = e.GetCurrentPoint(fe).Position();
            float x = sideways() ? at.Y : at.X, from = std::exchange(p->pressedAt, NAN);
            if (!(std::fabs(x - from) < 8)) return;  // not a left click, or a drag that reorders the row
            for (auto& i : p->icons)
                if (std::fabs(x - i.center) <= i.width / 2) return hop(i);
        } catch (...) {
        }
    };
    fe.AddHandler(UIElement::PointerPressedEvent(), box_value(f->pressed), true);
    fe.AddHandler(UIElement::PointerReleasedEvent(), box_value(f->released), true);
    fe.AddHandler(UIElement::PointerMovedEvent(), box_value(f->moved), true);
    fe.AddHandler(UIElement::PointerExitedEvent(), box_value(f->exited), true);
    f->late = f->queue.CreateTimer();
    f->late.IsRepeating(false);
    f->late.Interval(std::chrono::milliseconds(300));
    f->late.Tick([self](auto&&, auto&&) {
        try {
            auto p = self.lock();
            if (!p || !p->styled) return;
            if (GetTickCount64() - p->laid < 250) p->late.Start();  // still moving
            else apply(*p);
        } catch (...) {
        }
    });
    f->watch = f->queue.CreateTimer();
    f->watch.Interval(std::chrono::seconds(1));
    f->watch.Tick([self](auto&&, auto&&) {
        try {
            auto p = self.lock();
            if (!p) return;
            if (!p->frame.get()) return p->gone(), p->watch.Stop();
            if (auto host = p->host.get(); host && p->styled) set_shape(*p, host), draw_marks(*p);  // a mark can change colour without a layout pass
            if (p->glass && p->glass->alone != alone()) apply(*p);
        } catch (...) {
        }
    });
    apply(*f);
}

// ---- XAML diagnostics -------------------------------------------------------------------------

struct Watcher : implements<Watcher, IVisualTreeServiceCallback2> {
    com_ptr<IXamlDiagnostics> diag;

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation, VisualElement el, VisualMutationType type) noexcept override {
        try {
            if (!g_dead && type == Add && el.Type && wcscmp(el.Type, L"Windows.UI.Xaml.Hosting.DesktopWindowXamlSource") == 0) {
                wf::IInspectable obj;
                if (SUCCEEDED(diag->GetIInspectableFromHandle(el.Handle, reinterpret_cast<::IInspectable**>(put_abi(obj)))))
                    if (auto src = obj.try_as<wux::Hosting::DesktopWindowXamlSource>()) {
                        HWND island = nullptr;
                        src.as<IDesktopWindowXamlSourceNative>()->get_WindowHandle(&island);
                        std::lock_guard l(g_lock);
                        g_islands.push_back({src, GetAncestor(island, GA_ROOT)});
                    }
            }
            if (!g_dead && type == Add && el.Type && wcscmp(el.Type, L"Taskbar.TaskbarFrame") == 0) {
                wf::IInspectable obj;
                if (SUCCEEDED(diag->GetIInspectableFromHandle(el.Handle, reinterpret_cast<::IInspectable**>(put_abi(obj)))))
                    if (auto fe = obj.try_as<FrameworkElement>()) add_frame(fe);
            }
        } catch (...) {
            log(L"OnVisualTreeChange threw\n");
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) noexcept override { return S_OK; }
};

static com_ptr<Watcher> g_watcher;

// Set once this copy has stopped watching. A newer copy connecting before that crashes Explorer
// (XAML fails fast with E_UNEXPECTED), so it waits on this.
static HANDLE stopped_event() {
    wchar_t name[64];
    swprintf_s(name, L"Local\\PuloTapStopped-%u", GetCurrentProcessId());
    return CreateEventW(nullptr, TRUE, FALSE, name);
}
static bool g_had_older;

// Put the taskbar back and stop watching: Pulo turned it off for good, or a newer copy arrived.
static void stop() {
    g_dead = true;
    g_on = false;
    for_each_frame(detach);
    if (auto w = std::exchange(g_watcher, nullptr)) {
        std::thread([w] {
            try {
                HRESULT hr = w->diag.as<IVisualTreeService3>()->UnadviseVisualTreeChange(w.get());
                log(L"Unadvise 0x%08X\n", hr);
            } catch (...) {
            }
            Sleep(500);  // let XAML finish with the old connection
            if (HANDLE e = stopped_event()) SetEvent(e);
        }).detach();
    }
}

constexpr UINT WM_TAP_APPLY = WM_APP + 1;  // settings changed: read them again
constexpr UINT WM_TAP_STOP = WM_APP + 2;

// A message-only window per loaded copy, on the taskbar thread: Pulo and newer copies find it by class.
static LRESULT CALLBACK tap_wnd(HWND h, UINT m, WPARAM w, LPARAM l) {
    try {
        if (m == WM_TAP_APPLY && !g_dead) {
            read_settings();
            for_each_frame(apply);
            return 0;
        }
        if (m == WM_TAP_STOP) {
            stop();
            DestroyWindow(h);
            return 0;
        }
    } catch (...) {
    }
    return DefWindowProcW(h, m, w, l);
}

static void make_window() {
    if (HANDLE e = stopped_event()) ResetEvent(e);
    for (HWND old = nullptr; (old = FindWindowExW(HWND_MESSAGE, old, L"PuloTapWnd", nullptr));) {
        g_had_older = true;
        SendMessageW(old, WM_TAP_STOP, 0, 0);
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = tap_wnd;
    wc.hInstance = g_module;
    wc.lpszClassName = L"PuloTapWnd";
    RegisterClassW(&wc);
    g_tap_wnd = CreateWindowExW(0, L"PuloTapWnd", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_module, nullptr);
}

struct Tap : implements<Tap, IObjectWithSite> {
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* site) noexcept override {
        try {
            if (!site) return S_OK;
            auto w = make_self<Watcher>();
            com_ptr<IUnknown> s;
            s.copy_from(site);
            w->diag = s.as<IXamlDiagnostics>();
            g_watcher = w;
            // Advising on the UI thread hangs it (Advising::RunOnUIThread waits on itself).
            std::thread([w] {
                try {
                    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                    HRESULT hr = w->diag.as<IVisualTreeService3>()->AdviseVisualTreeChange(w.get());
                    log(L"Advise 0x%08X\n", hr);
                    if (SUCCEEDED(hr)) reached(2);
                } catch (...) {
                    log(L"Advise threw\n");
                }
            }).detach();
        } catch (...) {
            log(L"SetSite threw\n");
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSite(REFIID, void** out) noexcept override {
        *out = nullptr;
        return E_NOTIMPL;
    }
};

struct Factory : implements<Factory, IClassFactory> {
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** out) noexcept override {
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        try {
            return make<Tap>().as<IUnknown>()->QueryInterface(riid, out);
        } catch (...) {
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) noexcept override { return S_OK; }
};

_Check_return_ STDAPI DllGetClassObject(_In_ REFCLSID clsid, _In_ REFIID riid, _Outptr_ LPVOID FAR* out) {
    *out = nullptr;
    if (clsid != CLSID_PuloTap) return CLASS_E_CLASSNOTAVAILABLE;
    try {
        return make<Factory>().as<IUnknown>()->QueryInterface(riid, out);
    } catch (...) {
        return E_FAIL;
    }
}

// XAML diagnostics keeps hold of us; never unload under it.
__control_entrypoint(DllExport) STDAPI DllCanUnloadNow() { return S_FALSE; }

using Ixde = HRESULT(WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, CLSID, LPCWSTR);

static void start() {
    // Stay loaded after Pulo removes its hook.
    HMODULE pin;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&start), &pin);
    std::thread([] {
        if (g_had_older) {
            HANDLE e = stopped_event();
            DWORD r = e ? WaitForSingleObject(e, 10000) : WAIT_FAILED;
            log(L"older copy stopped: %s\n", r == WAIT_OBJECT_0 ? L"yes" : L"timed out");
            if (r != WAIT_OBJECT_0) return;  // connecting now could crash Explorer: stay idle
        }
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(g_module, path, MAX_PATH);
        HMODULE wux = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto ixde = wux ? reinterpret_cast<Ixde>(GetProcAddress(wux, "InitializeXamlDiagnosticsEx")) : nullptr;
        if (!ixde) {
            log(L"no InitializeXamlDiagnosticsEx\n");
            return;
        }
        HRESULT hr = E_FAIL;
        // Every name not found: the taskbar's XAML is not up yet (Explorer just started). Pulo
        // won't load us again while our window exists, so keep trying: giving up left a slow PC without the
        // dock until Explorer restarted.
        for (int tries = 0; !g_dead; tries++, Sleep(tries < 30 ? 2000 : 10000)) {
            for (int i = 1; i <= 100; i++) {
                wchar_t name[64];
                swprintf_s(name, L"VisualDiagConnection%d", i);
                hr = ixde(name, GetCurrentProcessId(), L"", path, CLSID_PuloTap, nullptr);
                if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) break;  // that name is taken: try the next
            }
            bool waiting = hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            if (!waiting || tries % 30 == 0) log(L"InitializeXamlDiagnosticsEx 0x%08X, try %d (%s)\n", hr, tries + 1, path);
            if (!waiting) break;
        }
    }).detach();
}

// Pulo hooks the taskbar's thread with this, then posts it the "PuloTap" message.
extern "C" __declspec(dllexport) LRESULT CALLBACK PuloHook(int code, WPARAM w, LPARAM l) {
    static UINT msg = RegisterWindowMessageW(L"PuloTap");
    if (code == HC_ACTION && !g_started) {
        auto m = reinterpret_cast<const MSG*>(l);
        if (m->message == msg) {
            g_started = true;
            try {
                log(L"--- loaded into %u\n", GetCurrentProcessId());
                reached(1);
                make_window();
                read_settings();
                start();
            } catch (...) {
            }
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}
