#include "weather.h"

#include <arpa/inet.h>
#include <axoverlay.h>
#include <axsdk/axparameter.h>
#include <cairo/cairo.h>
#include <curl/curl.h>
#include <errno.h>
#include <glib-unix.h>
#include <glib.h>
#include <jansson.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define APP_NAME "acap_weather"
#ifndef APP_VERSION
#define APP_VERSION "1.0.4"
#endif
#define DEFAULT_CITY "Warszawa"
#define DEFAULT_INTERVAL_SEC 300
#define MIN_INTERVAL_SEC 30
#define MAX_INTERVAL_SEC 3600
#define DEFAULT_BG_TRANSPARENCY 25
#define ERROR_RETRY_SEC 30
#define API_PORT 18765
#define MAX_LOG_ENTRIES 16
#define MAX_TRACKED_STREAMS 16

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef enum {
    FONT_SMALL = 0,
    FONT_MEDIUM = 1,
    FONT_LARGE = 2
} FontScale;

typedef struct {
    char city[128];
    AppLanguage language;
    int update_interval_sec;
    enum axoverlay_position_type position;
    FontScale font_scale;
    bool show_overlay;
    int bg_transparency_pct;
} AppConfig;

typedef struct {
    char time_str[16];
    char level[16];
    char msg[224];
} LogEntry;

typedef struct {
    gint id;
    gint camera;
    gint width;
    gint height;
    gint rotation;
    char type[16];
    gint ovl_w;
    gint ovl_h;
    long last_seen_epoch;
} TrackedStream;

typedef struct {
    GMutex mutex;
    GCond worker_cond;
    GMainLoop *main_loop;
    GThread *worker_thread;
    GThread *http_thread;
    AXParameter *param_handle;

    int http_listen_fd;
    gint overlay_id;
    bool overlay_ready;

    AppConfig config;
    WeatherData weather;
    char last_error[256];
    char status_text[256];

    char progress_state[16];
    int progress_pct;
    long next_refresh_epoch;
    char progress_msg[224];

    LogEntry logs[MAX_LOG_ENTRIES];
    int log_count;

    TrackedStream streams[MAX_TRACKED_STREAMS];
    int stream_count;

    bool shutdown_requested;
    bool fetch_now;
    bool fetch_in_progress;
    bool position_dirty;
    bool overlay_dirty;
    bool ui_idle_scheduled;
} AppState;

static AppState g_app;

static enum axoverlay_position_type parse_position(const char *val) {
    if (!val) return AXOVERLAY_TOP_LEFT;
    if (strcmp(val, "top_right") == 0) return AXOVERLAY_TOP_RIGHT;
    if (strcmp(val, "bottom_left") == 0) return AXOVERLAY_BOTTOM_LEFT;
    if (strcmp(val, "bottom_right") == 0) return AXOVERLAY_BOTTOM_RIGHT;
    return AXOVERLAY_TOP_LEFT;
}

static FontScale parse_font_scale(const char *val) {
    if (!val) return FONT_MEDIUM;
    if (strcmp(val, "small") == 0) return FONT_SMALL;
    if (strcmp(val, "large") == 0) return FONT_LARGE;
    return FONT_MEDIUM;
}

static bool parse_bool_param(const char *val) {
    if (!val) return true;
    return (strcmp(val, "yes") == 0 || strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
}

static int parse_interval_param(const char *val) {
    if (!val || !val[0]) return DEFAULT_INTERVAL_SEC;
    int v = atoi(val);
    if (v < MIN_INTERVAL_SEC) v = MIN_INTERVAL_SEC;
    if (v > MAX_INTERVAL_SEC) v = MAX_INTERVAL_SEC;
    return v;
}

static int parse_transparency_param(const char *val) {
    if (!val || !val[0]) return DEFAULT_BG_TRANSPARENCY;
    int v = atoi(val);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    return v;
}

static const char *tr_ui(AppLanguage lang, const char *pl, const char *en, const char *de) {
    switch (lang) {
        case LANG_EN: return en;
        case LANG_DE: return de;
        case LANG_PL:
        default:      return pl;
    }
}

static void format_weather_status_locked(void) {
    if (!g_app.weather.valid) {
        return;
    }
    AppLanguage lang = g_app.config.language;
    const WeatherData *w = &g_app.weather;
    const char *desc = weather_code_description(w->weather_code, w->cloud_cover_pct, lang);
    const char *wdir = weather_wind_direction_str(w->wind_direction_deg, lang);

    switch (lang) {
        case LANG_EN:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "%s | %.1f°C | Cloud cover: %d%% (%s) | Humidity: %d%% | Wind: %.1f km/h %s | Updated: %s",
                     w->resolved_city, w->temperature_c, w->cloud_cover_pct, desc,
                     w->humidity_pct, w->wind_speed_kmh, wdir, w->updated_at);
            break;
        case LANG_DE:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "%s | %.1f°C | Bewölkung: %d%% (%s) | Luftfeuchtigkeit: %d%% | Wind: %.1f km/h %s | Akt.: %s",
                     w->resolved_city, w->temperature_c, w->cloud_cover_pct, desc,
                     w->humidity_pct, w->wind_speed_kmh, wdir, w->updated_at);
            break;
        case LANG_PL:
        default:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "%s | %.1f°C | Zachmurzenie: %d%% (%s) | Wilgotność: %d%% | Wiatr: %.1f km/h %s | Akt.: %s",
                     w->resolved_city, w->temperature_c, w->cloud_cover_pct, desc,
                     w->humidity_pct, w->wind_speed_kmh, wdir, w->updated_at);
            break;
    }
}

static gint align16(gint value) {
    return ((value + 15) / 16) * 16;
}

static gint align16_down(gint value) {
    return (value / 16) * 16;
}

static const char *stream_type_name(enum axoverlay_stream_type type) {
    switch (type) {
        case AXOVERLAY_STREAM_JPEG:  return "JPEG";
        case AXOVERLAY_STREAM_H264:  return "H264";
        case AXOVERLAY_STREAM_H265:  return "H265";
        case AXOVERLAY_STREAM_YCBCR: return "YCBCR";
        case AXOVERLAY_STREAM_VOUT:  return "VOUT";
        case AXOVERLAY_STREAM_RGB:   return "RGB";
        case AXOVERLAY_STREAM_AV1:   return "AV1";
        case AXOVERLAY_STREAM_OTHER: return "OTHER";
        default:                     return "UNKNOWN";
    }
}

static void record_stream_render_locked(const struct axoverlay_stream_data *stream,
                                        gint ovl_w,
                                        gint ovl_h) {
    if (!stream) return;

    long now = (long)time(NULL);
    int idx = -1;
    for (int i = 0; i < g_app.stream_count; i++) {
        if (g_app.streams[i].id == stream->id) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (g_app.stream_count < MAX_TRACKED_STREAMS) {
            idx = g_app.stream_count++;
        } else {
            idx = 0;
            for (int i = 1; i < MAX_TRACKED_STREAMS; i++) {
                if (g_app.streams[i].last_seen_epoch < g_app.streams[idx].last_seen_epoch) {
                    idx = i;
                }
            }
        }
    }

    TrackedStream *ts = &g_app.streams[idx];
    ts->id = stream->id;
    ts->camera = stream->camera;
    ts->width = stream->width;
    ts->height = stream->height;
    ts->rotation = stream->rotation;
    snprintf(ts->type, sizeof(ts->type), "%s", stream_type_name(stream->type));
    ts->ovl_w = ovl_w;
    ts->ovl_h = ovl_h;
    ts->last_seen_epoch = now;
}

