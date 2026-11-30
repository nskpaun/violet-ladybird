//! Violet Ladybird: a mobile chrome for upstream Ladybird on VioletOS.
//!
//! The toolbar, address field and on-screen keyboard are drawn with the
//! `violet` crate straight into the app's /dev/violet/screen surface; the
//! page is painted by Ladybird's WebContent (Skia, CPU) and handed over as a
//! BGRA8888 bitmap by libviolet_webview.so (shim/violet_webview.h), whose
//! callbacks run on this thread inside `violet_webview_pump`.
//!
//! Touch comes from /dev/violet/events: a tap in the page is a click, a drag
//! scrolls it. The keyboard edits the address (Go loads it), or types into
//! the page when opened with the keyboard button. A Bluetooth keyboard types
//! wherever the on-screen one would.
mod ffi;

use std::cell::RefCell;
use std::ffi::{c_char, c_void, CString};
use std::path::{Path, PathBuf};
use std::sync::mpsc::TryRecvError;

use violet::device::{FOCUS_GAINED, FOCUS_LOST, LIFECYCLE, QUIT, TOUCH_DOWN, TOUCH_MOVE, TOUCH_UP};
use violet::keyboard::{self, Key, Keyboard, TOP as KEYBOARD_TOP};
use violet::{button, colors, home, log, paper, rgb, Canvas, Fonts, Rect, Screen, H, W};

const TOP_BAR_H: i32 = 152;
const BACK_BOX: Rect = Rect::new(200, 84, 262, 142);
const RELOAD_BOX: Rect = Rect::new(270, 84, 332, 142);
const ADDRESS_BOX: Rect = Rect::new(340, 84, 624, 142);
const KEYS_BOX: Rect = Rect::new(632, 84, 698, 142);
const VIEW_W: u32 = W as u32;
const VIEW_H: u32 = (H as i32 - TOP_BAR_H) as u32;
/// Ladybird lays the page out at 360 CSS px wide on the 720 px panel.
const DEVICE_PIXEL_RATIO: f32 = 2.0;
/// A finger that moves more than this is scrolling, not tapping.
const SLOP: i32 = 14;
const HOME_PAGE: &str = "https://example.com/";
const MAX_ADDRESS: usize = 2048;
const IDLE_WAIT_MS: i32 = 4;

/// What the shim's callbacks report, read by the loop between pumps.
struct Page {
    /// An editable element has focus: show the keyboard for the page.
    wants_keyboard: Option<bool>,
    frame: Vec<u32>,
    frame_w: usize,
    frame_h: usize,
    url: String,
    title: String,
    loading: bool,
    dirty: bool,
}

/// The callbacks' user data: only touched on this thread, and never while
/// the loop holds a borrow (they run inside `violet_webview_pump`).
type Shared = RefCell<Page>;

unsafe fn shared<'a>(user_data: *mut c_void) -> Option<&'a Shared> {
    (user_data as *const Shared).as_ref()
}

unsafe fn text(ptr: *const c_char, len: usize) -> String {
    if ptr.is_null() {
        return String::new();
    }
    String::from_utf8_lossy(std::slice::from_raw_parts(ptr as *const u8, len)).into_owned()
}

unsafe extern "C" fn on_paint(user_data: *mut c_void, bgra: *const u8, width: u32, height: u32, stride: u32) {
    let Some(page) = shared(user_data) else { return };
    if bgra.is_null() || width == 0 || height == 0 || (stride as usize) < width as usize * 4 {
        return;
    }
    let Ok(mut st) = page.try_borrow_mut() else { return };
    let (w, h) = (width as usize, height as usize);
    st.frame.resize(w * h, 0);
    for y in 0..h {
        let row = bgra.add(y * stride as usize);
        for x in 0..w {
            // BGRA8888 in memory is 0xAARRGGBB as a little-endian u32, the
            // canvas's own format; the page is shown opaque.
            let p = (row.add(x * 4) as *const u32).read_unaligned();
            st.frame[y * w + x] = p | 0xff00_0000;
        }
    }
    st.frame_w = w;
    st.frame_h = h;
    st.dirty = true;
}

unsafe extern "C" fn on_url_change(user_data: *mut c_void, ptr: *const c_char, len: usize) {
    if let Some(Ok(mut st)) = shared(user_data).map(|p| p.try_borrow_mut()) {
        st.url = text(ptr, len);
        st.dirty = true;
    }
}

