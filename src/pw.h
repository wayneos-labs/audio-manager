#pragma once
#include <glib.h>

/* PipeWire clock settings from the "settings" metadata (pw-metadata).
 * Forced values are runtime only: PipeWire forgets them on restart. */
typedef struct {
  int rate;          /* default graph rate (clock.rate) */
  int force_rate;    /* 0 = not forced */
  int quantum;       /* default buffer size in samples */
  int min_quantum, max_quantum;
  int force_quantum; /* 0 = not forced */
  char *allowed;     /* clock.allowed-rates, e.g. "[ 48000 ]" */
} PwSettings;

typedef void (*PwSettingsCb)(const PwSettings *s, gpointer ud); /* s NULL: failed */

void pw_settings_fetch(PwSettingsCb cb, gpointer ud);
void pw_settings_set(const char *key, int value); /* "clock.force-rate" / "clock.force-quantum", 0 = auto */

/* Persistent defaults in ~/.config/pipewire/pipewire.conf.d/50-audio-manager.conf,
 * read when PipeWire starts. 0 = not set; both 0 removes the file. */
void pw_persist_load(int *rate, int *quantum);
gboolean pw_persist_save(int rate, int quantum); /* FALSE on error (logged) or when the file was removed */
const char *pw_persist_path_display(void);        /* with ~ for messages */

/* Virtual devices kept across restarts: pulse.cmd load-module entries in
 * ~/.config/pipewire/pipewire-pulse.conf.d/50-audio-manager.conf, which
 * pipewire-pulse runs when it starts. module + args exactly as loaded. */
gboolean pw_virtual_save(const char *module, const char *args);
void pw_virtual_forget(const char *module, const char *args);
gboolean pw_virtual_saved(const char *module, const char *args);
GPtrArray *pw_virtual_list(void); /* saved "module args" strings; unref when done */
