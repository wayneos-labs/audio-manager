#pragma once
#include <notcurses/notcurses.h>
#include <glib.h>
#include "audio.h"

typedef void (*MenuCb)(int idx, gpointer ud);            /* idx -1: cancelled */
typedef void (*PromptCb)(const char *text, gpointer ud); /* NULL: cancelled */

gboolean ui_init(void);
void ui_stop(void);
int ui_input_fd(void);
int ui_next_input(ncinput *ni); /* 1 = event, 0 = none, -1 = error */
void ui_render(void);
gboolean ui_animating(void);

AuEntry *ui_selected(void);
/* per-channel volume: focused channel of the selected entry, -1 = all channels */
int ui_channel_focus(void);
void ui_set_channel_focus(const AuEntry *e, int ch);
void ui_cycle_channel(void);
/* equalizer band for +/- while the EQ output is selected, -1 = none */
int ui_eq_focus(void);
void ui_cycle_eq(int dir);
gboolean ui_select_name(AuKind k, const char *name); /* switch view and select */
void ui_move(int delta);
void ui_scroll_details(int delta);
void ui_cycle_view(int dir);  /* +1 next, -1 previous */
void ui_set_view(int v);      /* 0..4: Playback, Recording, Outputs, Inputs, Cards */
void ui_set_search(const char *s);

/* Mouse event: updates hover/selection; returns a key to dispatch or 0. */
uint32_t ui_mouse(const ncinput *ni);

/* Modals are stacked; the callback runs after the modal is closed and
 * free_ud (if set) when it is destroyed. */
void ui_menu(const char *title, const char *text, char **items, int sel, const char *tag,
             MenuCb cb, gpointer ud, GDestroyNotify free_ud);
void ui_prompt(const char *title, const char *text, const char *initial, gboolean numeric,
               const char *tag, PromptCb cb, gpointer ud, GDestroyNotify free_ud);
void ui_info(const char *title, const char *text, const char *tag);
gboolean ui_set_text(const char *tag, const char *text);
void ui_close_tag(const char *tag);   /* runs the callback as cancelled */
gboolean ui_modal_active(void);
void ui_modal_input(const ncinput *ni);
