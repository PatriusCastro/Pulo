fn main() {
    build_tap();
    tauri_build::build()
}

/// pulo_tap.dll, loaded into Explorer to restyle the taskbar (tap/tap.cpp, skin.rs). Built with
/// MSVC, found the way cc finds it, so it works wherever Visual Studio is installed.
fn build_tap() {
    println!("cargo:rerun-if-changed=tap/tap.cpp");
    println!("cargo:rerun-if-changed=tap/liquid.h");
    println!("cargo:rerun-if-changed=tap/tap.def");
    std::fs::create_dir_all("tap/out").unwrap();
    let target = std::env::var("TARGET").unwrap();
    let mut cl = cc::windows_registry::find(&target, "cl.exe").expect("building tap/tap.cpp needs MSVC (Visual Studio Build Tools)");
    let ok = cl
        .args(["/nologo", "/std:c++20", "/EHsc", "/O2", "/MT", "/W4", "/permissive-", "/DUNICODE", "/D_UNICODE"])
        .args(["tap/tap.cpp", "/LD", "/Fotap/out/", "/Fetap/out/pulo_tap.dll"])
        .args(["/link", "/DEF:tap/tap.def", "WindowsApp.lib", "dwmapi.lib", "user32.lib", "gdi32.lib", "ole32.lib", "oleaut32.lib", "comctl32.lib", "d2d1.lib", "d3d11.lib", "dxgi.lib", "dxguid.lib"])
        .status()
        .expect("running cl.exe")
        .success();
    assert!(ok, "building tap/tap.cpp failed (see the cl output above)");
}
