#include "audio.h"
#include "app.h"
#include "pw.h"
#include <pulse/ext-stream-restore.h>
#include <pulse/glib-mainloop.h>
#include <string.h>

static pa_glib_mainloop *ml;
static pa_context *ctx;
static GPtrArray *lists[AU_NKINDS];
static char *def_sink, *def_source, *server;
static gboolean ready, retry_logged;
static gint64 ready_time; /* when the current connection became ready */
static guint retry_id;
static AuNewFn new_fn;
static AuAliasFn alias_fn;

/* Peak meters: one PEAK_DETECT record stream per output, input and playback
 * stream (pavucontrol's technique), keyed by entry index per kind. */
typedef struct {
  pa_stream *s;
  guint32 src;     /* source recorded from */
  guint32 stream;  /* monitored playback stream, PA_INVALID_INDEX = whole source */
  gboolean dead;   /* server ended the meter stream: recreate on the next sync */
  float level;     /* 0..1 linear peak, decaying */
  gint64 time;     /* last data, monotonic µs */
  float hold;      /* peak-hold value and when it was set */
  gint64 hold_time;
} Meter;

#define PEAK_HOLD_US (1500 * 1000)

static GHashTable *meters[AU_NKINDS];
static guint sync_id;
static gboolean metering = TRUE;

static const char *kind_names[] = {"Playback", "Recording", "Output", "Input", "Card"};

static void connect_server(void);
static void meters_schedule(void);

/* ---------- model ---------- */

static void opt_free(AuOption *o) {
  g_free(o->name);
  g_free(o->desc);
  g_free(o);
}

static void entry_free(AuEntry *e) {
  g_free(e->name);
  g_free(e->label);
  g_free(e->desc);
  g_free(e->binary);
  g_free(e->pid);
  g_free(e->driver);
  g_free(e->app_id);
  g_free(e->active);
  g_free(e->codec);
  g_ptr_array_unref(e->options);
  g_free(e);
}

static AuEntry *entry_new(AuKind k, guint32 index) {
  AuEntry *e = g_new0(AuEntry, 1);
  e->kind = k;
  e->index = index;
  e->device = PA_INVALID_INDEX;
  e->monitor_src = PA_INVALID_INDEX;
  e->options = g_ptr_array_new_with_free_func((GDestroyNotify)opt_free);
  return e;
}

/* devices and cards: own description, shown under the user's alias if set
 * (name must be set first) */
static void set_label(AuEntry *e, const char *desc) {
  const char *alias = alias_fn && !e->monitor ? alias_fn(e->name) : NULL;
  g_free(e->desc);
  g_free(e->label);
  e->desc = g_strdup(desc);
  e->label = g_strdup(alias ? alias : desc);
}

void au_set_alias_fn(AuAliasFn fn) { alias_fn = fn; }

void au_relabel(void) {
  for (int k = AU_OUTPUT; k <= AU_CARD; k++)
    for (guint i = 0; i < lists[k]->len; i++) {
      AuEntry *e = lists[k]->pdata[i];
      g_autofree char *desc = g_strdup(e->desc);
      if (desc)
        set_label(e, desc);
    }
  app_dirty();
}

static void opt_add(AuEntry *e, const char *name, const char *desc, gboolean available) {
  AuOption *o = g_new0(AuOption, 1);
  o->name = g_strdup(name);
  o->desc = g_strdup(desc ? desc : name);
  o->available = available;
  g_ptr_array_add(e->options, o);
}

static int find_pos(AuKind k, guint32 index) {
  for (guint i = 0; i < lists[k]->len; i++)
    if (((AuEntry *)lists[k]->pdata[i])->index == index)
      return i;
  return -1;
}

static gboolean logged(const AuEntry *e) {
  return e->kind >= AU_OUTPUT && !e->monitor; /* hotplug is worth an event line, streams are not */
}

/* replaces the entry with the same index, or appends it */
static void entry_put(AuEntry *e, gboolean announce) {
  int pos = find_pos(e->kind, e->index);
  if (pos >= 0) {
    AuEntry *old = lists[e->kind]->pdata[pos];
    /* a server echo of an older request must not undo newer local changes */
    if (old->vol_pending) {
      e->vol = old->vol;
      e->vol_pending = old->vol_pending;
    }
    if (old->mute_pending) {
      e->mute = old->mute;
      e->mute_pending = old->mute_pending;
    }
    e->appeared = old->appeared;
    e->last_balance = old->last_balance;
    e->placed = old->device == e->device ? old->placed : g_get_monotonic_time();
    if (!e->codec) /* the codec arrives by its own message */
      e->codec = g_steal_pointer(&old->codec);
    entry_free(old);
    lists[e->kind]->pdata[pos] = e;
  } else {
    e->placed = g_get_monotonic_time();
    if (announce)
      e->appeared = g_get_monotonic_time();
    g_ptr_array_add(lists[e->kind], e);
    if (announce && logged(e))
      app_log(LOG_INFO, "%s added: %s", kind_names[e->kind], e->label);
    if (announce && !e->monitor && new_fn)
      new_fn(e);
  }
  meters_schedule();
  app_dirty();
}

static void entry_remove(AuKind k, guint32 index) {
  int pos = find_pos(k, index);
  if (pos < 0)
    return;
  AuEntry *e = lists[k]->pdata[pos];
  if (logged(e))
    app_log(LOG_INFO, "%s removed: %s", kind_names[k], e->label);
  g_ptr_array_remove_index(lists[k], pos);
  meters_schedule();
  app_dirty();
}

static const char *prop(pa_proplist *p, const char *key) {
  return p ? pa_proplist_gets(p, key) : NULL;
}

/* ---------- info callbacks ---------- */

#define ADD_PORTS(e, i)                                                                     \
  do {                                                                                      \
    for (uint32_t n = 0; n < (i)->n_ports; n++)                                             \
      opt_add(e, (i)->ports[n]->name, (i)->ports[n]->description,                           \
              (i)->ports[n]->available != PA_PORT_AVAILABLE_NO);                            \
    if ((i)->active_port)                                                                   \
      (e)->active = g_strdup((i)->active_port->name);                                       \
  } while (0)

