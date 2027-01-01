#pragma once

#include <SDL2/SDL.h>

namespace native {

// One per controller slot. Close before the slot is reused.
struct GamepadRumble {
#ifdef __ANDROID__
    SDL_Haptic* haptic = nullptr;
    bool tried = false;
#endif

    int Play(SDL_GameController* pad, Uint16 low, Uint16 high, Uint32 ms) {
#ifdef __ANDROID__
        // Android can expose a vibrator through SDL haptics even without joystick rumble.
        if (!SDL_GameControllerHasRumble(pad)) {
            if ((!low && !high) || !ms) return haptic ? SDL_HapticRumbleStop(haptic) : 0;
            if (!tried) {
                tried = true;
                if (!SDL_WasInit(SDL_INIT_HAPTIC) && SDL_InitSubSystem(SDL_INIT_HAPTIC) < 0) return -1;
                haptic = SDL_HapticOpenFromJoystick(SDL_GameControllerGetJoystick(pad));
                if (haptic && SDL_HapticRumbleInit(haptic) < 0) {
                    SDL_HapticClose(haptic);
                    haptic = nullptr;
                }
            }
            // Match SDL's Android left/right mix when reducing to a single intensity.
            const float strength = (0.6f * low + 0.4f * high) / 65535.0f;
            return haptic ? SDL_HapticRumblePlay(haptic, strength, ms) : -1;
        }
#endif
        return SDL_GameControllerRumble(pad, low, high, ms);
    }

    void Close() {
#ifdef __ANDROID__
        if (haptic) SDL_HapticClose(haptic);
        haptic = nullptr;
        tried = false;
#endif
    }
};

}  // namespace native
