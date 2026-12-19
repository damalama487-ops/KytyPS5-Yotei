#ifndef COMMON_HOST_GAMEPAD_BINDINGS_H_
#define COMMON_HOST_GAMEPAD_BINDINGS_H_

#include <SDL3/SDL_gamepad.h>
#include <array>
#include <string_view>

namespace Common::HostGamepad {

struct Source {
    const char* name;
    const char* label;
    SDL_GamepadButton button = SDL_GAMEPAD_BUTTON_INVALID;
    SDL_GamepadAxis axis = SDL_GAMEPAD_AXIS_INVALID;
    int direction = 0;
};

inline constexpr std::array Sources = {
    Source {"South", "A", SDL_GAMEPAD_BUTTON_SOUTH},
    Source {"East", "B", SDL_GAMEPAD_BUTTON_EAST},
    Source {"West", "X", SDL_GAMEPAD_BUTTON_WEST},
    Source {"North", "Y", SDL_GAMEPAD_BUTTON_NORTH},
    Source {"Back", "View", SDL_GAMEPAD_BUTTON_BACK},
    Source {"Guide", "Xbox / Guide", SDL_GAMEPAD_BUTTON_GUIDE},
    Source {"Start", "Menu", SDL_GAMEPAD_BUTTON_START},
    Source {"LeftStick", "LS click", SDL_GAMEPAD_BUTTON_LEFT_STICK},
    Source {"RightStick", "RS click", SDL_GAMEPAD_BUTTON_RIGHT_STICK},
    Source {"LeftShoulder", "LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
    Source {"RightShoulder", "RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    Source {"DpadUp", "D-pad Up", SDL_GAMEPAD_BUTTON_DPAD_UP},
    Source {"DpadDown", "D-pad Down", SDL_GAMEPAD_BUTTON_DPAD_DOWN},
    Source {"DpadLeft", "D-pad Left", SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    Source {"DpadRight", "D-pad Right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    Source {"Misc1", "Share", SDL_GAMEPAD_BUTTON_MISC1},
    Source {"RightPaddle1", "Right paddle 1", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1},
    Source {"LeftPaddle1", "Left paddle 1", SDL_GAMEPAD_BUTTON_LEFT_PADDLE1},
    Source {"RightPaddle2", "Right paddle 2", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2},
    Source {"LeftPaddle2", "Left paddle 2", SDL_GAMEPAD_BUTTON_LEFT_PADDLE2},
    Source {"Touchpad", "Touchpad click", SDL_GAMEPAD_BUTTON_TOUCHPAD},
    Source {"LeftTrigger", "LT", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
    Source {"RightTrigger", "RT", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    Source {"LeftStickLeft", "Left stick Left", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_LEFTX, -1},
    Source {"LeftStickRight", "Left stick Right", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_LEFTX, 1},
    Source {"LeftStickUp", "Left stick Up", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_LEFTY, -1},
    Source {"LeftStickDown", "Left stick Down", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_LEFTY, 1},
    Source {"RightStickLeft", "Right stick Left", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_RIGHTX, -1},
    Source {"RightStickRight", "Right stick Right", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_RIGHTX, 1},
    Source {"RightStickUp", "Right stick Up", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_RIGHTY, -1},
    Source {"RightStickDown", "Right stick Down", SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_AXIS_RIGHTY, 1},
};

inline constexpr std::size_t BackSource = 4;
inline constexpr std::size_t TouchpadSource = 20;
inline constexpr std::size_t LeftTriggerSource = 21;
inline constexpr std::size_t RightTriggerSource = 22;
inline constexpr std::size_t FirstStickSource = 23;

struct Binding {
    const char* control;
    const char* source;
};

inline constexpr std::array DefaultButtons = {
    Binding {"Cross", "South"}, Binding {"Circle", "East"},
    Binding {"Square", "West"}, Binding {"Triangle", "North"},
    Binding {"Options", "Start"}, Binding {"L3", "LeftStick"},
    Binding {"R3", "RightStick"}, Binding {"L1", "LeftShoulder"},
    Binding {"R1", "RightShoulder"}, Binding {"L2", "LeftTrigger"},
    Binding {"R2", "RightTrigger"}, Binding {"Up", "DpadUp"},
    Binding {"Down", "DpadDown"}, Binding {"Left", "DpadLeft"},
    Binding {"Right", "DpadRight"},
};

inline constexpr std::string_view XboxRumblePrefix = "XboxRumbleFloor=";
inline constexpr int DefaultXboxRumbleFloor = 15;

inline bool IsXbox(SDL_GamepadType type) {
    return type == SDL_GAMEPAD_TYPE_XBOXONE || type == SDL_GAMEPAD_TYPE_XBOX360;
}

} // namespace Common::HostGamepad

#endif
