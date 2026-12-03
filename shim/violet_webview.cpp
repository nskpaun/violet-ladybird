/*
 * C ABI over upstream Ladybird's LibWebView (see violet_webview.h).
 *
 * The view is a WebView::HeadlessWebView, the way upstream's TerminalWebView (Libraries/LibWebView/TerminalWebView.cpp)
 * shows pages without a toolkit: it asks the Compositor to present from CPU memory, and takes each presented
 * backing store as a Gfx::Bitmap. Input goes in as Web::MouseEvent / Web::KeyEvent / Web::PinchEvent through
 * ViewImplementation::enqueue_input_event(), as TerminalWebView does for its terminal's reports.
 *
 * The Application is configured as upstream's own headless runs are (BrowserOptions::headless_mode), with CPU painting
 * forced, the helper sandboxes off, the helpers taken from one directory, and a self-contained profile in the data dir.
 */

#include "violet_webview.h"

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/LexicalPath.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/OwnPtr.h>
#include <AK/StringBuilder.h>
#include <AK/Time.h>
#include <AK/Utf16String.h>
#include <AK/Utf8View.h>
#include <AK/Vector.h>
#include <AK/WeakPtr.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/Directory.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/ResourceImplementation.h>
#include <LibCore/ResourceImplementationFile.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/SharedImageBuffer.h>
#include <LibGfx/SystemTheme.h>
#include <LibMain/Main.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebCommon/UIEvents/KeyCode.h>
#include <LibWebCommon/UIEvents/MouseButton.h>
#include <LibWebCommon/WebView/Utilities.h>
#include <LibWebView/Application.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Options.h>
#include <LibWebView/PageBackingStores.h>
#include <LibWebView/Settings.h>
#include <LibWebView/URL.h>

#include <string.h>
#include <sys/stat.h>

namespace {

using Web::UIEvents::KeyCode;
using Web::UIEvents::KeyModifier;
using Web::UIEvents::MouseButton;

constexpr auto double_click_interval = AK::Duration::from_milliseconds(500);
constexpr int double_click_distance_in_device_pixels = 8;

ByteString string_or_empty(char const* string)
{
    if (!string)
        return {};
    return ByteString { StringView { string, strlen(string) } };
}

// What violet_webview_init_ex() resolved, for the Application to configure itself with.
struct ResolvedConfig {
    u32 flags { 0 };
    ByteString resource_dir;
    ByteString libexec_dir;
    ByteString data_dir;
    Vector<String> font_directories;
    ByteString ca_file;
    ByteString dns_server;
};

class VioletApplication final : public WebView::Application {
    WEB_VIEW_APPLICATION(VioletApplication)

public:
    VioletApplication(Optional<ByteString> ladybird_binary_directory, ResolvedConfig const& config)
        : WebView::Application(move(ladybird_binary_directory))
        , m_config(config)
    {
        // The base constructor ran platform_init(), which guessed the resource root from the binary's directory. The
        // bundle names it, and the helpers sit in one directory: initialize() reads both.
        WebView::s_ladybird_resource_root = m_config.resource_dir;
        Core::ResourceImplementation::install(make<Core::ResourceImplementationFile>(MUST(String::from_byte_string(m_config.resource_dir))));
        WebView::set_helper_process_directory_for_testing(m_config.libexec_dir);
    }

    ErrorOr<void> initialize_violet(Main::Arguments const& arguments) { return initialize(arguments); }

private:
    virtual void create_platform_options(WebView::BrowserOptions& browser_options, WebView::RequestServerOptions& request_server_options, WebView::WebContentOptions& web_content_options) override
    {
        // The views are this library's, and none is a window of the system's: the same as upstream's headless modes,
        // which keep no session to restore, discard no tab, show no first-run page and never check for updates.
        browser_options.headless_mode = WebView::HeadlessMode::Manual;
        browser_options.additional_font_directories.extend(m_config.font_directories);

        if (!(m_config.flags & VIOLET_WEBVIEW_FLAG_ENABLE_SANDBOX))
            browser_options.disable_sandbox = WebView::DisableSandbox::Yes;
        if (m_config.flags & VIOLET_WEBVIEW_FLAG_NO_PERSISTENT_STORAGE)
            browser_options.disable_sql_database = WebView::DisableSQLDatabase::Yes;
        if (m_config.flags & VIOLET_WEBVIEW_FLAG_DISABLE_CONTENT_BLOCKER)
            browser_options.enable_content_blocker = WebView::EnableContentBlocker::No;
        if (!m_config.dns_server.is_empty())
            browser_options.dns_settings = WebView::DNSSettings { WebView::DNSOverUDP { m_config.dns_server, 53, false } };

        // Turns off gpu_painting and, through it, every feature that needs a GPU (Vulkan video, YCbCr import), so the
        // Compositor starts at once with Skia's raster backend and never waits for the SystemProbe.
        if (!(m_config.flags & VIOLET_WEBVIEW_FLAG_ALLOW_GPU))
            web_content_options.force_cpu_painting = WebView::ForceCPUPainting::Yes;

        if (!m_config.ca_file.is_empty() && request_server_options.certificates.is_empty())
            request_server_options.certificates.append(m_config.ca_file);
    }

