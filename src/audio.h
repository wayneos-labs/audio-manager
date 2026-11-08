#pragma once
#include <glib.h>
#include <pulse/pulseaudio.h>

#define AU_MAX_PERCENT 150

/* order matches the UI views */
typedef enum { AU_PLAYBACK, AU_RECORDING, AU_OUTPUT, AU_INPUT, AU_CARD, AU_NKINDS } AuKind;

typedef struct {
  char *name, *desc;
  gboolean available;
} AuOption;

typedef struct {
  AuKind kind;
  guint32 index;
  char *name;     /* sink/source/card name; stream: media name */
  char *label;    /* device description or application name */
  char *binary;   /* streams: process binary */
  char *pid;
  char *driver;
  char *app_id;   /* streams: application id, binary or name (per-app memory key) */
  pa_cvolume vol;
  pa_channel_map map;
  gboolean has_vol, mute, corked, monitor;
  guint32 device; /* streams: sink/source index; devices: card index */
  guint32 monitor_src; /* outputs: their monitor source */
  char *active;   /* active port (devices) or profile (cards) */
  GPtrArray *options; /* AuOption: ports or profiles */
} AuEntry;

typedef void (*AuNewFn)(AuEntry *e); /* an entry appeared after the initial load (hotplug, new stream) */

void au_init(AuNewFn on_new);
void au_stop(void);
gboolean au_ready(void);
gboolean au_metering(void);            /* meters running: keep redrawing */
float au_level(const AuEntry *e);      /* live peak 0..1; recording streams show their source */
gboolean au_can_balance(const AuEntry *e);
float au_balance(const AuEntry *e);    /* -1 left .. +1 right */
const char *au_server(void);           /* e.g. "PulseAudio (on PipeWire 1.0.5)"; NULL while disconnected */
GPtrArray *au_list(AuKind k);           /* borrowed */
AuEntry *au_find(AuKind k, guint32 index);
AuEntry *au_find_name(AuKind k, const char *name);
AuEntry *au_default(AuKind k);          /* default output / input */
void au_set_metering(gboolean on);      /* level meters (on by default; the tray needs none) */
gboolean au_is_default(const AuEntry *e);
int au_percent(const AuEntry *e);       /* loudest channel, 100 = 0 dB */
const char *au_device_label(const AuEntry *e); /* streams: their sink/source */
const char *au_option_desc(const AuEntry *e, const char *name);

/* Actions: requests go out asynchronously; failures land in the event log.
 * FALSE when not applicable or not connected. */
gboolean au_set_volume(AuEntry *e, int percent); /* clamped to 0..AU_MAX_PERCENT, keeps balance */
gboolean au_step_volume(AuEntry *e, int delta);  /* ±delta %, snapped to multiples of |delta| */
gboolean au_set_mute(AuEntry *e, gboolean mute);
gboolean au_set_balance(AuEntry *e, float balance);
gboolean au_set_default(AuEntry *e);              /* outputs / inputs */
gboolean au_move(AuEntry *e, guint32 device);     /* streams: to sink / source index */
gboolean au_set_option(AuEntry *e, const char *name); /* port (devices) or profile (cards) */

/* Server modules (virtual devices). They live in pipewire-pulse until unloaded
 * or until it restarts, independent of this client. */
typedef struct {
  guint32 index;
  char *name, *args;
} AuModule;

typedef void (*AuModulesCb)(GPtrArray *mods, gpointer ud); /* AuModule, borrowed; NULL: failed */

void au_modules_fetch(AuModulesCb cb, gpointer ud);
gboolean au_load_module(const char *name, const char *args, const char *what); /* what: for the log */
gboolean au_unload_module(guint32 index, const char *what);
