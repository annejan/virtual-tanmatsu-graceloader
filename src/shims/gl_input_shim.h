#pragma once

// The mouse and gamepad half of graceloader's gl_input_* API.
//
// On the badge that state is built by the loader's own USB HID host
// (components/gl_input/gl_hidhost.c) and read out by gl_input_read_mouse and
// gl_input_read_gamepad. Here the shim keeps the same state and the SDL bsp
// feeds it from the host's own mouse and gamepad events: a device plugged
// into this host is a device plugged into the emulated badge's USB-A port
// (see mouse_and_gamepad handling in src/bsp/bsp_input.c).
//
// The types below are copied from graceloader's
// components/gl_input/include/gl_input.h and must stay byte-identical to it:
// gl_input_read_mouse hands the app a copy of this host struct, and both
// sides are ILP32 (the whole emulator is built -m32, see the top of
// CMakeLists.txt), so the layout here matches the app's own compile.

#include <stdbool.h>
#include <stdint.h>

// ---- Copied from graceloader's gl_input.h ------------------------------

#define GL_INPUT_MOUSE_LEFT   (1 << 0)
#define GL_INPUT_MOUSE_RIGHT  (1 << 1)
#define GL_INPUT_MOUSE_MIDDLE (1 << 2)

typedef struct {
    bool     connected;    // a mouse is plugged in
    uint8_t  buttons;      // held now: GL_INPUT_MOUSE_LEFT | _RIGHT | _MIDDLE
    uint8_t  presses[3];   // presses so far: left, right, middle
    int32_t  x;            // movement so far, in the mouse's counts; right is positive
    int32_t  y;            // down is positive
    int32_t  wheel;        // away from the user is positive
} gl_input_mouse_t;

#define GL_INPUT_PAD_A      (1u << 0)
#define GL_INPUT_PAD_B      (1u << 1)
#define GL_INPUT_PAD_X      (1u << 2)
#define GL_INPUT_PAD_Y      (1u << 3)
#define GL_INPUT_PAD_SELECT (1u << 4)
#define GL_INPUT_PAD_START  (1u << 5)
#define GL_INPUT_PAD_L1     (1u << 6)
#define GL_INPUT_PAD_R1     (1u << 7)
#define GL_INPUT_PAD_L2     (1u << 8)
#define GL_INPUT_PAD_R2     (1u << 9)
#define GL_INPUT_PAD_L3     (1u << 10)
#define GL_INPUT_PAD_R3     (1u << 11)
#define GL_INPUT_PAD_HOME   (1u << 12)
#define GL_INPUT_PAD_UP     (1u << 13)
#define GL_INPUT_PAD_DOWN   (1u << 14)
#define GL_INPUT_PAD_LEFT   (1u << 15)
#define GL_INPUT_PAD_RIGHT  (1u << 16)
#define GL_INPUT_PAD_BUTTONS 17

typedef struct {
    bool     connected;                      // a gamepad is plugged in
    uint32_t buttons;                        // held now: GL_INPUT_PAD_*
    uint8_t  presses[GL_INPUT_PAD_BUTTONS];  // presses so far, per button bit
    int8_t   lx, ly;                         // left stick, -127 .. 127: right and down are positive
    int8_t   rx, ry;                         // right stick, the same
    uint8_t  lt, rt;                         // analog triggers, 0 .. 255; 0 on a pad without them
    uint16_t vid, pid;                       // the pad's USB vendor and product ID
} gl_input_gamepad_t;

// ---- Fed by the SDL bsp --------------------------------------------------
//
// The equivalent of the badge's HID report callbacks: they update the state
// above, and the traps below only ever copy it out.

// A mouse is there or has gone away. Held buttons are cleared either way,
// the running totals are not: like the badge's, an app that stops getting
// reports keeps the last values it read.
void gl_input_shim_mouse_connected(bool connected);
// Movement and wheel ticks, added to the running totals. `buttons` is
// whatever is held now; a press is counted on a bit's rising edge.
void gl_input_shim_mouse_motion(int dx, int dy, int wheel);
void gl_input_shim_mouse_button(uint8_t button_bit, bool down);

// One gamepad at a time, like the badge's pad_dev. `sample` is what the pad
// looks like right now; NULL (or connected == false) means it is gone.
typedef struct {
    uint32_t buttons;
    int8_t   lx, ly, rx, ry;
    uint8_t  lt, rt;
    uint16_t vid, pid;
} gl_input_pad_sample_t;
void gl_input_shim_gamepad_report(bool connected, gl_input_pad_sample_t const *sample);

// True once the app has actually asked for the mouse. The bsp uses it to
// decide whether capturing the host pointer is wanted (see bsp_input.c).
bool gl_input_shim_mouse_requested(void);
