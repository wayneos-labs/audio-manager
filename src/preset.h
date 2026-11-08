#pragma once
#include <glib.h>

/* Presets: snapshots of the default output/input, every output's and input's
 * volume, mute, balance and port, and every card's profile. Stored in
 * ~/.config/audio-manager/presets.ini as [preset <name>] groups. */

GStrv preset_names(void);              /* sorted; free with g_strfreev */
gboolean preset_save(const char *name); /* overwrites a preset of the same name */
gboolean preset_apply(const char *name);
gboolean preset_delete(const char *name);