static gint clamp_int(gint v, gint lo, gint hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void push_log_locked(const char *level, const char *msg) {
    if (!msg || !msg[0]) return;

    /* Avoid duplicate consecutive message */
    if (g_app.log_count > 0 && strcmp(g_app.logs[0].msg, msg) == 0) {
        return;
    }

    int move_cnt = g_app.log_count < MAX_LOG_ENTRIES ? g_app.log_count : (MAX_LOG_ENTRIES - 1);
    if (move_cnt > 0) {
        memmove(&g_app.logs[1], &g_app.logs[0], (size_t)move_cnt * sizeof(LogEntry));
    }

    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) != NULL) {
        strftime(g_app.logs[0].time_str, sizeof(g_app.logs[0].time_str), "%H:%M:%S", &tm_now);
    } else {
        snprintf(g_app.logs[0].time_str, sizeof(g_app.logs[0].time_str), "--:--:--");
    }
    snprintf(g_app.logs[0].level, sizeof(g_app.logs[0].level), "%s", level ? level : "loading");
    snprintf(g_app.logs[0].msg, sizeof(g_app.logs[0].msg), "%s", msg);

    if (g_app.log_count < MAX_LOG_ENTRIES) {
        g_app.log_count++;
    }
}

static void set_progress_locked(const char *state, int percent, long next_epoch, const char *msg) {
    snprintf(g_app.progress_state, sizeof(g_app.progress_state), "%s", state ? state : "loading");
    g_app.progress_pct = clamp_int(percent, 0, 100);
    g_app.next_refresh_epoch = next_epoch;
    snprintf(g_app.progress_msg, sizeof(g_app.progress_msg), "%s", msg ? msg : "");

    const char *lvl = (strcmp(g_app.progress_state, "ok") == 0) ? "ok"
                    : (strcmp(g_app.progress_state, "error") == 0 ? "err" : "loading");
    push_log_locked(lvl, g_app.progress_msg);
}

static void draw_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    double radius = r;
    if (radius > w / 2.0) radius = w / 2.0;
    if (radius > h / 2.0) radius = h / 2.0;

    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI / 2.0, 0.0);
    cairo_arc(cr, x + w - radius, y + h - radius, radius, 0.0, M_PI / 2.0);
    cairo_arc(cr, x + radius, y + h - radius, radius, M_PI / 2.0, M_PI);
    cairo_arc(cr, x + radius, y + radius, radius, M_PI, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
}

static void draw_cloud_shape(cairo_t *cr, double cx, double cy, double s,
                             double r, double g, double b, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_new_path(cr);
    cairo_arc(cr, cx - 0.22 * s, cy + 0.08 * s, 0.22 * s, 0.0, 2.0 * M_PI);
    cairo_arc(cr, cx - 0.02 * s, cy - 0.08 * s, 0.27 * s, 0.0, 2.0 * M_PI);
    cairo_arc(cr, cx + 0.23 * s, cy + 0.06 * s, 0.21 * s, 0.0, 2.0 * M_PI);
    cairo_rectangle(cr, cx - 0.24 * s, cy + 0.05 * s, 0.48 * s, 0.25 * s);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_sun_shape(cairo_t *cr, double cx, double cy, double rad) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, 0.98, 0.80, 0.08, 0.98);
    cairo_arc(cr, cx, cy, rad, 0.0, 2.0 * M_PI);
    cairo_fill(cr);

    cairo_set_line_width(cr, fmax(1.5, rad * 0.22));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    for (int i = 0; i < 8; i++) {
        double ang = i * (M_PI / 4.0);
        double x1 = cx + cos(ang) * (rad * 1.38);
        double y1 = cy + sin(ang) * (rad * 1.38);
        double x2 = cx + cos(ang) * (rad * 1.85);
        double y2 = cy + sin(ang) * (rad * 1.85);
        cairo_move_to(cr, x1, y1);
        cairo_line_to(cr, x2, y2);
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_weather_icon(cairo_t *cr, double x, double y, double size,
                              int wcode, int cloud_pct) {
    double cx = x + size * 0.5;
    double cy = y + size * 0.5;

    bool is_storm = (wcode >= 95);
    bool is_snow = (wcode >= 71 && wcode <= 77) || (wcode == 85 || wcode == 86);
    bool is_rain = (wcode >= 51 && wcode <= 67) || (wcode >= 80 && wcode <= 82);
    bool is_fog = (wcode == 45 || wcode == 48);
    bool is_clear = (wcode == 0) || (wcode < 0 && cloud_pct <= 15);
    bool is_partly = (wcode == 1 || wcode == 2) || (wcode < 0 && cloud_pct > 15 && cloud_pct <= 65);

    if (is_clear) {
        draw_sun_shape(cr, cx, cy, size * 0.22);
    } else if (is_partly) {
        draw_sun_shape(cr, cx - size * 0.14, cy - size * 0.14, size * 0.16);
        draw_cloud_shape(cr, cx + size * 0.06, cy + size * 0.08, size * 0.72,
                         0.93, 0.96, 1.0, 0.95);
    } else if (is_fog) {
        draw_cloud_shape(cr, cx, cy - size * 0.08, size * 0.70,
                         0.82, 0.86, 0.92, 0.90);
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0.80, 0.86, 0.94, 0.90);
        cairo_set_line_width(cr, fmax(1.8, size * 0.06));
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (int i = 0; i < 2; i++) {
            double ly = cy + size * (0.24 + i * 0.13);
            cairo_move_to(cr, cx - size * 0.28, ly);
            cairo_line_to(cr, cx + size * 0.28, ly);
        }
        cairo_stroke(cr);
        cairo_restore(cr);
    } else if (is_storm) {
        draw_cloud_shape(cr, cx, cy - size * 0.10, size * 0.76,
                         0.62, 0.68, 0.78, 0.96);
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0.99, 0.88, 0.20, 1.0);
        cairo_move_to(cr, cx + size * 0.02, cy + size * 0.06);
        cairo_line_to(cr, cx - size * 0.10, cy + size * 0.26);
        cairo_line_to(cr, cx + size * 0.01, cy + size * 0.26);
        cairo_line_to(cr, cx - size * 0.06, cy + size * 0.44);
        cairo_line_to(cr, cx + size * 0.14, cy + size * 0.20);
        cairo_line_to(cr, cx + size * 0.03, cy + size * 0.20);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_restore(cr);
    } else if (is_rain) {
        draw_cloud_shape(cr, cx, cy - size * 0.10, size * 0.76,
                         0.76, 0.83, 0.92, 0.96);
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0.22, 0.74, 0.97, 0.98);
        cairo_set_line_width(cr, fmax(1.8, size * 0.06));
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (int i = -1; i <= 1; i++) {
            double rx = cx + i * size * 0.18;
            cairo_move_to(cr, rx, cy + size * 0.18);
            cairo_line_to(cr, rx - size * 0.06, cy + size * 0.36);
        }
        cairo_stroke(cr);
        cairo_restore(cr);
    } else if (is_snow) {
        draw_cloud_shape(cr, cx, cy - size * 0.10, size * 0.76,
                         0.85, 0.90, 0.96, 0.96);
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0.95, 0.98, 1.0, 0.98);
        for (int i = -1; i <= 1; i++) {
            double sx = cx + i * size * 0.18;
            double sy = cy + size * (i == 0 ? 0.34 : 0.24);
            cairo_arc(cr, sx, sy, fmax(2.0, size * 0.055), 0.0, 2.0 * M_PI);
            cairo_fill(cr);
        }
        cairo_restore(cr);
    } else {
        draw_cloud_shape(cr, cx, cy + size * 0.02, size * 0.80,
                         0.84, 0.89, 0.95, 0.96);
    }
}

