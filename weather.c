#include "weather.h"

#include <ctype.h>
#include <curl/curl.h>
#include <jansson.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <time.h>

#ifndef APP_VERSION
#define APP_VERSION "1.00"
#endif

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} HttpBuffer;

AppLanguage weather_parse_language(const char *val) {
    if (!val || !val[0]) return LANG_PL;
    if (strcasecmp(val, "en") == 0 || strcasecmp(val, "english") == 0) return LANG_EN;
    if (strcasecmp(val, "de") == 0 || strcasecmp(val, "deutsch") == 0 || strcasecmp(val, "german") == 0) return LANG_DE;
    return LANG_PL;
}

const char *weather_language_code(AppLanguage lang) {
    switch (lang) {
        case LANG_EN: return "en";
        case LANG_DE: return "de";
        case LANG_PL:
        default:      return "pl";
    }
}

static const char *tr_str(AppLanguage lang, const char *pl, const char *en, const char *de) {
    switch (lang) {
        case LANG_EN: return en;
        case LANG_DE: return de;
        case LANG_PL:
        default:      return pl;
    }
}

static void report_progress(WeatherProgressCb cb, void *ud, int percent, const char *msg) {
    if (cb && msg) {
        cb(percent, msg, ud);
    }
}

static size_t http_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    HttpBuffer *buf = (HttpBuffer *)userp;

    if (realsize == 0) {
        return 0;
    }
    if (buf->len + realsize + 1 > 524288) {
        return 0;
    }

    if (buf->len + realsize + 1 > buf->cap) {
        size_t new_cap = buf->cap == 0 ? 4096 : buf->cap * 2;
        while (new_cap < buf->len + realsize + 1) {
            new_cap *= 2;
        }
        char *ptr = realloc(buf->data, new_cap);
        if (!ptr) {
            return 0;
        }
        buf->data = ptr;
        buf->cap = new_cap;
    }

    memcpy(buf->data + buf->len, contents, realsize);
    buf->len += realsize;
    buf->data[buf->len] = '\0';
    return realsize;
}

static bool http_get_json(const char *url,
                          AppLanguage lang,
                          json_t **out_root,
                          char *err_buf,
                          size_t err_len) {
    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Błąd inicjalizacji libcurl",
                        "libcurl initialization error",
                        "Fehler bei der libcurl-Initialisierung"));
        return false;
    }

    HttpBuffer buf = {0};
    char curl_err[CURL_ERROR_SIZE] = {0};

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_err);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ACAP_Weather/" APP_VERSION);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        const char *detail = curl_err[0] ? curl_err : curl_easy_strerror(res);
        switch (lang) {
            case LANG_EN:
                snprintf(err_buf, err_len, "Network error: %s", detail);
                break;
            case LANG_DE:
                snprintf(err_buf, err_len, "Netzwerkfehler: %s", detail);
                break;
            case LANG_PL:
            default:
                snprintf(err_buf, err_len, "Błąd sieci: %s", detail);
                break;
        }
        free(buf.data);
        return false;
    }

    if (http_code < 200 || http_code >= 300) {
        switch (lang) {
            case LANG_EN:
                snprintf(err_buf, err_len, "Weather server error (HTTP %ld)", http_code);
                break;
            case LANG_DE:
                snprintf(err_buf, err_len, "Wetterserver-Fehler (HTTP %ld)", http_code);
                break;
            case LANG_PL:
            default:
                snprintf(err_buf, err_len, "Błąd serwera pogodowego (HTTP %ld)", http_code);
                break;
        }
        free(buf.data);
        return false;
    }

    if (!buf.data || buf.len == 0) {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Pusta odpowiedź serwera pogodowego",
                        "Empty response from weather server",
                        "Leere Antwort vom Wetterserver"));
        free(buf.data);
        return false;
    }

    json_error_t jerr;
    json_t *root = json_loads(buf.data, 0, &jerr);
    free(buf.data);

    if (!root) {
        switch (lang) {
            case LANG_EN:
                snprintf(err_buf, err_len, "JSON parsing error: %s", jerr.text);
                break;
            case LANG_DE:
                snprintf(err_buf, err_len, "JSON-Analysefehler: %s", jerr.text);
                break;
            case LANG_PL:
            default:
                snprintf(err_buf, err_len, "Błąd parsowania JSON: %s", jerr.text);
                break;
        }
        return false;
    }

    *out_root = root;
    return true;
}

