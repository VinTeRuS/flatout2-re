// Live debug console (FO2RE_DBG=<prefix>): a thread reads commands from the FIFO <prefix>.cmd and appends the answers to
// <prefix>.out, each answer closed by a line "<<done>>". tools/dbg.sh wraps this. It lets a running game be inspected
// and driven (guest memory, the Lua call stack and tables, keys, clicks, screenshots) without restarting it or gdb.
#include <algorithm>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>
#include <thread>

#include <SDL2/SDL.h>

#include "guest.h"

namespace native {

void InjectKey(SDL_Scancode sc, bool down);
void DebugClick(int x, int y);
std::string DebugTexture(uint32_t guest);
void DebugDrawShot(int n);
std::string ArenaUsage();

namespace {

FILE* g_out = nullptr;

bool Safe(uint32_t a, void* buf, size_t n) {
    iovec local{buf, n}, remote{reinterpret_cast<void*>(uintptr_t(kGuestBase) + a), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == ssize_t(n);
}
uint32_t U32(uint32_t a) {
    uint32_t v = 0;
    Safe(a, &v, 4);
    return v;
}
int32_t I32(uint32_t a) { return int32_t(U32(a)); }
std::string CStr(uint32_t a, size_t max = 60) {
    std::string s;
    for (size_t i = 0; i < max; ++i) {
        char ch = 0;
        if (!Safe(a + uint32_t(i), &ch, 1) || !ch) break;
        s += (ch >= 32 && ch < 127) ? ch : '?';
    }
    return s;
}

void Run(const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd == "u32") {
        uint32_t a = 0, n = 1;
        in >> std::hex >> a;
        in >> std::dec >> n;
        for (uint32_t i = 0; i < n; ++i) fprintf(g_out, "%08x: %08x\n", a + 4 * i, U32(a + 4 * i));
    } else if (cmd == "mem") {
        uint32_t a = 0, n = 64;
        in >> std::hex >> a >> std::dec >> n;
        for (uint32_t o = 0; o < n; o += 16) {
            fprintf(g_out, "%08x:", a + o);
            for (uint32_t i = 0; i < 16 && o + i < n; ++i) {
                uint8_t b = 0;
                Safe(a + o + i, &b, 1);
                fprintf(g_out, " %02x", b);
            }
            fprintf(g_out, "\n");
        }
    } else if (cmd == "str") {
        uint32_t a = 0;
        in >> std::hex >> a;
        fprintf(g_out, "%s\n", CStr(a, 200).c_str());
    } else if (cmd == "key") {
        std::string name;
        in >> name;
        // key NAME[+NAME...] [MS]: hold the keys together for MS; '_' stands for a space ("Left_Ctrl")
        std::vector<SDL_Scancode> scs;
        std::stringstream parts(name);
        for (std::string part; std::getline(parts, part, '+');) {
            for (char& ch : part) if (ch == '_') ch = ' ';
            scs.push_back(SDL_GetScancodeFromName(part.c_str()));
        }
        if (std::find(scs.begin(), scs.end(), SDL_SCANCODE_UNKNOWN) != scs.end()) {
            fprintf(g_out, "unknown key '%s'\n", name.c_str());
        } else {
            int ms = 150;  // hold time
            in >> ms;
            // Released from another thread, so a screenshot can be taken while the keys are held.
            for (SDL_Scancode sc : scs) InjectKey(sc, true);
            std::thread([scs, ms] {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms > 0 ? ms : 150));
                for (SDL_Scancode sc : scs) InjectKey(sc, false);
            }).detach();
            fprintf(g_out, "pressed %s\n", name.c_str());
        }
    } else if (cmd == "pad") {  // pad attach | pad detach | pad a AXIS VALUE | pad b BUTTON 0/1: a virtual SDL game controller
        static int vj = -1;
        std::string sub;
        int i = 0, v = 0;
        in >> sub >> i >> v;
        if (sub == "attach") {
            vj = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX,
                                           SDL_CONTROLLER_BUTTON_MAX, 0);
            if (g_out) fprintf(g_out, "virtual pad %d: %s\n", vj, vj >= 0 && SDL_IsGameController(vj) ? "game controller" : SDL_GetError());
        } else if (sub == "detach") {
            if (g_out) fprintf(g_out, "detach -> %d\n", SDL_JoystickDetachVirtual(vj >= 0 ? vj : 0));
        } else {
            static SDL_Joystick* j = nullptr;
            if (!j || !SDL_JoystickGetAttached(j)) j = SDL_JoystickOpen(vj >= 0 ? vj : 0);
            int r = sub == "a" ? SDL_JoystickSetVirtualAxis(j, i, int16_t(v)) : SDL_JoystickSetVirtualButton(j, i, uint8_t(v));
            fprintf(g_out, "pad %s %d %d -> %d\n", sub.c_str(), i, v, r);
        }
    } else if (cmd == "click") {
        int x = 0, y = 0;
        in >> x >> y;
        DebugClick(x, y);
        fprintf(g_out, "clicked %d %d\n", x, y);
    } else if (cmd == "shot") {
        unlink("shot_now.ppm");
        FILE* f = fopen("shot_now", "w");
        if (f) fclose(f);
        for (int i = 0; i < 100 && access("shot_now.ppm", F_OK) != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        fprintf(g_out, "%s\n", access("shot_now.ppm", F_OK) == 0 ? "shot_now.ppm written" : "no screenshot");
    } else if (cmd == "trace") {  // trace MS: every import/D3D call for MS milliseconds goes to fo2-native.log
        int ms = 100;
        in >> ms;
        g_trace_until_ns = uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()) + uint64_t(ms) * 1000000ull;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms + 50));
        fprintf(g_out, "traced %d ms\n", ms);
    } else if (cmd == "fn") {  // fn add A... | fn dump | fn reset | fn clear
        std::string sub;
        in >> sub;
        if (sub == "add") { 
            uint32_t a;
            while (in >> std::hex >> a) TraceAdd(a);
            fprintf(g_out, "ok\n");
        } else if (sub == "watch") {  // fn watch FUNC ADDR: record the dword at ADDR whenever FUNC is called
            uint32_t f = 0, a = 0;
            in >> std::hex >> f >> a;
            TraceWatch(f, a);
            fprintf(g_out, "ok\n");
        } else if (sub == "log") {  // fn log FUNC...: every call of FUNC is appended to fnlog.txt
            uint32_t a;
            while (in >> std::hex >> a) TraceLog(a);
            fprintf(g_out, "ok\n");
        } else if (sub == "clear") {
            TraceClear();
            fprintf(g_out, "cleared\n");
        } else {
            fprintf(g_out, "%s", TraceDump(sub == "reset").c_str());
        }
    } else if (cmd == "tex") {  // tex ADDR: texture level 0 statistics
        uint32_t a = 0;
        in >> std::hex >> a;
        fprintf(g_out, "%s", DebugTexture(a).c_str());
    } else if (cmd == "drawshot") {  // drawshot N: picture right after the N-th draw call of a frame -> shot_draw.ppm
        int n = 0;
        in >> n;
        DebugDrawShot(n);
        for (int i = 0; i < 100 && access("shot_draw.ppm", F_OK) != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        fprintf(g_out, "%s\n", access("shot_draw.ppm", F_OK) == 0 ? "shot_draw.ppm written" : "no screenshot");
    } else if (cmd == "heap") {
        fprintf(g_out, "arena %s\n", ArenaUsage().c_str());
        if (FILE* f = fopen("/proc/self/status", "r")) {
            char l[128];
            while (fgets(l, sizeof l, f)) if (!strncmp(l, "VmRSS", 5) || !strncmp(l, "VmSize", 6)) fputs(l, g_out);
            fclose(f);
        }
    } else if (cmd == "mouse") {  // mouse X Y [click]: the engine's cursor to client coordinates (needs FO2RE_MOUSE_STEP)
        int x = 0, y = 0;
        std::string how;
        in >> std::dec >> x >> y >> how;
        DebugMouse(x, y, how == "click");
        fprintf(g_out, "ok\n");
    } else if (cmd == "blocks") {
        fprintf(g_out, "%s", ArenaBlocks().c_str());
    } else if (cmd == "ping") {
        fprintf(g_out, "pong\n");
    } else {
        fprintf(g_out, "commands: u32 A [N] | mem A N | str A | key NAME | click X Y | shot | trace MS | tex A | fn add A.. / dump / reset / clear | ping\n");
    }
}

void Loop(std::string prefix) {
    std::string cmd_path = prefix + ".cmd", out_path = prefix + ".out";
    unlink(cmd_path.c_str());
    mkfifo(cmd_path.c_str(), 0666);
    for (;;) {
        FILE* in = fopen(cmd_path.c_str(), "r");  // blocks until a client writes
        if (!in) return;
        char line[512];
        while (fgets(line, sizeof line, in)) {
            g_out = fopen(out_path.c_str(), "a");
            if (!g_out) continue;
            std::string l(line);
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            Run(l);
            fprintf(g_out, "<<done>>\n");
            fclose(g_out);
        }
        fclose(in);
    }
}

}  // namespace

void StartDebugConsole() {
    if (const char* fl = getenv("FO2RE_FNLOG")) {  // hex guest function addresses: every call goes to fnlog.txt
        std::istringstream in(fl);
        uint32_t a;
        while (in >> std::hex >> a) TraceLog(a);
    }
    const char* p = getenv("FO2RE_DBG");
    if (!p || !*p) return;
    std::thread(Loop, std::string(p)).detach();
    Log("debug console on %s.cmd / %s.out", p, p);
}

}  // namespace native
