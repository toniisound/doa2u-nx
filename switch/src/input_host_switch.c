/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Nintendo Switch input host: libnx pads instead of SDL3 gamepads.
   Implements input_host_win32.h for the four Xbox ports.

   Face buttons map by position, as the SDL host does: the bottom button (B
   on a Switch pad) is Xbox A, right (A) is Xbox B, left (Y) is Xbox X and
   top (X) is Xbox Y. L/R are Black/White, ZL/ZR the analog triggers, + is
   START and - is BACK. Port 0 also accepts the handheld controls. */
#include "input_host_win32.h"
#include "input_pulse_source.h"

#include <switch.h>

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define NX_PORT_COUNT 4u

/* XInput wButtons bits, as input_host_win32.c defines them. */
enum {
    XBOX_DPAD_UP = 0x0001u,
    XBOX_DPAD_DOWN = 0x0002u,
    XBOX_DPAD_LEFT = 0x0004u,
    XBOX_DPAD_RIGHT = 0x0008u,
    XBOX_START = 0x0010u,
    XBOX_BACK = 0x0020u,
    XBOX_LEFT_THUMB = 0x0040u,
    XBOX_RIGHT_THUMB = 0x0080u,
};

static PadState pads[NX_PORT_COUNT];
static bool initialized;

/* The quick menu (d3d_backend_gl.cpp): opened and closed with player 1's R3,
   driven with the D-pad; meanwhile player 1's pad is held still for the game. */
extern bool doa2u_nx_quick_menu_open(void);
static RecompInputCaptureHook capture_hook;

static void initialize(void)
{
    if (initialized) return;
    initialized = true;
    padConfigureInput(NX_PORT_COUNT, HidNpadStyleSet_NpadStandard);
    for (uint32_t port = 0u; port < NX_PORT_COUNT; ++port) {
        if (port == 0u) {
            /* Player 1 is a docked pad or the console in handheld mode. */
            padInitialize(&pads[port], HidNpadIdType_No1, HidNpadIdType_Handheld);
        } else {
            padInitialize(&pads[port], (HidNpadIdType)(HidNpadIdType_No1 + port));
        }
    }
}

static int16_t clamp_axis(int32_t value)
{
    if (value > INT16_MAX) return INT16_MAX;
    if (value < -INT16_MAX) return -INT16_MAX;
    return (int16_t)value;
}

bool recomp_input_host_sample(uint32_t port, RecompInputGamepad *gamepad)
{
    if (gamepad == NULL || port >= RECOMP_INPUT_PORT_COUNT || port >= NX_PORT_COUNT) {
        return false;
    }
    initialize();
    memset(gamepad, 0, sizeof *gamepad);

    PadState *pad = &pads[port];
    padUpdate(pad);
    if (!padIsConnected(pad)) {
        /* Port 0 stays plugged in, as the keyboard keeps it on desktop hosts. */
        return port == 0u;
    }

    const u64 held = padGetButtons(pad);
    static const struct { u64 key; uint16_t mask; } digital[] = {
        {HidNpadButton_Up, XBOX_DPAD_UP},
        {HidNpadButton_Down, XBOX_DPAD_DOWN},
        {HidNpadButton_Left, XBOX_DPAD_LEFT},
        {HidNpadButton_Right, XBOX_DPAD_RIGHT},
        {HidNpadButton_Plus, XBOX_START},
        {HidNpadButton_Minus, XBOX_BACK},
        {HidNpadButton_StickL, XBOX_LEFT_THUMB},
        {HidNpadButton_StickR, XBOX_RIGHT_THUMB},
    };
    for (size_t i = 0; i < sizeof digital / sizeof digital[0]; ++i) {
        if ((held & digital[i].key) != 0) gamepad->buttons |= digital[i].mask;
    }

    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_A] = (held & HidNpadButton_B) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_B] = (held & HidNpadButton_A) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_X] = (held & HidNpadButton_Y) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_Y] = (held & HidNpadButton_X) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_BLACK] = (held & HidNpadButton_L) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_WHITE] = (held & HidNpadButton_R) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] = (held & HidNpadButton_ZL) ? 0xffu : 0u;
    gamepad->analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] = (held & HidNpadButton_ZR) ? 0xffu : 0u;

    /* libnx sticks already point up for positive Y, as XInput does. */
    const HidAnalogStickState left = padGetStickPos(pad, 0);
    const HidAnalogStickState right = padGetStickPos(pad, 1);
    gamepad->thumb_lx = clamp_axis(left.x);
    gamepad->thumb_ly = clamp_axis(left.y);
    gamepad->thumb_rx = clamp_axis(right.x);
    gamepad->thumb_ry = clamp_axis(right.y);

    if (port == 0u) {
        /* Player 1's R3 is the quick menu's own. */
        gamepad->buttons &= (uint16_t)~XBOX_RIGHT_THUMB;
        if (doa2u_nx_quick_menu_open()) {
            memset(gamepad, 0, sizeof *gamepad);
            return true;
        }
    }
    /* The free camera (PC Settings, Free Camera On) toggles with player 1's
       L3 here: its hook takes the right stick's click, so L3 is handed to it
       as that and kept from the game, as the desktop hosts keep R3. */
    if (capture_hook != NULL) {
        uint16_t stick_clicks = 0u;
        if (port == 0u) {
            if (gamepad->buttons & XBOX_LEFT_THUMB) stick_clicks = XBOX_RIGHT_THUMB;
            gamepad->buttons &= (uint16_t)~XBOX_LEFT_THUMB;
        } else {
            stick_clicks = gamepad->buttons & (XBOX_LEFT_THUMB | XBOX_RIGHT_THUMB);
        }
        capture_hook(port, gamepad, stick_clicks);
    }
    return true;
}

/* Rumble is off: the game's vibration requests are accepted and ignored. */
void recomp_input_host_set_vibration(uint32_t port, uint16_t left_motor, uint16_t right_motor)
{
    (void)port;
    (void)left_motor;
    (void)right_motor;
}

void recomp_input_host_stop_vibration(void)
{
}

/* Desktop-only pieces of input_host_win32.h: the Switch has no keyboard or
   mouse, so no runtime key is ever down and no drag starts. The capture hook
   (the free camera's) is called from recomp_input_host_sample above. */

bool recomp_input_host_pad_connected(uint32_t port)
{
    if (port >= NX_PORT_COUNT) return false;
    initialize();
    padUpdate(&pads[port]);
    return padIsConnected(&pads[port]) || port == 0u;
}

void recomp_input_host_set_capture_hook(RecompInputCaptureHook hook)
{
    capture_hook = hook;
}

void recomp_input_host_keyboard_buttons(RecompInputGamepad *pressed_buttons)
{
    if (pressed_buttons != NULL) memset(pressed_buttons, 0, sizeof *pressed_buttons);
}

bool recomp_input_host_key(RecompInputHostKey key)
{
    (void)key;
    return false;
}

bool recomp_input_host_mouse_drag(float *dx, float *dy)
{
    if (dx != NULL) *dx = 0.0f;
    if (dy != NULL) *dy = 0.0f;
    return false;
}
