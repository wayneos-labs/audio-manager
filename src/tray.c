#include "tray.h"
#include "app.h"
#include "audio.h"
#include "config.h"
#include "eq.h"
#include "preset.h"
#include "smart.h"
#include <gio/gio.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

/* The top-bar icon is drawn by our GNOME Shell extension
 * (gnome-shell-extension/), which talks to this interface. */
#define TRAY_PATH  "/io/github/audio_manager/Tray"
#define TRAY_IFACE "io.github.audio_manager.Tray"
#define MAX_MENU_DEVICES 8
#define TRAY_STEP 5

enum { M_SEPARATOR = 1 << 0, M_DISABLED = 1 << 1, M_CHECK = 1 << 2, M_CHECKED = 1 << 3 };

static const char iface_xml[] =
  "<node><interface name='" TRAY_IFACE "'>"
  "<property name='IconName' type='s' access='read'/>"
  "<method name='Open'/>"
  "<method name='CloseUi'/>"
  "<method name='GetMenu'><arg type='a(usu)' direction='out'/></method>"
  "<method name='ActivateMenu'><arg type='u' direction='in'/></method>"
  "<method name='Scroll'><arg type='i' direction='in'/></method>"
  "<method name='ToggleMute'/>"
  "</interface></node>";

typedef void (*MenuCb)(gpointer ud);

typedef struct {
  char *label;
  unsigned flags;
  MenuCb cb;
  gpointer ud;
  GDestroyNotify free_ud;
} MenuItem;

static GDBusConnection *bus;
static GPtrArray *menu; /* MenuItem*, id = index */
static char *icon;
static gboolean started;
static gboolean ui_open;
static int exit_status;
static guint update_id;

static gboolean name_has_owner(GDBusConnection *c, const char *name) {
  g_autoptr(GVariant) r = g_dbus_connection_call_sync(
      c, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
      g_variant_new("(s)", name), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
  gboolean owned = FALSE;
  if (r)
    g_variant_get(r, "(b)", &owned);
  return owned;
}

static char *self_exe(void) {
  char *exe = g_file_read_link("/proc/self/exe", NULL);
  /* after a reinstall the running binary shows up as "<path> (deleted)" */
  if (exe && g_str_has_suffix(exe, " (deleted)"))
    exe[strlen(exe) - strlen(" (deleted)")] = '\0';
  return exe ? exe : g_strdup("audio-manager");
}

static void open_ui(gpointer ud) {
  (void)ud;
  if (ui_open) {
    app_log(LOG_INFO, "Terminal UI is already open");
    return;
  }
  g_autofree char *exe = self_exe();
  g_autofree char *gt = g_find_program_in_path("gnome-terminal");
  const char *gt_argv[] = {"gnome-terminal", "--geometry=125x35", "--", exe, NULL};
  const char *x_argv[] = {"x-terminal-emulator", "-e", exe, NULL};
  g_autoptr(GError) err = NULL;
  if (!g_spawn_async(NULL, (char **)(gt ? gt_argv : x_argv), NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &err))
    app_log(LOG_ERR, "Opening terminal failed: %s", err->message);
}

/* the terminal UI exits on SIGTERM and its terminal window closes with it */
static void close_ui(void) {
  g_autoptr(GVariant) r = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
      "GetConnectionUnixProcessID", g_variant_new("(s)", APP_UI_NAME), G_VARIANT_TYPE("(u)"),
      G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
  guint32 pid = 0;
  if (r)
    g_variant_get(r, "(u)", &pid);
  if (pid > 1)
    kill((pid_t)pid, SIGTERM);
}

/* ---------- icon & menu ---------- */

static void set_icon(const char *name) {
  if (g_strcmp0(icon, name) == 0)
    return;
  g_free(icon);
  icon = g_strdup(name);
  if (!bus)
    return;
  GVariantBuilder changed;
  g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&changed, "{sv}", "IconName", g_variant_new_string(icon));
  g_dbus_connection_emit_signal(bus, NULL, TRAY_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                g_variant_new("(sa{sv}as)", TRAY_IFACE, &changed, NULL), NULL);
}

/* our own mixer icon (GNOME's volume icon is already in the top bar);
 * dimmed while the default output is muted or the sound server is gone */
static void update_icon(void) {
  AuEntry *out = au_default(AU_OUTPUT);
  set_icon(!out || out->mute || au_percent(out) == 0 ? "audio-manager-muted-symbolic"
           : ui_open ? "audio-manager-open-symbolic" : "audio-manager-symbolic");
}