static void trim_string(const char *src, char *dst, size_t dst_len) {
    if (!src || dst_len == 0) {
        if (dst_len > 0) dst[0] = '\0';
        return;
    }
    while (*src && isspace((unsigned char)*src)) {
        src++;
    }
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) {
        len--;
    }
    if (len >= dst_len) {
        len = dst_len - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* Direct coordinate input: "52.2297, 21.0122" */
static bool try_parse_coords(const char *query, double *lat_out, double *lon_out) {
    char *end1 = NULL;
    double lat = strtod(query, &end1);
    if (end1 == query) {
        return false;
    }
    while (*end1 && isspace((unsigned char)*end1)) {
        end1++;
    }
    if (*end1 != ',') {
        return false;
    }
    end1++;
    while (*end1 && isspace((unsigned char)*end1)) {
        end1++;
    }
    char *end2 = NULL;
    double lon = strtod(end1, &end2);
    if (end2 == end1) {
        return false;
    }
    while (*end2 && isspace((unsigned char)*end2)) {
        end2++;
    }
    if (*end2 != '\0') {
        return false;
    }
    if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
        return false;
    }
    *lat_out = lat;
    *lon_out = lon;
    return true;
}

/* Named coordinate input from GUI search picker: "Dąbrowa, PL (52.392, 16.814)" */
static bool try_parse_named_coords(const char *query,
                                   char *name_out,
                                   size_t name_len,
                                   double *lat_out,
                                   double *lon_out) {
    size_t qlen = strlen(query);
    if (qlen < 8 || query[qlen - 1] != ')') {
        return false;
    }
    const char *lparen = strrchr(query, '(');
    if (!lparen || lparen == query) {
        return false;
    }

    char inner[64];
    size_t inner_len = (size_t)(query + qlen - 1 - (lparen + 1));
    if (inner_len == 0 || inner_len >= sizeof(inner)) {
        return false;
    }
    memcpy(inner, lparen + 1, inner_len);
    inner[inner_len] = '\0';

    if (!try_parse_coords(inner, lat_out, lon_out)) {
        return false;
    }

    size_t prefix_len = (size_t)(lparen - query);
    char raw_name[128];
    if (prefix_len >= sizeof(raw_name)) {
        prefix_len = sizeof(raw_name) - 1;
    }
    memcpy(raw_name, query, prefix_len);
    raw_name[prefix_len] = '\0';
    trim_string(raw_name, name_out, name_len);
    return name_out[0] != '\0';
}

