/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "perf_overlay.h"
#include "input_host_win32.h"
#include "overlay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

const char *recomp_perf_meter_frame(RecompPerfMeter *meter, double now_ms, bool f3_down)
{
    if (f3_down && !meter->held) meter->shown = !meter->shown;
    meter->held = f3_down;
    if (meter->last_ms != 0.0 && now_ms - meter->last_ms > meter->slowest_ms)
        meter->slowest_ms = now_ms - meter->last_ms;
    meter->last_ms = now_ms;
    if (meter->window_ms == 0.0) meter->window_ms = now_ms; /* the first frame opens the window */
    else ++meter->frames;
    const double elapsed = now_ms - meter->window_ms;
    if (elapsed >= 1000.0) {
        snprintf(meter->line, sizeof meter->line, "%.0f FPS  %.1f MS  MAX %.1f",
            meter->frames * 1000.0 / elapsed, elapsed / meter->frames, meter->slowest_ms);
        meter->window_ms = now_ms;
        meter->frames = 0u;
        meter->slowest_ms = 0.0;
    }
    return meter->shown && meter->line[0] != '\0' ? meter->line : NULL;
}

/* doa2u-nx: the Switch quick menu (R3) shows and hides the counter from the
   render thread; the request is taken by the game thread's next frame. */
static volatile int shown_request = -1;
static volatile bool shown_now;

void recomp_perf_overlay_set_shown(bool shown)
{
    shown_request = shown ? 1 : 0;
    shown_now = shown;
}

bool recomp_perf_overlay_shown(void)
{
    return shown_now;
}

void recomp_perf_overlay(const RecompD3dPresenterTarget *target, unsigned output_fps)
{
    static RecompPerfMeter meter;
    static bool configured;
    if (!configured) {
        /* A launcher can show the counter from the start (the Switch's saved choice). */
        const char *shown = getenv("RECOMP_PERF_OVERLAY");
        meter.shown = shown != NULL && strcmp(shown, "0") != 0;
        if (shown_request < 0) shown_now = meter.shown;
        configured = true;
    }
    const int request = shown_request;
    if (request >= 0) {
        meter.shown = request != 0;
        shown_request = -1;
    }
    /* SDL's clock is monotonic, so clock changes cannot skew it. */
    const char *line = recomp_perf_meter_frame(&meter, (double)SDL_GetTicksNS() / 1e6,
        recomp_input_host_key(RECOMP_INPUT_HOST_KEY_F3));
    if (line == NULL) return;
    char combined[80];
    uint32_t text_color = 0xffffffffu;
    float x = 4.0f;
#ifdef __SWITCH__
    /* doa2u-nx: the quick menu's counter is the frame rate alone ("60 FPS"). */
    (void)output_fps;
    const char *end = strstr(line, " FPS");
    snprintf(combined, sizeof combined, "%.*s FPS", end != NULL ? (int)(end - line) : 0, line);
    line = combined;
    /* Green from 55, yellow from 40, red below. */
    const int fps = atoi(line);
    text_color = fps >= 55 ? 0xff40ff40u : fps >= 40 ? 0xffffe040u : 0xffff4040u;
    /* The overlay's 640x480 area is the centred 4:3 part of the screen: in
       16:9 step left past its margin, to the screen's top-left corner. */
    x -= (640.0f * recomp_overlay_display_aspect() * 0.75f - 640.0f) * 0.5f;
#else
    if (output_fps > 0u) {
        snprintf(combined, sizeof combined, "%u OUT  %s", output_fps, line);
        line = combined;
    }
#endif
    recomp_overlay_rect(x, 4.0f, recomp_overlay_text_width(line, 2.0f) + 12.0f, 26.0f, 0xb0000000u);
    recomp_overlay_text(x + 6.0f, 10.0f, 2.0f, text_color, line);
    recomp_overlay_submit(target, recomp_overlay_display_aspect());
}
