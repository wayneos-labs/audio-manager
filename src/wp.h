#pragma once
#include <glib.h>

/* Aliases for GNOME and every other app: WirePlumber 0.4 Lua rules setting
 * node.description / device.description, in
 * ~/.config/wireplumber/{main,bluetooth}.lua.d/51-audio-manager.lua.
 * Only ALSA and Bluetooth devices can be renamed this way. */

gboolean wp_can_rename(const char *name);  /* alsa_* / bluez_* device or card */
void wp_write_aliases(void);              /* from config_alias(); removes files without rules */

/* WirePlumber reads rules only at start. Restarting it recreates all devices
 * (sound drops for a moment) and can pick other defaults, so the current
 * default output and input are set again afterwards. */
void wp_restart(void);
