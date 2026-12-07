// SPDX-License-Identifier: GPL-3.0-or-later
/* Desktop renderer features the Switch build leaves out, answering as off.

   Texture packs (texture_pack.cpp) decode PNGs with SDL, the xBRZ upscaler
   (texture_upscale.cpp) and the PlayStation button prompts
   (playstation_buttons.cpp) feed the desktop presenters' texture uploads; the
   OpenGL backend does none of them, so their settings are taken and ignored. */
#include "playstation_buttons.h"
#include "texture_pack.h"
#include "texture_upscale.h"

#include <cstdint>
#include <string>

void recomp_texture_pack_configure(const std::string &textures_folder)
{
    (void)textures_folder;
}

void recomp_playstation_buttons_configure(const std::string &textures_folder, const std::string &art_folder)
{
    (void)textures_folder;
    (void)art_folder;
}

void recomp_playstation_buttons_set_active(bool active)
{
    (void)active;
}

bool recomp_playstation_buttons_active(void)
{
    return false;
}

void recomp_playstation_buttons_set_keyboard_active(bool active)
{
    (void)active;
}

bool recomp_playstation_buttons_keyboard_active(void)
{
    return false;
}

void recomp_playstation_buttons_set_keyboard_labels(const char *const labels[RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT])
{
    (void)labels;
}

uint32_t recomp_playstation_buttons_generation(void)
{
    return 0u;
}

extern "C" bool recomp_texture_upscale_exclude(uint32_t guest_address)
{
    return guest_address != 0u;
}

extern "C" void recomp_texture_upscale_include(uint32_t guest_address)
{
    (void)guest_address;
}

extern "C" bool recomp_texture_upscale_excluded(uint32_t guest_address)
{
    (void)guest_address;
    return false;
}
