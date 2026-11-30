// violet-webview-smoke: loads one URL through libviolet_webview's C ABI and writes the painted frame as a PPM.
//
//   violet-webview-smoke [options] URL OUT.ppm
//     --prefix DIR     tree with libexec/ and share/Lagom/ (or res/); default: <dir of this executable>/..
//     --resources DIR  resource root (default: <prefix>/share/Lagom, or <prefix>/res if that exists)
//     --libexec DIR    helper directory (default: <prefix>/libexec)
//     --data-dir DIR   writable data directory (default: a new /tmp/violet-webview-smoke-XXXXXX)
//     --size WxH       viewport in physical pixels (default 720x1280)
//     --dpr RATIO      device pixel ratio (default 2)
//     --timeout SEC    give up after this long (default 60)
//     --settle MS      after the load finished, wait this long without a new frame before writing (default 1000)
//     --gpu            allow GPU painting (default: CPU only)
//     --action A       after the page settled, run A; repeatable, run in order. A is one of
//                        shot:PATH       write the current frame to PATH
//                        scroll:DY       scroll the middle of the view by DY physical pixels, wait for a new frame
//                        click:X,Y       tap at (X, Y) physical pixels; if the URL changes, wait for that load to paint
//                        wait:MS         pump the event loop for MS milliseconds
//                      Exit status 3: an action saw no effect (no new frame after a scroll, no navigation after a click).
//
// Exit status: 0 = wrote a frame painted after the load finished; 2 = timed out, wrote the last frame it had;
// 1 = no frame at all, or an error. Uses only the C ABI, so it also checks what chrome/src/ffi.rs relies on.

#include "violet_webview.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace {

struct State {
    std::vector<uint8_t> frame;
    uint32_t width { 0 };
    uint32_t height { 0 };
    unsigned paints { 0 };
    bool load_finished { false };
    bool painted_after_load_finished { false };
    double last_paint_at { 0 };
    std::string url;
    std::string title;
    unsigned loads_finished { 0 };
};

double now_seconds()
{
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

State& state_of(void* user_data)
{
    return *static_cast<State*>(user_data);
}

void on_paint(void* user_data, uint8_t const* bgra, uint32_t width, uint32_t height, uint32_t stride)
{
    auto& state = state_of(user_data);
    state.width = width;
    state.height = height;
    state.frame.resize(static_cast<size_t>(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y)
        memcpy(state.frame.data() + static_cast<size_t>(y) * width * 4, bgra + static_cast<size_t>(y) * stride, static_cast<size_t>(width) * 4);
    ++state.paints;
    state.last_paint_at = now_seconds();
    if (state.load_finished)
        state.painted_after_load_finished = true;
}

void on_url_change(void* user_data, char const* text, size_t length)
{
    state_of(user_data).url.assign(text, length);
    fprintf(stderr, "smoke: url %.*s\n", static_cast<int>(length), text);
}

void on_title_change(void* user_data, char const* text, size_t length)
{
    state_of(user_data).title.assign(text, length);
    fprintf(stderr, "smoke: title %.*s\n", static_cast<int>(length), text);
}

void on_load_start(void*, char const* text, size_t length)
{
    fprintf(stderr, "smoke: load start %.*s\n", static_cast<int>(length), text);
}

void on_load_finish(void* user_data, char const* text, size_t length)
{
    state_of(user_data).load_finished = true;
    ++state_of(user_data).loads_finished;
    fprintf(stderr, "smoke: load finish %.*s\n", static_cast<int>(length), text);
}

void on_notice(void*, uint32_t kind, char const* text, size_t length)
{
    fprintf(stderr, "smoke: notice %u: %.*s\n", kind, static_cast<int>(length), text);
}

bool write_ppm(State const& state, char const* path)
{
    FILE* file = fopen(path, "wb");
    if (!file) {
        perror(path);
        return false;
    }
    fprintf(file, "P6\n%u %u\n255\n", state.width, state.height);
    std::vector<uint8_t> row(static_cast<size_t>(state.width) * 3);
    for (uint32_t y = 0; y < state.height; ++y) {
        uint8_t const* in = state.frame.data() + static_cast<size_t>(y) * state.width * 4;
        for (uint32_t x = 0; x < state.width; ++x) {
            row[x * 3 + 0] = in[x * 4 + 2];
            row[x * 3 + 1] = in[x * 4 + 1];
            row[x * 3 + 2] = in[x * 4 + 0];
        }
        fwrite(row.data(), 1, row.size(), file);
    }
    return fclose(file) == 0;
}

// How many distinct colors a sample of the frame has: 1 means a blank page.
size_t sampled_color_count(State const& state)
{
    std::vector<uint32_t> colors;
    for (uint32_t y = 0; y < state.height; y += 7) {
        for (uint32_t x = 0; x < state.width; x += 7) {
            uint8_t const* p = state.frame.data() + (static_cast<size_t>(y) * state.width + x) * 4;
            uint32_t color = p[0] | (p[1] << 8) | (static_cast<uint32_t>(p[2]) << 16);
            bool seen = false;
            for (auto c : colors) {
                if (c == color) {
                    seen = true;
                    break;
                }
            }
            if (!seen && colors.size() < 4096)
                colors.push_back(color);
        }
    }
    return colors.size();
}

std::string executable_directory()
{
    char buffer[PATH_MAX];
    auto length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length <= 0)
        return ".";
    buffer[length] = '\0';
    std::string path { buffer };
    auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string { "." } : path.substr(0, slash);
}

bool is_directory(std::string const& path)
{
    return access((path + "/.").c_str(), F_OK) == 0;
}

int usage()
{
    fprintf(stderr, "usage: violet-webview-smoke [--prefix DIR] [--resources DIR] [--libexec DIR] [--data-dir DIR] [--size WxH] [--dpr R] [--timeout S] [--settle MS] [--gpu] [--action A]... URL OUT.ppm\n");
    return 1;
}

}