static bool geocode_city(const char *city_trimmed,
                         AppLanguage lang,
                         GeocodeCache *cache,
                         double *lat_out,
                         double *lon_out,
                         char *resolved_out,
                         size_t resolved_len,
                         char *err_buf,
                         size_t err_len,
                         WeatherProgressCb progress_cb,
                         void *progress_ud) {
    char stage[220];

    if (cache && cache->has_cache &&
        cache->cached_lang == lang &&
        strcmp(cache->cached_query, city_trimmed) == 0) {
        *lat_out = cache->latitude;
        *lon_out = cache->longitude;
        snprintf(resolved_out, resolved_len, "%s", cache->resolved_name);
        switch (lang) {
            case LANG_EN:
                snprintf(stage, sizeof(stage),
                         "Step 1/4: Cached location (%s: %.3f, %.3f)",
                         resolved_out, *lat_out, *lon_out);
                break;
            case LANG_DE:
                snprintf(stage, sizeof(stage),
                         "Schritt 1/4: Gespeicherter Ort (%s: %.3f, %.3f)",
                         resolved_out, *lat_out, *lon_out);
                break;
            case LANG_PL:
            default:
                snprintf(stage, sizeof(stage),
                         "Etap 1/4: Lokalizacja z pamięci (%s: %.3f, %.3f)",
                         resolved_out, *lat_out, *lon_out);
                break;
        }
        report_progress(progress_cb, progress_ud, 30, stage);
        return true;
    }

    double direct_lat = 0.0;
    double direct_lon = 0.0;
    char named[128] = {0};

    if (try_parse_named_coords(city_trimmed, named, sizeof(named), &direct_lat, &direct_lon)) {
        *lat_out = direct_lat;
        *lon_out = direct_lon;
        snprintf(resolved_out, resolved_len, "%.120s", named);
        if (cache) {
            cache->has_cache = true;
            cache->cached_lang = lang;
            snprintf(cache->cached_query, sizeof(cache->cached_query), "%s", city_trimmed);
            snprintf(cache->resolved_name, sizeof(cache->resolved_name), "%s", resolved_out);
            cache->latitude = direct_lat;
            cache->longitude = direct_lon;
        }
        switch (lang) {
            case LANG_EN:
                snprintf(stage, sizeof(stage),
                         "Step 1/4: Selected location %s (%.3f, %.3f)",
                         resolved_out, direct_lat, direct_lon);
                break;
            case LANG_DE:
                snprintf(stage, sizeof(stage),
                         "Schritt 1/4: Ausgewählter Ort %s (%.3f, %.3f)",
                         resolved_out, direct_lat, direct_lon);
                break;
            case LANG_PL:
            default:
                snprintf(stage, sizeof(stage),
                         "Etap 1/4: Wybrano lokalizację %s (%.3f, %.3f)",
                         resolved_out, direct_lat, direct_lon);
                break;
        }
        report_progress(progress_cb, progress_ud, 35, stage);
        return true;
    }

    if (try_parse_coords(city_trimmed, &direct_lat, &direct_lon)) {
        *lat_out = direct_lat;
        *lon_out = direct_lon;
        snprintf(resolved_out, resolved_len, "%.3f, %.3f", direct_lat, direct_lon);
        if (cache) {
            cache->has_cache = true;
            cache->cached_lang = lang;
            snprintf(cache->cached_query, sizeof(cache->cached_query), "%s", city_trimmed);
            snprintf(cache->resolved_name, sizeof(cache->resolved_name), "%s", resolved_out);
            cache->latitude = direct_lat;
            cache->longitude = direct_lon;
        }
        switch (lang) {
            case LANG_EN:
                snprintf(stage, sizeof(stage),
                         "Step 1/4: GPS coordinates (%.3f, %.3f)", direct_lat, direct_lon);
                break;
            case LANG_DE:
                snprintf(stage, sizeof(stage),
                         "Schritt 1/4: GPS-Koordinaten (%.3f, %.3f)", direct_lat, direct_lon);
                break;
            case LANG_PL:
            default:
                snprintf(stage, sizeof(stage),
                         "Etap 1/4: Współrzędne GPS (%.3f, %.3f)", direct_lat, direct_lon);
                break;
        }
        report_progress(progress_cb, progress_ud, 35, stage);
        return true;
    }

    switch (lang) {
        case LANG_EN:
            snprintf(stage, sizeof(stage),
                     "Step 1/4: Searching for '%s' in Open-Meteo...", city_trimmed);
            break;
        case LANG_DE:
            snprintf(stage, sizeof(stage),
                     "Schritt 1/4: Suche nach '%s' in Open-Meteo...", city_trimmed);
            break;
        case LANG_PL:
        default:
            snprintf(stage, sizeof(stage),
                     "Etap 1/4: Wyszukiwanie miejscowości '%s' w bazie Open-Meteo...", city_trimmed);
            break;
    }
    report_progress(progress_cb, progress_ud, 20, stage);

    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Błąd inicjalizacji kodowania URL",
                        "URL encoder initialization error",
                        "Fehler bei der URL-Kodierung"));
        return false;
    }
    char *escaped = curl_easy_escape(curl, city_trimmed, 0);
    curl_easy_cleanup(curl);
    if (!escaped) {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Błąd kodowania nazwy miejscowości",
                        "Failed to encode location name",
                        "Fehler beim Kodieren des Ortsnamens"));
        return false;
    }

    char url[512];
    snprintf(url, sizeof(url),
             "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=%s&format=json",
             escaped, weather_language_code(lang));
    curl_free(escaped);

    json_t *root = NULL;
    if (!http_get_json(url, lang, &root, err_buf, err_len)) {
        return false;
    }

    json_t *results = json_object_get(root, "results");
    if (!json_is_array(results) || json_array_size(results) == 0) {
        switch (lang) {
            case LANG_EN:
                snprintf(err_buf, err_len, "Location not found: %s", city_trimmed);
                break;
            case LANG_DE:
                snprintf(err_buf, err_len, "Ort nicht gefunden: %s", city_trimmed);
                break;
            case LANG_PL:
            default:
                snprintf(err_buf, err_len, "Nie znaleziono miejscowości: %s", city_trimmed);
                break;
        }
        json_decref(root);
        return false;
    }

    json_t *first = json_array_get(results, 0);
    json_t *j_lat = json_object_get(first, "latitude");
    json_t *j_lon = json_object_get(first, "longitude");
    json_t *j_name = json_object_get(first, "name");
    json_t *j_cc = json_object_get(first, "country_code");

    if (!json_is_number(j_lat) || !json_is_number(j_lon)) {
        switch (lang) {
            case LANG_EN:
                snprintf(err_buf, err_len, "Invalid coordinates for: %s", city_trimmed);
                break;
            case LANG_DE:
                snprintf(err_buf, err_len, "Ungültige Koordinaten für: %s", city_trimmed);
                break;
            case LANG_PL:
            default:
                snprintf(err_buf, err_len, "Nieprawidłowe współrzędne dla: %s", city_trimmed);
                break;
        }
        json_decref(root);
        return false;
    }

    double lat = json_number_value(j_lat);
    double lon = json_number_value(j_lon);
    const char *name = json_is_string(j_name) ? json_string_value(j_name) : city_trimmed;
    const char *cc = json_is_string(j_cc) ? json_string_value(j_cc) : NULL;

    if (cc && cc[0] != '\0') {
        snprintf(resolved_out, resolved_len, "%.110s, %.10s", name, cc);
    } else {
        snprintf(resolved_out, resolved_len, "%.120s", name);
    }

    *lat_out = lat;
    *lon_out = lon;

    if (cache) {
        cache->has_cache = true;
        cache->cached_lang = lang;
        snprintf(cache->cached_query, sizeof(cache->cached_query), "%s", city_trimmed);
        snprintf(cache->resolved_name, sizeof(cache->resolved_name), "%s", resolved_out);
        cache->latitude = lat;
        cache->longitude = lon;
    }

    json_decref(root);
    return true;
}

