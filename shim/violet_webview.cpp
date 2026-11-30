#include "violet_webview.h"

#include <AK/ByteString.h>
#include <AK/LexicalPath.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/OwnPtr.h>
#include <AK/Utf8View.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/ResourceImplementationFile.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Palette.h>
#include <LibGfx/SystemTheme.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebCommon/UIEvents/KeyCode.h>
#include <LibWebCommon/UIEvents/MouseButton.h>
#include <LibWebView/Application.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Options.h>
#include <LibWebView/Utilities.h>

#include <cstdlib>
#include <cstring>

namespace {

class VioletApplication final : public WebView::Application {
    WEB_VIEW_APPLICATION(VioletApplication)

public:
    explicit VioletApplication(Optional<ByteString> binary_path)
        : WebView::Application(move(binary_path))
    {
    }

    void create_platform_options(WebView::BrowserOptions& browser_options,
        WebView::RequestServerOptions& request_server_options,
        WebView::WebContentOptions& web_content_options) override
    {
        browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
        web_content_options.force_cpu_painting = WebView::ForceCPUPainting::Yes;
        (void)request_server_options;
    }
};

OwnPtr<VioletApplication> s_app;
Core::AnonymousBuffer s_theme;
ByteString s_resource_dir;

} // namespace

struct VioletWebView {
    NonnullOwnPtr<WebView::HeadlessWebView> view;
    VioletWebViewCallbacks callbacks;
    float dpr { 2.0f };
    bool mouse_pressed { false };
};