    // A headless run never joins a browser already running on its profile.
    virtual bool should_coordinate_browser_process() const override { return false; }
    // Location comes from no system service (there is no GeoClue or D-Bus).
    virtual bool should_use_os_geolocation() const override { return false; }
    // Touch scrolling has no momentum from the system; the page scrolls by what the finger moved.
    virtual bool platform_reports_scroll_momentum() const override { return false; }

    ResolvedConfig m_config;
};

OwnPtr<VioletApplication> s_application;
Core::EventLoop* s_event_loop { nullptr };
RefPtr<Core::Timer> s_pump_timer;
Core::AnonymousBuffer s_theme;

class ShimWebView final : public WebView::HeadlessWebView {
public:
    AK_ALLOC_WITH_KMALLOC;

    static NonnullOwnPtr<ShimWebView> create(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio, VioletWebViewCallbacks callbacks)
    {
        auto view = adopt_own(*new ShimWebView(move(theme), viewport_size, device_pixel_ratio, callbacks));
        view->initialize_tab(Web::HTML::VisibilityState::Visible);
        // The Compositor then leaves every frame in shared CPU memory, where the bitmap can be read.
        view->set_presents_from_cpu_memory(true);
        view->set_has_system_focus(true);
        return view;
    }

    VioletWebViewCallbacks const& callbacks() const { return m_callbacks; }
    void set_text_input_callback(void (*callback)(void*, int)) { m_on_text_input_state = callback; }
    void set_notice_callback(void (*callback)(void*, u32, char const*, size_t)) { m_on_notice = callback; }

    void deliver_frame()
    {
        if (!m_callbacks.on_paint)
            return;

        auto frame = backing_stores().displayed_frame();
        if (!frame.has_value() || !frame->shared_image_buffer)
            return;
        auto bitmap = frame->shared_image_buffer->bitmap_if_present();
        if (!bitmap) {
            if (!m_warned_about_gpu_frames) {
                warnln("violet-webview: the displayed frame is not in CPU memory; is GPU painting on?");
                m_warned_about_gpu_frames = true;
            }
            return;
        }

        // A backing store can be larger than the frame painted into it.
        auto width = min(frame->size.width(), bitmap->width());
        auto height = min(frame->size.height(), bitmap->height());
        if (width <= 0 || height <= 0)
            return;

        auto format = bitmap->format();
        if (format == Gfx::BitmapFormat::BGRA8888 || format == Gfx::BitmapFormat::BGRx8888) {
            m_callbacks.on_paint(m_callbacks.user_data, bitmap->scanline_u8(0), static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(bitmap->pitch()));
            return;
        }
        if (format != Gfx::BitmapFormat::RGBA8888 && format != Gfx::BitmapFormat::RGBx8888) {
            warnln("violet-webview: cannot deliver a frame of format {}", Gfx::bitmap_format_name(format));
            return;
        }

        // The ABI promises B,G,R,A bytes, so frames painted as R,G,B,A are swizzled into a buffer of our own.
        auto stride = static_cast<size_t>(width) * 4;
        if (m_swizzled.try_resize(stride * height).is_error())
            return;
        for (int y = 0; y < height; ++y) {
            auto const* in = bitmap->scanline_u8(y);
            auto* out = m_swizzled.data() + stride * y;
            for (int x = 0; x < width; ++x) {
                out[x * 4 + 0] = in[x * 4 + 2];
                out[x * 4 + 1] = in[x * 4 + 1];
                out[x * 4 + 2] = in[x * 4 + 0];
                out[x * 4 + 3] = in[x * 4 + 3];
            }
        }
        m_callbacks.on_paint(m_callbacks.user_data, m_swizzled.data(), static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(stride));
    }

