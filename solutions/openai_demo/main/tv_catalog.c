/* Approved shows
 *
 * The list lives on the SD card at TV_CATALOG_PATH and is read once at boot.
 * The array below is the seed: it is written to the card when no file is there,
 * so the card is populated on first boot and the list is edited as data from
 * then on.
 *
 * A file that exists but cannot be read is never overwritten - a typo must not
 * cost the edits that went with it. The seed runs in memory until it is fixed.
 *
 * Curated for a 6 and an 8 year old - calm, kind, no fighting, no screeching, no
 * menacing villains. Selection notes and the deliberate exclusions are in
 * docs/approved-shows.md.
 *
 * URLs came from each provider's own site. Only Disney+ is switched on, because
 * only its link form has been opened on real hardware and seen to play - see
 * TV_ENABLE_* in tv_ctl.h. Shows on the other three stay in the file and are
 * skipped at load, so enabling one later needs no re-entry.
 *
 * There is no limit on the length of the list. The card holds it and the vector
 * store searches it; the only ceiling is memory.
 *
 * Disney+ note: the /series/<slug>/<id> URL form is legacy and returns error 41.
 * Only /browse/entity-<uuid> works.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "tv_ctl.h"
#include "sdcard.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <cJSON.h>
#include "esp_log.h"

#define TAG "TV_CAT"

// The read buffer is sized from the file itself, so the list can be any length.
// This only guards against a card holding something that is not our catalogue.
#define TV_CATALOG_JSON_SANE (1024 * 1024)

// Seed only - the live list is g_shows below
// Identity only - what a show is and where it lives. What it is ABOUT is not
// here: descriptions are long, exist solely to be searched, and are fetched once
// by the sync routine and kept on the card. Carrying them in the firmware cost
// 50 KB of flash to say something the device can look up for itself.
typedef struct {
    const char *name;
    const char *short_name;
    tv_app_t    app;
    const char *url;
} tv_seed_t;

static const tv_seed_t g_seed[] = {

    // ---------- Disney+ ----------
    { "Bluey", "Bluey", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-fa6973b9-e7cf-49fb-81a2-d4908e4bf694" },
    { "Bluey Minisodes", "Bluey Mini", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-b3563311-3e65-42d5-921c-9c9c3a43cb0f" },
    { "Chip 'n Dale's Rescue Rangers", "Rescue Rangers", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-e726147e-3ac5-4ecf-b5f4-debf38e9a78a" },
    // confirmed playing on real hardware
    { "Mickey Mouse Clubhouse", "Mickey Mouse", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-eb0bb177-6278-48ec-902d-4efb916a7a39" },
    { "Mickey Mouse Funhouse", "Mickey Fun", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-5d98f826-b31c-4661-bd65-90e95e630bdd" },
    { "Puppy Dog Pals", "Puppy Dog Pals", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-87e268f4-1dc3-4fd3-8e41-41dc246eed02" },
    { "Doc McStuffins", "Doc McStuffins", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-e6d3337a-4efc-4143-97e1-afc505a40a48" },
    { "Bear in the Big Blue House", "Bear Blue Hse", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-89d30dcb-5584-434b-b990-beb3ccc0dce4" },
    { "Alice's Wonderland Bakery", "Alice Bakery", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-1d2914e7-7a77-47d4-a9eb-706e78f6ad92" },
    { "Muppet Babies", "Muppet Babies", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-3961b209-f436-4f51-8f99-6b2de6cf39b4" },
    { "Sofia the First", "Sofia First", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-bc455c45-a11d-43fe-ac7d-3afdfc264909" },
    { "Vampirina", "Vampirina", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-f8943a45-a9dd-4554-92ba-5c43560ee888" },
    { "Winnie the Pooh", "Winnie Pooh", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-12f24f7f-e650-4fa2-93ff-50e339c56b22" },
    { "The Aristocats", "Aristocats", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-ddf5fd68-acd7-47ae-8632-22aa3b6a4ba8" },
    { "Luca", "Luca", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-f28b825f-c207-406b-923a-67f85e6d90e0" },
    { "Christopher Robin", "Chris Robin", TV_APP_DISNEY,
      "https://www.disneyplus.com/browse/entity-e3fe63c9-42ee-4f32-901d-a17d456aba36" },

    // ---------- Netflix ----------
    { "Gabby's Dollhouse", "Gabby's House", TV_APP_NETFLIX,
      "https://www.netflix.com/title/81009946" },
    { "Puffin Rock", "Puffin Rock", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80044965" },
    { "Trash Truck", "Trash Truck", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80234731" },
    { "Ask the StoryBots", "StoryBots", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80108159" },
    { "StoryBots Answer Time", "Answer Time", TV_APP_NETFLIX,
      "https://www.netflix.com/title/81091578" },
    { "Octonauts", "Octonauts", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80020935" },
    { "Octonauts Above and Beyond", "Octonauts A&B", TV_APP_NETFLIX,
      "https://www.netflix.com/title/81154899" },
    { "Shaun the Sheep", "Shaun Sheep", TV_APP_NETFLIX,
      "https://www.netflix.com/title/70155567" },
    { "The Magic School Bus", "Magic Sch Bus", TV_APP_NETFLIX,
      "https://www.netflix.com/title/70264612" },
    { "The Magic School Bus Rides Again", "Magic Bus Again", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80108373" },
    { "Waffles and Mochi", "Waffles Mochi", TV_APP_NETFLIX,
      "https://www.netflix.com/title/81035680" },
    { "Green Eggs and Ham", "Green Eggs", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80057250" },
    { "Ada Twist Scientist", "Ada Twist", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80198673" },
    { "Chip and Potato", "Chip & Potato", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80213643" },
    { "Hilda", "Hilda", TV_APP_NETFLIX,
      "https://www.netflix.com/title/80115346" },

    // ---------- Prime Video - no series-level link exists, these are season 1 ----------
    { "Tumble Leaf", "Tumble Leaf", TV_APP_PRIME,
      "https://www.primevideo.com/detail/0QSRG0AVZB88E1CTXU737QPM7N" },
    { "Pete the Cat", "Pete the Cat", TV_APP_PRIME,
      "https://www.primevideo.com/detail/0TVNLRJYW8KQVILEXQWJUHOCAP" },
    { "The Stinky and Dirty Show", "Stinky & Dirty", TV_APP_PRIME,
      "https://www.primevideo.com/detail/0U44E08N4F3GMFVIDRHREE3UU7" },

    // ---------- Hulu - thin, because most PBS Kids content there is Live TV only ----------
    { "Curious George", "Curious George", TV_APP_HULU,
      "https://www.hulu.com/series/curious-george-29a4727e-6ac4-4b99-9e91-08c8d872c733" },
    { "Oddbods", "Oddbods", TV_APP_HULU,
      "https://www.hulu.com/series/oddbods-08833ac4-a22c-441a-9fc2-b6d9ce9ef34e" },
};

#define SEED_COUNT ((int)(sizeof(g_seed) / sizeof(g_seed[0])))

static tv_show_t *g_shows;
static int        g_count;
static int        g_cap;

// Grows as shows are added rather than sizing to a limit. There is no cap on the
// list: the card holds it and the vector store searches it, so the only ceiling
// is memory - roughly 270 bytes a show, which PSRAM swallows by the thousand.
#define CATALOG_GROW 32

static bool ensure_room(int need)
{
    if (need <= g_cap) {
        return true;
    }
    int        want = ((need + CATALOG_GROW - 1) / CATALOG_GROW) * CATALOG_GROW;
    tv_show_t *grown = (tv_show_t *)realloc(g_shows, (size_t)want * sizeof(tv_show_t));
    if (grown == NULL) {
        ESP_LOGE(TAG, "Out of memory growing the show list to %d", want);
        return false;
    }
    memset(grown + g_cap, 0, (size_t)(want - g_cap) * sizeof(tv_show_t));
    g_shows = grown;
    g_cap   = want;
    return true;
}

const char *tv_app_name(tv_app_t app)
{
    switch (app) {
        case TV_APP_DISNEY:  return "Disney+";
        case TV_APP_NETFLIX: return "Netflix";
        case TV_APP_PRIME:   return "Prime Video";
        case TV_APP_HULU:    return "Hulu";
        default:             return "?";
    }
}

bool tv_app_enabled(tv_app_t app)
{
    switch (app) {
        case TV_APP_DISNEY:  return TV_ENABLE_DISNEY  != 0;
        case TV_APP_NETFLIX: return TV_ENABLE_NETFLIX != 0;
        case TV_APP_PRIME:   return TV_ENABLE_PRIME   != 0;
        case TV_APP_HULU:    return TV_ENABLE_HULU    != 0;
        default:             return false;
    }
}

int tv_app_enabled_names(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return -1;
    }
    out[0] = '\0';
    size_t o = 0;
    for (int a = 0; a < TV_APP_MAX; a++) {
        if (!tv_app_enabled((tv_app_t)a)) {
            continue;
        }
        int w = snprintf(out + o, cap - o, "%s%s", o ? ", " : "",
                         tv_app_name((tv_app_t)a));
        if (w < 0 || (size_t)w >= cap - o) {
            out[o] = '\0';
            return -1;
        }
        o += (size_t)w;
    }
    return (int)o;
}

// Words rather than numbers in the file, so it can be hand-edited without a
// lookup table
static const char *app_key(tv_app_t app)
{
    switch (app) {
        case TV_APP_DISNEY:  return "disney";
        case TV_APP_NETFLIX: return "netflix";
        case TV_APP_PRIME:   return "prime";
        case TV_APP_HULU:    return "hulu";
        default:             return "";
    }
}

// The last line of defence on where a deep link can point. The model picks show
// names, never URLs, so this normally never fires - but the catalogue is a plain
// file on a removable card, and an entry claiming "app": "disney" with a
// youtube.com link would otherwise be launched exactly as written.
//
// Prefixes rather than patterns: the id formats differ per service and change,
// the host does not.
bool tv_url_valid_for_app(tv_app_t app, const char *url)
{
    if (url == NULL) {
        return false;
    }
    // Host AND path shape. The host alone stops a link pointing somewhere else
    // entirely; the path stops a plausible-looking link that goes to the
    // service's home page or search screen instead of a title, which is what a
    // web search returns when it cannot find the real thing.
    //
    // Disney+ is the form proven on hardware: /browse/entity- plays, and the
    // older /series/<slug>/<id> returns error 41. The other three follow each
    // service's current documented deep link and are marked unproven in
    // docs/google-tv-voice-control.md.
    switch (app) {
        case TV_APP_DISNEY:
            return strncmp(url, "https://www.disneyplus.com/browse/entity-", 41) == 0;
        case TV_APP_NETFLIX:
            return strncmp(url, "https://www.netflix.com/title/", 30) == 0;
        case TV_APP_PRIME:
            return strncmp(url, "https://app.primevideo.com/detail", 33) == 0 ||
                   strncmp(url, "https://www.primevideo.com/detail", 33) == 0;
        case TV_APP_HULU:
            return strncmp(url, "https://www.hulu.com/series/", 28) == 0 ||
                   strncmp(url, "https://www.hulu.com/movie/", 27) == 0;
        default:
            return false;
    }
}

static bool app_from_key(const char *key, tv_app_t *out)
{
    if (key == NULL) {
        return false;
    }
    for (int a = 0; a < TV_APP_MAX; a++) {
        if (strcasecmp(key, app_key((tv_app_t)a)) == 0) {
            *out = (tv_app_t)a;
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------ storage

static void load_seed(void)
{
    if (!ensure_room(SEED_COUNT)) {
        return;
    }
    g_count = SEED_COUNT;
    for (int i = 0; i < SEED_COUNT; i++) {
        snprintf(g_shows[i].name, TV_NAME_LEN, "%s", g_seed[i].name);
        snprintf(g_shows[i].short_name, TV_SHORT_LEN, "%s", g_seed[i].short_name);
        snprintf(g_shows[i].url, TV_URL_LEN, "%s", g_seed[i].url);
        g_shows[i].app     = g_seed[i].app;
        g_shows[i].enabled = tv_app_enabled(g_seed[i].app);
    }
}

// A malformed entry is skipped, not fatal: one bad hand-edited line costs that
// show rather than every show. Each skip is logged with its name, because a show
// silently missing from the list is otherwise hard to explain.
static int load_from_json(const char *json)
{
    cJSON *list = cJSON_Parse(json);
    if (list == NULL) {
        ESP_LOGE(TAG, "%s is not valid JSON", TV_CATALOG_PATH);
        return -1;
    }
    if (!cJSON_IsArray(list)) {
        ESP_LOGE(TAG, "%s must contain a JSON array", TV_CATALOG_PATH);
        cJSON_Delete(list);
        return -1;
    }

    int    n     = 0;
    cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, list) {
        if (!ensure_room(n + 1)) {
            break;
        }
        const cJSON *name   = cJSON_GetObjectItemCaseSensitive(entry, "name");
        const cJSON *shortn = cJSON_GetObjectItemCaseSensitive(entry, "short");
        const cJSON *app    = cJSON_GetObjectItemCaseSensitive(entry, "app");
        const cJSON *url    = cJSON_GetObjectItemCaseSensitive(entry, "url");

        tv_app_t which;
        if (!cJSON_IsString(name) || !cJSON_IsString(url)) {
            ESP_LOGW(TAG, "Skipping an entry with no name or url");
            continue;
        }
        if (!cJSON_IsString(app) || !app_from_key(app->valuestring, &which)) {
            ESP_LOGW(TAG, "Skipping \"%s\": app must be disney, netflix, prime or hulu",
                     name->valuestring);
            continue;
        }
        if (strlen(name->valuestring) >= TV_NAME_LEN ||
            strlen(url->valuestring) >= TV_URL_LEN) {
            ESP_LOGW(TAG, "Skipping \"%s\": name or url too long", name->valuestring);
            continue;
        }
        if (!tv_url_valid_for_app(which, url->valuestring)) {
            ESP_LOGW(TAG, "Skipping \"%s\": the link does not point at %s",
                     name->valuestring, tv_app_name(which));
            continue;
        }
        snprintf(g_shows[n].name, TV_NAME_LEN, "%s", name->valuestring);
        snprintf(g_shows[n].short_name, TV_SHORT_LEN, "%s",
                 cJSON_IsString(shortn) ? shortn->valuestring : name->valuestring);
        snprintf(g_shows[n].url, TV_URL_LEN, "%s", url->valuestring);
        g_shows[n].app     = which;
        // Kept, not dropped: store_to_card() writes the whole array, so a
        // show on a switched-off service survives every rewrite.
        g_shows[n].enabled = tv_app_enabled(which);

        const cJSON *fid = cJSON_GetObjectItemCaseSensitive(entry, "fid");
        g_shows[n].file_id[0] = '\0';
        if (cJSON_IsString(fid) && strlen(fid->valuestring) < TV_FILE_ID_LEN) {
            snprintf(g_shows[n].file_id, TV_FILE_ID_LEN, "%s", fid->valuestring);
        }
        n++;
    }
    cJSON_Delete(list);

    g_count = n;
    return n > 0 ? 0 : -1;
}

// Formatted rather than compact, unlike the printer shortlist: this file is
// meant to be opened and edited.
static int store_to_card(void)
{
    cJSON *list = cJSON_CreateArray();
    if (list == NULL) {
        return -1;
    }
    for (int i = 0; i < g_count; i++) {
        cJSON *entry = cJSON_CreateObject();
        if (entry == NULL) {
            cJSON_Delete(list);
            return -1;
        }
        cJSON_AddStringToObject(entry, "name", g_shows[i].name);
        cJSON_AddStringToObject(entry, "short", g_shows[i].short_name);
        cJSON_AddStringToObject(entry, "app", app_key(g_shows[i].app));
        cJSON_AddStringToObject(entry, "url", g_shows[i].url);
        // Only written once a show has actually been indexed, so a card edited
        // by hand does not have to carry a field nobody types
        if (g_shows[i].file_id[0] != '\0') {
            cJSON_AddStringToObject(entry, "fid", g_shows[i].file_id);
        }
        cJSON_AddItemToArray(list, entry);
    }
    char *json = cJSON_Print(list);
    cJSON_Delete(list);
    if (json == NULL) {
        return -1;
    }
    int ret = sdcard_write_file(TV_CATALOG_PATH, (const uint8_t *)json, strlen(json));
    free(json);
    return ret;
}

int tv_catalog_init(void)
{
    if (g_shows != NULL) {
        return g_count > 0 ? 0 : -1;
    }
    if (!sdcard_is_mounted()) {
        ESP_LOGE(TAG, "No SD card, so the television will not be offered");
        return -1;
    }

    if (!ensure_room(CATALOG_GROW)) {
        return -1;
    }

    // stat() rather than the read result, because sdcard_read_file() returns -1
    // for both "absent" and "too large" and the two must not be confused: an
    // absent file gets written, an unreadable one must be left exactly as it is.
    struct stat st;
    bool        present = (stat(TV_CATALOG_PATH, &st) == 0);

    if (present && st.st_size > 0 && st.st_size < TV_CATALOG_JSON_SANE) {
        size_t cap  = (size_t)st.st_size + 1;
        char  *json = (char *)malloc(cap);
        if (json != NULL) {
            size_t len = 0;
            if (sdcard_read_file(TV_CATALOG_PATH, (uint8_t *)json, cap - 1, &len) == 0) {
                json[len] = '\0';
                if (load_from_json(json) == 0) {
                    free(json);
                    ESP_LOGI(TAG, "%d approved shows from %s", g_count, TV_CATALOG_PATH);
                    return 0;
                }
            }
            free(json);
        }
        // Never overwritten - a typo in the file must not cost the edits that
        // went with it. Run from the built-in list until it is fixed.
        ESP_LOGE(TAG, "%s could not be read, so the built-in list is in use and "
                      "your file has been left alone", TV_CATALOG_PATH);
        load_seed();
        return 0;
    }
    if (present) {
        ESP_LOGE(TAG, "%s is %ld bytes, which is not a show list; leaving it alone",
                 TV_CATALOG_PATH, (long)st.st_size);
        load_seed();
        return 0;
    }

    load_seed();
    // The whole seed goes to the card, including services that are switched off,
    // and only then is the in-memory list filtered. Writing the filtered list
    // instead would lose those shows permanently: the file exists from then on,
    // so switching a service on later would find nothing to bring back.
    if (store_to_card() == 0) {
        ESP_LOGI(TAG, "Wrote %d shows to %s - edit that file to change the list",
                 g_count, TV_CATALOG_PATH);
    } else {
        ESP_LOGW(TAG, "Could not write %s; the list will be the built-in one "
                      "until it can be created", TV_CATALOG_PATH);
    }
    return 0;
}

// ------------------------------------------------------------------ lookup

// Playable shows, not entries: the array also holds shows on services that are
// switched off, which are on the card and in memory but cannot be reached.
int tv_catalog_count(void)
{
    int n = 0;
    for (int i = 0; i < g_count; i++) {
        if (g_shows[i].enabled) {
            n++;
        }
    }
    return n;
}

// Lowercase, drop non-alphanumerics, expand '&' to "and", drop a leading "the",
// so "Chip 'n Dale's Rescue Rangers" and "chip n dales rescue rangers" fold onto
// the same key.
static void normalize(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (*p == '&') {
            if (o + 4 < cap) {
                memcpy(out + o, "and", 3);
                o += 3;
            }
        } else if (isalnum((unsigned char)*p)) {
            out[o++] = (char)tolower((unsigned char)*p);
        }
    }
    out[o] = '\0';
    if (o > 3 && strncmp(out, "the", 3) == 0) {
        memmove(out, out + 3, o - 3 + 1);
    }
}

// Exact match on the normalised string, nothing looser. This is the enforcement
// point: the model is handed the exact names in its tool description, so a miss
// costs one turn in which it offers alternatives, while a false positive plays
// the wrong thing to a child.
const tv_show_t *tv_catalog_find(const char *name)
{
    if (g_shows == NULL || name == NULL || *name == '\0') {
        return NULL;
    }
    char want[96];
    normalize(name, want, sizeof(want));
    if (want[0] == '\0') {
        return NULL;
    }

    for (int i = 0; i < g_count; i++) {
        // A show on a switched-off service is held so it survives card writes,
        // but it must not resolve: its link form has never been proven, and
        // launching it would fail in front of a child.
        if (!g_shows[i].enabled) {
            continue;
        }
        char have[96];
        normalize(g_shows[i].name, have, sizeof(have));
        if (strcmp(want, have) == 0) {
            return &g_shows[i];
        }
    }
    return NULL;
}

// Returns bytes written, or -1 if the list did not fit. A silently truncated
// list would advertise a show name cut in half, so callers must check.
bool tv_titles_match(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    char na[TV_NAME_LEN * 2];
    char nb[TV_NAME_LEN * 2];
    normalize(a, na, sizeof(na));
    normalize(b, nb, sizeof(nb));
    if (na[0] == '\0' || nb[0] == '\0') {
        return false;
    }
    // Containment, not equality: a television reports "101 Dalmatians (Series)"
    // for a show catalogued as "101 Dalmatians", and an episode subtitle can
    // extend it further. This only ever confirms a link the parent already
    // asked for by name, so a near miss costs a retry - while the case that
    // matters, a well-formed link opening something else entirely, has no
    // overlap at all.
    return strstr(na, nb) != NULL || strstr(nb, na) != NULL;
}

const tv_show_t *tv_catalog_at(int idx)
{
    if (g_shows == NULL || idx < 0) {
        return NULL;
    }
    for (int i = 0; i < g_count; i++) {
        if (!g_shows[i].enabled) {
            continue;
        }
        if (idx-- == 0) {
            return &g_shows[i];
        }
    }
    return NULL;
}

int tv_catalog_add(const tv_show_t *show)
{
    if (show == NULL || g_shows == NULL) {
        return -1;
    }
    if (show->name[0] == '\0' || show->url[0] == '\0') {
        return -1;
    }
    if (!ensure_room(g_count + 1)) {
        return -1;
    }
    // Same check the card gets on load. A caller that skipped it would otherwise
    // put a link to anywhere at all into the approved list.
    if (!tv_app_enabled(show->app)) {
        ESP_LOGW(TAG, "Refusing \"%s\": %s is switched off", show->name,
                 tv_app_name(show->app));
        return -1;
    }
    if (!tv_url_valid_for_app(show->app, show->url)) {
        ESP_LOGW(TAG, "Refusing \"%s\": the link does not point at %s", show->name,
                 tv_app_name(show->app));
        return -1;
    }
    if (tv_catalog_find(show->name) != NULL) {
        ESP_LOGI(TAG, "\"%s\" is already on the list", show->name);
        return -1;
    }

    g_shows[g_count] = *show;
    g_count++;

    if (store_to_card() != 0) {
        // Rolled back rather than left in memory: a list that disagrees with the
        // card comes back different after the next reboot, and a parent who was
        // told "added" would be right to be confused.
        g_count--;
        ESP_LOGE(TAG, "Could not write %s, so \"%s\" was not added", TV_CATALOG_PATH,
                 show->name);
        return -1;
    }
    ESP_LOGI(TAG, "Added \"%s\" on %s", show->name, tv_app_name(show->app));
    return 0;
}

int tv_catalog_remove(const char *name, char *file_id, size_t file_id_len)
{
    if (file_id != NULL && file_id_len > 0) {
        file_id[0] = '\0';
    }
    const tv_show_t *found = tv_catalog_find(name);
    if (found == NULL) {
        return -1;
    }
    int idx = (int)(found - g_shows);

    if (file_id != NULL && file_id_len > 0) {
        snprintf(file_id, file_id_len, "%s", g_shows[idx].file_id);
    }
    char gone[TV_NAME_LEN];
    snprintf(gone, sizeof(gone), "%s", g_shows[idx].name);

    tv_show_t saved = g_shows[idx];
    for (int i = idx; i + 1 < g_count; i++) {
        g_shows[i] = g_shows[i + 1];
    }
    g_count--;

    if (store_to_card() != 0) {
        for (int i = g_count; i > idx; i--) {
            g_shows[i] = g_shows[i - 1];
        }
        g_shows[idx] = saved;
        g_count++;
        ESP_LOGE(TAG, "Could not write %s, so \"%s\" was not removed", TV_CATALOG_PATH,
                 gone);
        return -1;
    }
    ESP_LOGI(TAG, "Removed \"%s\"", gone);
    return 0;
}

int tv_catalog_set_file_id(const char *name, const char *file_id)
{
    const tv_show_t *found = tv_catalog_find(name);
    if (found == NULL || file_id == NULL) {
        return -1;
    }
    int idx = (int)(found - g_shows);
    snprintf(g_shows[idx].file_id, TV_FILE_ID_LEN, "%s", file_id);
    return store_to_card();
}

/* ---------------------------------------------------------- descriptions --- */