static bool get_json_number_field(json_t *obj, const char *key, double *out_val) {
    json_t *v = json_object_get(obj, key);
    if (!json_is_number(v)) {
        return false;
    }
    *out_val = json_number_value(v);
    return true;
}

bool weather_fetch_for_city(const char *city_query,
                            AppLanguage lang,
                            GeocodeCache *cache,
                            WeatherData *out,
                            char *err_buf,
                            size_t err_len,
                            WeatherProgressCb progress_cb,
                            void *progress_user_data) {
    if (!out || !err_buf || err_len == 0) {
        return false;
    }
    err_buf[0] = '\0';

    char trimmed[128];
    trim_string(city_query, trimmed, sizeof(trimmed));
    if (trimmed[0] == '\0') {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Nie wpisano miejscowości w konfiguracji",
                        "No location specified in configuration",
                        "Kein Ort in der Konfiguration angegeben"));
        return false;
    }

    double lat = 0.0;
    double lon = 0.0;
    char resolved[128] = {0};
    if (!geocode_city(trimmed, lang, cache, &lat, &lon, resolved, sizeof(resolved),
                      err_buf, err_len, progress_cb, progress_user_data)) {
        return false;
    }

    char stage[220];
    switch (lang) {
        case LANG_EN:
            snprintf(stage, sizeof(stage),
                     "Step 2/4: Fetching weather for %s (%.3f, %.3f)...",
                     resolved, lat, lon);
            break;
        case LANG_DE:
            snprintf(stage, sizeof(stage),
                     "Schritt 2/4: Wetterdaten für %s (%.3f, %.3f) werden abgerufen...",
                     resolved, lat, lon);
            break;
        case LANG_PL:
        default:
            snprintf(stage, sizeof(stage),
                     "Etap 2/4: Pobieranie pogody dla %s (%.3f, %.3f)...",
                     resolved, lat, lon);
            break;
    }
    report_progress(progress_cb, progress_user_data, 55, stage);

    char url[512];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast"
             "?latitude=%.5f&longitude=%.5f"
             "&current=temperature_2m,relative_humidity_2m,cloud_cover,weather_code,wind_speed_10m,wind_direction_10m"
             "&wind_speed_unit=kmh&timezone=auto",
             lat, lon);

    json_t *root = NULL;
    if (!http_get_json(url, lang, &root, err_buf, err_len)) {
        return false;
    }

    report_progress(progress_cb, progress_user_data, 80,
                    tr_str(lang,
                           "Etap 3/4: Przetwarzanie danych i aktualizacja nakładki...",
                           "Step 3/4: Processing data and updating overlay...",
                           "Schritt 3/4: Daten werden verarbeitet und Overlay aktualisiert..."));

    json_t *current = json_object_get(root, "current");
    if (!json_is_object(current)) {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Brak sekcji 'current' w danych pogodowych",
                        "Missing 'current' section in weather data",
                        "Abschnitt 'current' in den Wetterdaten fehlt"));
        json_decref(root);
        return false;
    }

    double temp = 0.0;
    double hum = 0.0;
    double cloud = 0.0;
    double wcode = 0.0;
    double wind_spd = 0.0;
    double wind_dir = 0.0;

    if (!get_json_number_field(current, "temperature_2m", &temp) ||
        !get_json_number_field(current, "relative_humidity_2m", &hum) ||
        !get_json_number_field(current, "cloud_cover", &cloud) ||
        !get_json_number_field(current, "wind_speed_10m", &wind_spd)) {
        snprintf(err_buf, err_len, "%s",
                 tr_str(lang,
                        "Niekompletne dane z Open-Meteo",
                        "Incomplete data from Open-Meteo",
                        "Unvollständige Daten von Open-Meteo"));
        json_decref(root);
        return false;
    }

    if (!get_json_number_field(current, "weather_code", &wcode)) {
        wcode = -1.0;
    }
    if (!get_json_number_field(current, "wind_direction_10m", &wind_dir)) {
        wind_dir = -1.0;
    }

    WeatherData result;
    memset(&result, 0, sizeof(result));
    result.valid = true;
    result.stale = false;
    snprintf(result.requested_city, sizeof(result.requested_city), "%s", trimmed);
    snprintf(result.resolved_city, sizeof(result.resolved_city), "%s", resolved);
    result.latitude = lat;
    result.longitude = lon;
    result.temperature_c = temp;
    result.humidity_pct = (int)lround(hum);
    result.cloud_cover_pct = (int)lround(cloud);
    if (result.cloud_cover_pct < 0) result.cloud_cover_pct = 0;
    if (result.cloud_cover_pct > 100) result.cloud_cover_pct = 100;
    result.weather_code = (int)lround(wcode);
    result.wind_speed_kmh = wind_spd;
    result.wind_direction_deg = (int)lround(wind_dir);

    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) != NULL) {
        strftime(result.updated_at, sizeof(result.updated_at), "%H:%M:%S", &tm_now);
    } else {
        snprintf(result.updated_at, sizeof(result.updated_at), "--:--:--");
    }

    json_decref(root);
    *out = result;
    return true;
}