unsafe extern "C" fn on_title_change(user_data: *mut c_void, ptr: *const c_char, len: usize) {
    if let Some(Ok(mut st)) = shared(user_data).map(|p| p.try_borrow_mut()) {
        st.title = text(ptr, len);
        st.dirty = true;
    }
}

unsafe extern "C" fn on_load_start(user_data: *mut c_void, ptr: *const c_char, len: usize) {
    if let Some(Ok(mut st)) = shared(user_data).map(|p| p.try_borrow_mut()) {
        let url = text(ptr, len);
        if !url.is_empty() {
            st.url = url;
        }
        st.loading = true;
        st.dirty = true;
    }
}

unsafe extern "C" fn on_load_finish(user_data: *mut c_void, ptr: *const c_char, len: usize) {
    if let Some(Ok(mut st)) = shared(user_data).map(|p| p.try_borrow_mut()) {
        let url = text(ptr, len);
        if !url.is_empty() {
            st.url = url;
        }
        st.loading = false;
        st.dirty = true;
    }
}

unsafe extern "C" fn on_text_input_state(user_data: *mut c_void, enabled: std::ffi::c_int) {
    if let Some(Ok(mut st)) = shared(user_data).map(|p| p.try_borrow_mut()) {
        st.wants_keyboard = Some(enabled != 0);
        st.dirty = true;
    }
}

unsafe extern "C" fn on_notice(_user_data: *mut c_void, kind: u32, ptr: *const c_char, len: usize) {
    let what = if kind == ffi::NOTICE_CRASHED { "the renderer crashed" } else { "page dialog" };
    log(&format!("violet-ladybird: {what}: {}", text(ptr, len)));
}

/// The bundle's root, /apps/NAME. Home launches the root itself, which the
/// runtime then reports as /proc/self/exe; an execve of the entrypoint
/// reports /apps/NAME/bin/ladybird. argv[0] is the entrypoint either way.
fn bundle_root() -> PathBuf {
    let candidates = std::env::args_os().next().map(PathBuf::from).into_iter().chain(std::env::current_exe().ok());
    for exe in candidates {
        if !exe.is_absolute() {
            continue;
        }
        if exe.join("lib").is_dir() {
            return exe;
        }
        if let Some(root) = exe.parent().and_then(Path::parent) {
            if root.join("lib").is_dir() {
                return root.to_path_buf();
            }
        }
    }
    PathBuf::from("/apps/ladybird-web")
}

/// Ladybird keeps its settings, cookies and cache under the XDG directories.
/// An app may write only /data/NAME (and /tmp names without a dot), and
/// HOME is /data, whose dot names belong to the runtime: so each goes under
/// /data/NAME.
fn data_dirs(name: &str) {
    let data = PathBuf::from("/data").join(name);
    let run = PathBuf::from("/tmp").join(format!("{name}-run"));
    for (var, dir) in [
        ("XDG_CONFIG_HOME", data.join("config")),
        ("XDG_DATA_HOME", data.join("data")),
        ("XDG_CACHE_HOME", data.join("cache")),
        ("XDG_STATE_HOME", data.join("state")),
        ("XDG_RUNTIME_DIR", run),
    ] {
        if let Err(e) = std::fs::create_dir_all(&dir) {
            log(&format!("violet-ladybird: {}: {e}", dir.display()));
        }
        // Single-threaded here: nothing else reads the environment yet.
        std::env::set_var(var, &dir);
    }
    std::env::set_var("TMPDIR", "/tmp");
    // One WebContent per tab, no process swap per site (patches/0007): the
    // phone's memory, and site-bound network clients that refused a page's
    // own images while a navigation's binding was in flight.
    std::env::set_var("LADYBIRD_NO_SITE_ISOLATION", "1");
    // The shim's profile, caches and sockets (else $HOME/.violet-ladybird, a
    // /data dot name no app may use).
    std::env::set_var("VIOLET_LADYBIRD_DATA_DIR", data.join("profile"));
    let _ = std::fs::create_dir_all(data.join("profile"));
}

/// What the address field's text means: a URL, a host name, or a search.
fn address_to_url(text: &str) -> Option<String> {
    let t = text.trim();
    if t.is_empty() {
        return None;
    }
    if t.contains("://") || t.starts_with("about:") || t.starts_with("data:") || t.starts_with("file:") {
        return Some(t.to_string());
    }
    let hostlike = !t.contains(char::is_whitespace) && (t.contains('.') || t.starts_with("localhost"));
    if hostlike {
        return Some(format!("https://{t}"));
    }
    let query: String = t
        .bytes()
        .map(|b| match b {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' => (b as char).to_string(),
            b' ' => "+".into(),
            _ => format!("%{b:02X}"),
        })
        .collect();
    Some(format!("https://html.duckduckgo.com/html/?q={query}"))
}