static void sink_cb(pa_context *c, const pa_sink_info *i, int eol, void *ud) {
  (void)c;
  if (eol || !i)
    return;
  AuEntry *e = entry_new(AU_OUTPUT, i->index);
  e->name = g_strdup(i->name);
  set_label(e, i->description ? i->description : i->name);
  e->driver = g_strdup(i->driver);
  e->vol = i->volume;
  e->map = i->channel_map;
  e->has_vol = TRUE;
  e->mute = i->mute;
  e->device = i->card;
  e->monitor_src = i->monitor_source;
  ADD_PORTS(e, i);
  entry_put(e, GPOINTER_TO_INT(ud));
}

static void source_cb(pa_context *c, const pa_source_info *i, int eol, void *ud) {
  (void)c;
  if (eol || !i)
    return;
  AuEntry *e = entry_new(AU_INPUT, i->index);
  e->name = g_strdup(i->name);
  e->monitor = i->monitor_of_sink != PA_INVALID_INDEX; /* monitors have no alias */
  set_label(e, i->description ? i->description : i->name);
  e->driver = g_strdup(i->driver);
  e->vol = i->volume;
  e->map = i->channel_map;
  e->has_vol = TRUE;
  e->mute = i->mute;
  e->device = i->card;
  ADD_PORTS(e, i);
  entry_put(e, GPOINTER_TO_INT(ud));
}

static AuEntry *stream_new(AuKind k, guint32 index, const char *name, pa_proplist *p, const char *driver) {
  AuEntry *e = entry_new(k, index);
  const char *app = prop(p, PA_PROP_APPLICATION_NAME);
  const char *media = prop(p, PA_PROP_MEDIA_NAME);
  e->label = g_strdup(app ? app : name);
  e->name = g_strdup(media ? media : name);
  e->binary = g_strdup(prop(p, PA_PROP_APPLICATION_PROCESS_BINARY));
  e->pid = g_strdup(prop(p, PA_PROP_APPLICATION_PROCESS_ID));
  const char *id = prop(p, PA_PROP_APPLICATION_ID);
  e->app_id = g_strdup(id ? id : e->binary ? e->binary : e->label);
  e->driver = g_strdup(driver);
  return e;
}

static void sink_input_cb(pa_context *c, const pa_sink_input_info *i, int eol, void *ud) {
  (void)c;
  if (eol || !i)
    return;
  if (i->owner_module != PA_INVALID_INDEX)
    return; /* internal stream of a virtual device (combine, loopback, echo-cancel) */
  const char *node = prop(i->proplist, "node.name");
  if (node && g_str_has_prefix(node, "am_"))
    return; /* our own filter streams (equalizer output) */
  AuEntry *e = stream_new(AU_PLAYBACK, i->index, i->name, i->proplist, i->driver);
  e->vol = i->volume;
  e->map = i->channel_map;
  e->has_vol = i->has_volume;
  e->mute = i->mute;
  e->corked = i->corked;
  e->device = i->sink;
  entry_put(e, GPOINTER_TO_INT(ud));
}

static void source_output_cb(pa_context *c, const pa_source_output_info *i, int eol, void *ud) {
  (void)c;
  if (eol || !i || i->owner_module != PA_INVALID_INDEX) /* internal streams of virtual devices */
    return;
  /* level meters of any Audio Manager instance or pavucontrol are not apps */
  const char *id = prop(i->proplist, PA_PROP_APPLICATION_ID);
  if (g_strcmp0(id, APP_ID) == 0 || g_strcmp0(id, "org.PulseAudio.pavucontrol") == 0)
    return;
  AuEntry *e = stream_new(AU_RECORDING, i->index, i->name, i->proplist, i->driver);
  e->vol = i->volume;
  e->map = i->channel_map;
  e->has_vol = i->has_volume;
  e->mute = i->mute;
  e->corked = i->corked;
  e->device = i->source;
  entry_put(e, GPOINTER_TO_INT(ud));
}

static void codec_query(const AuEntry *card);

static void card_cb(pa_context *c, const pa_card_info *i, int eol, void *ud) {
  (void)c;
  if (eol || !i)
    return;
  AuEntry *e = entry_new(AU_CARD, i->index);
  e->bluez = g_strcmp0(prop(i->proplist, "device.api"), "bluez5") == 0;
  const char *desc = prop(i->proplist, PA_PROP_DEVICE_DESCRIPTION);
  e->name = g_strdup(i->name);
  set_label(e, desc ? desc : i->name);
  e->driver = g_strdup(i->driver);
  for (uint32_t n = 0; n < i->n_profiles; n++)
    opt_add(e, i->profiles2[n]->name, i->profiles2[n]->description, i->profiles2[n]->available);
  if (i->active_profile2)
    e->active = g_strdup(i->active_profile2->name);
  entry_put(e, GPOINTER_TO_INT(ud));
  if (e->bluez)
    codec_query(e); /* changes with the profile */
}

/* ---------- System sounds (stream-restore role "event") ---------- */

#define EVENT_ROLE "sink-input-by-media-role:event"

static AuEntry *event_entry(const pa_channel_map *map, const pa_cvolume *vol, gboolean mute, const char *device) {
  AuEntry *e = entry_new(AU_PLAYBACK, AU_EVENT_INDEX);
  e->role = TRUE;
  e->label = g_strdup("System sounds");
  e->name = g_strdup("Alerts and notification sounds");
  e->has_vol = TRUE;
  e->map = *map;
  e->vol = *vol;
  e->mute = mute;
  e->active = g_strdup(device);
  return e;
}

static void event_cb(pa_context *c, const pa_ext_stream_restore_info *i, int eol, void *ud) {
  (void)c;
  gboolean *found = ud;
  if (!eol && i) {
    if (g_strcmp0(i->name, EVENT_ROLE) == 0 && pa_channel_map_valid(&i->channel_map) &&
        i->volume.channels == i->channel_map.channels) {
      *found = TRUE;
      entry_put(event_entry(&i->channel_map, &i->volume, i->mute, i->device), FALSE);
    }
    return;
  }
  if (eol > 0 && !*found && !au_find(AU_PLAYBACK, AU_EVENT_INDEX)) {
    /* nothing stored yet: show the default, writing it creates the entry */
    pa_channel_map map;
    pa_cvolume vol;
    pa_channel_map_init_stereo(&map);
    pa_cvolume_reset(&vol, map.channels);
    entry_put(event_entry(&map, &vol, FALSE, NULL), FALSE);
  }
  g_free(found);
}

