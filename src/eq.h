#pragma once
#include <glib.h>

/* 10-band graphic equalizer: an "Equalizer" output (node am_eq) run by
 * PipeWire's filter-chain service from
 * ~/.config/pipewire/filter-chain.conf.d/50-audio-manager-eq.conf. It plays
 * into a chosen hardware output. Gains change live (pw-cli set-param) and are
 * kept in ~/.config/audio-manager/equalizer.ini. */

#define EQ_BANDS 10
#define EQ_MAX_DB 12
#define EQ_SINK "am_eq"
#define EQ_LIMIT_MIN -12.0f   /* lowest limiter ceiling, dB */
#define EQ_RELEASE_MIN 0.01f  /* limiter release range, s (plugin: 0.01–2) */
#define EQ_RELEASE_MAX 2.0f

extern const int eq_freqs[EQ_BANDS];
extern const char *const eq_preset_names[];
extern const int eq_npresets;

void eq_load(void);
void eq_flush(void);                  /* write pending changes now (on exit) */
gboolean eq_enabled(void);
const char *eq_target(void);          /* output the EQ plays into (name), NULL = not set */
float eq_gain(int band);              /* dB */
void eq_set_gain(int band, float db); /* clamped to ±EQ_MAX_DB; live + saved */
void eq_apply_preset(int idx);
const char *eq_preset_match(void);    /* name of the preset the gains equal, or NULL */
void eq_enable(gboolean on);          /* restarts the filter-chain service */
void eq_set_target(const char *sink); /* restarts the filter-chain service if on */
/* look-ahead limiter (-1 dB ceiling) after the bands; needs swh-plugins */
gboolean eq_limiter_available(void);
gboolean eq_limiter(void);               /* wanted (applies only if available) */
void eq_set_limiter(gboolean on);        /* restarts the filter-chain service if on */
float eq_limit_db(void);                 /* ceiling, EQ_LIMIT_MIN..0 dB */
float eq_release_s(void);
void eq_set_limit(float db);             /* live + saved */
void eq_set_release(float seconds);      /* live + saved */
void eq_sink_ready(void);                /* call when the EQ output appears */