#[derive(Clone, Copy, PartialEq)]
enum Typing {
    Off,
    /// Editing the address; Go loads it.
    Address,
    /// Keys go to the focused element of the page.
    Page,
}

struct Chrome {
    fonts: Fonts,
    kbd: Keyboard,
    typing: Typing,
    draft: String,
    /// The whole draft is selected (as when the address field is first
    /// tapped): the next character replaces it, Back clears it.
    selected: bool,
}

/// A key pressed in the address field: what it does to `draft` when the
/// whole of it is selected (replaced by what is typed, or cleared by Back)
/// and otherwise. True when something changed.
fn edit_address(kbd: &mut Keyboard, draft: &mut String, selected: &mut bool, key: Key) -> bool {
    if *selected {
        match key {
            Key::Char(_) | Key::Typed(_) | Key::Space => {
                draft.clear();
                *selected = false;
            }
            Key::Back => {
                draft.clear();
                *selected = false;
                return true;
            }
            _ => {}
        }
    }
    kbd.press(key, draft, MAX_ADDRESS)
}

impl Chrome {
    fn page_bottom(&self) -> i32 {
        if self.typing == Typing::Off {
            H as i32
        } else {
            KEYBOARD_TOP
        }
    }

    fn draw(&self, c: &mut Canvas, st: &Page) {
        c.fill(Rect::new(0, 0, W as i32, TOP_BAR_H), colors::BACKGROUND);
        let label = self.fonts.medium(24.0);
        button(c, &label, violet::HOME_BOX, "‹ Home", colors::PANEL, colors::INK);
        button(c, &label, BACK_BOX, "‹", colors::PANEL, colors::INK);
        button(c, &label, RELOAD_BOX, if st.loading { "×" } else { "↻" }, colors::PANEL, colors::INK);
        let keys_bg = if self.typing == Typing::Page { colors::ACCENT } else { colors::PANEL };
        button(c, &label, KEYS_BOX, "⌨", keys_bg, colors::INK);

        paper::slab(c, ADDRESS_BOX, 18.0, if self.typing == Typing::Address { paper::PAPER_PRESSED } else { colors::PANEL });
        let face = self.fonts.regular(22.0);
        let room = ADDRESS_BOX.width() - 28;
        let shown = match self.typing {
            Typing::Address if self.selected => {
                // All of it selected: its start, highlighted.
                let s = face.fit(&self.draft, room);
                let x0 = ADDRESS_BOX.x0 + 12;
                let h = face.ascent() - face.descent() + 8;
                let y0 = ADDRESS_BOX.y0 + (ADDRESS_BOX.height() - h) / 2;
                c.fill(Rect::new(x0, y0, (x0 + face.width(&s) + 4).min(ADDRESS_BOX.x1 - 10), y0 + h), colors::ACCENT);
                s
            }
            Typing::Address => {
                // The end of the draft, where the caret is.
                let mut tail: Vec<char> = self.draft.chars().collect();
                while tail.len() > 1 && face.width(&tail.iter().collect::<String>()) > room - 12 {
                    tail.remove(0);
                }
                tail.into_iter().collect::<String>() + "|"
            }
            _ => {
                let s = if st.url.is_empty() { st.title.as_str() } else { st.url.as_str() };
                let s = s.strip_prefix("https://").unwrap_or(s);
                face.fit(s, room)
            }
        };
        let base = ADDRESS_BOX.y0 + (ADDRESS_BOX.height() + face.ascent() - face.descent()) / 2;
        face.draw(c, &shown, ADDRESS_BOX.x0 + 14, base, colors::INK);
        if st.loading {
            c.fill(Rect::new(0, TOP_BAR_H - 4, W as i32, TOP_BAR_H), colors::ACCENT);
        }

        // The page, top-left aligned under the toolbar.
        let bottom = self.page_bottom();
        let rows = ((bottom - TOP_BAR_H).max(0) as usize).min(st.frame_h);
        let cols = st.frame_w.min(W);
        if rows > 0 && cols > 0 && st.frame.len() >= st.frame_w * rows {
            for y in 0..rows {
                let dst = (TOP_BAR_H as usize + y) * W;
                let src = y * st.frame_w;
                c.px[dst..dst + cols].copy_from_slice(&st.frame[src..src + cols]);
            }
            if cols < W {
                c.fill(Rect::new(cols as i32, TOP_BAR_H, W as i32, TOP_BAR_H + rows as i32), rgb(255, 255, 255));
            }
            if TOP_BAR_H + (rows as i32) < bottom {
                c.fill(Rect::new(0, TOP_BAR_H + rows as i32, W as i32, bottom), rgb(255, 255, 255));
            }
        } else {
            c.fill(Rect::new(0, TOP_BAR_H, W as i32, bottom), rgb(248, 246, 252));
            self.fonts.regular(30.0).centered(c, "Loading Ladybird…", 0, W as i32, TOP_BAR_H + 200, rgb(90, 80, 110));
        }
        if self.typing != Typing::Off {
            self.kbd.draw(c, &self.fonts);
        }
    }
}

