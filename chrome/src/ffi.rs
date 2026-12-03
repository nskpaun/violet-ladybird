//! shim/violet_webview.h, by hand. Keep the two in step.
#![allow(dead_code)]
use std::ffi::{c_char, c_int, c_void};

#[repr(C)]
pub struct VioletWebView {
    _private: [u8; 0],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct VioletWebViewCallbacks {
    pub user_data: *mut c_void,
    pub on_paint: Option<unsafe extern "C" fn(*mut c_void, *const u8, u32, u32, u32)>,
    pub on_url_change: Option<unsafe extern "C" fn(*mut c_void, *const c_char, usize)>,
    pub on_title_change: Option<unsafe extern "C" fn(*mut c_void, *const c_char, usize)>,
    pub on_load_start: Option<unsafe extern "C" fn(*mut c_void, *const c_char, usize)>,
    pub on_load_finish: Option<unsafe extern "C" fn(*mut c_void, *const c_char, usize)>,
}

unsafe extern "C" {
    pub fn violet_webview_init(resource_dir: *const c_char, libexec_dir: *const c_char) -> c_int;
    pub fn violet_webview_create(
        width: u32,
        height: u32,
        device_pixel_ratio: f32,
        callbacks: VioletWebViewCallbacks,
    ) -> *mut VioletWebView;
    pub fn violet_webview_destroy(view: *mut VioletWebView);
    pub fn violet_webview_pump(timeout_ms: c_int);
    pub fn violet_webview_load(view: *mut VioletWebView, url_utf8: *const c_char, len: usize);
    pub fn violet_webview_reload(view: *mut VioletWebView);
    pub fn violet_webview_back(view: *mut VioletWebView);
    pub fn violet_webview_forward(view: *mut VioletWebView);
    pub fn violet_webview_resize(view: *mut VioletWebView, width: u32, height: u32);
    pub fn violet_webview_mouse_down(view: *mut VioletWebView, x: i32, y: i32);
    pub fn violet_webview_mouse_move(view: *mut VioletWebView, x: i32, y: i32);
    pub fn violet_webview_mouse_up(view: *mut VioletWebView, x: i32, y: i32);
    pub fn violet_webview_scroll(view: *mut VioletWebView, x: i32, y: i32, dx: i32, dy: i32);
    pub fn violet_webview_text_input(view: *mut VioletWebView, utf8: *const c_char, len: usize);
    pub fn violet_webview_key_special(view: *mut VioletWebView, key_code: u32);

    // ---- Additions (after the original ABI) ----
    pub fn violet_webview_wake();
    pub fn violet_webview_set_focus(view: *mut VioletWebView, focused: c_int);
    pub fn violet_webview_set_text_input_callback(
        view: *mut VioletWebView,
        on_text_input_state: Option<unsafe extern "C" fn(*mut c_void, c_int)>,
    );
    pub fn violet_webview_set_notice_callback(
        view: *mut VioletWebView,
        on_notice: Option<unsafe extern "C" fn(*mut c_void, u32, *const c_char, usize)>,
    );
    /// Stop the load in progress (shim: the view's stop_loading).
    pub fn violet_webview_stop(view: *mut VioletWebView);
}

/// violet_webview_key_special codes.
pub const KEY_BACKSPACE: u32 = 1;
pub const KEY_ENTER: u32 = 2;
/// violet_webview_set_notice_callback kinds.
pub const NOTICE_CRASHED: u32 = 4;