static gboolean select_stream_cb(gint camera,
                                 gint width,
                                 gint height,
                                 gint rotation,
                                 gboolean is_mirrored,
                                 enum axoverlay_stream_type type) {
    gboolean accept = TRUE;

    /* Skip raw internal YCBCR analytics streams and invalid dimensions.
     * Accept all cameras/view areas/quad views and all viewable stream types
     * (H264, H265, AV1, JPEG, VOUT, RGB, OTHER) at any resolution. */
    if (type == AXOVERLAY_STREAM_YCBCR || width <= 0 || height <= 0) {
        accept = FALSE;
    }

    syslog(LOG_INFO, "Stream detected: cam=%d %dx%d rot=%d mirrored=%d type=%s -> %s",
           camera, width, height, rotation, is_mirrored ? 1 : 0,
           stream_type_name(type), accept ? "ACCEPT" : "SKIP");
    return accept;
}

static void adjustment_overlay_cb(gint id,
                                  struct axoverlay_stream_data *stream,
                                  enum axoverlay_position_type *postype,
                                  gfloat *overlay_x,
                                  gfloat *overlay_y,
                                  gint *overlay_width,
                                  gint *overlay_height,
                                  gpointer user_data) {
    (void)id;
    (void)postype;
    (void)overlay_x;
    (void)overlay_y;
    (void)user_data;

    if (!stream || !overlay_width || !overlay_height) {
        return;
    }

    gint stream_w = stream->width;
    gint stream_h = stream->height;
    if (stream->rotation == 90 || stream->rotation == 270) {
        gint tmp = stream_w;
        stream_w = stream_h;
        stream_h = tmp;
    }

    if (stream_w <= 0 || stream_h <= 0) {
        return;
    }

    /* Deterministic per-stream 16px-aligned overlay canvas that always fits within
     * stream bounds (supports multi-channel, View Areas, low-res substreams,
     * 4K/8K, non-16:9 aspect ratios, and 90/270 corridor rotation). */
    gint max_allowed_w = align16_down(stream_w);
    gint max_allowed_h = align16_down(stream_h);
    if (max_allowed_w < 16) max_allowed_w = stream_w;
    if (max_allowed_h < 16) max_allowed_h = stream_h;

    gint target_w = align16((gint)(stream_w * 0.55));
    gint min_w = (max_allowed_w >= 192) ? 192 : max_allowed_w;
    target_w = clamp_int(target_w, min_w, max_allowed_w);
    if (target_w > 1440) target_w = 1440;
    target_w = align16_down(target_w);
    if (target_w < 16) target_w = max_allowed_w;

    gint h_by_stream = (gint)(stream_h * 0.25);
    gint h_by_width = (gint)(target_w * 0.35);
    gint target_h = align16(h_by_stream < h_by_width ? h_by_stream : h_by_width);
    gint min_h = (max_allowed_h >= 64) ? 64 : max_allowed_h;
    target_h = clamp_int(target_h, min_h, max_allowed_h);
    if (target_h > 480) target_h = 480;
    target_h = align16_down(target_h);
    if (target_h < 16) target_h = max_allowed_h;

    *overlay_width = target_w;
    *overlay_height = target_h;
}