extern "C" {

int violet_webview_init(const char* resource_dir, const char* libexec_dir)
{
    if (s_app)
        return 0;

    s_resource_dir = resource_dir ? ByteString(resource_dir) : ByteString("/apps/ladybird-full/res");
    if (libexec_dir && libexec_dir[0] != '\0') {
        (void)Core::Environment::set("LADYBIRD_LIBEXEC_DIR"sv, StringView { libexec_dir, strlen(libexec_dir) }, Core::Environment::Overwrite::Yes);
    }

    Core::ResourceImplementation::install(make<Core::ResourceImplementationFile>(
        MUST(String::from_byte_string(s_resource_dir))));

    auto theme_path = LexicalPath::join(s_resource_dir, "themes"sv, "Default.ini"sv).string();
    auto theme_or_err = Gfx::load_system_theme(theme_path);
    if (!theme_or_err.is_error()) {
        s_theme = theme_or_err.release_value();
    } else {
        auto empty_buf = Core::AnonymousBuffer::create_with_size(sizeof(Gfx::SystemTheme));
        if (!empty_buf.is_error())
            s_theme = empty_buf.release_value();
    }

    static char arg0[] = "ladybird";
    static char* argv_buf[] = { arg0, nullptr };
    Main::Arguments args { 1, argv_buf };

    Optional<ByteString> binary_path;
    if (libexec_dir && libexec_dir[0] != '\0') {
        binary_path = LexicalPath::join(StringView { libexec_dir, strlen(libexec_dir) }, ".."sv, "bin"sv, "ladybird"sv).string();
    }

    auto app_or_err = VioletApplication::create(args, move(binary_path));
    if (app_or_err.is_error())
        return -1;
    s_app = app_or_err.release_value();
    return 0;
}

VioletWebView* violet_webview_create(uint32_t width, uint32_t height, float device_pixel_ratio, VioletWebViewCallbacks callbacks)
{
    if (!s_app)
        return nullptr;

    Web::DevicePixelSize size { static_cast<int>(width), static_cast<int>(height) };
    auto headless = WebView::HeadlessWebView::create(s_theme, size, WebView::IsPrivate::No);

    auto* wrapper = new VioletWebView {
        .view = move(headless),
        .callbacks = callbacks,
        .dpr = device_pixel_ratio > 0.0f ? device_pixel_ratio : 2.0f,
    };

    wrapper->view->on_ready_to_paint = [wrapper]() {
        if (!wrapper->callbacks.on_paint)
            return;
        auto frame = wrapper->view->backing_stores().displayed_frame();
        if (!frame.has_value() || !frame->shared_image_buffer)
            return;
        auto bitmap = frame->shared_image_buffer->bitmap_if_present();
        if (!bitmap)
            return;
        wrapper->callbacks.on_paint(
            wrapper->callbacks.user_data,
            bitmap->scanline_u8(0),
            static_cast<uint32_t>(bitmap->width()),
            static_cast<uint32_t>(bitmap->height()),
            static_cast<uint32_t>(bitmap->pitch()));
    };

    wrapper->view->on_url_change = [wrapper](URL::URL const& url) {
        if (!wrapper->callbacks.on_url_change)
            return;
        auto s = url.serialize();
        wrapper->callbacks.on_url_change(wrapper->callbacks.user_data, s.bytes_as_string_view().characters_without_null_termination(), s.bytes().size());
    };

    wrapper->view->on_title_change = [wrapper](Utf16String const& title) {
        if (!wrapper->callbacks.on_title_change)
            return;
        auto utf8 = title.to_utf8();
        wrapper->callbacks.on_title_change(wrapper->callbacks.user_data, utf8.characters(), utf8.length());
    };

    wrapper->view->on_load_start = [wrapper]() {
        if (!wrapper->callbacks.on_load_start)
            return;
        auto s = wrapper->view->url().serialize();
        wrapper->callbacks.on_load_start(wrapper->callbacks.user_data, s.bytes_as_string_view().characters_without_null_termination(), s.bytes().size());
    };

    wrapper->view->on_load_finish = [wrapper]() {
        if (!wrapper->callbacks.on_load_finish)
            return;
        auto s = wrapper->view->url().serialize();
        wrapper->callbacks.on_load_finish(wrapper->callbacks.user_data, s.bytes_as_string_view().characters_without_null_termination(), s.bytes().size());
    };

    return wrapper;
}

void violet_webview_destroy(VioletWebView* view)
{
    delete view;
}

void violet_webview_pump(int timeout_ms)
{
    if (!Core::EventLoop::is_running())
        return;
    auto mode = timeout_ms > 0
        ? Core::EventLoop::WaitMode::WaitForEvents
        : Core::EventLoop::WaitMode::PollForEvents;
    Core::EventLoop::current().pump(mode);
}

void violet_webview_load(VioletWebView* view, const char* url_utf8, size_t len)
{
    if (!view || !url_utf8 || len == 0)
        return;
    StringView sv { url_utf8, len };
    auto url = URL::Parser::basic_parse(sv);
    if (!url.has_value()) {
        auto with_https = ByteString::formatted("https://{}", sv);
        url = URL::Parser::basic_parse(with_https);
    }
    if (url.has_value())
        view->view->load_from_browser_ui(*url);
}

void violet_webview_reload(VioletWebView* view)
{
    if (view)
        view->view->reload();
}

void violet_webview_back(VioletWebView* view)
{
    if (view)
        view->view->traverse_the_history_by_delta(-1);
}

void violet_webview_forward(VioletWebView* view)
{
    if (view)
        view->view->traverse_the_history_by_delta(1);
}

void violet_webview_resize(VioletWebView* view, uint32_t width, uint32_t height)
{
    if (!view)
        return;
    view->view->reset_viewport_size({ static_cast<int>(width), static_cast<int>(height) });
}

void violet_webview_mouse_down(VioletWebView* view, int32_t x, int32_t y)
{
    if (!view)
        return;
    view->mouse_pressed = true;
    Web::MouseEvent ev {
        .type = Web::MouseEvent::Type::MouseDown,
        .position = { x, y },
        .screen_position = { x, y },
        .button = Web::UIEvents::MouseButton::Primary,
        .buttons = Web::UIEvents::MouseButton::Primary,
        .modifiers = Web::UIEvents::KeyModifier::Mod_None,
        .click_count = 1,
    };
    view->view->enqueue_input_event(move(ev));
}

void violet_webview_mouse_move(VioletWebView* view, int32_t x, int32_t y)
{
    if (!view)
        return;
    Web::MouseEvent ev {
        .type = Web::MouseEvent::Type::MouseMove,
        .position = { x, y },
        .screen_position = { x, y },
        .button = Web::UIEvents::MouseButton::None,
        .buttons = view->mouse_pressed ? Web::UIEvents::MouseButton::Primary : Web::UIEvents::MouseButton::None,
        .modifiers = Web::UIEvents::KeyModifier::Mod_None,
    };
    view->view->enqueue_input_event(move(ev));
}

void violet_webview_mouse_up(VioletWebView* view, int32_t x, int32_t y)
{
    if (!view)
        return;
    view->mouse_pressed = false;
    Web::MouseEvent ev {
        .type = Web::MouseEvent::Type::MouseUp,
        .position = { x, y },
        .screen_position = { x, y },
        .button = Web::UIEvents::MouseButton::Primary,
        .buttons = Web::UIEvents::MouseButton::None,
        .modifiers = Web::UIEvents::KeyModifier::Mod_None,
        .click_count = 1,
    };
    view->view->enqueue_input_event(move(ev));
}

void violet_webview_scroll(VioletWebView* view, int32_t x, int32_t y, int32_t delta_x, int32_t delta_y)
{
    if (!view)
        return;
    Web::MouseEvent ev {
        .type = Web::MouseEvent::Type::MouseWheel,
        .position = { x, y },
        .screen_position = { x, y },
        .button = Web::UIEvents::MouseButton::None,
        .buttons = Web::UIEvents::MouseButton::None,
        .modifiers = Web::UIEvents::KeyModifier::Mod_None,
        .wheel_delta_x = static_cast<double>(delta_x),
        .wheel_delta_y = static_cast<double>(delta_y),
        .wheel_tick_120ths_x = Web::wheel_tick_120ths_from_pixel_delta(delta_x, Web::WheelDeltaPrecision::Precise),
        .wheel_tick_120ths_y = Web::wheel_tick_120ths_from_pixel_delta(delta_y, Web::WheelDeltaPrecision::Precise),
        .wheel_delta_precision = Web::WheelDeltaPrecision::Precise,
        .scroll_gesture_phase = Web::ScrollGesturePhase::Ongoing,
    };
    view->view->enqueue_input_event(move(ev));
}

void violet_webview_text_input(VioletWebView* view, const char* utf8, size_t len)
{
    if (!view || !utf8 || len == 0)
        return;
    Utf8View text { StringView { utf8, len } };
    for (u32 cp : text) {
        Web::KeyEvent down {
            .type = Web::KeyEvent::Type::KeyDown,
            .key = Web::UIEvents::KeyCode::Key_Invalid,
            .modifiers = Web::UIEvents::KeyModifier::Mod_None,
            .code_point = cp,
            .should_insert_text = true,
        };
        Web::KeyEvent up {
            .type = Web::KeyEvent::Type::KeyUp,
            .key = Web::UIEvents::KeyCode::Key_Invalid,
            .modifiers = Web::UIEvents::KeyModifier::Mod_None,
            .code_point = cp,
            .should_insert_text = false,
        };
        view->view->enqueue_input_event(move(down));
        view->view->enqueue_input_event(move(up));
    }
}

void violet_webview_key_special(VioletWebView* view, uint32_t key_code)
{
    if (!view)
        return;
    auto key = Web::UIEvents::KeyCode::Key_Invalid;
    u32 cp = 0;
    switch (key_code) {
    case 1:
        key = Web::UIEvents::KeyCode::Key_Backspace;
        cp = '\b';
        break;
    case 2:
        key = Web::UIEvents::KeyCode::Key_Return;
        cp = '\n';
        break;
    case 3:
        key = Web::UIEvents::KeyCode::Key_Escape;
        cp = 27;
        break;
    default:
        return;
    }
    Web::KeyEvent down { .type = Web::KeyEvent::Type::KeyDown, .key = key, .code_point = cp };
    Web::KeyEvent up { .type = Web::KeyEvent::Type::KeyUp, .key = key, .code_point = cp };
    view->view->enqueue_input_event(move(down));
    view->view->enqueue_input_event(move(up));
}

} // extern "C"