static void menu_item_free(MenuItem *it) {
  if (it->free_ud)
    it->free_ud(it->ud);
  g_free(it->label);
  g_free(it);
}

static void menu_add(const char *label, unsigned flags, MenuCb cb, gpointer ud, GDestroyNotify free_ud) {
  MenuItem *it = g_new0(MenuItem, 1);
  it->label = g_strdup(label);
  it->flags = flags;
  it->cb = cb;
  it->ud = ud;
  it->free_ud = free_ud;
  g_ptr_array_add(menu, it);
}

static void step_output(int dir) {
  AuEntry *out = au_default(AU_OUTPUT);
  if (out)
    au_step_volume(out, dir * TRAY_STEP);
}

static void mute_cb(gpointer ud) {
  AuEntry *e = au_default(GPOINTER_TO_INT(ud));
  if (e)
    au_set_mute(e, !e->mute);
}

static void default_cb(gpointer ud) {
  char *name = ud;
  AuKind k = name[0] == 'o' ? AU_OUTPUT : AU_INPUT; /* "o:<name>" / "i:<name>" */
  AuEntry *e = au_find_name(k, name + 2);
  if (e && au_set_default(e))
    app_log(LOG_OK, "Default %s → %s", k == AU_OUTPUT ? "output" : "input", e->label);
}

static void open_cb(gpointer ud) { open_ui(ud); }

static void preset_cb(gpointer ud) { preset_apply(ud); }

static void eq_cb(gpointer ud) {
  (void)ud;
  eq_enable(!eq_enabled());
}

static void quit_cb(gpointer ud) {
  (void)ud;
  app_log(LOG_INFO, "Quit from indicator");
  app_quit();
}

/* switch for the default device's mute, then its alternatives */
static void device_section(AuKind k, const char *what) {
  AuEntry *def = au_default(k);
  g_autofree char *head = def ? g_strdup_printf("%s  %d%%", what, au_percent(def)) : g_strdup(what);
  menu_add(head, M_CHECK | (def && !def->mute ? M_CHECKED : 0) | (def ? 0 : M_DISABLED), mute_cb,
           GINT_TO_POINTER(k), NULL);
  GPtrArray *l = au_list(k);
  int n = 0;
  for (guint i = 0; i < l->len && n < MAX_MENU_DEVICES; i++) {
    AuEntry *e = l->pdata[i];
    if (e->monitor)
      continue;
    n++;
    g_autofree char *label = g_strdup_printf("%s %s", e == def ? "●" : "○", e->label);
    menu_add(label, 0, default_cb, g_strconcat(k == AU_OUTPUT ? "o:" : "i:", e->name, NULL), g_free);
  }
  if (!n)
    menu_add(au_ready() ? "None" : "Sound server not connected", M_DISABLED, NULL, NULL, NULL);
}

static void build_menu(void) {
  if (menu)
    g_ptr_array_unref(menu);
  menu = g_ptr_array_new_with_free_func((GDestroyNotify)menu_item_free);
  menu_add("Open Audio Manager", ui_open ? M_DISABLED : 0, open_cb, NULL, NULL);
  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  device_section(AU_OUTPUT, "Output");
  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  device_section(AU_INPUT, "Microphone");
  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  /* while the terminal UI is open it owns the EQ state */
  menu_add(ui_open ? "Equalizer  (in Audio Manager)" : "Equalizer",
           M_CHECK | (eq_enabled() ? M_CHECKED : 0) | (au_ready() && !ui_open ? 0 : M_DISABLED), eq_cb, NULL, NULL);
  menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  g_auto(GStrv) presets = preset_names();
  for (char **p = presets; *p; p++) {
    g_autofree char *label = g_strdup_printf("Preset: %s", *p);
    menu_add(label, au_ready() ? 0 : M_DISABLED, preset_cb, g_strdup(*p), g_free);
  }
  if (*presets)
    menu_add(NULL, M_SEPARATOR, NULL, NULL, NULL);
  menu_add("Quit", 0, quit_cb, NULL, NULL);
}

static gboolean update_now(gpointer ud) {
  (void)ud;
  update_id = 0;
  update_icon();
  return G_SOURCE_REMOVE;
}

static void schedule_update(void) {
  if (!update_id)
    update_id = g_timeout_add(200, update_now, NULL); /* coalesce bursts */
}

/* ---------- D-Bus interface for the shell extension ---------- */

