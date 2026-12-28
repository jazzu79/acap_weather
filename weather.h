#ifndef ACAP_WEATHER_H
#define ACAP_WEATHER_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    LANG_PL = 0,
    LANG_EN = 1,
    LANG_DE = 2
} AppLanguage;

typedef struct {
    bool valid;
    bool stale;
    char requested_city[128];
    char resolved_city[128];
    double latitude;
    double longitude;
    double temperature_c;
    int humidity_pct;
    int cloud_cover_pct;
    int weather_code;
    double wind_speed_kmh;
    int wind_direction_deg;
    char updated_at[32];
} WeatherData;

typedef struct {
    bool has_cache;
    AppLanguage cached_lang;
    char cached_query[128];
    char resolved_name[128];
    double latitude;
    double longitude;
} GeocodeCache;

typedef void (*WeatherProgressCb)(int percent, const char *stage_msg, void *user_data);

AppLanguage weather_parse_language(const char *val);
const char *weather_language_code(AppLanguage lang);

bool weather_fetch_for_city(const char *city_query,
                            AppLanguage lang,
                            GeocodeCache *cache,
                            WeatherData *out,
                            char *err_buf,
                            size_t err_len,
                            WeatherProgressCb progress_cb,
                            void *progress_user_data);

const char *weather_code_description(int weather_code, int cloud_cover_pct, AppLanguage lang);
const char *weather_code_description_pl(int weather_code, int cloud_cover_pct);
const char *weather_wind_direction_str(int deg, AppLanguage lang);

#endif /* ACAP_WEATHER_H */
