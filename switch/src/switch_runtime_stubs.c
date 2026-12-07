/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Runtime pieces the Switch build leaves out, answering as unavailable.

   The jukebox's IMPORT DISC row (jukebox_import.c) opens the system's file
   picker with SDL and runs tools/import_soundtrack.py: neither exists on the
   console, so the row reports no importer. Albums copied to the SD card by
   hand still play. */
#include "jukebox_import.h"

#include <string.h>

bool recomp_jukebox_import_available(void)
{
    return false;
}

bool recomp_jukebox_import_start(const char *out)
{
    (void)out;
    return false;
}

RecompJukeboxImport recomp_jukebox_import_poll(char *line, size_t size)
{
    if (line != NULL && size != 0u) line[0] = '\0';
    return RECOMP_JUKEBOX_IMPORT_IDLE;
}
