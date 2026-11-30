#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VioletWebView VioletWebView;

typedef struct VioletWebViewCallbacks {
    void* user_data;
    // Called whenever WebContent finishes painting a frame.
    // `bgra_pixels` is width * height * 4 bytes (BGRA8888 / premultiplied).
    void (*on_paint)(void* user_data, const uint8_t* bgra_pixels, uint32_t width, uint32_t height, uint32_t stride);
    void (*on_url_change)(void* user_data, const char* url_utf8, size_t len);
    void (*on_title_change)(void* user_data, const char* title_utf8, size_t len);
    void (*on_load_start)(void* user_data, const char* url_utf8, size_t len);
    void (*on_load_finish)(void* user_data, const char* url_utf8, size_t len);
} VioletWebViewCallbacks;

// Initialize Ladybird Core::EventLoop + WebView::Application (call once on main thread).
// `resource_dir`: path to Ladybird `res/` directory inside the VBDL1 bundle (e.g. "/apps/ladybird-full/res").
// `libexec_dir`: path to `libexec/` directory containing WebContent, RequestServer, ImageDecoder.
int violet_webview_init(const char* resource_dir, const char* libexec_dir);

// Create a browser view sized to `width` x `height` physical pixels at `device_pixel_ratio` (e.g. 2.0 on 720x1600).
VioletWebView* violet_webview_create(uint32_t width, uint32_t height, float device_pixel_ratio, VioletWebViewCallbacks callbacks);
void violet_webview_destroy(VioletWebView* view);

// Pump Ladybird's event loop for up to `timeout_ms` milliseconds (0 = non-blocking poll).
void violet_webview_pump(int timeout_ms);

// Navigation & viewport control.
void violet_webview_load(VioletWebView* view, const char* url_utf8, size_t len);
void violet_webview_reload(VioletWebView* view);
void violet_webview_back(VioletWebView* view);
void violet_webview_forward(VioletWebView* view);
void violet_webview_resize(VioletWebView* view, uint32_t width, uint32_t height);

// Touch / pointer / scroll / text input (coordinates in physical viewport pixels).
void violet_webview_mouse_down(VioletWebView* view, int32_t x, int32_t y);
void violet_webview_mouse_move(VioletWebView* view, int32_t x, int32_t y);
void violet_webview_mouse_up(VioletWebView* view, int32_t x, int32_t y);
void violet_webview_scroll(VioletWebView* view, int32_t x, int32_t y, int32_t delta_x, int32_t delta_y);
void violet_webview_text_input(VioletWebView* view, const char* utf8, size_t len);
void violet_webview_key_special(VioletWebView* view, uint32_t key_code); // 1=Backspace, 2=Enter, 3=Escape

#ifdef __cplusplus
}
#endif
