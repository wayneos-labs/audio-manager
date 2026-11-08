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