static void event_read_state(pa_operation *o, void *ud) {
  if (pa_operation_get_state(o) == PA_OPERATION_CANCELLED)
    g_free(ud); /* disconnected before the reply */
}

static void event_read(void) {
  gboolean *found = g_new0(gboolean, 1);
  pa_operation *o = pa_ext_stream_restore_read(ctx, event_cb, found);
  if (!o) {
    g_free(found); /* not supported by the server: no System sounds entry */
    return;
  }
  pa_operation_set_state_callback(o, event_read_state, found);
  pa_operation_unref(o);
}

/* pipewire-pulse applies stream-restore writes asynchronously: a read right
 * after a write or its change notification still returns the old value */
static guint event_timer;

static gboolean event_read_now(gpointer ud) {
  (void)ud;
  event_timer = 0;
  if (ready)
    event_read();
  return G_SOURCE_REMOVE;
}

static void event_read_later(void) {
  if (event_timer)
    g_source_remove(event_timer);
  event_timer = g_timeout_add(300, event_read_now, NULL);
}

static void event_changed(pa_context *c, void *ud) {
  (void)c; (void)ud;
  event_read_later();
}

static void server_cb(pa_context *c, const pa_server_info *i, void *ud) {
  (void)c; (void)ud;
  if (!i)
    return;
  gboolean first = !server;
  g_free(def_sink);
  g_free(def_source);
  g_free(server);
  def_sink = g_strdup(i->default_sink_name);
  def_source = g_strdup(i->default_source_name);
  server = g_strdup(i->server_name); /* "PulseAudio (on PipeWire x.y.z)" */
  if (first)
    app_log(LOG_OK, "Connected to %s", server);
  app_dirty();
}

/* ---------- queries & events ---------- */

static void event_read(void);
static void event_read_later(void);

static void query(AuKind k, guint32 index, gboolean announce) {
  void *ud = GINT_TO_POINTER(announce);
  pa_operation *o = NULL;
  if (k == AU_PLAYBACK && index == AU_EVENT_INDEX) {
    event_read_later();
    return;
  }
  switch (k) {
  case AU_OUTPUT: o = pa_context_get_sink_info_by_index(ctx, index, sink_cb, ud); break;
  case AU_INPUT: o = pa_context_get_source_info_by_index(ctx, index, source_cb, ud); break;
  case AU_PLAYBACK: o = pa_context_get_sink_input_info(ctx, index, sink_input_cb, ud); break;
  case AU_RECORDING: o = pa_context_get_source_output_info(ctx, index, source_output_cb, ud); break;
  case AU_CARD: o = pa_context_get_card_info_by_index(ctx, index, card_cb, ud); break;
  case AU_NKINDS: break;
  }
  if (o)
    pa_operation_unref(o);
}

static void subscribe_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t index, void *ud) {
  (void)ud;
  int fac = t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
  int type = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
  AuKind k;
  switch (fac) {
  case PA_SUBSCRIPTION_EVENT_SERVER:
    pa_operation_unref(pa_context_get_server_info(c, server_cb, NULL));
    return;
  case PA_SUBSCRIPTION_EVENT_SINK: k = AU_OUTPUT; break;
  case PA_SUBSCRIPTION_EVENT_SOURCE: k = AU_INPUT; break;
  case PA_SUBSCRIPTION_EVENT_SINK_INPUT: k = AU_PLAYBACK; break;
  case PA_SUBSCRIPTION_EVENT_SOURCE_OUTPUT: k = AU_RECORDING; break;
  case PA_SUBSCRIPTION_EVENT_CARD: k = AU_CARD; break;
  default: return;
  }
  if (type == PA_SUBSCRIPTION_EVENT_REMOVE)
    entry_remove(k, index);
  else
    query(k, index, type == PA_SUBSCRIPTION_EVENT_NEW);
}

static void load_all(void) {
  /* subscribe first: a device appearing between list reply and subscription would be missed */
  pa_operation_unref(pa_context_subscribe(ctx, PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE |
                                              PA_SUBSCRIPTION_MASK_SINK_INPUT |
                                              PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT |
                                              PA_SUBSCRIPTION_MASK_CARD | PA_SUBSCRIPTION_MASK_SERVER,
                                          NULL, NULL));
  pa_operation_unref(pa_context_get_server_info(ctx, server_cb, NULL));
  pa_operation_unref(pa_context_get_sink_info_list(ctx, sink_cb, NULL));
  pa_operation_unref(pa_context_get_source_info_list(ctx, source_cb, NULL));
  pa_operation_unref(pa_context_get_sink_input_info_list(ctx, sink_input_cb, NULL));
  pa_operation_unref(pa_context_get_source_output_info_list(ctx, source_output_cb, NULL));
  pa_operation_unref(pa_context_get_card_info_list(ctx, card_cb, NULL));
}

/* ---------- peak meters ---------- */

static void meter_read(pa_stream *s, size_t n, void *ud) {
  Meter *m = ud;
  const void *data;
  if (pa_stream_peek(s, &data, &n) < 0)
    return;
  if (!data) {
    if (n)
      pa_stream_drop(s); /* hole */
    return;
  }
  if (n >= sizeof(float)) {
    float v = CLAMP(((const float *)data)[n / sizeof(float) - 1], 0.0f, 1.0f);
    gint64 now = g_get_monotonic_time();
    m->level = MAX(v, m->level * 0.8f); /* fast attack, smooth fall */
    m->time = now;
    if (v >= m->hold || now - m->hold_time > PEAK_HOLD_US) {
      m->hold = v;
      m->hold_time = now;
    }
  }
  pa_stream_drop(s);
}

