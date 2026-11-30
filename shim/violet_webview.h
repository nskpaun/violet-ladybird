#pragma once

// C ABI over upstream Ladybird's LibWebView for the VioletOS mobile chrome (chrome/src/ffi.rs).
//
// The calling process is Ladybird's browser ("UI") process: this library owns a WebView::Application and the
// Core::EventLoop of the thread that calls violet_webview_init(). Call every function on that thread, except
// violet_webview_wake().
//
// Helper processes the Application starts from <libexec_dir> (upstream executable names):
//   mandatory, started by init:         ladybird-net (RequestServer), ladybird-gpu (Compositor; Skia on the CPU here)
//   mandatory, started for the 1st view: ladybird-render (WebContent), ladybird-image (ImageDecoder)
//   optional, started by init:          ladybird-probe (SystemProbe; if it is missing, init warns and goes on)
//   optional, on demand only:           ladybird-audio, ladybird-media, ladybird-video, ladybird-camera, ladybird-webrtc
//   never used here:                    ladybird-hub (Qt UI only), ladybird-reaper (macOS only)
//
// ABI history: the declarations up to violet_webview_key_special are the original ABI, unchanged (key_special takes
// more codes now). Everything after the "Additions" marker is new; callers that never use it keep working.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Ladybird builds with hidden symbols; these are the library's exports whatever the flags.
#pragma GCC visibility push(default)

typedef struct VioletWebView VioletWebView;

typedef struct VioletWebViewCallbacks {
    void* user_data;
    // Called once per event-loop turn in which WebContent presented a new frame.
    // `bgra_pixels` is `height` rows of `stride` bytes; each pixel is B,G,R,A in memory, alpha premultiplied. Frames
    // of a page are opaque, and the alpha byte may be unset (BGRx), so ignore it. The pointer is only valid during the
    // call: copy what you need.
    void (*on_paint)(void* user_data, const uint8_t* bgra_pixels, uint32_t width, uint32_t height, uint32_t stride);
    void (*on_url_change)(void* user_data, const char* url_utf8, size_t len);
    void (*on_title_change)(void* user_data, const char* title_utf8, size_t len);
    void (*on_load_start)(void* user_data, const char* url_utf8, size_t len);
    void (*on_load_finish)(void* user_data, const char* url_utf8, size_t len);
} VioletWebViewCallbacks;

// Initialize Ladybird Core::EventLoop + WebView::Application (call once on main thread). Returns 0 on success.
// `resource_dir`: Ladybird's resource root, what upstream installs as share/Lagom (themes/, fonts/, icons/, ladybird/).
//                 NULL or "": <libexec_dir>/../share/Lagom, which is where ladybird-render looks for its own copy
//                 (it derives the path from its executable), so a bundle needs the resources there in any case. A
//                 resource_dir that does not exist falls back to it.
// `libexec_dir`:  the directory of the helper executables listed above. NULL or "": <dir of this executable>/../libexec.
// The writable data directory is $VIOLET_LADYBIRD_DATA_DIR, else $HOME/.violet-ladybird, else /tmp/violet-ladybird.
// The same as violet_webview_init_ex() with only these two set.
int violet_webview_init(const char* resource_dir, const char* libexec_dir);

// Create a browser view sized to `width` x `height` physical pixels at `device_pixel_ratio` (e.g. 2.0 on 720x1600).
VioletWebView* violet_webview_create(uint32_t width, uint32_t height, float device_pixel_ratio, VioletWebViewCallbacks callbacks);
void violet_webview_destroy(VioletWebView* view);

// Pump Ladybird's event loop. 0: handle what is ready and return. > 0: wait up to `timeout_ms` for something to
// happen, handle it and return. < 0: wait for the next event, however long that takes.
void violet_webview_pump(int timeout_ms);

// Navigation & viewport control. load() takes what an address bar does: a URL, a host name (https:// is added) or
// words to search for with the profile's search engine.
void violet_webview_load(VioletWebView* view, const char* url_utf8, size_t len);
void violet_webview_reload(VioletWebView* view);
void violet_webview_back(VioletWebView* view);
void violet_webview_forward(VioletWebView* view);
void violet_webview_resize(VioletWebView* view, uint32_t width, uint32_t height);