    void mouse_down(Gfx::IntPoint position)
    {
        auto now = MonotonicTime::now();
        auto distance = max(abs(position.x() - m_last_press_position.x()), abs(position.y() - m_last_press_position.y()));
        if (m_has_pressed && now - m_last_press_time < double_click_interval && distance <= double_click_distance_in_device_pixels * m_device_pixel_ratio)
            ++m_click_count;
        else
            m_click_count = 1;
        m_has_pressed = true;
        m_last_press_position = position;
        m_last_press_time = now;
        m_buttons = MouseButton::Primary;

        auto event = mouse_event(Web::MouseEvent::Type::MouseDown, position, MouseButton::Primary);
        event.click_count = m_click_count;
        enqueue_input_event(move(event));
    }

    void mouse_move(Gfx::IntPoint position)
    {
        enqueue_input_event(mouse_event(Web::MouseEvent::Type::MouseMove, position, MouseButton::None));
    }

    void mouse_up(Gfx::IntPoint position)
    {
        m_buttons = MouseButton::None;
        auto event = mouse_event(Web::MouseEvent::Type::MouseUp, position, MouseButton::Primary);
        event.click_count = m_click_count;
        enqueue_input_event(move(event));
    }

    void scroll(Gfx::IntPoint position, int delta_x, int delta_y)
    {
        auto event = mouse_event(Web::MouseEvent::Type::MouseWheel, position, MouseButton::None);
        event.wheel_delta_x = delta_x;
        event.wheel_delta_y = delta_y;
        event.wheel_delta_precision = Web::WheelDeltaPrecision::Precise;
        event.wheel_tick_120ths_x = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_x, Web::WheelDeltaPrecision::Precise);
        event.wheel_tick_120ths_y = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_y, Web::WheelDeltaPrecision::Precise);
        enqueue_input_event(move(event));
    }

    void pinch(Gfx::IntPoint position, double scale_delta)
    {
        Web::PinchEvent event {};
        event.position = position.to_type<Web::DevicePixels>();
        event.modifiers = KeyModifier::Mod_None;
        event.scale_delta = scale_delta;
        enqueue_input_event(move(event));
    }

    void press_key(KeyCode key, u32 code_point, bool inserts_text)
    {
        Web::KeyEvent down {};
        down.type = Web::KeyEvent::Type::KeyDown;
        down.key = key;
        down.modifiers = KeyModifier::Mod_None;
        down.code_point = code_point;
        down.should_insert_text = inserts_text;
        enqueue_input_event(move(down));

        Web::KeyEvent up {};
        up.type = Web::KeyEvent::Type::KeyUp;
        up.key = key;
        up.modifiers = KeyModifier::Mod_None;
        up.code_point = code_point;
        enqueue_input_event(move(up));
    }