const char *weather_code_description(int weather_code, int cloud_cover_pct, AppLanguage lang) {
    switch (weather_code) {
        case 0:
            return tr_str(lang, "Bezchmurnie", "Clear sky", "Klar");
        case 1:
            return tr_str(lang, "Małe zachmurzenie", "Mainly clear", "Überwiegend klar");
        case 2:
            return tr_str(lang, "Częściowe zachmurzenie", "Partly cloudy", "Teilweise bewölkt");
        case 3:
            return tr_str(lang, "Pochmurno", "Overcast", "Bedeckt");
        case 45:
        case 48:
            return tr_str(lang, "Mgła", "Fog", "Nebel");
        case 51:
        case 53:
        case 55:
            return tr_str(lang, "Mżawka", "Drizzle", "Nieselregen");
        case 56:
        case 57:
            return tr_str(lang, "Marznąca mżawka", "Freezing drizzle", "Gefrierender Nieselregen");
        case 61:
            return tr_str(lang, "Słaby deszcz", "Light rain", "Leichter Regen");
        case 63:
            return tr_str(lang, "Deszcz", "Rain", "Regen");
        case 65:
            return tr_str(lang, "Silny deszcz", "Heavy rain", "Starker Regen");
        case 66:
        case 67:
            return tr_str(lang, "Marznący deszcz", "Freezing rain", "Gefrierender Regen");
        case 71:
            return tr_str(lang, "Słaby śnieg", "Light snow", "Leichter Schneefall");
        case 73:
            return tr_str(lang, "Śnieg", "Snow", "Schneefall");
        case 75:
            return tr_str(lang, "Silny śnieg", "Heavy snow", "Starker Schneefall");
        case 77:
            return tr_str(lang, "Śnieg ziarnisty", "Snow grains", "Schneegriesel");
        case 80:
        case 81:
        case 82:
            return tr_str(lang, "Przelotny deszcz", "Rain showers", "Regenschauer");
        case 85:
        case 86:
            return tr_str(lang, "Przelotny śnieg", "Snow showers", "Schneeschauer");
        case 95:
            return tr_str(lang, "Burza", "Thunderstorm", "Gewitter");
        case 96:
        case 99:
            return tr_str(lang, "Burza z gradem", "Thunderstorm with hail", "Gewitter mit Hagel");
        default:
            break;
    }

    if (cloud_cover_pct <= 10) return tr_str(lang, "Bezchmurnie", "Clear sky", "Klar");
    if (cloud_cover_pct <= 40) return tr_str(lang, "Małe zachmurzenie", "Mostly clear", "Leicht bewölkt");
    if (cloud_cover_pct <= 75) return tr_str(lang, "Umiarkowane zachmurzenie", "Partly cloudy", "Mäßig bewölkt");
    return tr_str(lang, "Pochmurno", "Overcast", "Bedeckt");
}

const char *weather_code_description_pl(int weather_code, int cloud_cover_pct) {
    return weather_code_description(weather_code, cloud_cover_pct, LANG_PL);
}

const char *weather_wind_direction_str(int deg, AppLanguage lang) {
    if (deg < 0) {
        return "";
    }
    static const char *dirs_intl[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    static const char *dirs_de[]   = {"N", "NO", "O", "SO", "S", "SW", "W", "NW"};
    int idx = ((deg % 360) + 360 + 22) % 360 / 45;
    return (lang == LANG_DE) ? dirs_de[idx & 7] : dirs_intl[idx & 7];
}