/// The page to open first when no argument names one: the first line of
/// /data/NAME/start-url, if there is one (set over USB with
/// `moto-package data-push=NAME/start-url`).
fn start_url_file(name: &str) -> Option<String> {
    let text = std::fs::read_to_string(PathBuf::from("/data").join(name).join("start-url")).ok()?;
    let line = text.lines().next()?.trim().to_string();
    (!line.is_empty()).then_some(line)
}

/// Ladybird's network process (libexec/ladybird-net) is never in front, so
/// VioletOS cannot ask the user for it. The net grant is the app's (every
/// program of the bundle shares it), so the browser asks once here: a socket
/// made while it is in front waits for the user's answer to the prompt.
fn ask_for_network() {
    match std::net::UdpSocket::bind("0.0.0.0:0") {
        Ok(_) => log("violet-ladybird: network allowed"),
        Err(e) => log(&format!("violet-ladybird: no network: {e}")),
    }
}

fn load(view: *mut ffi::VioletWebView, url: &str) {
    unsafe { ffi::violet_webview_load(view, url.as_ptr() as *const c_char, url.len()) };
}

fn main() {
    let root = bundle_root();
    let name = root.file_name().and_then(|n| n.to_str()).unwrap_or("ladybird-web").to_string();
    data_dirs(&name);
    log(&format!("violet-ladybird: bundle {} starting LibWebView", root.display()));
    let start = std::env::args().nth(1).or_else(|| start_url_file(&name));
    // A local first page (data:, about:, file:) needs no network yet.
    if !start.as_deref().and_then(address_to_url).is_some_and(|u| u.starts_with("data:") || u.starts_with("about:") || u.starts_with("file:")) {
        ask_for_network();
    }

    let res = CString::new(root.join("share/Lagom").to_string_lossy().into_owned()).unwrap();
    let libexec = CString::new(root.join("libexec").to_string_lossy().into_owned()).unwrap();
    if unsafe { ffi::violet_webview_init(res.as_ptr(), libexec.as_ptr()) } != 0 {
        log("violet-ladybird: violet_webview_init failed");
        return;
    }

    // Leaked: the shim keeps the pointer for the life of the view (the process).
    let page: &'static Shared = Box::leak(Box::new(RefCell::new(Page {
        wants_keyboard: None,
        frame: Vec::new(),
        frame_w: 0,
        frame_h: 0,
        url: String::new(),
        title: "Ladybird".into(),
        loading: true,
        dirty: true,
    })));
    let callbacks = ffi::VioletWebViewCallbacks {
        user_data: page as *const Shared as *mut c_void,
        on_paint: Some(on_paint),
        on_url_change: Some(on_url_change),
        on_title_change: Some(on_title_change),
        on_load_start: Some(on_load_start),
        on_load_finish: Some(on_load_finish),
    };
    let view = unsafe { ffi::violet_webview_create(VIEW_W, VIEW_H, DEVICE_PIXEL_RATIO, callbacks) };
    if view.is_null() {
        log("violet-ladybird: violet_webview_create failed");
        return;
    }
    unsafe {
        ffi::violet_webview_set_text_input_callback(view, Some(on_text_input_state));
        ffi::violet_webview_set_notice_callback(view, Some(on_notice));
    }
    let first = start
        .and_then(|a| address_to_url(&a))
        .unwrap_or_else(|| HOME_PAGE.into());
    page.borrow_mut().url = first.clone();
    load(view, &first);

    let mut screen = match Screen::open() {
        Ok(s) => s,
        Err(e) => {
            log(&format!("violet-ladybird: /dev/violet/screen: {e}"));
            return;
        }
    };
    let events = match violet::events() {
        Ok(e) => e,
        Err(e) => {
            log(&format!("violet-ladybird: /dev/violet/events: {e}"));
            return;
        }
    };
    let mut chrome = Chrome { fonts: Fonts::load(), kbd: Keyboard::address(), typing: Typing::Off, draft: String::new(), selected: false };
    // A touch in the page: where it went down, the last y, and whether it moved past SLOP.
    let mut touch: Option<(i32, i32, i32, bool)> = None;

    loop {
        let mut redraw = false;
        // The page asks for the keyboard when a text field takes focus, and
        // lets it go when none has it (the address field keeps its own).
        let wants = page.borrow_mut().wants_keyboard.take();
        match wants {
            Some(true) if chrome.typing == Typing::Off => {
                chrome.typing = Typing::Page;
                resize(view, &chrome);
                redraw = true;
            }
            Some(false) if chrome.typing == Typing::Page => {
                chrome.typing = Typing::Off;
                resize(view, &chrome);
                redraw = true;
            }
            _ => {}
        }
        loop {
            let ev = match events.try_recv() {
                Ok(ev) => ev,
                Err(TryRecvError::Empty) => break,
                Err(TryRecvError::Disconnected) => return,
            };
            if ev.kind == LIFECYCLE {
                match ev.value {
                    QUIT => {
                        unsafe { ffi::violet_webview_destroy(view) };
                        return;
                    }
                    FOCUS_GAINED => unsafe { ffi::violet_webview_set_focus(view, 1) },
                    FOCUS_LOST => unsafe { ffi::violet_webview_set_focus(view, 0) },
                    _ => {}
                }
                redraw = true;
                continue;
            }
            // A Bluetooth keyboard: the same keys as the on-screen one.
            if let Some(key) = keyboard::from_event(&ev) {
                if chrome.typing == Typing::Off {
                    chrome.typing = Typing::Page;
                }
                redraw |= press(&mut chrome, view, key);
                continue;
            }
            let (x, y) = (ev.x, ev.y);
            match ev.kind {
                TOUCH_DOWN => {
                    if chrome.typing != Typing::Off && y >= KEYBOARD_TOP {
                        if let Some(key) = chrome.kbd.key_at(x, y) {
                            chrome.kbd.pressed = Some(key);
                            redraw = true;
                        }
                    } else if violet::HOME_BOX.contains(x, y) {
                        home();
                    } else if BACK_BOX.contains(x, y) {
                        unsafe { ffi::violet_webview_back(view) };
                    } else if RELOAD_BOX.contains(x, y) {
                        unsafe { ffi::violet_webview_reload(view) };
                    } else if KEYS_BOX.contains(x, y) {
                        chrome.typing = if chrome.typing == Typing::Page { Typing::Off } else { Typing::Page };
                        resize(view, &chrome);
                        redraw = true;
                    } else if ADDRESS_BOX.contains(x, y) {
                        if chrome.typing != Typing::Address {
                            // The address, all selected: typing replaces it.
                            chrome.typing = Typing::Address;
                            chrome.draft = page.borrow().url.clone();
                            chrome.selected = true;
                            resize(view, &chrome);
                        } else {
                            // A second tap: a caret at the end, to edit it.
                            chrome.selected = false;
                        }
                        redraw = true;
                    } else if y >= TOP_BAR_H && y < chrome.page_bottom() {
                        if chrome.typing == Typing::Address {
                            chrome.typing = Typing::Off;
                            resize(view, &chrome);
                            redraw = true;
                        }
                        touch = Some((x, y, y, false));
                    }
                }
                TOUCH_MOVE => {
                    if let Some((sx, sy, last, moved)) = touch.as_mut() {
                        if (y - *sy).abs() > SLOP || (x - *sx).abs() > SLOP {
                            *moved = true;
                        }
                        let dy = y - *last;
                        if *moved && dy != 0 {
                            unsafe { ffi::violet_webview_scroll(view, x, y - TOP_BAR_H, 0, -dy) };
                            *last = y;
                        }
                    }
                }
                TOUCH_UP => {
                    if let Some(key) = chrome.kbd.pressed.take() {
                        redraw = true;
                        if chrome.kbd.key_at(x, y) == Some(key) {
                            press(&mut chrome, view, key);
                        }
                    }
                    if let Some((sx, sy, _, moved)) = touch.take() {
                        if !moved {
                            let vy = sy - TOP_BAR_H;
                            unsafe {
                                ffi::violet_webview_mouse_move(view, sx, vy);
                                ffi::violet_webview_mouse_down(view, sx, vy);
                                ffi::violet_webview_mouse_up(view, sx, vy);
                            }
                        }
                    }
                }
                _ => {}
            }
        }

        let dirty = std::mem::take(&mut page.borrow_mut().dirty);
        if dirty || redraw {
            let mut canvas = screen.canvas();
            chrome.draw(&mut canvas, &page.borrow());
            screen.show_all(&canvas);
        }
        // Ladybird's work (IPC from the helpers, timers) and its callbacks.
        // Touches arrive on the events thread meanwhile: waiting at most a
        // few milliseconds keeps them prompt without spinning.
        unsafe { ffi::violet_webview_pump(if dirty || redraw { 0 } else { IDLE_WAIT_MS }) };
    }
}

