// SPDX-License-Identifier: GPL-3.0-only
// MeshZero: a Meshtastic client for the M5Stack CardputerZero.

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>

#include <unistd.h>

#include "common/util.h"
#include "lvgl.h"
#include "ui/app.h"
#include "ui/display.h"
#include "ui/keys.h"
#include "ui/mesh.h"

using namespace mz;

namespace {

volatile sig_atomic_t g_signal = 0;

void on_signal(int)
{
    g_signal = 1;
}

uint32_t tick_cb()
{
    return static_cast<uint32_t>(now_ms());
}

void usage()
{
    printf("MeshZero %s - Meshtastic client for the CardputerZero\n\n"
           "  meshzero [options]\n\n"
           "  --host HOST[:PORT]   API endpoint to connect to (default 127.0.0.1:4403)\n"
           "  --display KIND       fbdev, sdl or headless (default: fbdev on the device)\n"
           "  --fb PATH            framebuffer device (default: the built-in LCD)\n"
           "  --zoom N             SDL window scale (default 3)\n"
           "  --script FILE        headless automation, one command per line:\n"
           "                         wait MS              run for that long\n"
           "                         wait-sync [MS]       run until the radio is synced (default 30000)\n"
           "                         key NAME...          press keys; NAME*N presses one N times\n"
           "                         type TEXT            type text\n"
           "                         shot FILE.png        save a screenshot\n"
           "                         stats-reset          start counting redrawn pixels from zero\n"
           "                         expect-flush-max N   fail when more than N pixels were redrawn\n"
           "                                              since the last stats-reset\n"
           "                         quit\n"
           "  --version\n",
           MESHZERO_VERSION);
}

// Runs the main loop for the given time; returns false when asked to stop.
bool pump(App& app, Mesh& mesh, Keypad* keypad, uint64_t duration_ms)
{
    const uint64_t until = now_ms() + duration_ms;
    std::deque<Key> keys;
    do {
        mesh.poll();
        if (keypad) keypad->poll(keys);
        display_poll_keys(keys);
        while (!keys.empty()) {
            const Key k = keys.front();
            keys.pop_front();
            app.handle_key(k);
        }
        app.tick();
        const uint32_t idle = lv_timer_handler();
        if (g_signal || app.quit_requested() || display_quit_requested()) return false;
        usleep((idle < 5 ? 5 : idle > 20 ? 20 : idle) * 1000);
    } while (now_ms() < until);
    return true;
}

int run_script(const std::string& path, App& app, Mesh& mesh)
{
    std::ifstream in(path);
    if (!in) {
        fprintf(stderr, "meshzero: cannot read script %s\n", path.c_str());
        return 2;
    }
    int rc = 0;  // a failed check does not stop the run, so every budget gets reported
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string cmd;
        ss >> cmd;
        std::string arg;
        std::getline(ss, arg);
        arg = trim(arg);
        if (cmd == "wait") {
            if (!pump(app, mesh, nullptr, static_cast<uint64_t>(atoi(arg.c_str())))) return 0;
        } else if (cmd == "wait-sync") {
            const uint64_t limit = arg.empty() ? 30000 : static_cast<uint64_t>(atoi(arg.c_str()));
            const uint64_t until = now_ms() + limit;
            while (!mesh.ready()) {
                if (now_ms() >= until) {
                    fprintf(stderr, "meshzero: the radio did not sync within %llu ms\n",
                            static_cast<unsigned long long>(limit));
                    return 1;
                }
                if (!pump(app, mesh, nullptr, 50)) return 0;
            }
        } else if (cmd == "key") {
            std::istringstream names(arg);
            std::string name;
            while (names >> name) {
                // "down*40" presses the key forty times.
                int count         = 1;
                const size_t star = name.find('*');
                if (star != std::string::npos && star > 0) {
                    count = atoi(name.substr(star + 1).c_str());
                    name  = name.substr(0, star);
                }
                Key key;
                if (count < 1 || !key_from_name(name, key)) {
                    fprintf(stderr, "meshzero: unknown key '%s'\n", name.c_str());
                    return 2;
                }
                for (int n = 0; n < count; ++n) {
                    app.handle_key(key);
                    pump(app, mesh, nullptr, 30);
                }
            }
        } else if (cmd == "stats-reset") {
            pump(app, mesh, nullptr, 60);  // let what is already queued be drawn first
            display_stats_reset();
        } else if (cmd == "expect-flush-max") {
            pump(app, mesh, nullptr, 60);
            const DisplayStats stats = display_stats();
            const uint64_t limit     = strtoull(arg.c_str(), nullptr, 10);
            const bool ok            = stats.pixels <= limit;
            fprintf(ok ? stdout : stderr, "meshzero: %s: flushed %llu px in %llu areas, limit %llu px\n",
                    ok ? "flush budget ok" : "flush budget exceeded", static_cast<unsigned long long>(stats.pixels),
                    static_cast<unsigned long long>(stats.flushes), static_cast<unsigned long long>(limit));
            fflush(stdout);
            if (!ok) rc = 1;
        } else if (cmd == "type") {
            for (const char c : arg) {
                Key key;
                key.k  = K::Char;
                key.ch = static_cast<uint8_t>(c);
                app.handle_key(key);
            }
            pump(app, mesh, nullptr, 30);
        } else if (cmd == "shot") {
            pump(app, mesh, nullptr, 60);
            if (!display_screenshot(arg)) {
                fprintf(stderr, "meshzero: screenshot %s failed\n", arg.c_str());
                return 2;
            }
        } else if (cmd == "quit") {
            return rc;
        } else {
            fprintf(stderr, "meshzero: unknown script command '%s'\n", cmd.c_str());
            return 2;
        }
    }
    return rc;
}

}  // namespace

int main(int argc, char** argv)
{
    std::string host = "127.0.0.1";
    int port         = kDefaultApiPort;
    std::string script;
    DisplayOptions display;

    if (const char* env = getenv("MESHZERO_HOST"); env && env[0]) host = env;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto next     = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--host") {
            host = next();
        } else if (a == "--display") {
            const std::string kind = next();
            display.kind = kind == "sdl" ? DisplayKind::Sdl : kind == "headless" ? DisplayKind::Headless : DisplayKind::Fbdev;
        } else if (a == "--fb") {
            display.fb_device = next();
        } else if (a == "--zoom") {
            display.zoom = atoi(next().c_str());
        } else if (a == "--script") {
            script       = next();
            display.kind = DisplayKind::Headless;
        } else if (a == "--version") {
            printf("%s\n", MESHZERO_VERSION);
            return 0;
        } else {
            usage();
            return a == "--help" || a == "-h" ? 0 : 2;
        }
    }
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos) {
        port = atoi(host.substr(colon + 1).c_str());
        host = host.substr(0, colon);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    lv_init();
    lv_tick_set_cb(tick_cb);
    if (!display_init(display)) {
        fprintf(stderr, "meshzero: could not initialise the display\n");
        return 1;
    }

    int rc = 0;
    {
        Mesh mesh;
        mesh.configure(host, static_cast<uint16_t>(port));
        App app(mesh);
        app.start();

        if (!script.empty()) {
            rc = run_script(script, app, mesh);
        } else {
            Keypad keypad;
            const bool device_keys = display_kind() == DisplayKind::Fbdev;
            if (device_keys && !keypad.open_default()) fprintf(stderr, "meshzero: no keyboard found\n");
            while (pump(app, mesh, device_keys ? &keypad : nullptr, 1000)) {
            }
        }
    }
    display_shutdown();
    return rc;
}
