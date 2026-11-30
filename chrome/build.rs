fn main() {
    let shim_build = std::env::var("SHIM_BUILD_DIR").unwrap_or_else(|_| "../build/shim".into());
    println!("cargo:rustc-link-search=native={shim_build}");
    println!("cargo:rustc-link-lib=dylib=violet_webview");
    println!("cargo:rustc-link-arg=-Wl,-rpath,$ORIGIN/../lib");
    println!("cargo:rerun-if-env-changed=SHIM_BUILD_DIR");
    println!("cargo:rerun-if-changed=../shim/violet_webview.h");
}