static void method_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                        const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)ud;
  if (g_str_equal(method, "GetMenu")) {
    build_menu();
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(usu)"));
    for (guint i = 0; i < menu->len; i++) {
      MenuItem *it = menu->pdata[i];
      g_variant_builder_add(&b, "(usu)", i, it->label ? it->label : "", it->flags);
    }
    g_dbus_method_invocation_return_value(inv, g_variant_new("(a(usu))", &b));
    return;
  }
  g_dbus_method_invocation_return_value(inv, NULL);
  if (g_str_equal(method, "Open")) {
    open_ui(NULL);
  } else if (g_str_equal(method, "CloseUi")) {
    close_ui();
  } else if (g_str_equal(method, "Scroll")) {
    gint32 dir;
    g_variant_get(params, "(i)", &dir);
    step_output(dir > 0 ? 1 : -1);
  } else if (g_str_equal(method, "ToggleMute")) {
    mute_cb(GINT_TO_POINTER(AU_OUTPUT));
  } else if (g_str_equal(method, "ActivateMenu")) {
    guint32 id;
    g_variant_get(params, "(u)", &id);
    MenuItem *it = menu && id < menu->len ? menu->pdata[id] : NULL;
    if (it && it->cb && !(it->flags & (M_DISABLED | M_SEPARATOR)))
      it->cb(it->ud);
  }
}

static GVariant *get_property(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                              const char *prop, GError **err, gpointer ud) {
  (void)c; (void)sender; (void)path; (void)iface; (void)prop; (void)err; (void)ud;
  return g_variant_new_string(icon ? icon : "audio-manager-muted-symbolic");
}

/* ---------- terminal UI presence ---------- */

static void ui_appeared(GDBusConnection *c, const char *name, const char *owner, gpointer ud) {
  (void)c; (void)name; (void)owner; (void)ud;
  if (ui_open)
    return;
  ui_open = TRUE;
  smart_set_paused(TRUE);
  app_log(LOG_INFO, "Terminal UI opened — background automation paused");
  update_icon();
}

static void ui_vanished(GDBusConnection *c, const char *name, gpointer ud) {
  (void)c; (void)name; (void)ud;
  if (!ui_open)
    return;
  ui_open = FALSE;
  config_load(); /* pick up settings, per-app memory, aliases and EQ the terminal UI saved */
  eq_load();
  au_relabel();
  smart_set_paused(FALSE);
  app_log(LOG_INFO, "Terminal UI closed — background automation resumed");
  update_icon();
}

/* ---------- lifecycle ---------- */

static void on_bus(GDBusConnection *c, const char *name, gpointer ud) {
  (void)name; (void)ud;
  static const GDBusInterfaceVTable vt = {.method_call = method_call, .get_property = get_property};
  g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(iface_xml, NULL);
  bus = c;
  g_dbus_connection_register_object(c, TRAY_PATH, info->interfaces[0], &vt, NULL, NULL, NULL);
}

static void on_acquired(GDBusConnection *c, const char *name, gpointer ud) {
  (void)c; (void)name; (void)ud;
  started = TRUE;
  log_open("tray");
  config_load();
  eq_load();
  app_on_dirty(schedule_update);
  au_set_alias_fn(config_alias);
  au_init(smart_new_entry);
  au_set_metering(FALSE);
  g_bus_watch_name(G_BUS_TYPE_SESSION, APP_UI_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE, ui_appeared, ui_vanished,
                   NULL, NULL);
  app_log(LOG_OK, "Running in background (top-bar indicator)");
  update_now(NULL);
}

static void on_lost(GDBusConnection *c, const char *name, gpointer ud) {
  (void)name; (void)ud;
  if (!c) {
    fprintf(stderr, "No session bus — the indicator needs a desktop session\n");
    exit_status = 1;
  } else if (!started) {
    /* already running in the background: just bring up the terminal UI */
    ui_open = name_has_owner(c, APP_UI_NAME);
    open_ui(NULL);
  } else {
    app_log(LOG_ERR, "Lost bus name %s, exiting", APP_TRAY_NAME);
  }
  app_quit();
}

static gboolean on_signal(gpointer ud) {
  (void)ud;
  app_quit();
  return G_SOURCE_CONTINUE;
}

int tray_main(void) {
  g_unix_signal_add(SIGTERM, on_signal, NULL); /* logout: save pending per-app memory */
  g_unix_signal_add(SIGINT, on_signal, NULL);
  g_bus_own_name(G_BUS_TYPE_SESSION, APP_TRAY_NAME, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, on_bus, on_acquired,
                 on_lost, NULL, NULL);
  g_main_loop_run(app_main_loop());
  config_flush();
  eq_flush();
  au_stop();
  return exit_status;
}
