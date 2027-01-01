// DirectInput 8 (ANSI interfaces) for the native host, on SDL input state.
//
// The engine's core::ControllerSystemDirectInput gets IDirectInput8A from CoCreateInstance, enumerates all attached
// devices and turns each into a controller: EnumObjects lists its buttons and axes, SetDataFormat installs a format
// with one dword per object, and every frame it calls Acquire, Poll and GetDeviceState. The system keyboard and
// mouse must show up here: the game's PhysicalController for keyboard/mouse is only bound once they are announced.
//
// Guest objects are 16-byte blocks: [0] guest vtable (import thunks), [4] index into g_devices (0 = the
// IDirectInput8A object itself).
#include <SDL2/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

#include <sys/stat.h>
#include <string>
#include <vector>

#include "win.h"

namespace native {

std::vector<uint8_t> KeyboardDiks();  // input.cpp
bool DikDown(uint8_t dik);
void TakeMouseMotion(int32_t* dx, int32_t* dy, int32_t* dz);
SDL_GameController* GamepadSlot(uint32_t index);
void RumblePlayerOne(SDL_GameController* pad, uint16_t low, uint16_t high, uint32_t ms);
bool GameUiActive();                                   // d3d9.cpp
void InjectKey(SDL_Scancode sc, bool down);            // input.cpp
uint32_t MouseButtonMask();

namespace {

constexpr uint32_t kDI_OK = 0, kDIERR_Unsupported = 0x80004001u, kDIERR_DeviceNotReg = 0x80040154u,
                   kDIERR_ObjectNotFound = 0x80070002u, kE_NoInterface = 0x80004002u, kE_Pointer = 0x80004003u;

// DIDFT_* object type bits.
constexpr uint32_t kRelAxis = 0x01, kAbsAxis = 0x02, kAxis = 0x03, kPshButton = 0x04, kButton = 0x0c, kPov = 0x10,
                   kAnyInstance = 0x00ffff00u;
constexpr uint32_t kAspectPosition = 0x100;  // DIDOI_ASPECTPOSITION

struct Guid {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
    bool operator==(const Guid& o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
};
constexpr Guid kSysMouse = {0x6f1d2b60, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kSysKeyboard = {0x6f1d2b61, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kXAxis = {0xa36d02e0, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kYAxis = {0xa36d02e1, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kZAxis = {0xa36d02e2, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kRxAxis = {0xa36d02f4, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kRyAxis = {0xa36d02f5, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kRzAxis = {0xa36d02e3, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kPovGuid = {0xa36d02f2, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kButtonGuid = {0xa36d02f0, 0xc9f3, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr Guid kKeyGuid = {0x55728220, 0xd33c, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
// {25e609e4-b259-11cf-bfc7-444553540000} CLSID_DirectInput8
constexpr Guid kClsidDirectInput8 = {0x25e609e4, 0xb259, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

struct Object {
    Guid guid;
    uint32_t type;     // DIDFT_* | instance << 8
    uint32_t ofs;      // offset in the device's default data format
    uint32_t flags;    // DIDOI_*
    std::string name;
    uint8_t dik;       // keyboard: key code
};

enum class Kind { Keyboard, Mouse, Pad };

struct Device {
    Kind kind;
    Guid guid;
    uint32_t dev_type;  // DI8DEVTYPE_* | subtype << 8
    const char* name;
    std::vector<Object> objects;
    // Installed data format: object index -> offset in the application's buffer, or -1.
    std::vector<int32_t> format_ofs;
    uint32_t data_size = 0;
    bool acquired = false;
    uint32_t slot = 0;                         // pad: XInput slot (gamepad.cpp)
    int32_t range_min = 0, range_max = 65535;  // pad: DIPROP_RANGE of all axes
    uint32_t deadzone = 1000;                  // pad: DIPROP_DEADZONE, 0..10000
};

const char* KeyName(uint8_t dik) {
    static const struct {
        uint8_t dik;
        const char* name;
    } kNames[] = {
        {0x01, "Esc"}, {0x0c, "-"}, {0x0d, "="}, {0x0e, "Backspace"}, {0x0f, "Tab"}, {0x1a, "["}, {0x1b, "]"},
        {0x1c, "Enter"}, {0x1d, "Ctrl"}, {0x27, ";"}, {0x28, "'"}, {0x29, "`"}, {0x2a, "Shift"}, {0x2b, "\\"},
        {0x33, ","}, {0x34, "."}, {0x35, "/"}, {0x36, "Right Shift"}, {0x37, "Num *"}, {0x38, "Alt"},
        {0x39, "Space"}, {0x3a, "Caps Lock"}, {0x45, "Num Lock"}, {0x46, "Scroll Lock"}, {0x47, "Num 7"},
        {0x48, "Num 8"}, {0x49, "Num 9"}, {0x4a, "Num -"}, {0x4b, "Num 4"}, {0x4c, "Num 5"}, {0x4d, "Num 6"},
        {0x4e, "Num +"}, {0x4f, "Num 1"}, {0x50, "Num 2"}, {0x51, "Num 3"}, {0x52, "Num 0"}, {0x53, "Num Del"},
        {0x57, "F11"}, {0x58, "F12"}, {0x9c, "Num Enter"}, {0x9d, "Right Ctrl"}, {0xb5, "Num /"},
        {0xb8, "Right Alt"}, {0xc5, "Pause"}, {0xc7, "Home"}, {0xc8, "Up"}, {0xc9, "Page Up"}, {0xcb, "Left"},
        {0xcd, "Right"}, {0xcf, "End"}, {0xd0, "Down"}, {0xd1, "Page Down"}, {0xd2, "Insert"}, {0xd3, "Delete"},
    };
    for (const auto& n : kNames) {
        if (n.dik == dik) return n.name;
    }
    static char buf[256][8];
    char* b = buf[dik];
    if (dik >= 0x02 && dik <= 0x0b) snprintf(b, 8, "%d", (dik - 1) % 10);
    else if (dik >= 0x3b && dik <= 0x44) snprintf(b, 8, "F%d", dik - 0x3a);
    else {
        static const char kRows[] = "QWERTYUIOP\0\0\0\0ASDFGHJKL\0\0\0\0\0ZXCVBNM";
        uint8_t i = uint8_t(dik - 0x10);
        if (dik >= 0x10 && i < sizeof(kRows) && kRows[i]) snprintf(b, 8, "%c", kRows[i]);
        else snprintf(b, 8, "Key %02x", dik);
    }
    return b;
}

Device MakeKeyboard() {
    Device d{Kind::Keyboard, kSysKeyboard, 0x13 | 4 << 8, "Keyboard", {}, {}};  // DI8DEVTYPE_KEYBOARD, PCENH
    for (uint8_t dik : KeyboardDiks()) {
        d.objects.push_back({kKeyGuid, kPshButton | uint32_t(dik) << 8, dik, 0, KeyName(dik), dik});
    }
    return d;
}

Device MakeMouse() {
    Device d{Kind::Mouse, kSysMouse, 0x12 | 2 << 8, "Mouse", {}, {}};  // DI8DEVTYPE_MOUSE, TRADITIONAL
    d.objects.push_back({kXAxis, kRelAxis | 0 << 8, 0, kAspectPosition, "X-axis", 0});
    d.objects.push_back({kYAxis, kRelAxis | 1 << 8, 4, kAspectPosition, "Y-axis", 0});
    d.objects.push_back({kZAxis, kRelAxis | 2 << 8, 8, kAspectPosition, "Wheel", 0});
    for (uint32_t i = 0; i < 5; ++i) {
        d.objects.push_back({kButtonGuid, kPshButton | (3 + i) << 8, 12 + i, 0, "Button " + std::to_string(i), 0});
    }
    return d;
}

// A game controller as Windows' driver for Xbox pads shows it (buttons A B X Y LB RB Back Start LS RS, the d-pad as
// POV 0, sticks on X/Y and Rx/Ry), except that the triggers get an axis each (Z left, Rz right), resting at the centre
// and going positive when pressed, so gas and brake can be held together.
constexpr uint32_t kPadOfsPov = 32, kPadOfsButtons = 48;
Device MakePad(uint32_t slot) {
    Guid g = {0xf02e0000u + slot, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    Device d{Kind::Pad, g, 0x15 | 2 << 8, "Gamepad", {}, {}};  // DI8DEVTYPE_GAMEPAD, STANDARD
    d.slot = slot;
    const struct { Guid g; const char* n; } axes[] = {{kXAxis, "X Axis"}, {kYAxis, "Y Axis"}, {kZAxis, "Z Axis"},
                                                     {kRxAxis, "X Rotation"}, {kRyAxis, "Y Rotation"},
                                                     {kRzAxis, "Z Rotation"}};
    // X and Y are force feedback actuators (DIDFT_FFACTUATOR, DIDOI_FFACTUATOR): the engine only plays effects on
    // a device with FF axes, the host turns them into rumble.
    for (uint32_t i = 0; i < 6; ++i)
        d.objects.push_back({axes[i].g, kAbsAxis | i << 8 | (i < 2 ? 0x01000000u : 0), 4 * i,
                             kAspectPosition | (i < 2 ? 1u : 0), axes[i].n, 0});
    d.objects.push_back({kPovGuid, kPov | 0u << 8, kPadOfsPov, 0, "Hat Switch", 0});
    static const char* const kNames[] = {"A", "B", "X", "Y", "LB", "RB", "Back", "Start", "Left Stick", "Right Stick"};
    for (uint32_t i = 0; i < 10; ++i) d.objects.push_back({kButtonGuid, kPshButton | i << 8, kPadOfsButtons + i, 0, kNames[i], 0});
    return d;
}

// Pad 0 while it is the game's controller: the keyboard's default keys (the touch controls on Android)
// move its axes and buttons, so the pad layout of PadDefaults still drives.
double KeyAxis(uint32_t i) {
    switch (i) {
        case 0: return double(DikDown(0xcd)) - DikDown(0xcb);  // Right / Left: steering
        case 2: return DikDown(0xd0);                          // Down: brake (LT)
        case 5: return DikDown(0xc8);                          // Up: throttle (RT)
        default: return 0;
    }
}
bool KeyButton(uint32_t i) {
    // A nitro (Ctrl), B handbrake (Space), X look back (PgDn), Y reset (R), LB / RB gears (Z / A), LS player list (L).
    // Not Back / camera: the game reads C itself in pad mode too, so it would switch twice. Start stays Esc.
    static const uint8_t kDiks[10] = {0x1d, 0x39, 0xd1, 0x13, 0x2c, 0x1e, 0, 0, 0x26, 0};
    return i < 10 && kDiks[i] && DikDown(kDiks[i]);
}

// Value of pad axis `i` (object order of MakePad) in the device's range, with its dead zone.
int32_t PadAxis(const Device& d, SDL_GameController* p, uint32_t i, bool keys = false) {
    static const SDL_GameControllerAxis kAxes[] = {SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY,
                                                   SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_RIGHTX,
                                                   SDL_CONTROLLER_AXIS_RIGHTY, SDL_CONTROLLER_AXIS_TRIGGERRIGHT};
    const double k = keys ? KeyAxis(i) : 0.0;  // a held key (touch button) wins over the pad
    double v = k != 0.0 ? k : p ? SDL_GameControllerGetAxis(p, kAxes[i]) / 32767.0 : 0.0;  // -1..1, triggers 0..1
    v = std::max(-1.0, std::min(1.0, v));
    const double dz = std::min(d.deadzone, 9999u) / 10000.0;
    v = std::fabs(v) <= dz ? 0.0 : (v - std::copysign(dz, v)) / (1.0 - dz);
    const double mid = (double(d.range_min) + d.range_max) / 2, half = (double(d.range_max) - d.range_min) / 2;
    return int32_t(std::lround(mid + v * half));
}

uint32_t PadPov(SDL_GameController* p) {
    if (!p) return 0xffffffffu;
    const int x = SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) -
                  SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    const int y = SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_DOWN) -
                  SDL_GameControllerGetButton(p, SDL_CONTROLLER_BUTTON_DPAD_UP);
    static const uint32_t kPov[3][3] = {{31500, 0, 4500}, {27000, 0xffffffffu, 9000}, {22500, 18000, 13500}};
    return kPov[y + 1][x + 1];  // hundredths of a degree clockwise from up, centred = -1
}

bool PadButton(SDL_GameController* p, uint32_t i) {
    static const SDL_GameControllerButton kButtons[] = {
        SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
        SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_BACK,
        SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK};
    return p && i < 10 && SDL_GameControllerGetButton(p, kButtons[i]);
}

std::atomic<bool> g_pad_in_game{false};  // the game created a pad device (TouchControls hides its buttons)
// The game drives with pad 0 through its action map (set before the game started). Otherwise a pad attached later
// (the game reads its controller choice once) drives through keyboard keys until the next start.
std::atomic<bool> g_pad_controller{false};
// Pad buttons (DirectInput numbers) pressed in a menu: the game does not see them until released, so A closing the
// pause menu does not fire the nitro too.
uint32_t g_pad_menu_held = 0;
std::recursive_mutex g_mutex;
std::vector<Device*> g_devices;  // index 0: unused (the IDirectInput8A object)
uint32_t g_vtable_di = 0, g_vtable_dev = 0, g_vtable_fx = 0;
std::vector<Device> g_attached;  // devices EnumDevices reports

Device* Dev(uint32_t guest) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return g_devices[R32(guest + 4)];
}

uint32_t NewGuest(uint32_t vtable, Device* d) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    uint32_t g = HeapAlloc(16);
    W32(g, vtable);
    W32(g + 4, uint32_t(g_devices.size()));
    g_devices.push_back(d);
    return g;
}

// DIDEVICEINSTANCEA (580 bytes).
void FillDeviceInstance(uint32_t out, const Device& d) {
    memset(Ptr<void>(out + 4), 0, 576);
    W32(out, 580);
    memcpy(Ptr<void>(out + 4), &d.guid, 16);   // guidInstance
    // guidProduct: HID devices carry {PIDVID-0000-0000-0000-504944564944}; a pad passes for an Xbox 360 controller.
    constexpr Guid kXbox360 = {0x028e045eu, 0, 0, {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'}};
    memcpy(Ptr<void>(out + 20), d.kind == Kind::Pad ? &kXbox360 : &d.guid, 16);
    W32(out + 36, d.dev_type);
    strncpy(Str(out + 40), d.name, 259);   // tszInstanceName
    strncpy(Str(out + 300), d.name, 259);  // tszProductName
}

// DIDEVICEOBJECTINSTANCEA (316 bytes).
void FillObjectInstance(uint32_t out, const Object& o, uint32_t ofs) {
    uint32_t size = R32(out) >= 316 ? 316 : R32(out) ? R32(out) : 316;
    memset(Ptr<void>(out + 4), 0, size - 4);
    W32(out, size);
    memcpy(Ptr<void>(out + 4), &o.guid, 16);
    W32(out + 20, ofs);
    W32(out + 24, o.type);
    W32(out + 28, o.flags);
    strncpy(Str(out + 32), o.name.c_str(), 259);
}

bool TypeMatches(const Object& o, uint32_t filter) {
    // DIDFT_ALL (0) or any of the requested type classes.
    uint32_t classes = filter & 0xff;
    if (classes == 0) return true;
    if ((classes & kAxis) && (o.type & kAxis)) return true;
    if ((classes & kButton) && (o.type & kButton)) return true;
    if ((classes & kPov) && (o.type & kPov)) return true;
    return false;
}

#define M(name) void name(Ctx* c)

// ---- IUnknown ----
M(QueryInterface) {
    W32(Arg(c, 2), 0);
    Return(c, kE_NoInterface, 3);
}
M(AddRef) { Return(c, 1, 1); }
M(Release) { Return(c, 0, 1); }  // objects live for the whole run

// ---- IDirectInput8A ----
// The menus only read the keyboard: there pad 0 presses keys (d-pad / left stick: arrows, A: Enter, B: Esc). Start
// is Esc everywhere (pause while driving; actions 8 and 9 stay unbound so nothing fires twice). Menu keys follow the
// pad's press edges, so a button held into a menu (Start opening the pause menu) does not press again. A pad that is
// not the game's controller also drives with the keyboard's keys (digital steering).
void PadKeys(SDL_GameController* p) {
    auto b = [p](SDL_GameControllerButton x) { return p && SDL_GameControllerGetButton(p, x); };
    auto ax = [p](SDL_GameControllerAxis a) { return p ? int(SDL_GameControllerGetAxis(p, a)) : 0; };
    const int lx = ax(SDL_CONTROLLER_AXIS_LEFTX), ly = ax(SDL_CONTROLLER_AXIS_LEFTY);
    const bool ui = GameUiActive(), keys_drive = !g_pad_controller && !ui;
    struct Menu { bool now; SDL_Scancode key; bool any_time; int button = -1; };
    const Menu menu[] = {
        {b(SDL_CONTROLLER_BUTTON_DPAD_UP) || ly < -16000, SDL_SCANCODE_UP, false},
        {b(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || ly > 16000, SDL_SCANCODE_DOWN, false},
        {b(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || lx < -16000, SDL_SCANCODE_LEFT, false},
        {b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || lx > 16000, SDL_SCANCODE_RIGHT, false},
        {b(SDL_CONTROLLER_BUTTON_A), SDL_SCANCODE_RETURN, false, 0},
        {b(SDL_CONTROLLER_BUTTON_B), SDL_SCANCODE_ESCAPE, false, 1},
        {b(SDL_CONTROLLER_BUTTON_START), SDL_SCANCODE_ESCAPE, true}};
    constexpr int kM = sizeof(menu) / sizeof(menu[0]);
    static bool was[kM], armed[kM];
    bool want[SDL_NUM_SCANCODES] = {};
    g_pad_menu_held = 0;
    for (int i = 0; i < kM; ++i) {
        if (menu[i].now && !was[i] && (ui || menu[i].any_time)) armed[i] = true;
        if (!menu[i].now) armed[i] = false;
        was[i] = menu[i].now;
        if (armed[i] && (ui || menu[i].any_time)) want[menu[i].key] = true;
        if (armed[i] && menu[i].button >= 0) g_pad_menu_held |= 1u << menu[i].button;
    }
    if (keys_drive) {  // the keyboard's default keys (am0...0.dat)
        const struct { bool now; SDL_Scancode key; } drive[] = {
            {ax(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000, SDL_SCANCODE_UP},
            {ax(SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000, SDL_SCANCODE_DOWN},
            {lx < -12000 || b(SDL_CONTROLLER_BUTTON_DPAD_LEFT), SDL_SCANCODE_LEFT},
            {lx > 12000 || b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT), SDL_SCANCODE_RIGHT},
            {b(SDL_CONTROLLER_BUTTON_A) && !(g_pad_menu_held & 1), SDL_SCANCODE_LCTRL},
            {b(SDL_CONTROLLER_BUTTON_B) && !(g_pad_menu_held & 2), SDL_SCANCODE_SPACE},
            {b(SDL_CONTROLLER_BUTTON_X), SDL_SCANCODE_PAGEDOWN},   {b(SDL_CONTROLLER_BUTTON_Y), SDL_SCANCODE_R},
            {b(SDL_CONTROLLER_BUTTON_BACK), SDL_SCANCODE_C},       {b(SDL_CONTROLLER_BUTTON_LEFTSTICK), SDL_SCANCODE_L},
            {b(SDL_CONTROLLER_BUTTON_LEFTSHOULDER), SDL_SCANCODE_Z}, {b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER), SDL_SCANCODE_A}};
        for (const auto& d : drive) want[d.key] |= d.now;
    }
    static bool sent[SDL_NUM_SCANCODES];
    static const SDL_Scancode kUsed[] = {SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
                                         SDL_SCANCODE_RETURN, SDL_SCANCODE_ESCAPE, SDL_SCANCODE_LCTRL, SDL_SCANCODE_SPACE,
                                         SDL_SCANCODE_PAGEDOWN, SDL_SCANCODE_R, SDL_SCANCODE_C, SDL_SCANCODE_L,
                                         SDL_SCANCODE_Z, SDL_SCANCODE_A};
    for (SDL_Scancode k : kUsed) {
        if (want[k] != sent[k]) {
            InjectKey(k, want[k]);
            sent[k] = want[k];
        }
    }
}

// FlatOut 2 on PC binds nothing to a pad until the player remaps every action in Options, and keeps the keyboard as
// the controller. With a pad attached, the port gives it a ready layout (Savegame/am<product guid>.dat, while that is
// missing or still the copy of the keyboard's) and makes it the controller in options.cfg unless one is chosen.
// am*.dat: u16 2, u16 1, u32 sensitivity, dead zone, saturation; 20 x {u32 action, u32 code, u32 kind (0 key, 1 axis,
// 2 button), i16 0, i16 direction (+-10000 for an axis)}. Actions (keyboard default): 0 handbrake (Space), 1 nitro
// (Ctrl), 3 camera (C), 4 look back (PgDn), 5 reset (R), 7 player list (L), 8 Enter, 9 pause (Esc), 10 throttle,
// 11 brake, 12 / 13 steer left / right, 18 / 19 gear down / up.
constexpr char kPadGuidText[] = "444956444950000000000000028e045e";  // the Xbox 360 product guid as the game prints it
void PadDefaults(bool present) {
    if (!g_game_dir) return;
    const std::string dir = std::string(g_game_dir) + "/Savegame/";
    const std::string am = dir + "am" + kPadGuidText + ".dat";
    bool bound = !present;  // without a pad only options.cfg goes back to the keyboard
    if (present) if (std::ifstream f{am, std::ios::binary}) {
        char b[336] = {};
        f.read(b, sizeof b);
        for (int i = 0; i < 20; ++i) bound |= f.gcount() == 336 && b[16 + 16 * i + 8] != 0;
    }
    if (!bound) {
        struct Bind { uint32_t action, code, kind; int16_t zero = 0, dir = 0; };
        const Bind kBinds[20] = {
            {0, 1, 2},  {1, 0, 2},  {2, 0, 0},  {3, 6, 2},  {4, 2, 2},  {5, 3, 2},  {6, 0, 0},
            {7, 8, 2},  {8, 0, 0},  {9, 0, 0},  {10, 5, 1, 0, 10000}, {11, 2, 1, 0, 10000},
            {12, 0, 1, 0, -10000},  {13, 0, 1, 0, 10000}, {14, 0, 0}, {15, 0, 0}, {16, 0, 0}, {17, 0, 0},
            {18, 4, 2}, {19, 5, 2}};
        const uint32_t head[4] = {0x00010002u, 80, 50, 90};
        mkdir(dir.c_str(), 0755);
        std::ofstream f{am, std::ios::binary | std::ios::trunc};
        f.write(reinterpret_cast<const char*>(head), sizeof head);
        f.write(reinterpret_cast<const char*>(kBinds), sizeof kBinds);
        Log("dinput: pad layout written to %s", am.c_str());
    }
    const std::string cfg = dir + "options.cfg";
    std::ifstream in{cfg};
    if (!in) return;
    std::stringstream ss;
    ss << in.rdbuf();
    std::string t = ss.str();
    const std::string zero = "Settings.Control.ControllerGuid = \"00000000000000000000000000000000\"";
    const std::string pad = std::string("Settings.Control.ControllerGuid = \"") + kPadGuidText + "\"";
    const size_t g = t.find(zero), k = t.find("Settings.Control.Controller = 0");
    const size_t gp = t.find(pad), kp = t.find("Settings.Control.Controller = 1");
    if (!present && gp != std::string::npos && kp != std::string::npos) {  // the pad is gone: the keyboard drives
        t.replace(kp, 31, "Settings.Control.Controller = 0");
        t.replace(t.find(pad), pad.size(), zero);
        in.close();
        std::ofstream{cfg, std::ios::trunc} << t;
        Log("dinput: no pad, keyboard chosen as the controller in options.cfg");
    } else if (present && g != std::string::npos && k != std::string::npos) {
        t.replace(k, 31, "Settings.Control.Controller = 1");
        t.replace(t.find(zero), zero.size(), pad);
        in.close();
        std::ofstream{cfg, std::ios::trunc} << t;
        Log("dinput: pad chosen as the controller in options.cfg");
    }
    g_pad_controller = t.find(pad) != std::string::npos;
}

// Pads attached now are listed after the keyboard and the mouse (the engine enumerates when its controller system
// starts and on its controller screens). A pad that goes away stays listed (pad 0 then reads the keys, see KeyAxis).
void RefreshPads() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    for (uint32_t slot = 0; slot < 4; ++slot) {
        if (slot > 0 && !GamepadSlot(slot)) break;  // slot 0 is always there: a pad may come during the session
        bool known = false;
        for (const Device& d : g_attached) known |= d.kind == Kind::Pad && d.slot == slot;
        if (!known) {
            g_attached.push_back(MakePad(slot));
            Log("dinput: pad %u listed (%s)", slot, GamepadSlot(slot) ? SDL_GameControllerName(GamepadSlot(slot)) : "none yet");
        }
    }
}

M(CreateDevice) {
    // (this, rguid, LPDIRECTINPUTDEVICE8A*, pUnkOuter)
    const Guid& g = *Ptr<Guid>(Arg(c, 1));
    for (const Device& d : g_attached) {
        if (d.guid == g) {
            W32(Arg(c, 2), NewGuest(g_vtable_dev, new Device(d)));
            if (d.kind == Kind::Pad) g_pad_in_game = true;
            Log("dinput: CreateDevice(%s)", d.name);
            Return(c, kDI_OK, 4);
            return;
        }
    }
    W32(Arg(c, 2), 0);
    Return(c, kDIERR_DeviceNotReg, 4);
}
M(EnumDevices) {
    // (this, dwDevType, callback, pvRef, dwFlags); dwDevType: DI8DEVCLASS_ALL 0, POINTER 2, KEYBOARD 3, GAMECTRL 4
    uint32_t cls = Arg(c, 1), cb = Arg(c, 2), ref = Arg(c, 3);
    RefreshPads();
    uint32_t inst = HeapAlloc(580);
    for (const Device& d : std::vector<Device>(g_attached)) {
        uint32_t type = d.dev_type & 0xff;
        bool match = cls == 0 || cls == 1 || (cls == 2 && type == 0x12) || (cls == 3 && type == 0x13) ||
                     (cls == 4 && type >= 0x14) || cls == type;
        if (!match) continue;
        FillDeviceInstance(inst, d);
        if (GuestCall(cb, {inst, ref}) == 0) break;  // DIENUM_STOP
    }
    HeapFree(inst);
    Return(c, kDI_OK, 5);
}
M(GetDeviceStatus) { Return(c, kDI_OK, 2); }  // attached
M(RunControlPanel) { Return(c, kDI_OK, 3); }
M(DiInitialize) { Return(c, kDI_OK, 3); }
M(FindDevice) { Return(c, kDIERR_DeviceNotReg, 4); }
M(EnumDevicesBySemantics) { Return(c, kDI_OK, 6); }
M(ConfigureDevices) { Return(c, kDIERR_Unsupported, 5); }

// ---- IDirectInputDevice8A ----
M(GetCapabilities) {
    // DIDEVCAPS: dwSize, dwFlags, dwDevType, dwAxes, dwButtons, dwPOVs, ...
    Device* d = Dev(Arg(c, 0));
    uint32_t out = Arg(c, 1);
    uint32_t axes = 0, buttons = 0, povs = 0;
    for (const Object& o : d->objects) (o.type & kAxis) ? ++axes : (o.type & kPov) ? ++povs : ++buttons;
    memset(Ptr<void>(out + 4), 0, 40);
    W32(out + 4, d->kind == Kind::Pad ? 0x101 : 1);  // DIDC_ATTACHED, DIDC_FORCEFEEDBACK
    W32(out + 8, d->dev_type);
    W32(out + 12, axes);
    W32(out + 16, buttons);
    W32(out + 20, povs);
    Return(c, kDI_OK, 2);
}
M(EnumObjects) {
    // (this, callback, pvRef, dwFlags)
    Device* d = Dev(Arg(c, 0));
    uint32_t cb = Arg(c, 1), ref = Arg(c, 2), filter = Arg(c, 3);
    uint32_t inst = HeapAlloc(316);
    for (const Object& o : d->objects) {
        if (!TypeMatches(o, filter)) continue;
        W32(inst, 316);
        FillObjectInstance(inst, o, o.ofs);
        if (GuestCall(cb, {inst, ref}) == 0) break;
    }
    HeapFree(inst);
    Return(c, kDI_OK, 4);
}
M(GetProperty) {
    // (this, rguidProp, DIPROPHEADER*); properties are MAKEDIPROP(n) small integers.
    Device* d = Dev(Arg(c, 0));
    uint32_t prop = Arg(c, 1), hdr = Arg(c, 2);
    switch (prop) {
        case 1:  // DIPROP_BUFFERSIZE
        case 15:  // DIPROP_JOYSTICKID
            W32(hdr + 16, 0);
            Return(c, kDI_OK, 3);
            return;
        case 2:  // DIPROP_AXISMODE: relative (mouse), absolute (pad)
            W32(hdr + 16, d->kind == Kind::Pad ? 0 : 1);
            Return(c, kDI_OK, 3);
            return;
        case 4:  // DIPROP_RANGE (DIPROPRANGE: lMin, lMax)
            if (d->kind != Kind::Pad) break;
            W32(hdr + 16, uint32_t(d->range_min));
            W32(hdr + 20, uint32_t(d->range_max));
            Return(c, kDI_OK, 3);
            return;
        case 5:  // DIPROP_DEADZONE
            if (d->kind != Kind::Pad) break;
            W32(hdr + 16, d->deadzone);
            Return(c, kDI_OK, 3);
            return;
        case 20: {  // DIPROP_KEYNAME: the engine names its keys this way; without it every key binding is "None"
            std::string n = KeyName(uint8_t(R32(hdr + 8)));
            for (size_t i = 0; i <= n.size(); ++i) W16(hdr + 16 + 2 * uint32_t(i), i < n.size() ? uint16_t(uint8_t(n[i])) : 0);
            Return(c, kDI_OK, 3);
            return;
        }
        case 21:  // DIPROP_SCANCODE: DirectInput key codes are the scan codes
            W32(hdr + 16, R32(hdr + 8));
            Return(c, kDI_OK, 3);
            return;
        case 13:  // DIPROP_INSTANCENAME
        case 14: {  // DIPROP_PRODUCTNAME (DIPROPSTRING: WCHAR wsz[260])
            const char* s = d->name;
            for (int i = 0; i < 259 && (i == 0 || s[i - 1]); ++i) W16(hdr + 16 + 2 * uint32_t(i), uint8_t(s[i]));
            Return(c, kDI_OK, 3);
            return;
        }
        default:
            break;
    }
    Return(c, kDIERR_Unsupported, 3);
}
M(SetProperty) {
    // (this, rguidProp, DIPROPHEADER*): a pad keeps one range and dead zone for all its axes.
    Device* d = Dev(Arg(c, 0));
    const uint32_t prop = Arg(c, 1), hdr = Arg(c, 2);
    if (d->kind == Kind::Pad && prop == 4 && int32_t(R32(hdr + 16)) < int32_t(R32(hdr + 20))) {
        d->range_min = int32_t(R32(hdr + 16));
        d->range_max = int32_t(R32(hdr + 20));
    } else if (d->kind == Kind::Pad && prop == 5) {
        d->deadzone = std::min(R32(hdr + 16), 10000u);
    }
    Return(c, kDI_OK, 3);
}
M(Acquire) {
    Dev(Arg(c, 0))->acquired = true;
    Return(c, kDI_OK, 1);
}
M(Unacquire) {
    Dev(Arg(c, 0))->acquired = false;
    Return(c, kDI_OK, 1);
}
void PadRumble(SDL_GameController* p);  // below, with the effects
M(GetDeviceState) {
    // (this, cbData, lpvData): values of the objects at the offsets of the installed data format.
    Device* d = Dev(Arg(c, 0));
    uint32_t size = Arg(c, 1), out = Arg(c, 2);
    memset(Ptr<void>(out), 0, size);
    int32_t dx = 0, dy = 0, dz = 0;
    uint32_t buttons = 0;
    if (d->kind == Kind::Mouse) {
        TakeMouseMotion(&dx, &dy, &dz);
        buttons = MouseButtonMask();
    }
    SDL_GameController* pad = d->kind == Kind::Pad ? GamepadSlot(d->slot) : nullptr;
    if (d->kind == Kind::Pad && d->slot == 0) {
        PadKeys(pad);
        PadRumble(pad);
    }
    // While pad 0 is the game's controller the keyboard's keys (the touch buttons on Android) drive through it too:
    // the pad may be unplugged, idle, or a phone's built-in device that SDL lists as a game controller (#6: touch gas
    // did nothing on a Redmi 13C while the camera key worked).
    const bool keys = d->kind == Kind::Pad && d->slot == 0 && g_pad_controller;
    for (size_t i = 0; i < d->objects.size(); ++i) {
        int32_t ofs = i < d->format_ofs.size() ? d->format_ofs[i] : int32_t(d->objects[i].ofs);
        if (ofs < 0) continue;
        const Object& o = d->objects[i];
        if (d->kind == Kind::Pad) {
            if (o.type & kButton) {
                const uint32_t n = o.ofs - kPadOfsButtons;
                const bool down = ((keys && KeyButton(n)) || PadButton(pad, n)) && !(d->slot == 0 && (g_pad_menu_held >> n & 1));
                if (uint32_t(ofs) < size) W8(out + uint32_t(ofs), down ? 0x80 : 0);
            } else if (uint32_t(ofs) + 4 <= size) {
                W32(out + uint32_t(ofs), (o.type & kPov) ? PadPov(pad) : uint32_t(PadAxis(*d, pad, o.ofs / 4, keys)));
            }
            continue;
        }
        if (o.type & kAxis) {
            if (uint32_t(ofs) + 4 > size) continue;
            int32_t v = o.ofs == 0 ? dx : o.ofs == 4 ? dy : dz;
            W32(out + uint32_t(ofs), uint32_t(v));
        } else {
            if (uint32_t(ofs) >= size) continue;
            bool down = d->kind == Kind::Keyboard ? DikDown(o.dik) : (buttons >> (o.ofs - 12)) & 1;
            if (down && d->kind == Kind::Keyboard) { static bool seen[256]; if (!seen[o.dik & 255]) { seen[o.dik & 255] = true; Log("dinput: key dik %x first seen", unsigned(o.dik)); } }
            W8(out + uint32_t(ofs), down ? 0x80 : 0);
        }
    }
    Return(c, kDI_OK, 3);
}
M(GetDeviceData) {
    // Buffered input is not provided: no events.
    if (Arg(c, 3)) W32(Arg(c, 3), 0);
    Return(c, kDI_OK, 5);
}
M(SetDataFormat) {
    // DIDATAFORMAT: dwSize, dwObjSize, dwFlags, dwDataSize, dwNumObjs, rgodf -> DIOBJECTDATAFORMAT
    // {const GUID* pguid, dwOfs, dwType, dwFlags}
    Device* d = Dev(Arg(c, 0));
    uint32_t f = Arg(c, 1);
    uint32_t n = R32(f + 16), objs = R32(f + 20);
    d->data_size = R32(f + 12);
    d->format_ofs.assign(d->objects.size(), -1);
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t od = objs + 16 * k;
        uint32_t pguid = R32(od), ofs = R32(od + 4), type = R32(od + 8);
        bool any_instance = (type & kAnyInstance) == kAnyInstance;
        for (size_t i = 0; i < d->objects.size(); ++i) {
            const Object& o = d->objects[i];
            if (d->format_ofs[i] >= 0) continue;
            if ((type & 0xff) && !(type & o.type & 0xff)) continue;
            if (!any_instance && ((type >> 8) & 0xffff) != ((o.type >> 8) & 0xffff)) continue;
            if (pguid && !(*Ptr<Guid>(pguid) == o.guid)) continue;
            d->format_ofs[i] = int32_t(ofs);
            break;
        }
    }
    Return(c, kDI_OK, 2);
}
M(SetEventNotification) { Return(c, kDI_OK, 2); }
M(SetCooperativeLevel) { Return(c, kDI_OK, 3); }
M(GetObjectInfo) {
    // (this, DIDEVICEOBJECTINSTANCEA*, dwObj, dwHow): DIPH_BYOFFSET 1 (data format offset), DIPH_BYID 2
    Device* d = Dev(Arg(c, 0));
    uint32_t out = Arg(c, 1), obj = Arg(c, 2), how = Arg(c, 3);
    for (size_t i = 0; i < d->objects.size(); ++i) {
        const Object& o = d->objects[i];
        int32_t ofs = i < d->format_ofs.size() ? d->format_ofs[i] : int32_t(o.ofs);
        if ((how == 1 && ofs == int32_t(obj)) || (how == 2 && (o.type & 0xffffff) == (obj & 0xffffff))) {
            FillObjectInstance(out, o, uint32_t(ofs));
            Return(c, kDI_OK, 4);
            return;
        }
    }
    Return(c, kDIERR_ObjectNotFound, 4);
}
M(GetDeviceInfo) {
    FillDeviceInstance(Arg(c, 1), *Dev(Arg(c, 0)));
    Return(c, kDI_OK, 2);
}
M(DevRunControlPanel) { Return(c, kDI_OK, 3); }
M(DevInitialize) { Return(c, kDI_OK, 4); }
// ---- force feedback as rumble ----
// The engine drives a wheel: a constant force (the steering torque, swinging hard on bumps and hits), a spring, a
// damper and, on events, periodic effects. A pad cannot push back, so periodic effects shake it by their magnitude
// and the constant force by how fast it changes; spring and damper are silent. The pad is updated every frame.
struct Effect {
    uint32_t type = 0;      // GUID Data1: 13541c20 constant, 21 ramp, 22..26 periodic, 27.. conditions
    double level = 0;       // 0..1 from the type-specific parameters and the gain
    bool playing = false;
    uint32_t duration_ms = 0;  // 0: until stopped
    uint64_t until_ms = 0;     // end of the current play, 0: until stopped
    void Play() {
        playing = true;
        until_ms = duration_ms ? SDL_GetTicks64() + duration_ms : 0;
    }
};
std::vector<Effect> g_effects;

uint64_t NowMs() { return SDL_GetTicks64(); }

void ReadEffect(Effect& e, uint32_t p, uint32_t flags) {
    // DIEFFECT: dwSize, dwFlags, dwDuration @8, dwSamplePeriod, dwGain @16, ..., cbTypeSpecificParams @44,
    // lpvTypeSpecificParams @48
    const double gain = (flags & 0x4) ? std::min(R32(p + 16), 10000u) / 10000.0 : 1.0;  // DIEP_GAIN
    if (flags & 0x100) {  // DIEP_TYPESPECIFICPARAMS
        const uint32_t tp = R32(p + 48), cb = R32(p + 44);
        double m = 0;
        if (tp && e.type == 0x13541c20 && cb >= 4) {
            m = std::abs(int32_t(R32(tp))) / 10000.0;
        } else if (tp && e.type == 0x13541c21 && cb >= 8) {
            m = std::max(std::abs(int32_t(R32(tp))), std::abs(int32_t(R32(tp + 4)))) / 10000.0;
        } else if (tp && e.type >= 0x13541c22 && e.type <= 0x13541c26 && cb >= 16) {
            m = std::min(R32(tp), 10000u) / 10000.0;
        }
        e.level = std::min(1.0, m * gain);
    }
    if (flags & 0x1) {  // DIEP_DURATION, microseconds, INFINITE = -1
        const uint32_t us = R32(p + 8);
        e.duration_ms = us == 0xffffffffu ? 0 : std::max(1u, us / 1000);
    }
}

Effect* Fx(uint32_t guest) { return &g_effects[R32(guest + 4)]; }  // with g_mutex held

// Sets the pad's motors from every playing effect (game thread, once a frame).
void PadRumble(SDL_GameController* p) {
    if (!p) return;
    static double sent = -1, constant_avg = 0;
    static uint64_t sent_at = 0;
    double periodic = 0, constant = 0;
    const uint64_t now = NowMs();
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        for (Effect& e : g_effects) {
            if (e.playing && e.until_ms && now >= e.until_ms) e.playing = false;
            if (!e.playing) continue;
            if (e.type == 0x13541c20 || e.type == 0x13541c21) constant = std::max(constant, e.level);
            else if (e.type >= 0x13541c22 && e.type <= 0x13541c26) periodic = std::max(periodic, e.level);
        }
    }
    const double jolt = std::min(1.0, 2.0 * std::fabs(constant - constant_avg));  // what the slow average misses
    constant_avg += (constant - constant_avg) * 0.15;
    double level = std::max(periodic, jolt);
    if (level < 0.08) level = 0;
    if (std::fabs(level - sent) < 0.03 && now - sent_at < 80) return;
    RumblePlayerOne(p, uint16_t(level * 0xffff), uint16_t(level * 0xc000), 120);
    sent = level;
    sent_at = now;
}

M(CreateEffect) {
    // (this, rguid, LPCDIEFFECT, LPDIRECTINPUTEFFECT*, pUnkOuter)
    Device* d = Dev(Arg(c, 0));
    if (d->kind != Kind::Pad || !Arg(c, 1) || !Arg(c, 3)) {
        if (Arg(c, 3)) W32(Arg(c, 3), 0);
        Return(c, kDIERR_Unsupported, 5);
        return;
    }
    Effect e;
    e.type = R32(Arg(c, 1));
    if (Arg(c, 2)) ReadEffect(e, Arg(c, 2), 0x105);  // gain, duration, type-specific parameters
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    const uint32_t g = HeapAlloc(16);
    W32(g, g_vtable_fx);
    W32(g + 4, uint32_t(g_effects.size()));
    g_effects.push_back(e);
    W32(Arg(c, 3), g);
    Return(c, kDI_OK, 5);
}
// ---- IDirectInputEffect ----
M(FxInitialize) { Return(c, kDI_OK, 4); }
M(FxGetEffectGuid) { Return(c, kDIERR_Unsupported, 2); }
M(FxGetParameters) { Return(c, kDIERR_Unsupported, 3); }
M(FxSetParameters) {
    // (this, LPCDIEFFECT, dwFlags): DIEP_START 0x20000000 starts it as well
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    Effect* e = Fx(Arg(c, 0));
    ReadEffect(*e, Arg(c, 1), Arg(c, 2));
    if (Arg(c, 2) & 0x20000000u) e->Play();
    Return(c, kDI_OK, 3);
}
M(FxStart) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    Fx(Arg(c, 0))->Play();
    Return(c, kDI_OK, 3);
}
M(FxStop) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    Fx(Arg(c, 0))->playing = false;
    Return(c, kDI_OK, 1);
}
M(FxGetEffectStatus) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    if (Arg(c, 1)) W32(Arg(c, 1), Fx(Arg(c, 0))->playing ? 1 : 0);  // DIEGES_PLAYING
    Return(c, kDI_OK, 2);
}
M(FxDownload) { Return(c, kDI_OK, 1); }
M(FxUnload) { Return(c, kDI_OK, 1); }
M(FxEscape) { Return(c, kDIERR_Unsupported, 2); }
M(EnumEffects) { Return(c, kDI_OK, 4); }
M(GetEffectInfo) { Return(c, kDIERR_Unsupported, 3); }
M(GetForceFeedbackState) {
    if (Arg(c, 1)) W32(Arg(c, 1), 0x200);  // DIGFFS_ACTUATORSON
    Return(c, Dev(Arg(c, 0))->kind == Kind::Pad ? kDI_OK : kDIERR_Unsupported, 2);
}
M(SendForceFeedbackCommand) {
    // DISFFC_RESET 1 / STOPALL 2 stop every effect; PAUSE, CONTINUE, actuators on/off need nothing here.
    if (Arg(c, 1) & 3) {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        for (Effect& e : g_effects) e.playing = false;
    }
    Return(c, Dev(Arg(c, 0))->kind == Kind::Pad ? kDI_OK : kDIERR_Unsupported, 2);
}
M(EnumCreatedEffectObjects) { Return(c, kDI_OK, 4); }
M(Escape) { Return(c, kDIERR_Unsupported, 2); }
M(Poll) { Return(c, 1, 1); }  // DI_NOEFFECT: not a polled device
M(SendDeviceData) { Return(c, kDIERR_Unsupported, 5); }
M(EnumEffectsInFile) { Return(c, kDI_OK, 5); }
M(WriteEffectToFile) { Return(c, kDIERR_Unsupported, 5); }
M(BuildActionMap) { Return(c, kDIERR_Unsupported, 4); }
M(SetActionMap) { Return(c, kDIERR_Unsupported, 4); }
M(GetImageInfo) { Return(c, kDIERR_Unsupported, 2); }

#undef M

const ImportFn kDiMethods[] = {
    QueryInterface, AddRef, Release, CreateDevice, EnumDevices, GetDeviceStatus, RunControlPanel, DiInitialize,
    FindDevice, EnumDevicesBySemantics, ConfigureDevices,
};
const ImportFn kFxMethods[] = {
    QueryInterface, AddRef, Release, FxInitialize, FxGetEffectGuid, FxGetParameters, FxSetParameters, FxStart,
    FxStop, FxGetEffectStatus, FxDownload, FxUnload, FxEscape,
};
const ImportFn kDevMethods[] = {
    QueryInterface, AddRef, Release, GetCapabilities, EnumObjects, GetProperty, SetProperty, Acquire, Unacquire,
    GetDeviceState, GetDeviceData, SetDataFormat, SetEventNotification, SetCooperativeLevel, GetObjectInfo,
    GetDeviceInfo, DevRunControlPanel, DevInitialize, CreateEffect, EnumEffects, GetEffectInfo,
    GetForceFeedbackState, SendForceFeedbackCommand, EnumCreatedEffectObjects, Escape, Poll, SendDeviceData,
    EnumEffectsInFile, WriteEffectToFile, BuildActionMap, SetActionMap, GetImageInfo,
};

std::vector<ImportDef> g_defs;

uint32_t BuildVtable(const char* prefix, const ImportFn* fns, size_t n) {
    uint32_t vt = HeapAlloc(uint32_t(4 * n));
    for (size_t k = 0; k < n; ++k) {
        std::string name = std::string(prefix) + "#" + std::to_string(k);
        g_defs.push_back({"dinput8.com", strdup(name.c_str()), fns[k]});
        RegisterImports(&g_defs.back(), 1);
        W32(vt + uint32_t(4 * k), ImportThunk("dinput8.com", g_defs.back().name));
    }
    return vt;
}

void Init() {
    static std::once_flag once;
    std::call_once(once, [] {
        constexpr size_t kD = sizeof(kDiMethods) / sizeof(ImportFn), kV = sizeof(kDevMethods) / sizeof(ImportFn),
                         kF = sizeof(kFxMethods) / sizeof(ImportFn);
        g_defs.reserve(kD + kV + kF);  // ImportDef pointers must stay valid
        g_vtable_di = BuildVtable("IDirectInput8A", kDiMethods, kD);
        g_vtable_dev = BuildVtable("IDirectInputDevice8A", kDevMethods, kV);
        g_vtable_fx = BuildVtable("IDirectInputEffect", kFxMethods, kF);
        g_devices.push_back(nullptr);
        g_attached.push_back(MakeKeyboard());
        g_attached.push_back(MakeMouse());
    });
}

}  // namespace

// Before the game starts (main.cpp): it reads options.cfg before it looks for controllers.
void PadStartup() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    PadDefaults(GamepadSlot(0) != nullptr);
}

// CoCreateInstance hook (misc.cpp): true when `clsid` is CLSID_DirectInput8.
bool CreateDirectInput8(uint32_t clsid, uint32_t out, uint32_t* hr) {
    if (!(*Ptr<Guid>(clsid) == kClsidDirectInput8)) return false;
    Init();
    if (!out) {
        *hr = kE_Pointer;
        return true;
    }
    W32(out, NewGuest(g_vtable_di, nullptr));
    *hr = kDI_OK;
    return true;
}

// dinput8.dll!DirectInput8Create(hinst, version, riid, ppv, outer): the IDirectInput8 that CoCreateInstance gives.
uint32_t NewDirectInput8() {
    Init();
    return NewGuest(g_vtable_di, nullptr);
}

}  // namespace native

#ifdef __ANDROID__
#include <jni.h>
extern "C" JNIEXPORT jboolean JNICALL Java_com_flatout2re_game_TouchControls_nativePadActive(JNIEnv*, jclass) {
    return native::g_pad_in_game.load() ? JNI_TRUE : JNI_FALSE;
}
// The pad is the game's controller (analog steering, rumble); false: it drives through keys until a restart.
extern "C" JNIEXPORT jboolean JNICALL Java_com_flatout2re_game_TouchControls_nativePadAnalog(JNIEnv*, jclass) {
    return native::g_pad_controller.load() ? JNI_TRUE : JNI_FALSE;
}
#endif