private:
    ShimWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio, VioletWebViewCallbacks callbacks)
        : HeadlessWebView(move(theme), viewport_size)
        , m_callbacks(callbacks)
    {
        // Read by initialize_tab(), which tells the page its device pixel ratio.
        m_device_pixel_ratio = device_pixel_ratio;

        on_url_change = [this](URL::URL const& url) {
            if (m_callbacks.on_url_change)
                send_string(m_callbacks.on_url_change, url.serialize().bytes_as_string_view());
        };
        on_title_change = [this](Utf16String const& title) {
            if (!m_callbacks.on_title_change)
                return;
            auto utf8 = title.to_utf8();
            send_string(m_callbacks.on_title_change, utf8.bytes_as_string_view());
        };
        on_load_start = [this]() {
            if (!m_callbacks.on_load_start)
                return;
            auto current_url = url();
            send_string(m_callbacks.on_load_start, current_url.serialize().bytes_as_string_view());
        };
        on_load_finish = [this](URL::URL const& url) {
            if (m_callbacks.on_load_finish)
                send_string(m_callbacks.on_load_finish, url.serialize().bytes_as_string_view());
        };
        on_input_method_state_change = [this]() {
            auto enabled = input_method_state().is_enabled;
            if (m_text_input_enabled == enabled)
                return;
            m_text_input_enabled = enabled;
            if (m_on_text_input_state)
                m_on_text_input_state(m_callbacks.user_data, enabled ? 1 : 0);
        };
        on_web_content_crashed = [this](WebContentCrashReason reason) {
            auto text = reason == WebContentCrashReason::ExceededMemoryLimit ? "the page used too much memory"sv : "the renderer crashed"sv;
            warnln("violet-webview: {} ({})", text, url());
            notice(4, text);
        };

        // HeadlessWebView records each dialog and waits for someone to answer it. Nobody would, and the page would
        // wait forever, so each is answered as soon as it is recorded.
        wrap_dialog(on_request_alert, 1, true);
        wrap_dialog(on_request_confirm, 2, false);
        auto record_prompt = move(on_request_prompt);
        on_request_prompt = [this, record_prompt = move(record_prompt)](Utf16String const& message, Utf16String const& default_) {
            record_prompt(message, default_);
            auto utf8 = message.to_utf8();
            notice(3, utf8.bytes_as_string_view());
            answer_dialog_later(false);
        };
    }

    void wrap_dialog(Function<void(Utf16String const&)>& handler, u32 kind, bool accept)
    {
        auto record = move(handler);
        handler = [this, kind, accept, record = move(record)](Utf16String const& message) {
            record(message);
            auto utf8 = message.to_utf8();
            notice(kind, utf8.bytes_as_string_view());
            answer_dialog_later(accept);
        };
    }

    void answer_dialog_later(bool accept)
    {
        Core::deferred_invoke([weak_this = make_weak_ptr<ShimWebView>(), accept] {
            if (!weak_this)
                return;
            auto& answer = accept ? weak_this->on_request_accept_dialog : weak_this->on_request_dismiss_dialog;
            if (answer)
                answer();
        });
    }

    void notice(u32 kind, StringView text)
    {
        if (m_on_notice)
            m_on_notice(m_callbacks.user_data, kind, text.characters_without_null_termination(), text.length());
    }

    void send_string(void (*callback)(void*, char const*, size_t), StringView text)
    {
        callback(m_callbacks.user_data, text.characters_without_null_termination(), text.length());
    }

    Web::MouseEvent mouse_event(Web::MouseEvent::Type type, Gfx::IntPoint position, MouseButton button) const
    {
        Web::MouseEvent event {};
        event.type = type;
        event.position = position.to_type<Web::DevicePixels>();
        event.screen_position = event.position;
        event.button = button;
        event.buttons = m_buttons;
        event.modifiers = KeyModifier::Mod_None;
        return event;
    }

    // ^ViewImplementation
    virtual void did_accept_presented_backing_store(i32, Gfx::IntRect) override
    {
        // Several frames can arrive in one turn of the event loop; the chrome gets the last of them.
        if (m_frame_delivery_scheduled)
            return;
        m_frame_delivery_scheduled = true;
        Core::deferred_invoke([weak_this = make_weak_ptr<ShimWebView>()] {
            if (!weak_this)
                return;
            weak_this->m_frame_delivery_scheduled = false;
            weak_this->deliver_frame();
        });
    }

    VioletWebViewCallbacks m_callbacks;
    void (*m_on_text_input_state)(void*, int) { nullptr };
    void (*m_on_notice)(void*, u32, char const*, size_t) { nullptr };
    bool m_text_input_enabled { false };
    bool m_frame_delivery_scheduled { false };
    bool m_warned_about_gpu_frames { false };
    ByteBuffer m_swizzled;

    MouseButton m_buttons { MouseButton::None };
    bool m_has_pressed { false };
    Gfx::IntPoint m_last_press_position;
    MonotonicTime m_last_press_time { MonotonicTime::now_coarse() };
    int m_click_count { 0 };
};

ErrorOr<void> create_directory(ByteString const& path)
{
    TRY(Core::Directory::create(path, Core::Directory::CreateDirectories::Yes, 0700));
    return {};
}