static void render_overlay_cb(gpointer rendering_context,
                              gint id,
                              struct axoverlay_stream_data *stream,
                              enum axoverlay_position_type postype,
                              gfloat overlay_x,
                              gfloat overlay_y,
                              gint overlay_width,
                              gint overlay_height,
                              gpointer user_data) {
    (void)id;
    (void)overlay_x;
    (void)overlay_y;
    (void)user_data;

    cairo_t *cr = (cairo_t *)rendering_context;
    if (!cr || overlay_width <= 0 || overlay_height <= 0) {
        return;
    }

    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
    cairo_paint(cr);
    cairo_restore(cr);

    AppConfig cfg;
    WeatherData weather;
    char err_msg[256];

    g_mutex_lock(&g_app.mutex);
    record_stream_render_locked(stream, overlay_width, overlay_height);
    cfg = g_app.config;
    weather = g_app.weather;
    snprintf(err_msg, sizeof(err_msg), "%s", g_app.last_error);
    g_mutex_unlock(&g_app.mutex);

    if (!cfg.show_overlay) {
        return;
    }

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double scale_mult = 1.0;
    if (cfg.font_scale == FONT_SMALL) scale_mult = 0.78;
    else if (cfg.font_scale == FONT_LARGE) scale_mult = 1.20;

    double base_font = fmax(7.0, (double)overlay_height * 0.135 * scale_mult);
    double title_font = base_font * 1.18;
    double body_font = base_font * 0.94;
    double pad_x = fmax(5.0, base_font * 0.75);
    double pad_y = fmax(4.0, base_font * 0.55);
    double margin = fmax(3.0, overlay_height * 0.04);
    double icon_size = weather.valid ? (title_font * 2.15) : 0.0;
    double icon_gap = weather.valid ? (pad_x * 0.75) : 0.0;

    char line1[256];
    char line2[256];
    char line3[256];

    if (weather.valid) {
        const char *desc = weather_code_description(weather.weather_code,
                                                    weather.cloud_cover_pct,
                                                    cfg.language);
        const char *wdir = weather_wind_direction_str(weather.wind_direction_deg, cfg.language);

        snprintf(line1, sizeof(line1), "%s   %.1f°C%s",
                 weather.resolved_city[0] ? weather.resolved_city : weather.requested_city,
                 weather.temperature_c,
                 weather.stale ? " (!)" : "");
        switch (cfg.language) {
            case LANG_EN:
                snprintf(line2, sizeof(line2), "Cloud cover: %d%% (%s)",
                         weather.cloud_cover_pct, desc);
                if (wdir[0] != '\0') {
                    snprintf(line3, sizeof(line3), "Humidity: %d%%   Wind: %.1f km/h (%s)",
                             weather.humidity_pct, weather.wind_speed_kmh, wdir);
                } else {
                    snprintf(line3, sizeof(line3), "Humidity: %d%%   Wind: %.1f km/h",
                             weather.humidity_pct, weather.wind_speed_kmh);
                }
                break;
            case LANG_DE:
                snprintf(line2, sizeof(line2), "Bewölkung: %d%% (%s)",
                         weather.cloud_cover_pct, desc);
                if (wdir[0] != '\0') {
                    snprintf(line3, sizeof(line3), "Luftfeuchtigkeit: %d%%   Wind: %.1f km/h (%s)",
                             weather.humidity_pct, weather.wind_speed_kmh, wdir);
                } else {
                    snprintf(line3, sizeof(line3), "Luftfeuchtigkeit: %d%%   Wind: %.1f km/h",
                             weather.humidity_pct, weather.wind_speed_kmh);
                }
                break;
            case LANG_PL:
            default:
                snprintf(line2, sizeof(line2), "Zachmurzenie: %d%% (%s)",
                         weather.cloud_cover_pct, desc);
                if (wdir[0] != '\0') {
                    snprintf(line3, sizeof(line3), "Wilgotność: %d%%   Wiatr: %.1f km/h (%s)",
                             weather.humidity_pct, weather.wind_speed_kmh, wdir);
                } else {
                    snprintf(line3, sizeof(line3), "Wilgotność: %d%%   Wiatr: %.1f km/h",
                             weather.humidity_pct, weather.wind_speed_kmh);
                }
                break;
        }
    } else if (err_msg[0] != '\0') {
        snprintf(line1, sizeof(line1), "ACAP_Weather v%s — %s",
                 APP_VERSION, cfg.city[0] ? cfg.city : DEFAULT_CITY);
        snprintf(line2, sizeof(line2), "%s", err_msg);
        snprintf(line3, sizeof(line3), "%s",
                 tr_ui(cfg.language,
                       "Ponawianie automatyczne...",
                       "Retrying automatically...",
                       "Automatischer Neuversuch..."));
    } else {
        snprintf(line1, sizeof(line1), "ACAP_Weather v%s — %s",
                 APP_VERSION, cfg.city[0] ? cfg.city : DEFAULT_CITY);
        snprintf(line2, sizeof(line2), "%s",
                 tr_ui(cfg.language,
                       "Pobieranie danych pogodowych...",
                       "Fetching weather data...",
                       "Wetterdaten werden abgerufen..."));
        line3[0] = '\0';
    }

    cairo_text_extents_t ext1, ext2, ext3;
    double max_card_w = (double)overlay_width - 2.0 * margin;
    double max_card_h = (double)overlay_height - 2.0 * margin;

    for (int attempt = 0; attempt < 6; attempt++) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, title_font);
        cairo_text_extents(cr, line1, &ext1);

        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, body_font);
        cairo_text_extents(cr, line2, &ext2);
        if (line3[0] != '\0') {
            cairo_text_extents(cr, line3, &ext3);
        } else {
            memset(&ext3, 0, sizeof(ext3));
        }

        double max_text_w = fmax(ext1.x_advance, fmax(ext2.x_advance, ext3.x_advance));
        double needed_w = pad_x * 2.0 + icon_size + icon_gap + max_text_w;
        double line_gap = body_font * 0.42;
        double needed_h = pad_y * 2.0 + title_font + line_gap + body_font +
                          (line3[0] != '\0' ? (line_gap + body_font) : 0.0);

        if (needed_w <= max_card_w && needed_h <= max_card_h) {
            break;
        }
        double shrink_w = (needed_w > max_card_w) ? (max_card_w / needed_w) : 1.0;
        double shrink_h = (needed_h > max_card_h) ? (max_card_h / needed_h) : 1.0;
        double shrink = fmin(shrink_w, shrink_h) * 0.95;
        title_font *= shrink;
        body_font *= shrink;
        pad_x *= shrink;
        pad_y *= shrink;
        icon_size *= shrink;
        icon_gap *= shrink;
    }

    double max_text_w = fmax(ext1.x_advance, fmax(ext2.x_advance, ext3.x_advance));
    double line_gap = body_font * 0.42;
    double card_w = fmin(max_card_w, pad_x * 2.0 + icon_size + icon_gap + max_text_w);
    double text_block_h = title_font + line_gap + body_font +
                          (line3[0] != '\0' ? (line_gap + body_font) : 0.0);
    double card_h = fmin(max_card_h, pad_y * 2.0 + fmax(text_block_h, icon_size));

    double card_x = margin;
    double card_y = margin;
    enum axoverlay_position_type pos = postype;

    if (pos == AXOVERLAY_TOP_RIGHT || pos == AXOVERLAY_BOTTOM_RIGHT) {
        card_x = (double)overlay_width - card_w - margin;
    }
    if (pos == AXOVERLAY_BOTTOM_LEFT || pos == AXOVERLAY_BOTTOM_RIGHT) {
        card_y = (double)overlay_height - card_h - margin;
    }
    if (card_x < 0.0) card_x = 0.0;
    if (card_y < 0.0) card_y = 0.0;

    double bg_alpha = (100.0 - (double)clamp_int(cfg.bg_transparency_pct, 0, 100)) / 100.0;
    if (bg_alpha > 0.005) {
        double corner_r = fmax(6.0, body_font * 0.5);
        draw_rounded_rect(cr, card_x, card_y, card_w, card_h, corner_r);
        cairo_set_source_rgba(cr, 0.06, 0.09, 0.16, bg_alpha);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.24 * bg_alpha);
        cairo_set_line_width(cr, fmax(1.0, body_font * 0.06));
        cairo_stroke(cr);
    }

    if (weather.valid && icon_size > 8.0) {
        double ix = card_x + pad_x;
        double iy = card_y + (card_h - icon_size) * 0.5;
        draw_weather_icon(cr, ix, iy, icon_size, weather.weather_code, weather.cloud_cover_pct);
    }

    double tx = card_x + pad_x + icon_size + icon_gap;
    double ty = card_y + (card_h - text_block_h) * 0.5 + title_font * 0.85;
    double sh = fmax(1.2, body_font * 0.07);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, title_font);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.72);
    cairo_move_to(cr, tx + sh, ty + sh);
    cairo_show_text(cr, line1);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.98);
    cairo_move_to(cr, tx, ty);
    cairo_show_text(cr, line1);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, body_font);
    ty += line_gap + body_font * 0.92;
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.70);
    cairo_move_to(cr, tx + sh, ty + sh);
    cairo_show_text(cr, line2);
    cairo_set_source_rgba(cr, 0.89, 0.93, 0.98, 0.96);
    cairo_move_to(cr, tx, ty);
    cairo_show_text(cr, line2);

    if (line3[0] != '\0') {
        ty += line_gap + body_font * 0.92;
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.70);
        cairo_move_to(cr, tx + sh, ty + sh);
        cairo_show_text(cr, line3);
        cairo_set_source_rgba(cr, 0.78, 0.85, 0.94, 0.94);
        cairo_move_to(cr, tx, ty);
        cairo_show_text(cr, line3);
    }
}