static void meter_close(pa_stream *s) {
  pa_stream_set_read_callback(s, NULL, NULL);
  pa_stream_set_state_callback(s, NULL, NULL);
  pa_stream_disconnect(s);
  pa_stream_unref(s);
}

/* A meter dropped while the server is still creating its stream: dropping
 * it then makes libpulse treat the server's late answer as a protocol error
 * and the whole connection fails (seen when a monitored app stream moves or
 * ends right after its meter was requested). Keep it until the answer. */
static void meter_orphan_state(pa_stream *s, void *ud) {
  (void)ud;
  pa_stream_state_t st = pa_stream_get_state(s);
  if (st != PA_STREAM_CREATING && st != PA_STREAM_UNCONNECTED)
    meter_close(s); /* ready → disconnect now; failed/terminated → just release */
}

static void meter_free(Meter *m) {
  if (m->s && pa_stream_get_state(m->s) == PA_STREAM_CREATING) {
    pa_stream_set_read_callback(m->s, NULL, NULL);
    pa_stream_set_state_callback(m->s, meter_orphan_state, NULL);
  } else if (m->s) {
    meter_close(m->s);
  }
  g_free(m);
}

/* stream = PA_INVALID_INDEX: the whole source; else that playback stream only */
static gboolean meters_retry(gpointer ud) {
  (void)ud;
  meters_schedule();
  return G_SOURCE_REMOVE;
}

static void meter_state(pa_stream *s, void *ud) {
  Meter *m = ud;
  pa_stream_state_t st = pa_stream_get_state(s);
  if ((st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) && !m->dead) {
    m->dead = TRUE;
    g_timeout_add_seconds(1, meters_retry, NULL); /* delayed: a failing source must not spin */
  }
}

static Meter *meter_new(guint32 src, guint32 stream) {
  Meter *m = g_new0(Meter, 1);
  m->src = src;
  m->stream = stream;
  pa_sample_spec ss = {.format = PA_SAMPLE_FLOAT32NE, .rate = 25, .channels = 1};
  m->s = pa_stream_new(ctx, "Peak detect", &ss, NULL);
  if (!m->s)
    return m;
  if (stream != PA_INVALID_INDEX)
    pa_stream_set_monitor_stream(m->s, stream);
  pa_stream_set_read_callback(m->s, meter_read, m);
  pa_stream_set_state_callback(m->s, meter_state, m);
  pa_buffer_attr attr = {.maxlength = (uint32_t)-1, .fragsize = sizeof(float)};
  char dev[16];
  g_snprintf(dev, sizeof dev, "%u", src);
  if (pa_stream_connect_record(m->s, dev, &attr,
                               PA_STREAM_DONT_MOVE | PA_STREAM_PEAK_DETECT | PA_STREAM_ADJUST_LATENCY |
                               PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND) < 0)
    app_log(LOG_WARN, "Level meter unavailable: %s", pa_strerror(pa_context_errno(ctx)));
  return m;
}

/* source an entry's meter records from, PA_INVALID_INDEX for none */
static guint32 meter_src(const AuEntry *e) {
  if (e->kind == AU_OUTPUT)
    return e->monitor_src;
  if (e->kind == AU_INPUT)
    return e->monitor ? PA_INVALID_INDEX : e->index;
  if (e->kind == AU_PLAYBACK) {
    AuEntry *sink = au_find(AU_OUTPUT, e->device);
    return sink ? sink->monitor_src : PA_INVALID_INDEX;
  }
  return PA_INVALID_INDEX;
}

/* creates/moves/drops meters to match the entry lists */
#define METER_SETTLE_US (1000 * 1000)
static guint settle_id;

static gboolean meters_sync(gpointer ud);

static gboolean meters_settled(gpointer ud) {
  (void)ud;
  settle_id = 0;
  meters_schedule();
  return G_SOURCE_REMOVE;
}

static gboolean meters_sync(gpointer ud) {
  (void)ud;
  sync_id = 0;
  gboolean settle = FALSE;
  if (!metering) {
    for (int k = 0; k < AU_NKINDS; k++)
      g_hash_table_remove_all(meters[k]);
    return G_SOURCE_REMOVE;
  }
  if (!ready)
    return G_SOURCE_REMOVE;
  for (int k = AU_PLAYBACK; k <= AU_INPUT; k++) {
    if (k == AU_RECORDING)
      continue; /* shown with their source's level */
    GHashTableIter it;
    gpointer key, val;
    g_hash_table_iter_init(&it, meters[k]);
    while (g_hash_table_iter_next(&it, &key, &val)) {
      AuEntry *e = au_find(k, GPOINTER_TO_UINT(key));
      Meter *m = val;
      /* gone, moved, index reused by another stream, or ended by the server */
      if (!e || meter_src(e) != m->src || m->dead ||
          m->stream != (k == AU_PLAYBACK ? e->index : PA_INVALID_INDEX))
        g_hash_table_iter_remove(&it);
    }
    for (guint i = 0; i < lists[k]->len; i++) {
      AuEntry *e = lists[k]->pdata[i];
      guint32 src = meter_src(e);
      if (src == PA_INVALID_INDEX || g_hash_table_contains(meters[k], GUINT_TO_POINTER(e->index)))
        continue;
      /* pipewire-pulse 1.0.5: if a monitored app stream vanishes while its
       * meter is being created, the server sends one message too many and
       * libpulse drops the whole connection. Apps often recreate or move
       * streams right after appearing (e.g. when the default output
       * changes), so wait until a stream has stayed on its output. */
      if (k == AU_PLAYBACK && g_get_monotonic_time() - e->placed < METER_SETTLE_US) {
        settle = TRUE;
        continue;
      }
      g_hash_table_insert(meters[k], GUINT_TO_POINTER(e->index),
                          meter_new(src, k == AU_PLAYBACK ? e->index : PA_INVALID_INDEX));
    }
  }
  if (settle && !settle_id)
    settle_id = g_timeout_add(METER_SETTLE_US / 1000 / 2, meters_settled, NULL);
  return G_SOURCE_REMOVE;
}

static void meters_schedule(void) {
  if (!sync_id)
    sync_id = g_idle_add(meters_sync, NULL);
}