// Points fontconfig (which Ladybird uses on Linux to list and match fonts) at the bundle's fonts, since the phone has
// no fontconfig configuration and no system fonts. A FONTCONFIG_FILE the caller set wins.
ErrorOr<void> write_fontconfig_file(ResolvedConfig const& config)
{
    if (Core::Environment::has("FONTCONFIG_FILE"sv) || config.font_directories.is_empty())
        return {};

    auto cache_directory = LexicalPath::join(config.data_dir, "cache"sv, "fontconfig"sv).string();
    TRY(create_directory(cache_directory));

    StringBuilder builder;
    builder.append("<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n<fontconfig>\n"sv);
    for (auto const& directory : config.font_directories)
        builder.appendff("  <dir>{}</dir>\n", directory);
    builder.appendff("  <cachedir>{}</cachedir>\n", cache_directory);
    builder.append("</fontconfig>\n"sv);

    auto path = LexicalPath::join(config.data_dir, "fonts.conf"sv).string();
    auto file = TRY(Core::File::open(path, Core::File::OpenMode::Write | Core::File::OpenMode::Truncate, 0600));
    TRY(file->write_until_depleted(builder.string_view().bytes()));
    TRY(Core::Environment::set("FONTCONFIG_FILE"sv, path, Core::Environment::Overwrite::Yes));
    return {};
}

ErrorOr<ResolvedConfig> resolve_config(VioletWebViewConfig const& config)
{
    ResolvedConfig resolved;
    resolved.flags = config.flags;

    resolved.libexec_dir = string_or_empty(config.libexec_dir);
    if (resolved.libexec_dir.is_empty()) {
        auto executable_directory = LexicalPath::dirname(TRY(Core::System::current_executable_path()));
        resolved.libexec_dir = LexicalPath::join(executable_directory, ".."sv, "libexec"sv).string();
    }
    resolved.libexec_dir = LexicalPath::canonicalized_path(resolved.libexec_dir);

    // WebContent finds its resources by itself, from its own path (platform_init() in Services/WebContent/main.cpp):
    // <libexec>/../share/Lagom. The browser's root should be the same directory.
    auto helper_resource_dir = LexicalPath::canonicalized_path(LexicalPath::join(resolved.libexec_dir, ".."sv, "share"sv, "Lagom"sv).string());
    resolved.resource_dir = string_or_empty(config.resource_dir);
    if (resolved.resource_dir.is_empty())
        resolved.resource_dir = helper_resource_dir;
    resolved.resource_dir = LexicalPath::canonicalized_path(resolved.resource_dir);
    if (resolved.resource_dir != helper_resource_dir) {
        if (!FileSystem::is_directory(resolved.resource_dir) && FileSystem::is_directory(helper_resource_dir)) {
            warnln("violet-webview: {} does not exist; using {}", resolved.resource_dir, helper_resource_dir);
            resolved.resource_dir = helper_resource_dir;
        } else if (!FileSystem::is_directory(helper_resource_dir)) {
            warnln("violet-webview: ladybird-render reads its resources from {}, which does not exist (resources are in {})", helper_resource_dir, resolved.resource_dir);
        }
    }

    resolved.data_dir = string_or_empty(config.data_dir);
    if (resolved.data_dir.is_empty()) {
        if (auto from_environment = Core::Environment::get("VIOLET_LADYBIRD_DATA_DIR"sv); from_environment.has_value() && !from_environment->is_empty())
            resolved.data_dir = *from_environment;
        else if (auto home = Core::Environment::get("HOME"sv); home.has_value() && !home->is_empty())
            resolved.data_dir = LexicalPath::join(*home, ".violet-ladybird"sv).string();
        else
            resolved.data_dir = "/tmp/violet-ladybird"sv;
    }
    if (!LexicalPath { resolved.data_dir }.is_absolute())
        return Error::from_string_literal("The data directory must be an absolute path");

    auto bundled_fonts = LexicalPath::join(resolved.resource_dir, "fonts"sv).string();
    if (FileSystem::is_directory(bundled_fonts))
        resolved.font_directories.append(TRY(String::from_byte_string(bundled_fonts)));
    if (auto font_dir = string_or_empty(config.font_dir); !font_dir.is_empty())
        resolved.font_directories.append(TRY(String::from_byte_string(font_dir)));

    resolved.ca_file = string_or_empty(config.ca_file);
    if (resolved.ca_file.is_empty()) {
        auto bundled_ca_file = LexicalPath::join(resolved.resource_dir, "ssl"sv, "cacert.pem"sv).string();
        if (FileSystem::is_regular_file(bundled_ca_file))
            resolved.ca_file = bundled_ca_file;
    }

    resolved.dns_server = string_or_empty(config.dns_server);
    return resolved;
}

