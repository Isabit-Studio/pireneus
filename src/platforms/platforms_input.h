#ifndef _PLATFORMS_INPUT_H_
#define _PLATFORMS_INPUT_H_

#include "platforms/platforms_scancodes.h"

#ifdef __cplusplus
extern "C" {
#endif

// Whether the key at this physical position is currently held. Reflects the events last processed
// by handle_events() (see platforms_window.h).
int input_is_key_down(Scancode scancode);

// The label of the key at this physical position on the CURRENT keyboard layout, for UI hints :
// "Z" for SCANCODE_W on a French AZERTY keyboard, "W" on QWERTY. Never NULL (empty if unknown).
// The returned string stays valid for the next 15 calls, so several labels can be combined at once
// (e.g. in one printf-style call).
const char* input_key_label(Scancode scancode);

// Mouse capture, for games : the cursor disappears and only relative motion is reported.
void input_set_mouse_captured(int captured);

// The mouse's motion since the last handle_events(), in pixels.
void input_get_mouse_delta(float* out_dx, float* out_dy);

// Where the mouse is in the window, in pixels. Meaningless while it's captured.
void input_get_mouse_position(float* out_x, float* out_y);

// Whether a mouse button is held : MOUSE_LEFT...
int input_is_mouse_down(MouseButton button);

// How much the wheel turned since the last handle_events(), in notches : positive away from the user.
float input_get_mouse_wheel(void);

#ifdef __cplusplus
}
#endif

#endif // _PLATFORMS_INPUT_H_
