#pragma once
#include "audio.h"

/* Automation shared by the terminal UI and --tray: hotplug auto-switch,
 * per-app memory, defaults for freshly created virtual devices. */

void smart_new_entry(AuEntry *e);                         /* au_init() hook */
void smart_remember(const AuEntry *e, const AuEntry *dev); /* after a user change to a stream; dev NULL = current */
void smart_expect_default(const char *name);              /* make this device default once it appears */
void smart_set_paused(gboolean paused);                   /* tray: while the terminal UI does it */
void smart_cancel_default(const char *name);              /* drop smart_expect_default(name) */
void smart_suspend(int seconds);                          /* no hotplug auto-switch for a while */