// Touch / pointer / scroll / text input (coordinates in physical viewport pixels).
// A touch is the primary mouse button: down, moves, up. Two downs close in time and place make a double click.
void violet_webview_mouse_down(VioletWebView* view, int32_t x, int32_t y);
void violet_webview_mouse_move(VioletWebView* view, int32_t x, int32_t y);
void violet_webview_mouse_up(VioletWebView* view, int32_t x, int32_t y);
// Scrolls what is under (x, y) by (delta_x, delta_y) physical pixels. Positive delta_y shows more of what is further
// down, as a wheel turned towards the user does: a finger dragged up by d pixels gives delta_y = d.
void violet_webview_scroll(VioletWebView* view, int32_t x, int32_t y, int32_t delta_x, int32_t delta_y);
// Types UTF-8 text into the focused element, one key press per code point.
void violet_webview_text_input(VioletWebView* view, const char* utf8, size_t len);
// Presses and releases a key: 1=Backspace, 2=Enter, 3=Escape, 4=Tab, 5=Left, 6=Right, 7=Up, 8=Down, 9=Delete,
// 10=Home, 11=End, 12=PageUp, 13=PageDown. Other values are ignored.
void violet_webview_key_special(VioletWebView* view, uint32_t key_code);

// ---- Additions (after the original ABI) ----

enum {
    // Keep cookies, web storage and HSTS in memory only (no database under data_dir).
    VIOLET_WEBVIEW_FLAG_NO_PERSISTENT_STORAGE = 1u << 0,
    // Turn off the content blocker, which fetches filter lists over the network at startup.
    VIOLET_WEBVIEW_FLAG_DISABLE_CONTENT_BLOCKER = 1u << 1,
    // Keep Ladybird's helper sandboxes (seccomp, landlock). Off by default: VioletOS only stubs those system calls.
    VIOLET_WEBVIEW_FLAG_ENABLE_SANDBOX = 1u << 2,
    // Let the Compositor paint on a GPU it finds. Off by default: every frame is painted by Skia on the CPU.
    VIOLET_WEBVIEW_FLAG_ALLOW_GPU = 1u << 3,
};

typedef struct VioletWebViewConfig {
    uint32_t struct_size;     // sizeof(VioletWebViewConfig); fields past it count as NULL/0
    uint32_t flags;           // VIOLET_WEBVIEW_FLAG_*
    const char* resource_dir; // as for violet_webview_init(); NULL = default
    const char* libexec_dir;  // as for violet_webview_init(); NULL = default
    const char* data_dir;     // writable directory: profile, caches, runtime sockets; NULL = as for violet_webview_init()
    const char* font_dir;     // another directory of fonts, besides <resource_dir>/fonts; may be NULL
    const char* ca_file;      // PEM CA bundle; NULL = <resource_dir>/ssl/cacert.pem if present, else the system's
    const char* dns_server;   // address of a DNS server, asked over UDP port 53; NULL = the system's resolver
    const char* const* extra_args; // more Ladybird options, e.g. "--log-all-js-exceptions"; may be NULL
    uint32_t extra_arg_count;
} VioletWebViewConfig;

// Like violet_webview_init(), with every setting. Returns 0 on success, < 0 on failure (the reason goes to stderr).
int violet_webview_init_ex(const VioletWebViewConfig* config);

// Destroys the Application, which ends its helper processes. Destroy every view first. Meant for the end of the
// process: a later init makes a second event loop on the thread, which upstream never does and nothing tests.
void violet_webview_shutdown(void);

// Thread-safe: makes a waiting violet_webview_pump() return soon.
void violet_webview_wake(void);

// Calls on_paint again with the frame on display, if there is one.
void violet_webview_redeliver_frame(VioletWebView* view);

void violet_webview_stop(VioletWebView* view);

// Pinch zoom around (x, y): scale_delta 0.1 zooms in by 10%, -0.1 out.
void violet_webview_pinch(VioletWebView* view, int32_t x, int32_t y, double scale_delta);

// Whether the window has the system's focus, which shows the caret. Views start focused.
void violet_webview_set_focus(VioletWebView* view, int focused);

// Called with enabled=1 when an editable element takes focus (show the on-screen keyboard) and 0 when none has it.
// Gets the view's callbacks.user_data. NULL removes it.
void violet_webview_set_text_input_callback(VioletWebView* view, void (*on_text_input_state)(void* user_data, int enabled));

// Called when a page shows something the chrome may want to show: `kind` 1=alert, 2=confirm, 3=prompt (text is the
// message), 4=the renderer crashed. Dialogs are answered at once (alert accepted, confirm and prompt dismissed), so a
// page never waits on them. Gets the view's callbacks.user_data. NULL removes it.
void violet_webview_set_notice_callback(VioletWebView* view, void (*on_notice)(void* user_data, uint32_t kind, const char* text_utf8, size_t len));

#pragma GCC visibility pop

#ifdef __cplusplus
}
#endif