struct tv_desc_s {
    cJSON *root; /* NULL when the card has no file; the seed still answers */
};

tv_desc_t *tv_desc_open(void)
{
    tv_desc_t *d = (tv_desc_t *)calloc(1, sizeof(tv_desc_t));
    if (d == NULL) {
        return NULL;
    }
    if (!sdcard_is_mounted()) {
        return d;
    }

    struct stat st;
    if (stat(TV_DESC_PATH, &st) != 0 || st.st_size <= 0 ||
        st.st_size >= TV_CATALOG_JSON_SANE) {
        return d;
    }
    char *json = (char *)malloc((size_t)st.st_size + 1);
    if (json == NULL) {
        return d;
    }
    size_t len = 0;
    if (sdcard_read_file(TV_DESC_PATH, (uint8_t *)json, (size_t)st.st_size, &len) == 0) {
        json[len] = '\0';
        d->root = cJSON_Parse(json);
        if (d->root == NULL) {
            ESP_LOGW(TAG, "%s is not valid JSON; using the built-in descriptions",
                     TV_DESC_PATH);
        }
    }
    free(json);
    return d;
}

void tv_desc_close(tv_desc_t *d)
{
    if (d == NULL) {
        return;
    }
    cJSON_Delete(d->root);
    free(d);
}