static void clear_model(void) {
  for (int k = 0; k < AU_NKINDS; k++)
    g_hash_table_remove_all(meters[k]);
  for (int k = 0; k < AU_NKINDS; k++)
    g_ptr_array_set_size(lists[k], 0);
  g_clear_pointer(&def_sink, g_free);
  g_clear_pointer(&def_source, g_free);
  g_clear_pointer(&server, g_free);
  app_dirty();
}

static gboolean reconnect(gpointer ud) {
  (void)ud;
  retry_id = 0;
  connect_server();
  return G_SOURCE_REMOVE;
}

static void lost(void) {
  if (retry_id) /* a failed connect can report twice */
    return;
  if (ready)
    app_log(LOG_ERR, "Lost connection to the sound server, retrying…");
  else if (!retry_logged)
    app_log(LOG_ERR, "Cannot connect to the sound server (%s), retrying…", pa_strerror(pa_context_errno(ctx)));
  retry_logged = TRUE;
  ready = FALSE;
  clear_model();
  retry_id = g_timeout_add_seconds(2, reconnect, NULL);
}

static void state_cb(pa_context *c, void *ud) {
  (void)ud;
  switch (pa_context_get_state(c)) {
  case PA_CONTEXT_READY:
    ready = TRUE;
    ready_time = g_get_monotonic_time();
    retry_logged = FALSE;
    load_all();
    pa_ext_stream_restore_set_subscribe_cb(ctx, event_changed, NULL);
    pa_operation_unref(pa_ext_stream_restore_subscribe(ctx, 1, NULL, NULL));
    event_read();
    break;
  case PA_CONTEXT_FAILED:
  case PA_CONTEXT_TERMINATED:
    lost();
    break;
  default:
    break;
  }
}

static void connect_server(void) {
  if (ctx) {
    pa_context_set_state_callback(ctx, NULL, NULL);
    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
  }
  pa_proplist *p = pa_proplist_new();
  pa_proplist_sets(p, PA_PROP_APPLICATION_NAME, APP_WINDOW_TITLE);
  pa_proplist_sets(p, PA_PROP_APPLICATION_ID, APP_ID);
  ctx = pa_context_new_with_proplist(pa_glib_mainloop_get_api(ml), APP_WINDOW_TITLE, p);
  pa_proplist_free(p);
  pa_context_set_state_callback(ctx, state_cb, NULL);
  pa_context_set_subscribe_callback(ctx, subscribe_cb, NULL);
  if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0)
    lost();
}

/* ---------- public ---------- */

void au_init(AuNewFn on_new) {
  new_fn = on_new;
  ml = pa_glib_mainloop_new(NULL);
  for (int k = 0; k < AU_NKINDS; k++) {
    lists[k] = g_ptr_array_new_with_free_func((GDestroyNotify)entry_free);
    meters[k] = g_hash_table_new_full(NULL, NULL, NULL, (GDestroyNotify)meter_free);
  }
  connect_server();
}

void au_stop(void) {
  if (!ml)
    return; /* never started (second tray instance) */
  for (int k = 0; k < AU_NKINDS; k++)
    g_hash_table_remove_all(meters[k]);
  if (ctx) {
    pa_context_set_state_callback(ctx, NULL, NULL);
    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
    ctx = NULL;
  }
  if (ml)
    pa_glib_mainloop_free(ml);
  ml = NULL;
}

gboolean au_ready(void) { return ready; }

gboolean au_settled(void) {
  return ready && g_get_monotonic_time() - ready_time > AU_SETTLE_US;
}

gboolean au_card_is_new(guint32 card) {
  AuEntry *c = au_find(AU_CARD, card);
  return c && c->appeared && g_get_monotonic_time() - c->appeared < AU_SETTLE_US;
}

gboolean au_metering(void) {
  return ready && (g_hash_table_size(meters[AU_OUTPUT]) || g_hash_table_size(meters[AU_INPUT]));
}

/* meter of an entry if it has fresh data; recording streams use their source's */
static Meter *live_meter(const AuEntry *e) {
  AuKind k = e->kind == AU_RECORDING ? AU_INPUT : e->kind;
  guint32 idx = e->kind == AU_RECORDING ? e->device : e->index;
  Meter *m = k < AU_NKINDS ? g_hash_table_lookup(meters[k], GUINT_TO_POINTER(idx)) : NULL;
  if (!m || g_get_monotonic_time() - m->time > 250 * 1000)
    return NULL; /* no data: silent or suspended */
  return m;
}

float au_level(const AuEntry *e) {
  Meter *m = live_meter(e);
  return m ? m->level : 0;
}

float au_peak(const AuEntry *e) {
  Meter *m = live_meter(e);
  return m ? m->hold : 0;
}

gboolean au_can_balance(const AuEntry *e) {
  return e->has_vol && pa_channel_map_can_balance(&e->map);
}

float au_balance(const AuEntry *e) {
  return au_can_balance(e) ? pa_cvolume_get_balance(&e->vol, &e->map) : 0;
}
const char *au_server(void) { return server; }
GPtrArray *au_list(AuKind k) { return lists[k]; }

void au_set_metering(gboolean on) {
  metering = on;
  meters_schedule();
}

AuEntry *au_find_name(AuKind k, const char *name) {
  for (guint i = 0; name && i < lists[k]->len; i++)
    if (g_strcmp0(((AuEntry *)lists[k]->pdata[i])->name, name) == 0)
      return lists[k]->pdata[i];
  return NULL;
}

AuEntry *au_find(AuKind k, guint32 index) {
  int pos = find_pos(k, index);
  return pos >= 0 ? lists[k]->pdata[pos] : NULL;
}

gboolean au_is_default(const AuEntry *e) {
  const char *def = e->kind == AU_OUTPUT ? def_sink : e->kind == AU_INPUT ? def_source : NULL;
  return def && e->name && g_str_equal(def, e->name);
}

int au_percent(const AuEntry *e) {
  return (int)(((guint64)pa_cvolume_max(&e->vol) * 100 + PA_VOLUME_NORM / 2) / PA_VOLUME_NORM);
}