// Every file Ladybird and its helpers write goes under the data directory. The helpers inherit these variables (the
// helper environment keeps HOME and XDG_*, see LibWebView/Process.cpp).
ErrorOr<void> prepare_data_directory(ResolvedConfig const& config)
{
    auto subdirectory = [&](StringView name) { return LexicalPath::join(config.data_dir, name).string(); };
    TRY(create_directory(config.data_dir));
    for (auto name : { "config"sv, "data"sv, "cache"sv, "runtime"sv, "profile"sv, "downloads"sv })
        TRY(create_directory(subdirectory(name)));
    // Runtime directories hold sockets, and Ladybird expects only their owner to reach them.
    (void)Core::System::chmod(subdirectory("runtime"sv), 0700);

    if (!Core::Environment::has("HOME"sv))
        TRY(Core::Environment::set("HOME"sv, config.data_dir, Core::Environment::Overwrite::Yes));
    TRY(Core::Environment::set("XDG_CONFIG_HOME"sv, subdirectory("config"sv), Core::Environment::Overwrite::Yes));
    TRY(Core::Environment::set("XDG_DATA_HOME"sv, subdirectory("data"sv), Core::Environment::Overwrite::Yes));
    TRY(Core::Environment::set("XDG_CACHE_HOME"sv, subdirectory("cache"sv), Core::Environment::Overwrite::Yes));
    TRY(Core::Environment::set("XDG_RUNTIME_DIR"sv, subdirectory("runtime"sv), Core::Environment::Overwrite::Yes));
    TRY(Core::Environment::set("XDG_DOWNLOAD_DIR"sv, subdirectory("downloads"sv), Core::Environment::Overwrite::No));
    if (!config.ca_file.is_empty())
        TRY(Core::Environment::set("SSL_CERT_FILE"sv, config.ca_file, Core::Environment::Overwrite::No));

    if (auto result = write_fontconfig_file(config); result.is_error())
        warnln("violet-webview: could not write a fontconfig configuration: {}", result.error());
    return {};
}

// Ladybird's own argument parser reads these, as if they had been given to the ladybird executable.
struct ArgumentStorage {
    Vector<ByteString> strings;
    Vector<StringView> views;
    Vector<char*> pointers;
};
ArgumentStorage* s_arguments { nullptr };

Main::Arguments make_arguments(ResolvedConfig const& config, VioletWebViewConfig const& raw_config)
{
    delete s_arguments;
    s_arguments = new ArgumentStorage;

    s_arguments->strings.append("ladybird"sv);
    s_arguments->strings.append(ByteString::formatted("--profile-path={}", LexicalPath::join(config.data_dir, "profile"sv).string()));
    for (u32 i = 0; raw_config.extra_args && i < raw_config.extra_arg_count; ++i) {
        if (raw_config.extra_args[i])
            s_arguments->strings.append(string_or_empty(raw_config.extra_args[i]));
    }

    for (auto& string : s_arguments->strings) {
        s_arguments->views.append(string.view());
        // NB: Main::Arguments wants char*, and nothing writes through these.
        s_arguments->pointers.append(const_cast<char*>(string.characters()));
    }
    s_arguments->pointers.append(nullptr);

    Main::Arguments arguments;
    arguments.argc = static_cast<int>(s_arguments->strings.size());
    arguments.argv = s_arguments->pointers.data();
    arguments.strings = s_arguments->views.span();
    return arguments;
}