static gboolean apply_ui_updates_idle(gpointer user_data) {
    (void)user_data;

    bool do_pos = false;
    bool do_overlay = false;
    enum axoverlay_position_type pos = AXOVERLAY_TOP_LEFT;

    g_mutex_lock(&g_app.mutex);
    g_app.ui_idle_scheduled = false;
    if (g_app.position_dirty) {
        do_pos = true;
        pos = g_app.config.position;
        g_app.position_dirty = false;
        do_overlay = true;
    }
    if (g_app.overlay_dirty) {
        do_overlay = true;
        g_app.overlay_dirty = false;
    }
    g_mutex_unlock(&g_app.mutex);

    if (do_overlay && g_app.overlay_ready && g_app.overlay_id >= 0) {
        GError *err = NULL;
        if (do_pos) {
            axoverlay_set_overlay_position(g_app.overlay_id, pos, 0.0f, 0.0f, &err);
            if (err) {
                syslog(LOG_WARNING, "axoverlay_set_overlay_position error: %s", err->message);
                g_clear_error(&err);
            }
        }
        axoverlay_redraw(&err);
        if (err) {
            syslog(LOG_WARNING, "axoverlay_redraw error: %s", err->message);
            g_clear_error(&err);
        }
    }

    return G_SOURCE_REMOVE;
}

static void schedule_overlay_redraw_locked(void) {
    g_app.overlay_dirty = true;
    if (!g_app.ui_idle_scheduled && !g_app.shutdown_requested) {
        g_app.ui_idle_scheduled = true;
        g_idle_add(apply_ui_updates_idle, NULL);
    }
}

static void trigger_fetch_locked(const char *new_city, const char *reason_msg) {
    if (new_city && new_city[0] != '\0') {
        if (strcmp(g_app.config.city, new_city) != 0) {
            snprintf(g_app.config.city, sizeof(g_app.config.city), "%s", new_city);
            g_app.weather.valid = false;
            g_app.last_error[0] = '\0';
            schedule_overlay_redraw_locked();
        }
    }
    AppLanguage lang = g_app.config.language;
    switch (lang) {
        case LANG_EN:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "Fetching weather for: %s...", g_app.config.city);
            break;
        case LANG_DE:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "Wetterdaten werden abgerufen für: %s...", g_app.config.city);
            break;
        case LANG_PL:
        default:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "Pobieranie pogody dla: %s...", g_app.config.city);
            break;
    }
    set_progress_locked("loading", 5, 0,
                        reason_msg ? reason_msg : tr_ui(lang,
                                                        "Inicjowanie pobierania pogody...",
                                                        "Starting weather fetch...",
                                                        "Wetterabruf wird gestartet..."));
    g_app.fetch_now = true;
    g_cond_signal(&g_app.worker_cond);
}

static void on_weather_progress(int percent, const char *stage_msg, void *user_data) {
    (void)user_data;
    g_mutex_lock(&g_app.mutex);
    set_progress_locked("loading", percent, 0, stage_msg);
    g_mutex_unlock(&g_app.mutex);
}

static void on_param_changed(const gchar *name, const gchar *value, gpointer user_data) {
    (void)user_data;
    if (!name || !value) {
        return;
    }

    const char *leaf = strrchr(name, '.');
    leaf = leaf ? (leaf + 1) : name;

    syslog(LOG_INFO, "Parameter updated: %s = '%s'", leaf, value);

    g_mutex_lock(&g_app.mutex);

    if (g_ascii_strcasecmp(leaf, "Language") == 0) {
        AppLanguage new_lang = weather_parse_language(value);
        if (new_lang != g_app.config.language) {
            g_app.config.language = new_lang;
            if (g_app.weather.valid) {
                format_weather_status_locked();
            }
            schedule_overlay_redraw_locked();
            g_app.fetch_now = true;
            g_cond_signal(&g_app.worker_cond);
        }
    } else if (g_ascii_strcasecmp(leaf, "City") == 0) {
        trigger_fetch_locked(value,
                             tr_ui(g_app.config.language,
                                   "Zmieniono miejscowość — pobieranie pogody...",
                                   "Location changed — fetching weather...",
                                   "Ort geändert — Wetterdaten werden abgerufen..."));
    } else if (g_ascii_strcasecmp(leaf, "UpdateInterval") == 0) {
        g_app.config.update_interval_sec = parse_interval_param(value);
        g_cond_signal(&g_app.worker_cond);
    } else if (g_ascii_strcasecmp(leaf, "Position") == 0) {
        g_app.config.position = parse_position(value);
        g_app.position_dirty = true;
        schedule_overlay_redraw_locked();
    } else if (g_ascii_strcasecmp(leaf, "FontSize") == 0) {
        g_app.config.font_scale = parse_font_scale(value);
        schedule_overlay_redraw_locked();
    } else if (g_ascii_strcasecmp(leaf, "ShowOverlay") == 0) {
        g_app.config.show_overlay = parse_bool_param(value);
        schedule_overlay_redraw_locked();
    } else if (g_ascii_strcasecmp(leaf, "BgTransparency") == 0) {
        g_app.config.bg_transparency_pct = parse_transparency_param(value);
        schedule_overlay_redraw_locked();
    }

    g_mutex_unlock(&g_app.mutex);
}

/* ---------- Lightweight local HTTP JSON API (127.0.0.1:18765) ---------- */

