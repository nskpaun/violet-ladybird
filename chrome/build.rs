//! Links the chrome against libviolet_webview.so (shim/) as a dynamically
//! linked, position-independent AArch64 musl executable that VioletOS's
//! Open Runtime starts with /lib/ld-musl-aarch64.so.1 (runtime/open/elf.rs
//! accepts no other PT_INTERP).
//!
//! RUNPATH: `$ORIGIN/../lib` finds the bundle's lib/ when the program is
//! started by its own path (execve of /apps/NAME/bin/ladybird). When Home
//! launches the bundle root /apps/NAME, the runtime reports that root as
//! /proc/self/exe (runtime/open/mod.rs `launch` keeps the launched path), so
//! musl expands $ORIGIN to /apps and only the absolute /apps/NAME/lib entry
//! finds the libraries. NAME is VIOLET_APP_NAME (the bundle-push name).
use std::env;

fn main() {
    println!("cargo:rerun-if-env-changed=SHIM_BUILD_DIR");
    println!("cargo:rerun-if-env-changed=VIOLET_APP_NAME");
    println!("cargo:rerun-if-changed=../shim/violet_webview.h");
    println!("cargo:rerun-if-changed=build.rs");

    let target = env::var("TARGET").unwrap_or_default();
    if !(target.starts_with("aarch64-") && target.contains("linux-musl")) {
        // Host builds (cargo check on the Mac with another target) link nothing.
        return;
    }
    let app = env::var("VIOLET_APP_NAME").unwrap_or_else(|_| "ladybird-web".into());
    let valid = (1..=12).contains(&app.len())
        && app.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-' || b == b'_');
    if !valid {
        panic!("VIOLET_APP_NAME {app:?}: 1-12 of a-z 0-9 - _ (runtime/open/appstore.rs NEW_NAME, valid_name)");
    }

    let shim_build = env::var("SHIM_BUILD_DIR").unwrap_or_else(|_| "../build/shim".into());
    println!("cargo:rustc-link-search=native={shim_build}");
    println!("cargo:rustc-link-lib=dylib=violet_webview");
    for arg in [
        format!("-Wl,-rpath,$ORIGIN/../lib:/apps/{app}/lib"),
        "-Wl,--enable-new-dtags".into(),
        "-Wl,--dynamic-linker=/lib/ld-musl-aarch64.so.1".into(),
        "-Wl,-z,relro".into(),
        "-Wl,-z,now".into(),
        "-Wl,-z,noexecstack".into(),
        "-Wl,-z,text".into(),
        "-pie".into(),
    ] {
        println!("cargo:rustc-link-arg-bins={arg}");
    }
}