const char *au_device_label(const AuEntry *e) {
  AuKind k = e->kind == AU_PLAYBACK ? AU_OUTPUT : e->kind == AU_RECORDING ? AU_INPUT : AU_CARD;
  AuEntry *d = au_find(k, e->device);
  return d ? d->label : NULL;
}

const char *au_option_desc(const AuEntry *e, const char *name) {
  for (guint i = 0; name && i < e->options->len; i++) {
    AuOption *o = e->options->pdata[i];
    if (g_str_equal(o->name, name))
      return o->desc;
  }
  return name;
}

/* ---------- actions ---------- */

/* Every request carries an Op; it is freed by its reply callback or, when the
 * context goes away first, by the cancel hook. */
typedef enum { OP_PLAIN, OP_VOL, OP_MUTE } OpKind;

typedef struct {
  char *what;     /* for the log */
  char *module, *args; /* module loads to keep across restarts */
  OpKind kind;
  AuKind ekind;   /* entry with a pending local value (OP_VOL / OP_MUTE) */
  guint32 index;
} Op;

static Op *op_new(const char *what, OpKind kind, const AuEntry *e) {
  Op *o = g_new0(Op, 1);
  o->what = g_strdup(what);
  o->kind = kind;
  if (e) {
    o->ekind = e->kind;
    o->index = e->index;
  }
  return o;
}

static void op_free(Op *o) {
  g_free(o->what);
  g_free(o->module);
  g_free(o->args);
  g_free(o);
}

/* a pending volume/mute request finished: once none is left, re-read the
 * entry so a failed or superseded request cannot leave a stale local value */
static void op_settle(Op *o) {
  AuEntry *e = o->kind != OP_PLAIN ? au_find(o->ekind, o->index) : NULL;
  if (!e)
    return;
  int *pending = o->kind == OP_VOL ? &e->vol_pending : &e->mute_pending;
  if (*pending > 0 && --*pending == 0)
    query(o->ekind, o->index, FALSE);
}

static void op_state_cb(pa_operation *po, void *ud) {
  if (pa_operation_get_state(po) == PA_OPERATION_CANCELLED)
    op_free(ud);
}

static void op_cb(pa_context *c, int success, void *ud) {
  Op *o = ud;
  if (!success)
    app_log(LOG_ERR, "%s failed: %s", o->what, pa_strerror(pa_context_errno(c)));
  op_settle(o);
  op_free(o);
}

/* takes ownership of u */
static gboolean op(pa_operation *po, Op *u) {
  if (!po) {
    app_log(LOG_ERR, "%s failed: %s", u->what, pa_strerror(pa_context_errno(ctx)));
    op_free(u);
    return FALSE;
  }
  pa_operation_set_state_callback(po, op_state_cb, u);
  pa_operation_unref(po);
  return TRUE;
}

/* System sounds live in the stream-restore database, not on a stream */
static pa_operation *event_write(const AuEntry *e, const pa_cvolume *v, gboolean mute, Op *u) {
  pa_ext_stream_restore_info info = {
    .name = EVENT_ROLE, .channel_map = e->map, .volume = *v, .device = e->active, .mute = mute,
  };
  return pa_ext_stream_restore_write(ctx, PA_UPDATE_REPLACE, &info, 1, TRUE, op_cb, u);
}

static gboolean apply_volume(AuEntry *e, pa_cvolume v) {
  Op *u = op_new("Volume change", OP_VOL, e);
  pa_operation *o = NULL;
  switch (e->role ? AU_NKINDS : e->kind) {
  case AU_NKINDS: o = event_write(e, &v, e->mute, u); break;
  case AU_OUTPUT: o = pa_context_set_sink_volume_by_index(ctx, e->index, &v, op_cb, u); break;
  case AU_INPUT: o = pa_context_set_source_volume_by_index(ctx, e->index, &v, op_cb, u); break;
  case AU_PLAYBACK: o = pa_context_set_sink_input_volume(ctx, e->index, &v, op_cb, u); break;
  case AU_RECORDING: o = pa_context_set_source_output_volume(ctx, e->index, &v, op_cb, u); break;
  default: op_free(u); return FALSE;
  }
  if (!op(o, u))
    return FALSE;
  /* fast key repeat and drags build on this; entry_put keeps it until the
   * last request is answered */
  e->vol = v;
  e->vol_pending++;
  app_dirty();
  return TRUE;
}

gboolean au_set_volume(AuEntry *e, int pct) {
  if (!ready || !e->has_vol)
    return FALSE;
  pa_cvolume v = e->vol;
  pa_volume_t target = (pa_volume_t)((guint64)CLAMP(pct, 0, AU_MAX_PERCENT) * PA_VOLUME_NORM / 100);
  if (pa_cvolume_max(&v) == PA_VOLUME_MUTED) {
    /* all channels are 0: the balance is gone, use the one from before */
    pa_cvolume_set(&v, v.channels, target);
    if (target && au_can_balance(e) && e->last_balance != 0)
      pa_cvolume_set_balance(&v, &e->map, e->last_balance);
  } else {
    if (au_can_balance(e))
      e->last_balance = pa_cvolume_get_balance(&v, &e->map);
    pa_cvolume_scale(&v, target); /* keeps the balance */
  }
  return apply_volume(e, v);
}

gboolean au_set_channel(AuEntry *e, int ch, int pct) {
  if (!ready || !e->has_vol || ch < 0 || ch >= e->vol.channels)
    return FALSE;
  pa_cvolume v = e->vol;
  v.values[ch] = (pa_volume_t)((guint64)CLAMP(pct, 0, AU_MAX_PERCENT) * PA_VOLUME_NORM / 100);
  return apply_volume(e, v);
}

int au_channel_percent(const AuEntry *e, int ch) {
  if (ch < 0 || ch >= e->vol.channels)
    return 0;
  return (int)(((guint64)e->vol.values[ch] * 100 + PA_VOLUME_NORM / 2) / PA_VOLUME_NORM);
}

