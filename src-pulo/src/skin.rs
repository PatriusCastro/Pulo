//! Restyle the real Windows 11 taskbar from inside Explorer, as WinGlass does: pulo_tap.dll (tap/)
//! is loaded into explorer.exe with a message hook on the taskbar's thread, and from there into
//! XAML's visual tree. Settings go through HKCU\Software\Pulo\Taskbar; the DLL's message-only
//! window ("PuloTapWnd") is told to read them again.
//!
//! A loaded copy is never swapped for a newer one: XAML allows one visual-tree watcher per process,
//! and handing over while the old one lets go crashed Explorer once. A new DLL takes over when
//! Explorer next starts.
use serde::{Deserialize, Serialize};
use std::{
    path::{Path, PathBuf},
    sync::{
        atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering::Relaxed},
        Mutex,
    },
};
use tauri::{path::BaseDirectory, AppHandle, Manager};
use windows::{
    core::{s, w, HSTRING, PCWSTR},
    Win32::{
        Foundation::*,
        System::{
            LibraryLoader::{GetProcAddress, LoadLibraryW},
            Registry::{RegGetValueW, RegSetKeyValueW, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, REG_DWORD, RRF_RT_REG_DWORD, RRF_RT_REG_SZ},
            SystemInformation::GetTickCount64,
        },
        UI::{
            Shell::{SHAppBarMessage, ABM_GETSTATE, ABM_SETSTATE, ABS_ALWAYSONTOP, ABS_AUTOHIDE, APPBARDATA},
            WindowsAndMessaging::*,
        },
    },
};

#[derive(Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct Style {
    pub on: bool,
    pub magnify: u32, // % the icon under the mouse grows, 0-60
    pub blur: bool,   // the desktop behind, blurred; hides the taskbar from screen capture
    pub glide: bool,  // hover: a tile glides between icons; false: icons magnify
    pub auto: bool,   // glass: dark or light with Windows' own taskbar theme; false: `dark` says which
    pub dark: bool,   // glass: dark, as a terminal's acrylic; false: frosted white
    pub smart: bool,  // with Windows' auto-hide on: stay until a window covers the dock
    pub tint: u32,    // % the glass's colour covers what is behind, 0-95 (light: from 55)
}

impl Default for Style {
    fn default() -> Self {
        Self { on: false, magnify: 35, blur: true, glide: true, auto: false, dark: true, smart: false, tint: 15 }
    }
}

impl Style {
    fn dark_now(&self) -> bool {
        if self.auto { !crate::tools::light(w!("SystemUsesLightTheme")) } else { self.dark }
    }
}

const WM_TAP_APPLY: u32 = WM_APP + 1;

static ON: AtomicBool = AtomicBool::new(false);
static SHOWN: Mutex<Option<(Style, bool)>> = Mutex::new(None); // the style last sent, and whether its glass was dark
static DLL: Mutex<Option<PathBuf>> = Mutex::new(None);
static NEXT_TRY: AtomicU64 = AtomicU64::new(0);
static TRIED: AtomicU64 = AtomicU64::new(0); // when the DLL was last sent to Explorer; 0: not yet
static FAILED: Mutex<Option<String>> = Mutex::new(None); // why Windows would not load it, the last time

/// After saving settings and at start.
pub fn apply(app: &AppHandle, s: &Style) {
    ON.store(s.on, Relaxed);
    if s.on && s.blur {
        crate::behind::serve();
    }
    show(s);
    {
        let mut dll = DLL.lock().unwrap();
        if dll.is_none() {
            *dll = staged(app);
        }
    }
    if !tell() && s.on {
        NEXT_TRY.store(0, Relaxed);
        tick();
    }
}

fn show(s: &Style) {
    let dark = s.dark_now();
    write(s.on, s.magnify.min(60), s.blur, s.glide, dark, s.smart, s.tint.clamp(if dark { 0 } else { 55 }, 95)); // light glass has dark text, which a thinner tint over a dark desktop would hide
    *SHOWN.lock().unwrap() = Some((s.clone(), dark));
}

/// On quit and on a panic: give the taskbar its own look back. The DLL stays loaded, idle.
pub fn off() {
    ON.store(false, Relaxed);
    write(false, 0, false, false, true, false, 75);
    tell();
}

