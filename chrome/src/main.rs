mod ffi;

use std::ffi::{c_char, c_void, CString};
use std::path::PathBuf;
use std::time::{Duration, Instant};

use violet::device::{home, log, Events, TOUCH_DOWN, TOUCH_MOVE, TOUCH_UP};
use violet::keyboard::{Key, Keyboard, TOP as KEYBOARD_TOP};
use violet::{button, colors, paper, rgb, Canvas, Fonts, Rect, Screen, H, W};

const TOP_BAR_H: i32 = 152;
const BACK_BOX: Rect = Rect::new(200, 84, 266, 142);
const RELOAD_BOX: Rect = Rect::new(274, 84, 340, 142);
const ADDRESS_BOX: Rect = Rect::new(350, 84, 696, 142);
const VIEW_W: u32 = W as u32;
const VIEW_H: u32 = (H as i32 - TOP_BAR_H) as u32;

struct SharedState {
    frame: Vec<u32>,
    frame_w: u32,
    frame_h: u32,
    dirty: bool,
    url: String,
    title: String,
    loading: bool,
}

unsafe extern "C" fn on_paint(
    user_data: *mut c_void,
    bgra: *const u8,
    width: u32,
    height: u32,
    stride: u32,
) {
    if user_data.is_null() || bgra.is_null() || width == 0 || height == 0 {
        return;
    }
    let st = &mut *(user_data as *mut SharedState);
    let w = width as usize;
    let h = height as usize;
    st.frame.resize(w * h, 0xffff_ffff);
    for y in 0..h {
        let src = std::slice::from_raw_parts(bgra.add(y * stride as usize) as *const u32, w);
        st.frame[y * w..(y + 1) * w].copy_from_slice(src);
    }
    st.frame_w = width;
    st.frame_h = height;
    st.dirty = true;
}

unsafe extern "C" fn on_url_change(user_data: *mut c_void, ptr: *const c_char, len: usize) {
    if user_data.is_null() || ptr.is_null() {
        return;
    }
    let st = &mut *(user_data as *mut SharedState);
    let bytes = std::slice::from_raw_parts(ptr as *const u8, len);
    st.url = String::from_utf8_lossy(bytes).into_owned();
    st.dirty = true;
}

unsafe extern "C" fn on_title_change(user_data: *mut c_void, ptr: *const c_char, len: usize) {
    if user_data.is_null() || ptr.is_null() {
        return;
    }
    let st = &mut *(user_data as *mut SharedState);
    let bytes = std::slice::from_raw_parts(ptr as *const u8, len);
    st.title = String::from_utf8_lossy(bytes).into_owned();
    st.dirty = true;
}

unsafe extern "C" fn on_load_start(user_data: *mut c_void, _ptr: *const c_char, _len: usize) {
    if user_data.is_null() {
        return;
    }
    let st = &mut *(user_data as *mut SharedState);
    st.loading = true;
    st.dirty = true;
}

unsafe extern "C" fn on_load_finish(user_data: *mut c_void, _ptr: *const c_char, _len: usize) {
    if user_data.is_null() {
        return;
    }
    let st = &mut *(user_data as *mut SharedState);
    st.loading = false;
    st.dirty = true;
}

fn bundle_root() -> PathBuf {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(root) = exe.parent().and_then(|p| p.parent()) {
            return root.to_path_buf();
        }
    }
    PathBuf::from("/apps/ladybird-full")
}

fn draw_chrome(
    c: &mut Canvas,
    fonts: &Fonts,
    st: &SharedState,
    editing: bool,
    draft: &str,
    kbd: &Keyboard,
) {
    c.fill(Rect::new(0, 0, W as i32, TOP_BAR_H), colors::BACKGROUND);
    let label_face = fonts.medium(22.0);
    button(c, &label_face, violet::HOME_BOX, "‹ Home", colors::PANEL, colors::INK);
    button(c, &label_face, BACK_BOX, "‹", colors::PANEL, colors::INK);
    button(
        c,
        &label_face,
        RELOAD_BOX,
        if st.loading { "×" } else { "↻" },
        colors::PANEL,
        colors::INK,
    );

    paper::slab(c, ADDRESS_BOX, 18.0, colors::PANEL);
    let shown = if editing { draft } else { &st.url };
    let shown_trim = if shown.len() > 28 {
        &shown[shown.len() - 28..]
    } else {
        shown
    };
    let addr_face = fonts.regular(20.0);
    addr_face.draw(c, shown_trim, ADDRESS_BOX.x0 + 14, ADDRESS_BOX.y0 + 38, colors::INK);

    if st.loading {
        c.fill(Rect::new(0, TOP_BAR_H - 4, W as i32, TOP_BAR_H), colors::ACCENT);
    }

    // Blit WebContent BGRA8888 frame directly into canvas
    let view_bottom = if editing { KEYBOARD_TOP } else { H as i32 };
    let blit_h = (view_bottom - TOP_BAR_H).max(0) as usize;
    let src_w = st.frame_w as usize;
    let src_h = st.frame_h as usize;
    let copy_w = src_w.min(W);
    let copy_h = src_h.min(blit_h);
    if copy_w > 0 && copy_h > 0 && st.frame.len() >= src_w * copy_h {
        for y in 0..copy_h {
            let dst_off = (TOP_BAR_H as usize + y) * W;
            let src_off = y * src_w;
            c.px[dst_off..dst_off + copy_w].copy_from_slice(&st.frame[src_off..src_off + copy_w]);
        }
    } else {
        c.fill(Rect::new(0, TOP_BAR_H, W as i32, view_bottom), rgb(248, 246, 252));
        fonts.regular(28.0).centered(c, "Loading Ladybird…", 0, W as i32, TOP_BAR_H + 180, rgb(90, 80, 110));
    }

    if editing {
        kbd.draw(c, fonts);
    }
}