gboolean au_set_balance(AuEntry *e, float balance) {
  if (!ready || !au_can_balance(e))
    return FALSE;
  pa_cvolume v = e->vol;
  if (!pa_cvolume_set_balance(&v, &e->map, CLAMP(balance, -1.0f, 1.0f)))
    return FALSE;
  e->last_balance = CLAMP(balance, -1.0f, 1.0f);
  return apply_volume(e, v);
}

gboolean au_set_mute(AuEntry *e, gboolean mute) {
  if (!ready || !e->has_vol)
    return FALSE;
  Op *u = op_new(mute ? "Mute" : "Unmute", OP_MUTE, e);
  pa_operation *o = NULL;
  switch (e->role ? AU_NKINDS : e->kind) {
  case AU_NKINDS: o = event_write(e, &e->vol, mute, u); break;
  case AU_OUTPUT: o = pa_context_set_sink_mute_by_index(ctx, e->index, mute, op_cb, u); break;
  case AU_INPUT: o = pa_context_set_source_mute_by_index(ctx, e->index, mute, op_cb, u); break;
  case AU_PLAYBACK: o = pa_context_set_sink_input_mute(ctx, e->index, mute, op_cb, u); break;
  case AU_RECORDING: o = pa_context_set_source_output_mute(ctx, e->index, mute, op_cb, u); break;
  default: op_free(u); return FALSE;
  }
  if (!op(o, u))
    return FALSE;
  e->mute = mute;
  e->mute_pending++;
  app_dirty();
  return TRUE;
}

gboolean au_set_default(AuEntry *e) {
  if (!ready || (e->kind != AU_OUTPUT && e->kind != AU_INPUT))
    return FALSE;
  Op *u = op_new("Setting the default device", OP_PLAIN, NULL);
  return op(e->kind == AU_OUTPUT ? pa_context_set_default_sink(ctx, e->name, op_cb, u)
                                 : pa_context_set_default_source(ctx, e->name, op_cb, u), u);
}

gboolean au_move(AuEntry *e, guint32 device) {
  if (!ready || (e->kind != AU_PLAYBACK && e->kind != AU_RECORDING))
    return FALSE;
  Op *u = op_new("Moving the stream", OP_PLAIN, NULL);
  return op(e->kind == AU_PLAYBACK ? pa_context_move_sink_input_by_index(ctx, e->index, device, op_cb, u)
                                   : pa_context_move_source_output_by_index(ctx, e->index, device, op_cb, u),
            u);
}

gboolean au_set_option(AuEntry *e, const char *name) {
  if (!ready)
    return FALSE;
  Op *u = op_new(e->kind == AU_CARD ? "Profile switch" : "Port switch", OP_PLAIN, NULL);
  pa_operation *o = NULL;
  switch (e->kind) {
  case AU_OUTPUT: o = pa_context_set_sink_port_by_index(ctx, e->index, name, op_cb, u); break;
  case AU_INPUT: o = pa_context_set_source_port_by_index(ctx, e->index, name, op_cb, u); break;
  case AU_CARD: o = pa_context_set_card_profile_by_index(ctx, e->index, name, op_cb, u); break;
  default: op_free(u); return FALSE;
  }
  return op(o, u);
}

/* ---------- modules ---------- */

typedef struct {
  AuModulesCb cb;
  gpointer ud;
  GPtrArray *mods;
} ModFetch;

static void mod_free(AuModule *m) {
  g_free(m->name);
  g_free(m->args);
  g_free(m);
}

static void module_cb(pa_context *c, const pa_module_info *i, int eol, void *ud) {
  (void)c;
  ModFetch *f = ud;
  if (!eol && i) {
    AuModule *m = g_new0(AuModule, 1);
    m->index = i->index;
    m->name = g_strdup(i->name);
    m->args = g_strdup(i->argument ? i->argument : "");
    g_ptr_array_add(f->mods, m);
    return;
  }
  f->cb(eol < 0 ? NULL : f->mods, f->ud);
  g_ptr_array_unref(f->mods);
  g_free(f);
}

/* context lost before the list arrived: answer the caller anyway */
static void fetch_state_cb(pa_operation *po, void *ud) {
  ModFetch *f = ud;
  if (pa_operation_get_state(po) != PA_OPERATION_CANCELLED)
    return;
  f->cb(NULL, f->ud);
  g_ptr_array_unref(f->mods);
  g_free(f);
}

void au_modules_fetch(AuModulesCb cb, gpointer ud) {
  if (!ready) {
    cb(NULL, ud);
    return;
  }
  ModFetch *f = g_new0(ModFetch, 1);
  f->cb = cb;
  f->ud = ud;
  f->mods = g_ptr_array_new_with_free_func((GDestroyNotify)mod_free);
  pa_operation *o = pa_context_get_module_info_list(ctx, module_cb, f);
  if (o) {
    pa_operation_set_state_callback(o, fetch_state_cb, f);
    pa_operation_unref(o);
    return;
  }
  cb(NULL, ud);
  g_ptr_array_unref(f->mods);
  g_free(f);
}

static void load_cb(pa_context *c, uint32_t index, void *ud) {
  Op *o = ud;
  if (index == PA_INVALID_INDEX)
    app_log(LOG_ERR, "Creating %s failed: %s", o->what, pa_strerror(pa_context_errno(c)));
  else if (o->module && pw_virtual_save(o->module, o->args))
    app_log(LOG_OK, "Created %s (kept after restarts)", o->what);
  else
    app_log(LOG_OK, "Created %s", o->what);
  op_free(o);
}

gboolean au_load_module(const char *name, const char *args, const char *what, gboolean keep) {
  if (!ready)
    return FALSE;
  Op *u = op_new(what, OP_PLAIN, NULL);
  if (keep) {
    u->module = g_strdup(name);
    u->args = g_strdup(args);
  }
  return op(pa_context_load_module(ctx, name, args, load_cb, u), u);
}

static void unload_cb(pa_context *c, int success, void *ud) {
  Op *o = ud;
  if (success)
    app_log(LOG_OK, "Removed %s", o->what);
  else
    app_log(LOG_ERR, "Removing %s failed: %s", o->what, pa_strerror(pa_context_errno(c)));
  op_free(o);
}

