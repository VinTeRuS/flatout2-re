// mod.bfs for the online room screens. Nothing of the game is shipped: at start-up the host reads multiplayermenu.bed from the
// player's own archives, appends one dofile line, adds our own script (room_script.cpp) and writes both into a private
// archive in the data dir. The game gets it through a synthetic `patch` list (original list + mod.bfs); the player's
// game folder is never touched (HostPath asks RoomModHostPath).
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bfs.h"
#include "guest.h"

namespace native {

extern const int kRoomScriptVersion;
extern const char* const kRoomScript;

namespace {
std::string g_mod_path, g_patch_path;  // empty: not served
bool Slurp(const std::string& p, std::string* out) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    char b[4096];
    size_t n;
    out->clear();
    while ((n = fread(b, 1, sizeof b, f)) > 0) out->append(b, n);
    fclose(f);
    return true;
}
bool Spit(const std::string& p, const std::string& s) {
    FILE* f = fopen(p.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
    return fclose(f) == 0 && ok;
}
uint32_t Fnv(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) h = (h ^ c) * 16777619u;
    return h;
}
}  // namespace

void RoomModInit() {
    if (SettingInt("room_mod", 1) == 0 || !g_game_dir) return;
    std::string dir = g_game_dir;
    std::string patch;
    if (!Slurp(dir + "/patch", &patch)) {
        Log("room mod: no patch list in the game folder, skipped");
        return;
    }
    std::string mod = DataPath("fo2re_mod.bfs"), plist = DataPath("fo2re_patch"), ver = DataPath("fo2re_mod.ver");
    char stamp[96];
    snprintf(stamp, sizeof stamp, "%d %08x", kRoomScriptVersion, Fnv(patch + kRoomScript));
    std::string have;
    struct stat st;
    if (!(Slurp(ver, &have) && have == stamp && stat(mod.c_str(), &st) == 0 && stat(plist.c_str(), &st) == 0)) {
        std::vector<uint8_t> lg;
        if (!BfsRead("data/scripts/multiplayermenu.bed", lg)) {
            Log("room mod: multiplayermenu.bed not found in the archives, skipped");
            return;
        }
        std::string text(lg.begin(), lg.end());
        if (text.find("menu_multiplayer.create") == std::string::npos || text.find("fo2re_room") != std::string::npos) {
            Log("room mod: multiplayermenu.bed has an unexpected shape, skipped");
            return;
        }
        text += "\r\ndofile(\"data/scripts/fo2re_room.bed\")\r\n";
        std::vector<std::pair<std::string, std::string>> files = {
            {"data/scripts/multiplayermenu.bed", text}, {"data/scripts/fo2re_room.bed", kRoomScript}};
        std::string list = patch;
        while (!list.empty() && (list.back() == '\n' || list.back() == '\r' || list.back() == ' ')) list.pop_back();
        list += "\r\nmod.bfs";
        if (!BfsWrite(mod, files) || !Spit(plist, list) || !Spit(ver, stamp)) {
            Log("room mod: cannot write %s, skipped", mod.c_str());
            return;
        }
        Log("room mod: generated %s", mod.c_str());
    }
    g_mod_path = mod;
    g_patch_path = plist;
}

// The host path serving the game's `patch` / `mod.bfs`, or "" for every other file.
std::string RoomModHostPath(const std::string& rest) {
    if (g_mod_path.empty()) return "";
    if (strcasecmp(rest.c_str(), "\\patch") == 0) return g_patch_path;
    if (strcasecmp(rest.c_str(), "\\mod.bfs") == 0) return g_mod_path;
    return "";
}

}  // namespace native