/// Every second from the tick thread: follow Windows' theme, and load the DLL again after Explorer restarts.
pub fn tick() {
    if !ON.load(Relaxed) {
        return;
    }
    let turned = SHOWN.lock().unwrap().as_ref().filter(|(s, dark)| s.dark_now() != *dark).map(|(s, _)| s.clone());
    if let Some(s) = turned {
        show(&s);
        tell();
    }
    if window().is_some() {
        return;
    }
    let now = unsafe { GetTickCount64() };
    if now < NEXT_TRY.load(Relaxed) {
        return;
    }
    NEXT_TRY.store(now + 10_000, Relaxed); // Explorer may still be starting: try again in 10 s
    let Some(dll) = DLL.lock().unwrap().clone() else {
        *FAILED.lock().unwrap() = Some("its file is missing. Installing Pulo again puts it back".into());
        return;
    };
    TRIED.store(now.max(1), Relaxed);
    std::thread::spawn(move || {
        *FAILED.lock().unwrap() = inject(&dll).err().map(|e| format!("Windows wouldn't load it: {} ({:#010x})", e.message().trim_end_matches(['.', ' ']), e.code().0));
    });
}

/// Why the dock is on and the taskbar still looks as it did, for Settings. None: it works, or has only just started.
pub fn problem() -> Option<String> {
    if !ON.load(Relaxed) {
        return None;
    }
    let waited = match TRIED.load(Relaxed) {
        0 => 0,
        t => unsafe { GetTickCount64() }.saturating_sub(t),
    };
    let failed = FAILED.lock().unwrap().clone();
    explain(text(w!("SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"), w!("CurrentBuild")).parse().unwrap_or(0), &text(w!("SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment"), w!("PROCESSOR_ARCHITECTURE")), failed, window().is_some(), dword("Step"), waited)
}

/// step: how far the DLL got in Explorer (tap.cpp reached).
fn explain(build: u32, arch: &str, failed: Option<String>, loaded: bool, step: u32, waited_ms: u64) -> Option<String> {
    if build != 0 && build < 22000 {
        return Some("it needs Windows 11".into());
    }
    if arch.eq_ignore_ascii_case("ARM64") {
        return Some("it doesn't work on ARM (Snapdragon) PCs yet".into());
    }
    if let Some(why) = failed.filter(|_| !loaded) {
        return Some(why);
    }
    // Explorer may be starting: it is asked every 10 s, and the DLL waits for the taskbar, which can take a while at sign-in.
    // Step 0: a DLL from before it said how far it got, still in Explorer after an update.
    if loaded && (step == 0 || step >= 4) || waited_ms < if loaded { 60_000 } else { 5_000 } {
        return None;
    }
    Some(if !loaded {
        "Explorer didn't load it. Security software may be blocking it".into()
    } else {
        format!("it doesn't know this version of the taskbar yet (Windows build {build}, step {step})")
    })
}

fn text(key: PCWSTR, name: PCWSTR) -> String {
    let (mut buf, mut n) = ([0u16; 64], 128u32);
    let ok = unsafe { RegGetValueW(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, None, Some(buf.as_mut_ptr() as _), Some(&mut n)) }.is_ok();
    if ok { String::from_utf16_lossy(&buf).trim_end_matches('\0').to_string() } else { String::new() }
}

fn dword(name: &str) -> u32 {
    let (mut v, mut n) = (0u32, 4u32);
    unsafe {
        let _ = RegGetValueW(HKEY_CURRENT_USER, w!("Software\\Pulo\\Taskbar"), &HSTRING::from(name), RRF_RT_REG_DWORD, None, Some(&mut v as *mut u32 as _), Some(&mut n));
    }
    v
}

fn window() -> Option<HWND> {
    unsafe { FindWindowExW(Some(HWND_MESSAGE), None, w!("PuloTapWnd"), PCWSTR::null()) }.ok()
}

/// Ask the loaded DLL to read the settings again. False when there is none.
fn tell() -> bool {
    let Some(h) = window() else { return false };
    unsafe { PostMessageW(Some(h), WM_TAP_APPLY, WPARAM(0), LPARAM(0)) }.is_ok()
}

fn write(on: bool, magnify: u32, blur: bool, glide: bool, dark: bool, smart: bool, tint: u32) {
    // Owner: the DLL drops the style when this process ends, however it ends.
    let owner = std::process::id();
    for (name, v) in [(w!("On"), on as u32), (w!("Magnify"), magnify), (w!("Blur"), blur as u32), (w!("Glide"), glide as u32), (w!("Dark"), dark as u32), (w!("Smart"), smart as u32), (w!("Tint"), tint), (w!("Owner"), owner)] {
        unsafe {
            let _ = RegSetKeyValueW(HKEY_CURRENT_USER, w!("Software\\Pulo\\Taskbar"), name, REG_DWORD.0, Some(&v as *const u32 as _), 4);
        }
    }
}