/// The page's viewport is the space the keyboard leaves.
fn resize(view: *mut ffi::VioletWebView, chrome: &Chrome) {
    let h = (chrome.page_bottom() - TOP_BAR_H).max(1) as u32;
    unsafe { ffi::violet_webview_resize(view, VIEW_W, h) };
}

/// Apply a key; true when the chrome needs drawing.
fn press(chrome: &mut Chrome, view: *mut ffi::VioletWebView, key: Key) -> bool {
    match chrome.typing {
        Typing::Address => {
            if key == Key::Go {
                chrome.typing = Typing::Off;
                if let Some(url) = address_to_url(&chrome.draft) {
                    load(view, &url);
                }
                resize(view, chrome);
                return true;
            }
            edit_address(&mut chrome.kbd, &mut chrome.draft, &mut chrome.selected, key)
        }
        Typing::Page | Typing::Off => {
            let mut typed = String::new();
            match key {
                Key::Back => unsafe { ffi::violet_webview_key_special(view, ffi::KEY_BACKSPACE) },
                Key::Go => unsafe { ffi::violet_webview_key_special(view, ffi::KEY_ENTER) },
                _ => {
                    // The keyboard's own shift and page state turn the key into text.
                    chrome.kbd.press(key, &mut typed, 16);
                }
            }
            if !typed.is_empty() {
                unsafe { ffi::violet_webview_text_input(view, typed.as_ptr() as *const c_char, typed.len()) };
            }
            true
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{address_to_url, edit_address};
    use violet::keyboard::{Key, Keyboard};

    #[test]
    fn a_selected_address_is_replaced_or_cleared() {
        let mut kbd = Keyboard::address();
        let (mut d, mut sel) = (String::from("https://old.example/"), true);
        assert!(edit_address(&mut kbd, &mut d, &mut sel, Key::Char('c')));
        assert_eq!((d.as_str(), sel), ("c", false), "the first letter replaces it");
        assert!(edit_address(&mut kbd, &mut d, &mut sel, Key::Char('n')));
        assert_eq!(d, "cn");
        let (mut d, mut sel) = (String::from("https://old.example/"), true);
        assert!(edit_address(&mut kbd, &mut d, &mut sel, Key::Back));
        assert_eq!((d.as_str(), sel), ("", false), "Back clears it all");
        let (mut d, mut sel) = (String::from("abc"), false);
        assert!(edit_address(&mut kbd, &mut d, &mut sel, Key::Back));
        assert_eq!(d, "ab", "not selected: Back deletes one");
        let (mut d, mut sel) = (String::from("abc"), true);
        edit_address(&mut kbd, &mut d, &mut sel, Key::Shift);
        assert_eq!((d.as_str(), sel), ("abc", true), "Shift keeps the selection");
    }

    #[test]
    fn addresses() {
        assert_eq!(address_to_url("example.com").as_deref(), Some("https://example.com"));
        assert_eq!(address_to_url("http://a.b/c").as_deref(), Some("http://a.b/c"));
        assert_eq!(address_to_url("about:blank").as_deref(), Some("about:blank"));
        assert_eq!(address_to_url("rust & c").as_deref(), Some("https://html.duckduckgo.com/html/?q=rust+%26+c"));
        assert_eq!(address_to_url("  "), None);
    }
}