gboolean au_unload_module(guint32 index, const char *what) {
  if (!ready)
    return FALSE;
  Op *u = op_new(what, OP_PLAIN, NULL);
  return op(pa_context_unload_module(ctx, index, unload_cb, u), u);
}

AuEntry *au_default(AuKind k) {
  return au_find_name(k, k == AU_OUTPUT ? def_sink : k == AU_INPUT ? def_source : NULL);
}

gboolean au_step_volume(AuEntry *e, int delta) {
  int cur = au_percent(e), step = ABS(delta);
  if (!step)
    return FALSE;
  /* snap to the step grid so 37% → 40% / 35% */
  int pct = delta > 0 ? (cur / step + 1) * step : ((cur + step - 1) / step - 1) * step;
  return au_set_volume(e, pct);
}

/* ---------- Bluetooth codecs ---------- */

/* pipewire-pulse answers messages to /card/<name>/bluez:
 *   list-codecs  → [{"name":"sbc","description":"SBC"},...]  (for the active profile)
 *   get-codec    → "sbc" or null
 *   switch-codec "<name>" */

typedef struct {
  guint32 index;     /* card */
  AuCodecsCb cb;     /* list-codecs only */
  gpointer ud;
  char *codec;       /* switch-codec: target, for the log */
} CodecReq;

static void codec_req_free(CodecReq *r) {
  g_free(r->codec);
  g_free(r);
}

static void codec_req_state(pa_operation *po, void *ud) {
  CodecReq *r = ud;
  if (pa_operation_get_state(po) != PA_OPERATION_CANCELLED)
    return;
  if (r->cb)
    r->cb(NULL, r->ud);
  codec_req_free(r);
}

static char *bluez_path(const AuEntry *card) {
  return g_strdup_printf("/card/%s/bluez", card->name);
}

static gboolean codec_send(const AuEntry *card, const char *msg, const char *params,
                           pa_context_string_cb_t cb, CodecReq *r) {
  g_autofree char *path = bluez_path(card);
  pa_operation *o = pa_context_send_message_to_object(ctx, path, msg, params, cb, r);
  if (!o) {
    codec_req_free(r);
    return FALSE;
  }
  pa_operation_set_state_callback(o, codec_req_state, r);
  pa_operation_unref(o);
  return TRUE;
}

/* next "key":"value" string after p; returns the position after it */
static const char *json_str(const char *p, const char *key, char **out) {
  g_autofree char *needle = g_strdup_printf("\"%s\":\"", key);
  const char *s = p ? strstr(p, needle) : NULL;
  if (!s)
    return NULL;
  s += strlen(needle);
  const char *e = strchr(s, '"');
  if (!e)
    return NULL;
  *out = g_strndup(s, e - s);
  return e + 1;
}

static void get_codec_cb(pa_context *c, int success, char *response, void *ud) {
  (void)c;
  CodecReq *r = ud;
  AuEntry *card = au_find(AU_CARD, r->index);
  if (success && card && response) {
    g_free(card->codec);
    /* "name" or null */
    card->codec = response[0] == '"' ? g_strndup(response + 1, strcspn(response + 1, "\"")) : NULL;
    app_dirty();
  }
  codec_req_free(r);
}

static void codec_query(const AuEntry *card) {
  if (!ready || !card->bluez)
    return;
  CodecReq *r = g_new0(CodecReq, 1);
  r->index = card->index;
  codec_send(card, "get-codec", NULL, get_codec_cb, r);
}

static void list_codecs_cb(pa_context *c, int success, char *response, void *ud) {
  (void)c;
  CodecReq *r = ud;
  GPtrArray *list = NULL;
  if (success && response) {
    list = g_ptr_array_new_with_free_func((GDestroyNotify)opt_free);
    /* one {…} object per codec; look for the keys only inside it */
    for (const char *p = strchr(response, '{'); p; p = strchr(p, '{')) {
      const char *end = strchr(p, '}');
      if (!end)
        break;
      g_autofree char *obj = g_strndup(p, end - p + 1);
      char *name = NULL, *desc = NULL;
      json_str(obj, "name", &name);
      json_str(obj, "description", &desc);
      if (name) {
        AuOption *o = g_new0(AuOption, 1);
        o->name = name;
        o->desc = desc ? desc : g_strdup(name);
        o->available = TRUE;
        g_ptr_array_add(list, o);
      } else {
        g_free(desc);
      }
      p = end + 1;
    }
  }
  r->cb(list, r->ud);
  if (list)
    g_ptr_array_unref(list);
  codec_req_free(r);
}

void au_codecs_fetch(const AuEntry *card, AuCodecsCb cb, gpointer ud) {
  if (!ready || !card->bluez) {
    cb(NULL, ud);
    return;
  }
  CodecReq *r = g_new0(CodecReq, 1);
  r->index = card->index;
  r->cb = cb;
  r->ud = ud;
  if (!codec_send(card, "list-codecs", NULL, list_codecs_cb, r))
    cb(NULL, ud);
}

static void switch_codec_cb(pa_context *c, int success, char *response, void *ud) {
  (void)response;
  CodecReq *r = ud;
  AuEntry *card = au_find(AU_CARD, r->index);
  if (success)
    app_log(LOG_OK, "%s: codec → %s", card ? card->label : "Bluetooth", r->codec);
  else
    app_log(LOG_ERR, "Switching codec to %s failed: %s", r->codec, pa_strerror(pa_context_errno(c)));
  if (card)
    codec_query(card);
  codec_req_free(r);
}

gboolean au_set_codec(const AuEntry *card, const char *codec) {
  if (!ready || !card->bluez || strchr(codec, '"'))
    return FALSE;
  CodecReq *r = g_new0(CodecReq, 1);
  r->index = card->index;
  r->codec = g_strdup(codec);
  g_autofree char *param = g_strdup_printf("\"%s\"", codec);
  if (codec_send(card, "switch-codec", param, switch_codec_cb, r))
    return TRUE;
  app_log(LOG_ERR, "Switching codec failed: %s", pa_strerror(pa_context_errno(ctx)));
  return FALSE;
}
