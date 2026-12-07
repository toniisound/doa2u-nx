/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Nintendo Switch input host: libnx pads instead of SDL3 gamepads.
   Implements input_host_win32.h for the four Xbox ports.

   By default face buttons map by position, as the SDL host does: the bottom
   button (B on a Switch pad) is Xbox A, right (A) is Xbox B, left (Y) is Xbox
   X and top (X) is Xbox Y. L/R are Black/White, ZL/ZR the analog triggers, +
   is START and - is BACK. The game's Rebind screen can change these (one set
   for every pad: the Switch has no controller models to tell apart). Port 0
   also accepts the handheld controls. R3 is the quick menu's (player 1) and
   L3 the free camera's when it is on; the console has no keyboard. */
#include "input_host_win32.h"
#include "input_pulse_source.h"

#include <switch.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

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

/* The buttons a binding can take ("sources"), as the bindings file names them
   and as the screen shows them. */
static const struct {
    u64 key;
    const char *name, *label;
} sources[] = {
    {HidNpadButton_A, "a", "A"},           {HidNpadButton_B, "b", "B"},
    {HidNpadButton_X, "x", "X"},           {HidNpadButton_Y, "y", "Y"},
    {HidNpadButton_L, "l", "L"},           {HidNpadButton_R, "r", "R"},
    {HidNpadButton_ZL, "zl", "ZL"},        {HidNpadButton_ZR, "zr", "ZR"},
    {HidNpadButton_Plus, "plus", "+"},     {HidNpadButton_Minus, "minus", "-"},
    {HidNpadButton_Up, "dpup", "Up"},      {HidNpadButton_Down, "dpdown", "Down"},
    {HidNpadButton_Left, "dpleft", "Left"}, {HidNpadButton_Right, "dpright", "Right"},
};
enum { SOURCE_COUNT = (int)(sizeof sources / sizeof sources[0]) };
enum { SRC_A, SRC_B, SRC_X, SRC_Y, SRC_L, SRC_R, SRC_ZL, SRC_ZR, SRC_PLUS, SRC_MINUS,
    SRC_UP, SRC_DOWN, SRC_LEFT, SRC_RIGHT };

static const char *const binding_names[RECOMP_INPUT_BIND_COUNT] = {
    "up", "down", "left", "right", "start", "back", "a", "b", "x", "y", "white", "black", "ltrig", "rtrig"};
static const int default_sources[RECOMP_INPUT_BIND_COUNT] = {
    SRC_UP, SRC_DOWN, SRC_LEFT, SRC_RIGHT, SRC_PLUS, SRC_MINUS, SRC_B, SRC_A, SRC_Y, SRC_X, SRC_R, SRC_L,
    SRC_ZL, SRC_ZR};
static int bound_sources[RECOMP_INPUT_BIND_COUNT] = {
    SRC_UP, SRC_DOWN, SRC_LEFT, SRC_RIGHT, SRC_PLUS, SRC_MINUS, SRC_B, SRC_A, SRC_Y, SRC_X, SRC_R, SRC_L,
    SRC_ZL, SRC_ZR};

static PadState pads[NX_PORT_COUNT];
static bool initialized;
static volatile bool connected[NX_PORT_COUNT];
static u64 last_held[NX_PORT_COUNT];
static u64 pressed_since[NX_PORT_COUNT];  // bindable buttons pressed since the last take
static uint32_t keyboard_port;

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

