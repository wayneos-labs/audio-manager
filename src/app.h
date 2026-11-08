#pragma once
#include <glib.h>

typedef enum { LOG_INFO, LOG_OK, LOG_WARN, LOG_ERR } LogLevel;

typedef struct {
  gint64 time;   /* wall clock, µs */
  LogLevel level;
  char *msg;
} LogEntry;

#define APP_ID        "io.github.audio_manager"
#define APP_TRAY_NAME "io.github.audio_manager.Tray"
#define APP_UI_NAME   "io.github.audio_manager.UI"
#define APP_WINDOW_TITLE "Audio Manager"  /* the shell extension finds the window by it */

void log_open(const char *mode);  /* "tui" or "tray"; tray lines are tagged */
void app_log(LogLevel level, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
GQueue *app_logs(void);
void app_dirty(void);
void app_on_dirty(void (*fn)(void)); /* tray: react to model changes */
void app_quit(void);
GMainLoop *app_main_loop(void);