static void send_http_json(int fd, int status_code, const char *status_str, const char *json_body) {
    size_t body_len = strlen(json_body);
    char header[512];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: application/json; charset=UTF-8\r\n"
                        "Cache-Control: no-store, no-cache, must-revalidate\r\n"
                        "Connection: close\r\n"
                        "Content-Length: %zu\r\n"
                        "\r\n",
                        status_code, status_str, body_len);
    if (hlen > 0) {
        ssize_t w = send(fd, header, (size_t)hlen, MSG_NOSIGNAL);
        (void)w;
    }
    size_t sent = 0;
    while (sent < body_len) {
        ssize_t n = send(fd, json_body + sent, body_len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static char *build_status_json(void) {
    g_mutex_lock(&g_app.mutex);

    json_t *root = json_object();
    json_object_set_new(root, "version", json_string(APP_VERSION));
    json_object_set_new(root, "language", json_string(weather_language_code(g_app.config.language)));
    json_object_set_new(root, "city", json_string(g_app.config.city));
    json_object_set_new(root, "valid", json_boolean(g_app.weather.valid));
    json_object_set_new(root, "stale", json_boolean(g_app.weather.stale));
    json_object_set_new(root, "resolved_city", json_string(g_app.weather.resolved_city));
    json_object_set_new(root, "temperature_c", json_real(g_app.weather.temperature_c));
    json_object_set_new(root, "cloud_cover_pct", json_integer(g_app.weather.cloud_cover_pct));
    json_object_set_new(root, "description",
                        json_string(weather_code_description(g_app.weather.weather_code,
                                                             g_app.weather.cloud_cover_pct,
                                                             g_app.config.language)));
    json_object_set_new(root, "humidity_pct", json_integer(g_app.weather.humidity_pct));
    json_object_set_new(root, "wind_speed_kmh", json_real(g_app.weather.wind_speed_kmh));
    json_object_set_new(root, "wind_dir",
                        json_string(weather_wind_direction_str(g_app.weather.wind_direction_deg,
                                                               g_app.config.language)));
    json_object_set_new(root, "updated_at", json_string(g_app.weather.updated_at));
    json_object_set_new(root, "status_text", json_string(g_app.status_text));
    json_object_set_new(root, "error", json_string(g_app.last_error));

    json_object_set_new(root, "progress_state", json_string(g_app.progress_state));
    json_object_set_new(root, "progress_pct", json_integer(g_app.progress_pct));
    json_object_set_new(root, "progress_msg", json_string(g_app.progress_msg));
    json_object_set_new(root, "next_refresh_epoch", json_integer((json_int_t)g_app.next_refresh_epoch));
    json_object_set_new(root, "server_epoch", json_integer((json_int_t)time(NULL)));

    json_t *arr = json_array();
    for (int i = 0; i < g_app.log_count; i++) {
        json_t *entry = json_object();
        json_object_set_new(entry, "time", json_string(g_app.logs[i].time_str));
        json_object_set_new(entry, "level", json_string(g_app.logs[i].level));
        json_object_set_new(entry, "msg", json_string(g_app.logs[i].msg));
        json_array_append_new(arr, entry);
    }
    json_object_set_new(root, "logs", arr);

    json_t *streams_arr = json_array();
    for (int i = 0; i < g_app.stream_count; i++) {
        const TrackedStream *ts = &g_app.streams[i];
        json_t *st = json_object();
        json_object_set_new(st, "id", json_integer(ts->id));
        json_object_set_new(st, "camera", json_integer(ts->camera));
        json_object_set_new(st, "width", json_integer(ts->width));
        json_object_set_new(st, "height", json_integer(ts->height));
        json_object_set_new(st, "rotation", json_integer(ts->rotation));
        json_object_set_new(st, "type", json_string(ts->type));
        json_object_set_new(st, "ovl_w", json_integer(ts->ovl_w));
        json_object_set_new(st, "ovl_h", json_integer(ts->ovl_h));
        json_array_append_new(streams_arr, st);
    }
    json_object_set_new(root, "streams", streams_arr);

    g_mutex_unlock(&g_app.mutex);

    char *out = json_dumps(root, JSON_COMPACT);
    json_decref(root);
    return out;
}

static void handle_http_client(int client_fd) {
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[4096];
    ssize_t total = 0;
    while (total < (ssize_t)sizeof(req) - 1) {
        ssize_t n = recv(client_fd, req + total, sizeof(req) - 1 - (size_t)total, 0);
        if (n <= 0) break;
        total += n;
        req[total] = '\0';
        char *hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            /* Check if Content-Length requires reading more body bytes */
            const char *cl = strcasestr(req, "Content-Length:");
            if (!cl) break;
            long content_len = strtol(cl + 15, NULL, 10);
            if (content_len <= 0) break;
            size_t have_body = (size_t)(req + total - (hdr_end + 4));
            if ((long)have_body >= content_len) break;
        }
    }

    if (total <= 0) {
        return;
    }
    req[total] = '\0';

    char method[16] = {0};
    char path[256] = {0};
    if (sscanf(req, "%15s %255s", method, path) != 2) {
        send_http_json(client_fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"bad request\"}");
        return;
    }

    if (strstr(path, "/fetch") != NULL) {
        char req_city[128] = {0};
        char req_lang[16] = {0};
        char *body = strstr(req, "\r\n\r\n");
        if (body) {
            body += 4;
            json_error_t jerr;
            json_t *jbody = json_loads(body, 0, &jerr);
            if (jbody && json_is_object(jbody)) {
                json_t *jcity = json_object_get(jbody, "city");
                if (json_is_string(jcity)) {
                    snprintf(req_city, sizeof(req_city), "%s", json_string_value(jcity));
                }
                json_t *jlang = json_object_get(jbody, "language");
                if (json_is_string(jlang)) {
                    snprintf(req_lang, sizeof(req_lang), "%s", json_string_value(jlang));
                }
            }
            if (jbody) json_decref(jbody);
        }

        g_mutex_lock(&g_app.mutex);
        if (req_lang[0] != '\0') {
            AppLanguage parsed = weather_parse_language(req_lang);
            if (parsed != g_app.config.language) {
                g_app.config.language = parsed;
                schedule_overlay_redraw_locked();
            }
        }
        trigger_fetch_locked(req_city[0] ? req_city : NULL,
                             tr_ui(g_app.config.language,
                                   "Żądanie pobrania danych z GUI — uruchamianie...",
                                   "Fetch requested from GUI — starting...",
                                   "Abruf über die GUI angefordert — wird gestartet..."));
        g_mutex_unlock(&g_app.mutex);

        send_http_json(client_fd, 200, "OK", "{\"ok\":true}");
        return;
    }

    char *json = build_status_json();
    if (json) {
        send_http_json(client_fd, 200, "OK", json);
        free(json);
    } else {
        send_http_json(client_fd, 500, "Internal Server Error", "{\"ok\":false}");
    }
}

static gpointer http_server_main(gpointer user_data) {
    (void)user_data;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        syslog(LOG_ERR, "HTTP API socket() failed: %s", strerror(errno));
        return NULL;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(API_PORT);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        syslog(LOG_ERR, "HTTP API bind(127.0.0.1:%d) failed: %s", API_PORT, strerror(errno));
        close(fd);
        return NULL;
    }

    if (listen(fd, 16) < 0) {
        syslog(LOG_ERR, "HTTP API listen() failed: %s", strerror(errno));
        close(fd);
        return NULL;
    }

    g_app.http_listen_fd = fd;
    syslog(LOG_INFO, "Local HTTP API listening on 127.0.0.1:%d", API_PORT);

    while (true) {
        g_mutex_lock(&g_app.mutex);
        bool stop = g_app.shutdown_requested;
        g_mutex_unlock(&g_app.mutex);
        if (stop) break;

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int prc = poll(&pfd, 1, 500);
        if (prc <= 0) continue;

        if (pfd.revents & POLLIN) {
            int client_fd = accept(fd, NULL, NULL);
            if (client_fd >= 0) {
                handle_http_client(client_fd);
                close(client_fd);
            }
        }
    }

    close(fd);
    g_app.http_listen_fd = -1;
    return NULL;
}

/* ---------- Weather background worker ---------- */