static bool binding_held(u64 held, unsigned binding)
{
    const int source = bound_sources[binding];
    return source >= 0 && source < SOURCE_COUNT && (held & sources[source].key) != 0;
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
    connected[port] = padIsConnected(pad);
    if (!connected[port]) {
        last_held[port] = 0u;
        /* Port 0 stays plugged in, as the keyboard keeps it on desktop hosts. */
        return port == 0u;
    }

    const u64 held = padGetButtons(pad);
    if (!(port == 0u && doa2u_nx_quick_menu_open())) {
        for (int s = 0; s < SOURCE_COUNT; ++s)
            if ((held & sources[s].key) && !(last_held[port] & sources[s].key)) pressed_since[port] |= 1ull << s;
    }
    last_held[port] = held;

    static const uint16_t digital[] = {XBOX_DPAD_UP, XBOX_DPAD_DOWN, XBOX_DPAD_LEFT, XBOX_DPAD_RIGHT,
        XBOX_START, XBOX_BACK};
    for (unsigned b = RECOMP_INPUT_BIND_UP; b <= RECOMP_INPUT_BIND_BACK; ++b)
        if (binding_held(held, b)) gamepad->buttons |= digital[b];
    if (held & HidNpadButton_StickL) gamepad->buttons |= XBOX_LEFT_THUMB;
    if (held & HidNpadButton_StickR) gamepad->buttons |= XBOX_RIGHT_THUMB;

    static const struct { unsigned binding, analog; } analog[] = {
        {RECOMP_INPUT_BIND_A, RECOMP_INPUT_ANALOG_A}, {RECOMP_INPUT_BIND_B, RECOMP_INPUT_ANALOG_B},
        {RECOMP_INPUT_BIND_X, RECOMP_INPUT_ANALOG_X}, {RECOMP_INPUT_BIND_Y, RECOMP_INPUT_ANALOG_Y},
        {RECOMP_INPUT_BIND_BLACK, RECOMP_INPUT_ANALOG_BLACK}, {RECOMP_INPUT_BIND_WHITE, RECOMP_INPUT_ANALOG_WHITE},
        {RECOMP_INPUT_BIND_LTRIG, RECOMP_INPUT_ANALOG_LTRIG}, {RECOMP_INPUT_BIND_RTRIG, RECOMP_INPUT_ANALOG_RTRIG},
    };
    for (size_t i = 0; i < sizeof analog / sizeof analog[0]; ++i)
        gamepad->analog_buttons[analog[i].analog] = binding_held(held, analog[i].binding) ? 0xffu : 0u;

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

bool recomp_input_host_pad_connected(uint32_t port)
{
    if (port >= NX_PORT_COUNT) return false;
    return connected[port] || port == 0u;
}

bool recomp_input_host_pad_name(uint32_t port, char name[RECOMP_INPUT_PAD_NAME_MAX])
{
    name[0] = '\0';
    if (port >= NX_PORT_COUNT || !connected[port]) return false;
    const u32 style = padGetStyleSet(&pads[port]);
    const char *text = (style & HidNpadStyleTag_NpadHandheld) ? "Nintendo Switch (handheld)"
        : (style & HidNpadStyleTag_NpadFullKey) ? "Pro Controller"
        : (style & HidNpadStyleTag_NpadJoyDual) ? "Joy-Con (L/R)"
        : "Nintendo Switch controller";
    snprintf(name, RECOMP_INPUT_PAD_NAME_MAX, "%s", text);
    return true;
}

void recomp_input_host_set_capture_hook(RecompInputCaptureHook hook)
{
    capture_hook = hook;
}

/* ---- Bindings (the game's Rebind and Button Config screens) ----------------- */

const char *recomp_input_host_binding_name(unsigned binding)
{
    return binding < RECOMP_INPUT_BIND_COUNT ? binding_names[binding] : NULL;
}

int recomp_input_host_bound(unsigned binding, bool pad)
{
    return pad && binding < RECOMP_INPUT_BIND_COUNT ? bound_sources[binding] : -1;
}

void recomp_input_host_bind(unsigned binding, bool pad, int source)
{
    if (!pad || binding >= RECOMP_INPUT_BIND_COUNT) return;
    if (source < 0 || source >= SOURCE_COUNT) source = default_sources[binding];
    const int old = bound_sources[binding];
    for (unsigned b = 0u; b < RECOMP_INPUT_BIND_COUNT; ++b)
        if (b != binding && bound_sources[b] == source) bound_sources[b] = old;
    bound_sources[binding] = source;
}

const char *recomp_input_host_source_name(bool pad, int source)
{
    return pad && source >= 0 && source < SOURCE_COUNT ? sources[source].name : NULL;
}

const char *recomp_input_host_source_label(bool pad, int source)
{
    return pad && source >= 0 && source < SOURCE_COUNT ? sources[source].label : NULL;
}

const char *recomp_input_host_port_source_label(uint32_t port, int source)
{
    (void)port;
    return recomp_input_host_source_label(true, source);
}

const char *recomp_input_host_binding_label(unsigned binding)
{
    return binding < RECOMP_INPUT_BIND_COUNT ? recomp_input_host_source_label(true, bound_sources[binding]) : NULL;
}

bool recomp_input_host_playstation_pad(void)
{
    return false;
}

/* The game's own prompts are Xbox's; the Switch's buttons stand in their places. */
RecompInputPromptMode recomp_input_host_prompt_mode(void)
{
    return RECOMP_INPUT_PROMPT_XBOX;
}

int recomp_input_host_source(bool pad, const char *name)
{
    if (!pad || name == NULL) return -1;
    for (int s = 0; s < SOURCE_COUNT; ++s)
        if (strcasecmp(name, sources[s].name) == 0) return s;
    return -1;
}

void recomp_input_host_load_bindings(bool pad, const int sources_in[RECOMP_INPUT_BIND_COUNT],
    const bool given[RECOMP_INPUT_BIND_COUNT])
{
    if (!pad) return;
    int loaded[RECOMP_INPUT_BIND_COUNT];
    memcpy(loaded, default_sources, sizeof loaded);
    for (unsigned b = 0u; b < RECOMP_INPUT_BIND_COUNT; ++b) {
        if (!given[b]) continue;
        const int source = sources_in[b] >= 0 && sources_in[b] < SOURCE_COUNT ? sources_in[b] : -1;
        loaded[b] = source;
        // The binding that had this source by default, and was not given one, leaves it.
        for (unsigned other = 0u; other < RECOMP_INPUT_BIND_COUNT; ++other)
            if (other != b && !given[other] && source >= 0 && loaded[other] == source) loaded[other] = -1;
    }
    memcpy(bound_sources, loaded, sizeof loaded);
}

static int take_from(uint32_t port)
{
    const u64 mask = pressed_since[port];
    pressed_since[port] = 0u;
    for (int s = 0; s < SOURCE_COUNT; ++s)
        if (mask & (1ull << s)) return s;
    return -1;
}

int recomp_input_host_take_press(bool pad)
{
    if (!pad) return -1;
    int found = -1;
    for (uint32_t port = 0u; port < NX_PORT_COUNT; ++port) {
        const int source = take_from(port);
        if (found < 0) found = source;
    }
    return found;
}

int recomp_input_host_take_press_on(uint32_t port)
{
    return port < NX_PORT_COUNT ? take_from(port) : -1;
}

/* Every Switch pad is one model to the bindings: all share one set. */
bool recomp_input_host_pad_id(uint32_t port, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    id[0] = '\0';
    if (port >= NX_PORT_COUNT || !connected[port]) return false;
    snprintf(id, RECOMP_INPUT_PAD_ID_MAX, "057e:switch");
    return true;
}

int recomp_input_host_pad_bound(unsigned binding, const char *pad_id)
{
    (void)pad_id;
    return recomp_input_host_bound(binding, true);
}

bool recomp_input_host_pad_bind(unsigned binding, const char *pad_id, int source)
{
    if (pad_id == NULL || pad_id[0] == '\0') return false;
    recomp_input_host_bind(binding, true, source);
    return true;
}

void recomp_input_host_pad_reset(const char *pad_id)
{
    (void)pad_id;
}

bool recomp_input_host_pad_load(const char *pad_id, const int sources_in[RECOMP_INPUT_BIND_COUNT],
    const bool given[RECOMP_INPUT_BIND_COUNT])
{
    if (pad_id == NULL || pad_id[0] == '\0') return false;
    recomp_input_host_load_bindings(true, sources_in, given);
    return true;
}

bool recomp_input_host_pad_set_id(unsigned index, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    (void)index;
    id[0] = '\0';
    return false;
}

/* ---- Keyboard and mouse: the console has neither ---------------------------- */

void recomp_input_host_keyboard_buttons(RecompInputGamepad *pressed_buttons)
{
    if (pressed_buttons != NULL) memset(pressed_buttons, 0, sizeof *pressed_buttons);
}

void recomp_input_host_set_keyboard_port(uint32_t port)
{
    keyboard_port = port < NX_PORT_COUNT ? port : 0u;
}

uint32_t recomp_input_host_keyboard_port(void)
{
    return keyboard_port;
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
