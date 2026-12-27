#ifndef _PLATFORMS_SCANCODES_H_
#define _PLATFORMS_SCANCODES_H_

// Keyboard keys identified by PHYSICAL POSITION (scancodes), independent of the keyboard layout :
// SCANCODE_W is the key left of E on the top letter row, wherever that is "W" (QWERTY) or "Z"
// (French AZERTY). Use these for anything positional — movement (WASD on QWERTY is ZQSD on AZERTY),
// grouped tool keys — and layout-aware keys (e.g. ImGui's) for mnemonic shortcuts like Ctrl+Z.
//
// Names follow the US QWERTY layout, as is customary. Values are the USB HID keyboard usage IDs,
// which SDL scancodes also use (checked at compile time in the SDL implementation).
typedef enum
{
    SCANCODE_UNKNOWN = 0,

    SCANCODE_A = 4, SCANCODE_B, SCANCODE_C, SCANCODE_D, SCANCODE_E, SCANCODE_F, SCANCODE_G,
    SCANCODE_H, SCANCODE_I, SCANCODE_J, SCANCODE_K, SCANCODE_L, SCANCODE_M, SCANCODE_N,
    SCANCODE_O, SCANCODE_P, SCANCODE_Q, SCANCODE_R, SCANCODE_S, SCANCODE_T, SCANCODE_U,
    SCANCODE_V, SCANCODE_W, SCANCODE_X, SCANCODE_Y, SCANCODE_Z,

    SCANCODE_1 = 30, SCANCODE_2, SCANCODE_3, SCANCODE_4, SCANCODE_5,
    SCANCODE_6, SCANCODE_7, SCANCODE_8, SCANCODE_9, SCANCODE_0,

    SCANCODE_RETURN = 40,
    SCANCODE_ESCAPE = 41,
    SCANCODE_BACKSPACE = 42,
    SCANCODE_TAB = 43,
    SCANCODE_SPACE = 44,
    SCANCODE_LEFTBRACKET = 47,  // AZERTY : ^
    SCANCODE_RIGHTBRACKET = 48, // AZERTY : $

    SCANCODE_RIGHT = 79,
    SCANCODE_LEFT = 80,
    SCANCODE_DOWN = 81,
    SCANCODE_UP = 82,

    SCANCODE_LCTRL = 224,
    SCANCODE_LSHIFT = 225,
    SCANCODE_LALT = 226,
    SCANCODE_RCTRL = 228,
    SCANCODE_RSHIFT = 229,
    SCANCODE_RALT = 230,

    SCANCODE_COUNT = 512
} Scancode;

typedef enum
{
    MOUSE_LEFT,
    MOUSE_RIGHT,
    MOUSE_MIDDLE,
    MOUSE_BUTTON_COUNT
} MouseButton;

#endif // _PLATFORMS_SCANCODES_H_