static gpointer weather_worker_main(gpointer user_data) {
    (void)user_data;
    GeocodeCache geo_cache;
    memset(&geo_cache, 0, sizeof(geo_cache));

    while (true) {
        char city[128];
        AppLanguage lang = LANG_PL;
        int interval_sec = DEFAULT_INTERVAL_SEC;

        g_mutex_lock(&g_app.mutex);
        if (g_app.shutdown_requested) {
            g_mutex_unlock(&g_app.mutex);
            break;
        }
        snprintf(city, sizeof(city), "%s", g_app.config.city);
        lang = g_app.config.language;
        interval_sec = g_app.config.update_interval_sec;
        g_app.fetch_now = false;
        g_app.fetch_in_progress = true;
        set_progress_locked("loading", 10, 0,
                            tr_ui(lang,
                                  "Etap 1/4: Rozpoczynanie pobierania danych z internetu...",
                                  "Step 1/4: Starting internet weather fetch...",
                                  "Schritt 1/4: Wetterdatenabruf aus dem Internet wird gestartet..."));
        g_mutex_unlock(&g_app.mutex);

        WeatherData fetched;
        memset(&fetched, 0, sizeof(fetched));
        char err_buf[256] = {0};

        syslog(LOG_INFO, "Fetching weather for '%s' (lang=%s)...", city, weather_language_code(lang));

        bool ok = weather_fetch_for_city(city, lang, &geo_cache, &fetched, err_buf, sizeof(err_buf),
                                         on_weather_progress, NULL);

        int wait_sec = ok ? interval_sec : (interval_sec < ERROR_RETRY_SEC ? interval_sec : ERROR_RETRY_SEC);
        long next_epoch = (long)time(NULL) + (long)wait_sec;

        g_mutex_lock(&g_app.mutex);
        g_app.fetch_in_progress = false;

        if (g_app.fetch_now && strcmp(g_app.config.city, city) != 0) {
            g_mutex_unlock(&g_app.mutex);
            continue;
        }

        AppLanguage cur_lang = g_app.config.language;
        if (ok) {
            g_app.weather = fetched;
            g_app.last_error[0] = '\0';
            format_weather_status_locked();
            char done_msg[220];
            switch (cur_lang) {
                case LANG_EN:
                    snprintf(done_msg, sizeof(done_msg),
                             "Step 4/4: Done — fetched weather for %.110s at %.20s",
                             fetched.resolved_city, fetched.updated_at);
                    break;
                case LANG_DE:
                    snprintf(done_msg, sizeof(done_msg),
                             "Schritt 4/4: Fertig — Wetterdaten für %.110s um %.20s abgerufen",
                             fetched.resolved_city, fetched.updated_at);
                    break;
                case LANG_PL:
                default:
                    snprintf(done_msg, sizeof(done_msg),
                             "Etap 4/4: Zakończono — pobrano dane dla %.110s o %.20s",
                             fetched.resolved_city, fetched.updated_at);
                    break;
            }
            set_progress_locked("ok", 100, next_epoch, done_msg);
            syslog(LOG_INFO, "Weather updated: %s", g_app.status_text);
        } else {
            snprintf(g_app.last_error, sizeof(g_app.last_error), "%s", err_buf);
            if (g_app.weather.valid && strcmp(g_app.weather.requested_city, city) == 0) {
                g_app.weather.stale = true;
            } else {
                g_app.weather.valid = false;
            }
            char fail_msg[220];
            switch (cur_lang) {
                case LANG_EN:
                    snprintf(g_app.status_text, sizeof(g_app.status_text), "Error: %s", err_buf);
                    snprintf(fail_msg, sizeof(fail_msg),
                             "Fetch error: %.140s (retrying in %ds)", err_buf, wait_sec);
                    break;
                case LANG_DE:
                    snprintf(g_app.status_text, sizeof(g_app.status_text), "Fehler: %s", err_buf);
                    snprintf(fail_msg, sizeof(fail_msg),
                             "Abruffehler: %.140s (Neuversuch in %ds)", err_buf, wait_sec);
                    break;
                case LANG_PL:
                default:
                    snprintf(g_app.status_text, sizeof(g_app.status_text), "Błąd: %s", err_buf);
                    snprintf(fail_msg, sizeof(fail_msg),
                             "Błąd pobierania: %.140s (ponowienie za %ds)", err_buf, wait_sec);
                    break;
            }
            set_progress_locked("error", 100, next_epoch, fail_msg);
            syslog(LOG_WARNING, "Weather fetch failed for '%s': %s", city, err_buf);
        }

        schedule_overlay_redraw_locked();

        gint64 end_time = g_get_monotonic_time() + (gint64)wait_sec * G_TIME_SPAN_SECOND;
        while (!g_app.shutdown_requested && !g_app.fetch_now) {
            if (!g_cond_wait_until(&g_app.worker_cond, &g_app.mutex, end_time)) {
                break;
            }
        }
        g_mutex_unlock(&g_app.mutex);
    }

    return NULL;
}

