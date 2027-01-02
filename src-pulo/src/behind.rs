//! What is behind the taskbar, for its glass (tap/tap.cpp): the screen read through the Magnifier
//! API, which can leave one window out, so the taskbar need not hide from screenshots. Done here and
//! not in Explorer, where it froze the taskbar for 50-1300 ms as windows opened and closed.
//!
//! Explorer writes what it wants into shared memory, sets one event and waits for the other.
use std::{cell::Cell, ffi::c_void, sync::Once};
use windows::{
    core::{w, BOOL, HSTRING},
    Win32::{
        Foundation::*,
        Graphics::Gdi::HRGN,
        System::{
            Memory::{CreateFileMappingW, MapViewOfFile, FILE_MAP_ALL_ACCESS, PAGE_READWRITE},
            Threading::{CreateEventW, SetEvent, INFINITE},
        },
        UI::{HiDpi::*, Magnification::*, WindowsAndMessaging::*},
    },
};

/// The start of the shared memory; the pixels (BGRA, no gaps) follow. As in tap.cpp.
#[repr(C)]
struct Ask {
    part: RECT,
    without: u64, // the window to leave out
    ok: u32,
    _pad: u32,
}
const HEAD: usize = std::mem::size_of::<Ask>();
const ROOM: usize = 8192 * 256 * 4; // a taskbar along an 8K screen

thread_local! {
    static TO: Cell<(*mut u8, u32, u32, bool)> = const { Cell::new((std::ptr::null_mut(), 0, 0, false)) }; // where, width, height, done
}

unsafe extern "system" fn copy(_: HWND, src: *mut c_void, s: MAGIMAGEHEADER, _: *mut c_void, _: MAGIMAGEHEADER, _: RECT, _: RECT, _: HRGN) -> BOOL {
    unsafe {
        let (to, w, h, _) = TO.get();
        if !to.is_null() && (s.width, s.height) == (w, h) && s.stride >= w * 4 && s.cbSize >= s.stride as usize * h as usize {
            let row = w as usize * 4;
            for y in 0..h as usize {
                std::ptr::copy_nonoverlapping((src as *const u8).add(s.offset as usize + y * s.stride as usize), to.add(y * row), row);
            }
            TO.set((to, w, h, true));
        }
        true.into()
    }
}

/// Ready to answer from here on. Before the dock is told to start, as it asks at once.
pub fn serve() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| unsafe {
        let name = |what: &str| HSTRING::from(format!("Local\\PuloBehind{what}-{}", std::process::id()));
        let Ok(map) = CreateFileMappingW(INVALID_HANDLE_VALUE, None, PAGE_READWRITE, 0, (HEAD + ROOM) as u32, &name("")) else { return };
        let (Ok(ask), Ok(done)) = (CreateEventW(None, false, false, &name("Ask")), CreateEventW(None, false, false, &name("Done"))) else { return };
        let view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0).Value as usize;
        let (ask, done) = (ask.0 as usize, done.0 as usize); // handles are not Send; open for as long as Pulo runs
        if view != 0 {
            std::thread::spawn(move || answer(view as *mut Ask, HANDLE(ask as _), HANDLE(done as _)));
        }
    });
}

fn answer(head: *mut Ask, ask: HANDLE, done: HANDLE) {
    unsafe {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); // screen pixels
        let mut glass = None; // the Magnifier's window, and the one it leaves out
        loop {
            let why = MsgWaitForMultipleObjects(Some(&[ask]), false, INFINITE, QS_ALLINPUT);
            let mut m = MSG::default();
            while PeekMessageW(&mut m, None, 0, 0, PM_REMOVE).as_bool() {
                DispatchMessageW(&m);
            }
            if why != WAIT_OBJECT_0 {
                continue;
            }
            let Ask { part, without, .. } = std::ptr::read_volatile(head);
            let (w, h) = (part.right.saturating_sub(part.left), part.bottom.saturating_sub(part.top));
            let fits = w > 0 && h > 0 && (w as usize).saturating_mul(h as usize).saturating_mul(4) <= ROOM;
            if glass.is_none() {
                glass = magnifier().map(|view| (view, 0));
            }
            let mut ok = false;
            if let (true, Some((view, left_out))) = (fits, glass.as_mut()) {
                if *left_out != without && MagSetWindowFilterList(*view, MW_FILTERMODE_EXCLUDE, 1, &mut HWND(without as _)).as_bool() {
                    *left_out = without;
                }
                if *left_out == without {
                    let _ = SetWindowPos(*view, None, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                    TO.set(((head as *mut u8).add(HEAD), w as u32, h as u32, false));
                    ok = MagSetWindowSource(*view, part).as_bool() && TO.get().3;
                    TO.set((std::ptr::null_mut(), 0, 0, false));
                }
            }
            std::ptr::write_volatile(&raw mut (*head).ok, ok as u32);
            let _ = SetEvent(done);
        }
    }
}

fn magnifier() -> Option<HWND> {
    unsafe {
        MagInitialize().ok().ok()?;
        // Never shown.
        let host = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, w!("Static"), w!(""), WS_POPUP, 0, 0, 0, 0, None, None, None, None).ok()?;
        let view = CreateWindowExW(Default::default(), WC_MAGNIFIERW, w!(""), WS_CHILD | WS_VISIBLE, 0, 0, 1, 1, Some(host), None, None, None).ok()?;
        MagSetImageScalingCallback(view, Some(copy)).as_bool().then_some(view) // deprecated, and the only way to the pixels
    }
}
