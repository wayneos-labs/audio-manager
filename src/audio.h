#pragma once
#include <glib.h>
#include <pulse/pulseaudio.h>

#define AU_MAX_PERCENT 150
#define AU_EVENT_INDEX 0xFFFFFFFEu /* the "System sounds" pseudo-entry in Playback */
#define AU_SETTLE_US (5 * G_USEC_PER_SEC) /* hotplug window and reconnect grace period */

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
  char *label;    /* shown name: alias, device description or application name */
  char *desc;     /* devices and cards: their own description (label without alias) */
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
  gboolean bluez; /* cards: Bluetooth device (codec selection) */
  gboolean role;  /* playback pseudo-entry for a stream role (System sounds); active = its device */
  char *codec;    /* bluez cards: active codec, NULL = unknown/none */
  GPtrArray *options; /* AuOption: ports or profiles */
  /* local state, kept when the server replaces the entry */
  int vol_pending, mute_pending; /* requests in flight: e->vol / e->mute are ours until answered */
  gint64 appeared;     /* monotonic time it was announced as new, 0 = from the initial list */
  float last_balance;  /* restored when raising the volume from 0 */
  gint64 placed;       /* monotonic time the entry got its current device (meters wait for it to settle) */
} AuEntry;

typedef void (*AuNewFn)(AuEntry *e); /* an entry appeared after the initial load (hotplug, new stream) */

void au_init(AuNewFn on_new);
typedef const char *(*AuAliasFn)(const char *name); /* device/card name → alias or NULL */
void au_set_alias_fn(AuAliasFn fn); /* before au_init */
void au_relabel(void);              /* aliases changed */
void au_stop(void);
gboolean au_ready(void);
gboolean au_settled(void);             /* connected long enough that new devices are real hotplug */
gboolean au_card_is_new(guint32 card); /* card appeared within AU_SETTLE_US */
gboolean au_metering(void);            /* meters running: keep redrawing */
float au_level(const AuEntry *e);      /* live peak 0..1; recording streams show their source */
float au_peak(const AuEntry *e);       /* highest level of the last 1.5 s (peak hold) */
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
gboolean au_set_channel(AuEntry *e, int ch, int percent); /* one channel only */
int au_channel_percent(const AuEntry *e, int ch);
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
/* what: for the log; keep: also run it when PipeWire starts (pw_virtual_save) */
gboolean au_load_module(const char *name, const char *args, const char *what, gboolean keep);
gboolean au_unload_module(guint32 index, const char *what);

/* Bluetooth codecs of a bluez card for its active profile (AuOption list,
 * borrowed; NULL: failed). The active one is card->codec. */
typedef void (*AuCodecsCb)(GPtrArray *codecs, gpointer ud);
void au_codecs_fetch(const AuEntry *card, AuCodecsCb cb, gpointer ud);
gboolean au_set_codec(const AuEntry *card, const char *codec);