int main(int argc, char** argv)
{
    std::string prefix = executable_directory() + "/..";
    std::string resources;
    std::string libexec;
    std::string data_dir;
    uint32_t width = 720;
    uint32_t height = 1280;
    float dpr = 2.0f;
    double timeout = 60;
    double settle = 1.0;
    uint32_t flags = 0;
    std::vector<char const*> positional;
    std::vector<std::string> actions;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&]() -> char const* { return i + 1 < argc ? argv[++i] : nullptr; };
        char const* v = nullptr;
        if (arg == "--prefix" && (v = value()))
            prefix = v;
        else if (arg == "--resources" && (v = value()))
            resources = v;
        else if (arg == "--libexec" && (v = value()))
            libexec = v;
        else if (arg == "--data-dir" && (v = value()))
            data_dir = v;
        else if (arg == "--size" && (v = value())) {
            if (sscanf(v, "%ux%u", &width, &height) != 2 || width == 0 || height == 0)
                return usage();
        } else if (arg == "--dpr" && (v = value()))
            dpr = static_cast<float>(atof(v));
        else if (arg == "--timeout" && (v = value()))
            timeout = atof(v);
        else if (arg == "--settle" && (v = value()))
            settle = atof(v) / 1000.0;
        else if (arg == "--action" && (v = value()))
            actions.push_back(v);
        else if (arg == "--gpu")
            flags |= VIOLET_WEBVIEW_FLAG_ALLOW_GPU;
        else if (!arg.empty() && arg[0] == '-')
            return usage();
        else
            positional.push_back(argv[i]);
    }
    if (positional.size() != 2)
        return usage();

    if (resources.empty())
        resources = is_directory(prefix + "/res") ? prefix + "/res" : prefix + "/share/Lagom";
    if (libexec.empty())
        libexec = prefix + "/libexec";
    if (data_dir.empty()) {
        char pattern[] = "/tmp/violet-webview-smoke-XXXXXX";
        if (!mkdtemp(pattern)) {
            perror("mkdtemp");
            return 1;
        }
        data_dir = pattern;
    }
    fprintf(stderr, "smoke: resources %s, libexec %s, data %s\n", resources.c_str(), libexec.c_str(), data_dir.c_str());

    VioletWebViewConfig config {};
    config.struct_size = sizeof(config);
    config.flags = flags | VIOLET_WEBVIEW_FLAG_DISABLE_CONTENT_BLOCKER;
    config.resource_dir = resources.c_str();
    config.libexec_dir = libexec.c_str();
    config.data_dir = data_dir.c_str();
    if (violet_webview_init_ex(&config) != 0) {
        fprintf(stderr, "smoke: violet_webview_init_ex failed\n");
        return 1;
    }

    State state;
    VioletWebViewCallbacks callbacks {};
    callbacks.user_data = &state;
    callbacks.on_paint = on_paint;
    callbacks.on_url_change = on_url_change;
    callbacks.on_title_change = on_title_change;
    callbacks.on_load_start = on_load_start;
    callbacks.on_load_finish = on_load_finish;

    VioletWebView* view = violet_webview_create(width, height, dpr, callbacks);
    if (!view) {
        fprintf(stderr, "smoke: violet_webview_create failed\n");
        return 1;
    }
    violet_webview_set_notice_callback(view, on_notice);

    char const* url = positional[0];
    violet_webview_load(view, url, strlen(url));

    double started = now_seconds();
    bool timed_out = false;
    while (true) {
        violet_webview_pump(50);
        double now = now_seconds();
        if (state.painted_after_load_finished && now - state.last_paint_at >= settle)
            break;
        if (now - started > timeout) {
            timed_out = true;
            break;
        }
    }

    // Pumps until `done` holds and no frame came for `settle` seconds, or `limit` seconds passed. Returns whether
    // `done` held.
    auto pump_until = [&](auto done, double limit) {
        double begin = now_seconds();
        while (true) {
            violet_webview_pump(50);
            double t = now_seconds();
            if (done() && t - state.last_paint_at >= settle)
                return true;
            if (t - begin > limit)
                return done();
        }
    };

    int action_status = 0;
    for (auto const& action : actions) {
        if (timed_out || state.frame.empty())
            break;
        auto colon = action.find(':');
        auto kind = action.substr(0, colon);
        auto argument = colon == std::string::npos ? std::string {} : action.substr(colon + 1);
        if (kind == "shot") {
            if (write_ppm(state, argument.c_str()))
                fprintf(stderr, "smoke: action shot: wrote %s (%zu sampled colors)\n", argument.c_str(), sampled_color_count(state));
        } else if (kind == "scroll") {
            int dy = atoi(argument.c_str());
            unsigned paints_before = state.paints;
            violet_webview_scroll(view, static_cast<int32_t>(width / 2), static_cast<int32_t>(height / 2), 0, dy);
            bool ok = pump_until([&] { return state.paints > paints_before; }, 10);
            fprintf(stderr, "smoke: action scroll %d: %s (%u new paints)\n", dy, ok ? "repainted" : "NO new frame", state.paints - paints_before);
            if (!ok)
                action_status = 3;
        } else if (kind == "click") {
            int x = 0, y = 0;
            if (sscanf(argument.c_str(), "%d,%d", &x, &y) != 2)
                return usage();
            std::string url_before = state.url;
            unsigned loads_before = state.loads_finished;
            state.load_finished = false;
            state.painted_after_load_finished = false;
            violet_webview_mouse_move(view, x, y);
            violet_webview_mouse_down(view, x, y);
            violet_webview_pump(0);
            violet_webview_mouse_up(view, x, y);
            bool navigated = pump_until([&] { return state.url != url_before && state.loads_finished > loads_before && state.painted_after_load_finished; }, 15);
            fprintf(stderr, "smoke: action click %d,%d: %s (url %s)\n", x, y, navigated ? "navigated" : "NO navigation", state.url.c_str());
            if (!navigated)
                action_status = 3;
        } else if (kind == "wait") {
            double end = now_seconds() + atof(argument.c_str()) / 1000.0;
            while (now_seconds() < end)
                violet_webview_pump(50);
        } else {
            fprintf(stderr, "smoke: unknown action %s\n", action.c_str());
            return usage();
        }
    }

    int status = 0;
    if (state.frame.empty()) {
        fprintf(stderr, "smoke: no frame after %.1f s (load %s)\n", now_seconds() - started, state.load_finished ? "finished" : "did not finish");
        status = 1;
    } else {
        if (!write_ppm(state, positional[1]))
            status = 1;
        else
            fprintf(stderr, "smoke: wrote %ux%u frame (%u paints, %zu sampled colors) to %s after %.1f s%s\n",
                state.width, state.height, state.paints, sampled_color_count(state), positional[1], now_seconds() - started,
                timed_out ? " (timed out)" : "");
        if (status == 0 && timed_out)
            status = 2;
    }
    printf("title=%s\nurl=%s\n", state.title.c_str(), state.url.c_str());
    if (status == 0 && action_status != 0)
        status = action_status;

    violet_webview_destroy(view);
    violet_webview_shutdown();
    return status;
}