static bool init_parameters(void) {
    GError *err = NULL;
    g_app.param_handle = ax_parameter_new(APP_NAME, &err);
    if (!g_app.param_handle) {
        syslog(LOG_ERR, "ax_parameter_new failed: %s", err ? err->message : "unknown");
        g_clear_error(&err);
        return false;
    }

    gchar *val = NULL;

    if (ax_parameter_get(g_app.param_handle, "Language", &val, &err) && val) {
        g_app.config.language = weather_parse_language(val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        g_app.config.language = LANG_PL;
    }

    if (ax_parameter_get(g_app.param_handle, "City", &val, &err) && val) {
        snprintf(g_app.config.city, sizeof(g_app.config.city), "%s", val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        snprintf(g_app.config.city, sizeof(g_app.config.city), "%s", DEFAULT_CITY);
    }

    if (ax_parameter_get(g_app.param_handle, "UpdateInterval", &val, &err) && val) {
        g_app.config.update_interval_sec = parse_interval_param(val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        g_app.config.update_interval_sec = DEFAULT_INTERVAL_SEC;
    }

    if (ax_parameter_get(g_app.param_handle, "Position", &val, &err) && val) {
        g_app.config.position = parse_position(val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        g_app.config.position = AXOVERLAY_TOP_LEFT;
    }

    if (ax_parameter_get(g_app.param_handle, "FontSize", &val, &err) && val) {
        g_app.config.font_scale = parse_font_scale(val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        g_app.config.font_scale = FONT_MEDIUM;
    }

    if (ax_parameter_get(g_app.param_handle, "ShowOverlay", &val, &err) && val) {
        g_app.config.show_overlay = parse_bool_param(val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        g_app.config.show_overlay = true;
    }

    if (ax_parameter_get(g_app.param_handle, "BgTransparency", &val, &err) && val) {
        g_app.config.bg_transparency_pct = parse_transparency_param(val);
        g_free(val);
        val = NULL;
    } else {
        g_clear_error(&err);
        g_app.config.bg_transparency_pct = DEFAULT_BG_TRANSPARENCY;
    }

    static const char *watched[] = {
        "Language", "City", "UpdateInterval", "Position", "FontSize", "ShowOverlay", "BgTransparency"
    };
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); i++) {
        if (!ax_parameter_register_callback(g_app.param_handle, watched[i],
                                            on_param_changed, NULL, &err)) {
            syslog(LOG_WARNING, "Failed to register callback for '%s': %s",
                   watched[i], err ? err->message : "unknown");
            g_clear_error(&err);
        }
    }

    syslog(LOG_INFO, "Loaded config: Lang=%s, City='%s', Interval=%ds, Pos=%d, Font=%d, Show=%d, BgTransp=%d%%",
           weather_language_code(g_app.config.language),
           g_app.config.city,
           g_app.config.update_interval_sec,
           (int)g_app.config.position,
           (int)g_app.config.font_scale,
           g_app.config.show_overlay ? 1 : 0,
           g_app.config.bg_transparency_pct);
    return true;
}

static bool init_overlay(void) {
    if (!axoverlay_is_backend_supported(AXOVERLAY_CAIRO_IMAGE_BACKEND)) {
        syslog(LOG_ERR, "AXOVERLAY_CAIRO_IMAGE_BACKEND is not supported.");
        return false;
    }

    GError *err = NULL;
    struct axoverlay_settings settings;
    axoverlay_init_axoverlay_settings(&settings);
    settings.render_callback = render_overlay_cb;
    settings.adjustment_callback = adjustment_overlay_cb;
    settings.select_callback = select_stream_cb;
    settings.backend = AXOVERLAY_CAIRO_IMAGE_BACKEND;

    axoverlay_init(&settings, &err);
    if (err) {
        syslog(LOG_ERR, "axoverlay_init failed: %s", err->message);
        g_clear_error(&err);
        return false;
    }

    gint max_w = axoverlay_get_max_resolution_width(AXOVERLAY_DEFAULT_CAMERA_ID, &err);
    if (err || max_w <= 0) {
        g_clear_error(&err);
        max_w = 1920;
    }
    gint max_h = axoverlay_get_max_resolution_height(AXOVERLAY_DEFAULT_CAMERA_ID, &err);
    if (err || max_h <= 0) {
        g_clear_error(&err);
        max_h = 1080;
    }

    gint ovl_w = align16(clamp_int((gint)(max_w * 0.50), 560, 1440));
    gint ovl_h = align16(clamp_int((gint)(max_h * 0.24), 160, 480));

    struct axoverlay_overlay_data data;
    axoverlay_init_overlay_data(&data);
    data.postype = g_app.config.position;
    data.anchor_point = AXOVERLAY_ANCHOR_TOP_LEFT;
    data.x = 0.0f;
    data.y = 0.0f;
    data.width = ovl_w;
    data.height = ovl_h;
    data.z_priority = AXOVERLAY_Z_PRIO_HIGH;
    data.colorspace = AXOVERLAY_COLORSPACE_ARGB32;
    data.scale_to_stream = FALSE;

    g_app.overlay_id = axoverlay_create_overlay(&data, NULL, &err);
    if (err || g_app.overlay_id < 0) {
        syslog(LOG_ERR, "axoverlay_create_overlay failed: %s", err ? err->message : "unknown");
        g_clear_error(&err);
        axoverlay_cleanup();
        return false;
    }

    g_app.overlay_ready = true;
    syslog(LOG_INFO, "Overlay created: id=%d, canvas=%dx%d (max_res=%dx%d)",
           g_app.overlay_id, ovl_w, ovl_h, max_w, max_h);

    axoverlay_redraw(&err);
    if (err) {
        syslog(LOG_WARNING, "Initial axoverlay_redraw warning: %s", err->message);
        g_clear_error(&err);
    }

    return true;
}

static gboolean on_unix_signal(gpointer user_data) {
    (void)user_data;
    syslog(LOG_INFO, "Shutdown signal received.");

    g_mutex_lock(&g_app.mutex);
    g_app.shutdown_requested = true;
    g_cond_signal(&g_app.worker_cond);
    g_mutex_unlock(&g_app.mutex);

    if (g_app.main_loop) {
        g_main_loop_quit(g_app.main_loop);
    }
    return G_SOURCE_REMOVE;
}

int main(void) {
    memset(&g_app, 0, sizeof(g_app));
    g_app.overlay_id = -1;
    g_app.http_listen_fd = -1;
    g_mutex_init(&g_app.mutex);
    g_cond_init(&g_app.worker_cond);

    openlog(APP_NAME, LOG_PID | LOG_NDELAY, LOG_USER);
    syslog(LOG_INFO, "ACAP_Weather v%s starting...", APP_VERSION);

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        syslog(LOG_ERR, "curl_global_init failed.");
        closelog();
        return EXIT_FAILURE;
    }

    g_app.main_loop = g_main_loop_new(NULL, FALSE);

    g_unix_signal_add(SIGTERM, on_unix_signal, NULL);
    g_unix_signal_add(SIGINT, on_unix_signal, NULL);

    if (!init_parameters()) {
        syslog(LOG_WARNING, "Continuing with default configuration (AXParameter unavailable).");
        g_app.config.language = LANG_PL;
        snprintf(g_app.config.city, sizeof(g_app.config.city), "%s", DEFAULT_CITY);
        g_app.config.update_interval_sec = DEFAULT_INTERVAL_SEC;
        g_app.config.position = AXOVERLAY_TOP_LEFT;
        g_app.config.font_scale = FONT_MEDIUM;
        g_app.config.show_overlay = true;
        g_app.config.bg_transparency_pct = DEFAULT_BG_TRANSPARENCY;
    }

    switch (g_app.config.language) {
        case LANG_EN:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "Starting ACAP_Weather v%s...", APP_VERSION);
            break;
        case LANG_DE:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "ACAP_Weather v%s wird gestartet...", APP_VERSION);
            break;
        case LANG_PL:
        default:
            snprintf(g_app.status_text, sizeof(g_app.status_text),
                     "Uruchamianie ACAP_Weather v%s...", APP_VERSION);
            break;
    }
    set_progress_locked("loading", 5, 0,
                        tr_ui(g_app.config.language,
                              "Uruchamianie aplikacji...",
                              "Starting application...",
                              "Anwendung wird gestartet..."));

    if (!init_overlay()) {
        syslog(LOG_ERR, "Failed to initialize axoverlay. Exiting.");
        if (g_app.param_handle) {
            ax_parameter_free(g_app.param_handle);
        }
        g_main_loop_unref(g_app.main_loop);
        curl_global_cleanup();
        g_cond_clear(&g_app.worker_cond);
        g_mutex_clear(&g_app.mutex);
        closelog();
        return EXIT_FAILURE;
    }

    g_app.http_thread = g_thread_new("http_api", http_server_main, NULL);
    g_app.worker_thread = g_thread_new("weather_worker", weather_worker_main, NULL);

    g_main_loop_run(g_app.main_loop);

    syslog(LOG_INFO, "ACAP_Weather shutting down...");

    g_mutex_lock(&g_app.mutex);
    g_app.shutdown_requested = true;
    g_cond_signal(&g_app.worker_cond);
    g_mutex_unlock(&g_app.mutex);

    if (g_app.worker_thread) {
        g_thread_join(g_app.worker_thread);
        g_app.worker_thread = NULL;
    }

    if (g_app.http_thread) {
        g_thread_join(g_app.http_thread);
        g_app.http_thread = NULL;
    }

    if (g_app.overlay_ready) {
        GError *err = NULL;
        if (g_app.overlay_id >= 0) {
            axoverlay_destroy_overlay(g_app.overlay_id, &err);
            g_clear_error(&err);
        }
        axoverlay_cleanup();
        g_app.overlay_ready = false;
    }

    if (g_app.param_handle) {
        ax_parameter_free(g_app.param_handle);
        g_app.param_handle = NULL;
    }

    if (g_app.main_loop) {
        g_main_loop_unref(g_app.main_loop);
        g_app.main_loop = NULL;
    }

    curl_global_cleanup();
    g_cond_clear(&g_app.worker_cond);
    g_mutex_clear(&g_app.mutex);

    syslog(LOG_INFO, "ACAP_Weather stopped cleanly.");
    closelog();
    return EXIT_SUCCESS;
}