/// Icon size, % of Windows' own (75-125). The DLL saves it itself when the dock's handle is dragged,
/// so it lives in the registry rather than in settings.json.
pub fn size() -> u32 {
    let (mut v, mut n) = (100u32, 4u32);
    let ok = unsafe { RegGetValueW(HKEY_CURRENT_USER, w!("Software\\Pulo\\Taskbar"), w!("Size"), RRF_RT_REG_DWORD, None, Some(&mut v as *mut u32 as _), Some(&mut n)) }.is_ok();
    if ok { v.clamp(75, 125) } else { 100 }
}

pub fn set_size(size: u32) {
    let v = size.clamp(75, 125);
    unsafe {
        let _ = RegSetKeyValueW(HKEY_CURRENT_USER, w!("Software\\Pulo\\Taskbar"), w!("Size"), REG_DWORD.0, Some(&v as *const u32 as _), 4);
    }
    tell();
}

// ---- Windows' own taskbar settings, shown on Pulo's Taskbar page ------------------------------

const ADVANCED: PCWSTR = w!("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced");
const SEARCH: PCWSTR = w!("Software\\Microsoft\\Windows\\CurrentVersion\\Search");

/// The settings Pulo may change: (name, key, default when unset, highest value). The webview can
/// only name one of these. AutoHide is not a value: it goes through the appbar API.
const WINDOWS_BAR: [(&str, PCWSTR, u32, u32); 9] = [
    ("TaskbarLocation", ADVANCED, 3, 3),    // screen edge: 0 left, 1 top, 2 right, 3 bottom (the dock style needs bottom)
    ("TaskbarAl", ADVANCED, 1, 1),          // 0 left, 1 centre
    ("TaskbarGlomLevel", ADVANCED, 0, 2),   // combine buttons: 0 always, 1 when full, 2 never
    ("MMTaskbarEnabled", ADVANCED, 1, 1),   // a taskbar on every screen
    ("TaskbarBadges", ADVANCED, 1, 1),
    ("TaskbarFlashing", ADVANCED, 1, 1),
    ("ShowTaskViewButton", ADVANCED, 1, 1),
    ("TaskbarSd", ADVANCED, 1, 1),          // the far corner shows the desktop
    ("SearchboxTaskbarMode", SEARCH, 1, 3), // 0 hidden, 1 icon, 2 box, 3 icon and label
];

fn appbar(msg: u32, state: u32) -> u32 {
    let mut d = APPBARDATA { cbSize: std::mem::size_of::<APPBARDATA>() as u32, lParam: LPARAM(state as isize), ..Default::default() };
    unsafe { SHAppBarMessage(msg, &mut d) as u32 }
}

pub fn windows_bar() -> std::collections::HashMap<String, u32> {
    let mut all: std::collections::HashMap<String, u32> = WINDOWS_BAR
        .iter()
        .map(|&(name, key, def, max)| {
            let (mut v, mut n) = (def, 4u32);
            let ok = unsafe { RegGetValueW(HKEY_CURRENT_USER, key, &HSTRING::from(name), RRF_RT_REG_DWORD, None, Some(&mut v as *mut u32 as _), Some(&mut n)) }.is_ok();
            (name.to_string(), if ok { v.min(max) } else { def })
        })
        .collect();
    all.insert("Light".into(), crate::tools::light(w!("SystemUsesLightTheme")) as u32); // read only: what Auto glass follows
    all.insert("AutoHide".into(), (appbar(ABM_GETSTATE, 0) & ABS_AUTOHIDE != 0) as u32);
    all
}

/// Counts setting changes, so a pending auto-hide fix-up gives way to a newer choice.
static CHANGES: AtomicU32 = AtomicU32::new(0);

/// Change one of WINDOWS_BAR (or AutoHide) and tell Explorer, which applies it at once.
pub fn set_windows_bar(name: &str, value: u32) -> Result<(), String> {
    let change = CHANGES.fetch_add(1, Relaxed) + 1;
    if name == "AutoHide" {
        appbar(ABM_SETSTATE, if value != 0 { ABS_AUTOHIDE } else { ABS_ALWAYSONTOP });
        return Ok(());
    }
    let &(_, key, _, max) = WINDOWS_BAR.iter().find(|e| e.0 == name).ok_or_else(|| format!("not a taskbar setting: {name}"))?;
    let v = value.min(max);
    unsafe {
        RegSetKeyValueW(HKEY_CURRENT_USER, key, &HSTRING::from(name), REG_DWORD.0, Some(&v as *const u32 as _), 4).ok().map_err(|e| e.to_string())?;
        let _ = SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, WPARAM(0), LPARAM(w!("TraySettings").as_ptr() as isize), SMTO_ABORTIFHUNG, 1000, None);
    }
    tell(); // the dock lays itself out for the new edge
    if name == "TaskbarLocation" && appbar(ABM_GETSTATE, 0) & ABS_AUTOHIDE != 0 {
        // Explorer moves the bars but leaves the main one's auto-hide registered at the old edge: it
        // then never hides, and maximized apps cover it. Turning auto-hide off and on registers it again.
        std::thread::spawn(move || {
            std::thread::sleep(std::time::Duration::from_millis(1500)); // once the bars have moved
            if CHANGES.load(Relaxed) != change {
                return;
            }
            appbar(ABM_SETSTATE, ABS_ALWAYSONTOP);
            std::thread::sleep(std::time::Duration::from_millis(300));
            appbar(ABM_SETSTATE, ABS_AUTOHIDE);
        });
    }
    Ok(())
}