void tv_desc_get(tv_desc_t *d, const char *name, const char **synopsis,
                 const char **tags)
{
    *synopsis = "";
    *tags     = "";
    if (name == NULL) {
        return;
    }

    if (d != NULL && d->root != NULL) {
        char want[TV_NAME_LEN * 2];
        normalize(name, want, sizeof(want));

        const cJSON *e = NULL;
        cJSON_ArrayForEach(e, d->root) {
            const cJSON *n = cJSON_GetObjectItemCaseSensitive(e, "name");
            if (!cJSON_IsString(n)) {
                continue;
            }
            char have[TV_NAME_LEN * 2];
            normalize(n->valuestring, have, sizeof(have));
            if (strcmp(want, have) != 0) {
                continue;
            }
            const cJSON *sy = cJSON_GetObjectItemCaseSensitive(e, "synopsis");
            const cJSON *tg = cJSON_GetObjectItemCaseSensitive(e, "tags");
            if (cJSON_IsString(sy)) {
                *synopsis = sy->valuestring;
            }
            if (cJSON_IsString(tg)) {
                *tags = tg->valuestring;
            }
            return;
        }
    }
    // Nothing on the card yet. The caller fetches one and saves it; until then
    // the show is indexed by name and service alone.
}

int tv_desc_save(const char *name, const char *synopsis, const char *tags)
{
    if (name == NULL || !sdcard_is_mounted()) {
        return -1;
    }

    tv_desc_t *d = tv_desc_open();
    if (d == NULL) {
        return -1;
    }
    cJSON *root = d->root;
    if (root == NULL) {
        root = cJSON_CreateArray();
        if (root == NULL) {
            tv_desc_close(d);
            return -1;
        }
        d->root = root;
    }

    // Replace rather than append, so re-adding a show does not grow the file
    char want[TV_NAME_LEN * 2];
    normalize(name, want, sizeof(want));
    int   idx = 0;
    cJSON *e  = NULL;
    cJSON_ArrayForEach(e, root) {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(e, "name");
        char have[TV_NAME_LEN * 2];
        if (cJSON_IsString(n)) {
            normalize(n->valuestring, have, sizeof(have));
            if (strcmp(want, have) == 0) {
                cJSON_DeleteItemFromArray(root, idx);
                break;
            }
        }
        idx++;
    }

    cJSON *add = cJSON_CreateObject();
    if (add == NULL) {
        tv_desc_close(d);
        return -1;
    }
    cJSON_AddStringToObject(add, "name", name);
    cJSON_AddStringToObject(add, "synopsis", synopsis != NULL ? synopsis : "");
    cJSON_AddStringToObject(add, "tags", tags != NULL ? tags : "");
    cJSON_AddItemToArray(root, add);

    char *json = cJSON_PrintUnformatted(root);
    tv_desc_close(d);
    if (json == NULL) {
        return -1;
    }
    int ret = sdcard_write_file(TV_DESC_PATH, (const uint8_t *)json, strlen(json));
    free(json);
    if (ret != 0) {
        ESP_LOGE(TAG, "Could not write %s", TV_DESC_PATH);
    }
    return ret;
}