ErrorOr<void> initialize(VioletWebViewConfig const& raw_config)
{
    auto config = TRY(resolve_config(raw_config));

    if (!FileSystem::is_directory(config.libexec_dir))
        return Error::from_string_literal("The helper directory does not exist");
    if (!FileSystem::exists(LexicalPath::join(config.libexec_dir, "ladybird-render"sv).string()))
        warnln("violet-webview: {} has no ladybird-render; no page can load", config.libexec_dir);
    if (!FileSystem::is_directory(config.resource_dir))
        warnln("violet-webview: the resource directory {} does not exist", config.resource_dir);

    TRY(prepare_data_directory(config));

    auto theme_path = LexicalPath::join(config.resource_dir, "themes"sv, "Default.ini"sv).string();
    if (auto theme = Gfx::load_system_theme(theme_path); !theme.is_error()) {
        s_theme = theme.release_value();
    } else {
        warnln("violet-webview: cannot load {} ({}); using an empty theme", theme_path, theme.error());
        s_theme = TRY(Core::AnonymousBuffer::create_with_size(sizeof(Gfx::SystemTheme)));
    }

    // platform_init() takes the directory of the browser's binary; <libexec>/../bin keeps its guesses inside the bundle.
    auto binary_directory = LexicalPath::join(config.libexec_dir, ".."sv, "bin"sv).string();
    auto arguments = make_arguments(config, raw_config);

    // WEB_VIEW_APPLICATION's create() would call the protected initialize() itself; it is split here only to name it.
    auto application = adopt_own(*new VioletApplication(LexicalPath::canonicalized_path(binary_directory), config));
    TRY(application->initialize_violet(arguments));
    if (application->should_exit_after_profile_coordination())
        return Error::from_string_literal("Ladybird asked to exit after coordinating its profile");

    s_application = move(application);
    s_event_loop = &Core::EventLoop::current();
    s_pump_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(1), [] { });
    return {};
}

} // namespace

// The opaque handle the C ABI hands out.
struct VioletWebView {
    NonnullOwnPtr<ShimWebView> view;
};

namespace {

ShimWebView& as_view(VioletWebView* view)
{
    return *view->view;
}

}