fn main() {
    let root = bundle_root();
    let res_dir = CString::new(root.join("res").to_string_lossy().as_bytes()).unwrap();
    let libexec_dir = CString::new(root.join("libexec").to_string_lossy().as_bytes()).unwrap();

    log("violet-ladybird: initializing LibWebView");
    let rc = unsafe { ffi::violet_webview_init(res_dir.as_ptr(), libexec_dir.as_ptr()) };
    if rc != 0 {
        log("violet-ladybird: violet_webview_init failed");
        return;
    }

    let mut state = Box::new(SharedState {
        frame: Vec::new(),
        frame_w: 0,
        frame_h: 0,
        dirty: true,
        url: "https://example.com/".into(),
        title: "Ladybird".into(),
        loading: true,
    });

    let callbacks = ffi::VioletWebViewCallbacks {
        user_data: (&mut *state as *mut SharedState) as *mut c_void,
        on_paint: Some(on_paint),
        on_url_change: Some(on_url_change),
        on_title_change: Some(on_title_change),
        on_load_start: Some(on_load_start),
        on_load_finish: Some(on_load_finish),
    };

    let view = unsafe { ffi::violet_webview_create(VIEW_W, VIEW_H, 2.0, callbacks) };
    if view.is_null() {
        log("violet-ladybird: violet_webview_create failed");
        return;
    }

    let initial = std::env::args().nth(1).unwrap_or_else(|| "https://example.com/".into());
    unsafe {
        ffi::violet_webview_load(view, initial.as_ptr() as *const c_char, initial.len());
    }

    let mut screen = Screen::open().expect("open /dev/violet/screen");
    let mut events = Events::open().expect("open /dev/violet/events");
    let fonts = Fonts::load();
    let mut kbd = Keyboard::new();
    let mut editing = false;
    let mut draft = String::new();
    let mut drag_start: Option<(i32, i32)> = None;
    let mut last_y: i32 = 0;
    let mut dragging = false;

    loop {
        unsafe { ffi::violet_webview_pump(0) };

        while let Some(ev) = events.try_next() {
            if ev.kind == TOUCH_DOWN {
                let (x, y) = (ev.x, ev.y);
                if violet::HOME_BOX.contains(x, y) {
                    home();
                    continue;
                }
                if editing && y >= KEYBOARD_TOP {
                    if let Some(key) = kbd.tap(x, y) {
                        match key {
                            Key::Char(ch) => draft.push(ch),
                            Key::Back => {
                                draft.pop();
                            }
                            Key::Enter => {
                                editing = false;
                                let target = draft.trim().to_string();
                                if !target.is_empty() {
                                    unsafe {
                                        ffi::violet_webview_load(
                                            view,
                                            target.as_ptr() as *const c_char,
                                            target.len(),
                                        );
                                    }
                                }
                            }
                            Key::Dismiss => {
                                editing = false;
                            }
                            _ => {}
                        }
                        state.dirty = true;
                    }
                    continue;
                }
                if BACK_BOX.contains(x, y) {
                    unsafe { ffi::violet_webview_back(view) };
                    continue;
                }
                if RELOAD_BOX.contains(x, y) {
                    unsafe { ffi::violet_webview_reload(view) };
                    continue;
                }
                if ADDRESS_BOX.contains(x, y) {
                    editing = true;
                    draft = state.url.clone();
                    state.dirty = true;
                    continue;
                }
                if y >= TOP_BAR_H {
                    editing = false;
                    drag_start = Some((x, y));
                    last_y = y;
                    dragging = false;
                }
            } else if ev.kind == TOUCH_MOVE {
                if let Some((sx, sy)) = drag_start {
                    let dy = ev.y - last_y;
                    if (ev.y - sy).abs() > 14 || (ev.x - sx).abs() > 14 {
                        dragging = true;
                    }
                    if dragging && dy != 0 {
                        unsafe {
                            ffi::violet_webview_scroll(view, ev.x, ev.y - TOP_BAR_H, 0, -dy);
                        }
                        last_y = ev.y;
                    }
                }
            } else if ev.kind == TOUCH_UP {
                if let Some((sx, sy)) = drag_start.take() {
                    if !dragging && sy >= TOP_BAR_H {
                        let vy = sy - TOP_BAR_H;
                        unsafe {
                            ffi::violet_webview_mouse_down(view, sx, vy);
                            ffi::violet_webview_mouse_up(view, sx, vy);
                        }
                    }
                }
                dragging = false;
            }
        }

        if state.dirty {
            let mut canvas = screen.canvas();
            draw_chrome(&mut canvas, &fonts, &state, editing, &draft, &kbd);
            screen.present();
            state.dirty = false;
        } else {
            let _ = Instant::now();
            std::thread::sleep(Duration::from_millis(8));
        }
    }
}