/// Explorer keeps a loaded DLL locked, and the installer must still replace the bundled one, so
/// Explorer gets a copy named by its content. Older copies go once nothing holds them.
fn staged(app: &AppHandle) -> Option<PathBuf> {
    let src = app.path().resolve("pulo_tap.dll", BaseDirectory::Resource).ok()?;
    let bytes = std::fs::read(src).ok()?;
    let hash = bytes.iter().fold(0xcbf2_9ce4_8422_2325u64, |h, b| (h ^ *b as u64).wrapping_mul(0x0100_0000_01b3));
    let dir = app.path().app_local_data_dir().ok()?.join("tap");
    let dst = dir.join(format!("pulo_tap-{hash:016x}.dll"));
    if !dst.exists() {
        std::fs::create_dir_all(&dir).ok()?;
        std::fs::write(&dst, &bytes).ok()?;
    }
    for old in std::fs::read_dir(&dir).ok()?.flatten().map(|e| e.path()).filter(|p| *p != dst) {
        let _ = std::fs::remove_file(old); // fails while Explorer has it loaded: fine
    }
    Some(dst)
}

/// Load the DLL into Explorer. Once there it pins itself, so the hook is removed straight after.
pub fn inject(dll: &Path) -> windows::core::Result<()> {
    unsafe {
        let tray = FindWindowW(w!("Shell_TrayWnd"), PCWSTR::null())?;
        let tid = GetWindowThreadProcessId(tray, None);
        let module = LoadLibraryW(&HSTRING::from(dll.as_os_str()))?;
        let Some(proc) = GetProcAddress(module, s!("PuloHook")) else { return Err(windows::core::Error::from_win32()) };
        type Hook = unsafe extern "system" fn(i32, WPARAM, LPARAM) -> LRESULT;
        let hook = SetWindowsHookExW(WH_GETMESSAGE, Some(std::mem::transmute::<unsafe extern "system" fn() -> isize, Hook>(proc)), Some(module.into()), tid)?;
        PostMessageW(Some(tray), RegisterWindowMessageW(w!("PuloTap")), WPARAM(0), LPARAM(0))?;
        std::thread::sleep(std::time::Duration::from_millis(500)); // let Explorer pick the message up
        UnhookWindowsHookEx(hook)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn explains_a_dock_that_did_not_start() {
        let e = |build, arch, failed: Option<&str>, loaded, step, waited| super::explain(build, arch, failed.map(String::from), loaded, step, waited);
        assert_eq!(e(26100, "AMD64", None, true, 4, 60_000), None); // works
        assert_eq!(e(26100, "AMD64", None, false, 0, 0), None); // not tried yet
        assert_eq!(e(26100, "AMD64", None, true, 1, 3_000), None); // starting
        assert_eq!(e(26100, "AMD64", None, true, 0, 60_000), None); // an older DLL, which doesn't say
        assert_eq!(e(26100, "AMD64", Some("old"), true, 4, 60_000), None); // failed once, then worked
        assert_eq!(e(26100, "AMD64", Some("blocked"), false, 0, 0).unwrap(), "blocked");
        assert!(e(19045, "AMD64", None, false, 0, 0).unwrap().contains("Windows 11"));
        assert!(e(26100, "ARM64", None, false, 0, 0).unwrap().contains("ARM"));
        assert!(e(26100, "AMD64", None, false, 4, 60_000).unwrap().contains("Security software")); // step is from an earlier Explorer
        assert!(e(22631, "AMD64", None, true, 2, 61_000).unwrap().contains("22631, step 2"));
    }

    /// Live: loads a copy of tap/out/pulo_tap.dll into Explorer; it logs next to the copy in %TEMP%.
    /// Only when no copy is loaded yet (see the module comment).
    #[test]
    #[ignore]
    fn inject_tap() {
        assert!(super::window().is_none(), "a copy is already loaded: restart Explorer first");
        let src = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("tap/out/pulo_tap.dll");
        let secs = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_secs();
        let dll = std::env::temp_dir().join(format!("pulo_tap_{secs}.dll"));
        std::fs::copy(src, &dll).unwrap();
        println!("{}", dll.display());
        super::inject(&dll).unwrap();
    }
}