extern "C" {

int violet_webview_init_ex(VioletWebViewConfig const* config)
{
    if (s_application)
        return 0;

    VioletWebViewConfig copy {};
    if (config) {
        auto size = config->struct_size == 0 ? sizeof(VioletWebViewConfig) : min<size_t>(config->struct_size, sizeof(VioletWebViewConfig));
        memcpy(&copy, config, size);
    }

    if (auto result = initialize(copy); result.is_error()) {
        warnln("violet-webview: cannot start Ladybird: {}", result.error());
        s_application = nullptr;
        return -1;
    }
    return 0;
}

int violet_webview_init(char const* resource_dir, char const* libexec_dir)
{
    VioletWebViewConfig config {};
    config.struct_size = sizeof(config);
    config.resource_dir = resource_dir;
    config.libexec_dir = libexec_dir;
    return violet_webview_init_ex(&config);
}

void violet_webview_shutdown(void)
{
    s_pump_timer = nullptr;
    s_application = nullptr;
    s_event_loop = nullptr;
}

VioletWebView* violet_webview_create(uint32_t width, uint32_t height, float device_pixel_ratio, VioletWebViewCallbacks callbacks)
{
    if (!s_application || width == 0 || height == 0)
        return nullptr;

    double ratio = device_pixel_ratio > 0.0f ? device_pixel_ratio : 1.0;
    Web::DevicePixelSize size { static_cast<int>(width), static_cast<int>(height) };
    auto view = ShimWebView::create(s_theme, size, ratio, callbacks);
    return new VioletWebView { move(view) };
}

void violet_webview_destroy(VioletWebView* view)
{
    delete view;
}

void violet_webview_pump(int timeout_ms)
{
    if (!s_event_loop)
        return;
    if (timeout_ms == 0) {
        s_event_loop->pump(Core::EventLoop::WaitMode::PollForEvents);
        return;
    }
    if (timeout_ms > 0)
        s_pump_timer->restart(AK::Duration::from_milliseconds(timeout_ms));
    s_event_loop->pump(Core::EventLoop::WaitMode::WaitForEvents);
    s_pump_timer->stop();
}

void violet_webview_wake(void)
{
    if (s_event_loop)
        s_event_loop->wake();
}

void violet_webview_load(VioletWebView* view, char const* url_utf8, size_t len)
{
    if (!view || !url_utf8 || len == 0)
        return;
    StringView text { url_utf8, len };
    auto url = WebView::sanitize_url(text.trim_whitespace(), WebView::Application::settings().search_engine_settings().engine);
    if (!url.has_value())
        url = URL::Parser::basic_parse(ByteString::formatted("https://{}", text.trim_whitespace()));
    if (!url.has_value()) {
        warnln("violet-webview: not a URL: {}", text);
        return;
    }
    as_view(view).load_from_browser_ui(*url);
}

void violet_webview_reload(VioletWebView* view)
{
    if (view)
        as_view(view).reload();
}

void violet_webview_back(VioletWebView* view)
{
    if (view)
        as_view(view).traverse_the_history_by_delta(-1);
}

void violet_webview_forward(VioletWebView* view)
{
    if (view)
        as_view(view).traverse_the_history_by_delta(1);
}

void violet_webview_stop(VioletWebView* view)
{
    if (view)
        as_view(view).stop_loading();
}

void violet_webview_resize(VioletWebView* view, uint32_t width, uint32_t height)
{
    if (!view || width == 0 || height == 0)
        return;
    as_view(view).reset_viewport_size({ static_cast<int>(width), static_cast<int>(height) });
}

void violet_webview_mouse_down(VioletWebView* view, int32_t x, int32_t y)
{
    if (view)
        as_view(view).mouse_down({ x, y });
}

void violet_webview_mouse_move(VioletWebView* view, int32_t x, int32_t y)
{
    if (view)
        as_view(view).mouse_move({ x, y });
}

void violet_webview_mouse_up(VioletWebView* view, int32_t x, int32_t y)
{
    if (view)
        as_view(view).mouse_up({ x, y });
}

void violet_webview_scroll(VioletWebView* view, int32_t x, int32_t y, int32_t delta_x, int32_t delta_y)
{
    if (view && (delta_x != 0 || delta_y != 0))
        as_view(view).scroll({ x, y }, delta_x, delta_y);
}

void violet_webview_pinch(VioletWebView* view, int32_t x, int32_t y, double scale_delta)
{
    if (view && scale_delta != 0)
        as_view(view).pinch({ x, y }, scale_delta);
}

void violet_webview_text_input(VioletWebView* view, char const* utf8, size_t len)
{
    if (!view || !utf8 || len == 0)
        return;
    Utf8View text { StringView { utf8, len } };
    if (!text.validate()) {
        warnln("violet-webview: text input is not UTF-8");
        return;
    }
    for (u32 code_point : text) {
        if (code_point == '\n') {
            as_view(view).press_key(KeyCode::Key_Return, '\n', false);
            continue;
        }
        as_view(view).press_key(Web::UIEvents::code_point_to_key_code(code_point), code_point, true);
    }
}

void violet_webview_key_special(VioletWebView* view, uint32_t key_code)
{
    if (!view)
        return;

    KeyCode key;
    u32 code_point = 0;
    switch (key_code) {
    case 1:
        key = KeyCode::Key_Backspace;
        code_point = '\b';
        break;
    case 2:
        key = KeyCode::Key_Return;
        code_point = '\n';
        break;
    case 3:
        key = KeyCode::Key_Escape;
        code_point = 0x1b;
        break;
    case 4:
        key = KeyCode::Key_Tab;
        code_point = '\t';
        break;
    case 5:
        key = KeyCode::Key_Left;
        break;
    case 6:
        key = KeyCode::Key_Right;
        break;
    case 7:
        key = KeyCode::Key_Up;
        break;
    case 8:
        key = KeyCode::Key_Down;
        break;
    case 9:
        key = KeyCode::Key_Delete;
        code_point = 0x7f;
        break;
    case 10:
        key = KeyCode::Key_Home;
        break;
    case 11:
        key = KeyCode::Key_End;
        break;
    case 12:
        key = KeyCode::Key_PageUp;
        break;
    case 13:
        key = KeyCode::Key_PageDown;
        break;
    default:
        return;
    }
    as_view(view).press_key(key, code_point, false);
}

void violet_webview_redeliver_frame(VioletWebView* view)
{
    if (view)
        as_view(view).deliver_frame();
}

void violet_webview_set_focus(VioletWebView* view, int focused)
{
    if (view)
        as_view(view).set_has_system_focus(focused != 0);
}

void violet_webview_set_text_input_callback(VioletWebView* view, void (*on_text_input_state)(void* user_data, int enabled))
{
    if (view)
        as_view(view).set_text_input_callback(on_text_input_state);
}

void violet_webview_set_notice_callback(VioletWebView* view, void (*on_notice)(void* user_data, uint32_t kind, char const* text_utf8, size_t len))
{
    if (view)
        as_view(view).set_notice_callback(on_notice);
}

} // extern "C"
