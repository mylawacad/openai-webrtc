/* The searchable index of approved shows
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "show_index.h"
#include "openai_api.h"
#include "settings.h"
#include "tv_ctl.h"
#include "show_finder.h"

#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include "esp_log.h"

#define TAG "INDEX"

// The catalogue stores what this module returns, so the two sizes must agree
_Static_assert(TV_FILE_ID_LEN == SHOW_FILE_ID_LEN,
               "catalogue and index disagree on the file id length");

#define FILES_URL  "https://api.openai.com/v1/files"
#define STORES_URL "https://api.openai.com/v1/vector_stores"

#define INDEX_TIMEOUT_MS 30000
// A show's whole entry, multipart wrapper included. Descriptions are written to
// be searched rather than read, so they are long on purpose - the store splits
// them into chunks itself and returns them as one result either way.
#define UPLOAD_CAP 8192
#define SEARCH_CAP 16384

// A hundred covers any realistic house. Paging past it is handled by logging
// the shortfall rather than silently indexing half the list.
#define LIST_PAGE 100
// Each listed file is roughly 400 bytes of JSON
#define LIST_CAP 49152

// How many candidates to fetch. Every chunk of one show comes back inside a
// single result, so this counts shows rather than fragments. Three: the model
// is told to offer the best two, and the third is there for when a child says
// no to both.
#define SEARCH_RESULTS 3

// Describing a show is a web search, tens of seconds each. A first boot with
// an empty index would otherwise hold the thread for half an hour, so it is
// done a few at a time and the caller comes back for the rest.
#define ENRICH_PER_RUN 4

// Enough of a description to say why a show fits, without turning the reply
// into something the model reads out verbatim
#define SNIPPET_LEN 110

// Measured against a seeded store: a query with a real match scores 0.44 to 0.88,
// while one with nothing to match ("a show about wolfs") tops out at 0.15. The
// gap is wide, so this only has to sit somewhere sensible inside it.
#define SEARCH_MIN_SCORE 0.30

// Fixed rather than generated: the payload is text this file composed, so there
// is nothing for a boundary collision to hide behind.
#define MPART_BOUNDARY "----espopenaidemoformboundary"

static bool store_configured(void)
{
    return SHOWS_VECTOR_STORE_ID[0] != '\0';
}

esp_err_t show_index_add(const char *name, const char *app, const char *synopsis,
                         const char *tags, char *file_id, size_t file_id_len)
{
    if (name == NULL || file_id == NULL || file_id_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    file_id[0] = '\0';
    if (!store_configured()) {
        return ESP_ERR_INVALID_STATE;
    }

    char *body = (char *)malloc(UPLOAD_CAP);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // The name is the first line so that a search result, which returns the
    // matching chunk, always carries enough to identify the show even if the
    // attributes do not come back.
    int n = snprintf(body, UPLOAD_CAP,
                     "--" MPART_BOUNDARY "\r\n"
                     "Content-Disposition: form-data; name=\"purpose\"\r\n\r\n"
                     "assistants\r\n"
                     "--" MPART_BOUNDARY "\r\n"
                     "Content-Disposition: form-data; name=\"file\"; "
                     "filename=\"show.txt\"\r\n"
                     "Content-Type: text/plain\r\n\r\n"
                     "%s\n%s\n%s\nTags: %s\n\r\n"
                     "--" MPART_BOUNDARY "--\r\n",
                     name, app != NULL ? app : "", synopsis != NULL ? synopsis : "",
                     tags != NULL ? tags : "");
    if (n < 0 || n >= UPLOAD_CAP) {
        free(body);
        ESP_LOGE(TAG, "\"%s\" does not fit in the upload buffer", name);
        return ESP_ERR_INVALID_SIZE;
    }

    char     *resp = NULL;
    esp_err_t err  = openai_post(FILES_URL,
                                 "multipart/form-data; boundary=" MPART_BOUNDARY,
                                 body, (size_t)n, UPLOAD_CAP, INDEX_TIMEOUT_MS,
                                 &resp, NULL);
    free(body);
    if (err != ESP_OK) {
        free(resp);
        return err;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        return ESP_FAIL;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (cJSON_IsString(id)) {
        snprintf(file_id, file_id_len, "%s", id->valuestring);
    }
    cJSON_Delete(root);
    if (file_id[0] == '\0') {
        return ESP_FAIL;
    }

    // Attach it to the store. Attributes are set as well as the first line of
    // the text - they do come back on this API, and reading a name from a field
    // beats parsing it out of a chunk.
    cJSON *att = cJSON_CreateObject();
    if (att == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(att, "file_id", file_id);
    cJSON *attrs = cJSON_AddObjectToObject(att, "attributes");
    if (attrs != NULL) {
        cJSON_AddStringToObject(attrs, "name", name);
    }
    char *attach = cJSON_PrintUnformatted(att);
    cJSON_Delete(att);
    if (attach == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char url[128];
    snprintf(url, sizeof(url), "%s/%s/files", STORES_URL, SHOWS_VECTOR_STORE_ID);
    resp = NULL;
    err  = openai_post_json(url, attach, UPLOAD_CAP, INDEX_TIMEOUT_MS, &resp, NULL);
    free(attach);
    free(resp);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Indexed \"%s\" as %s", name, file_id);
    }
    return err;
}

esp_err_t show_index_remove(const char *file_id)
{
    if (file_id == NULL || file_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!store_configured()) {
        return ESP_ERR_INVALID_STATE;
    }
    // Deleting the file removes it from the store too, so one call is enough.
    // It has to be a real DELETE: there is no POST route for this, and one would
    // return an error while looking from here like it had worked - leaving a
    // removed show still being offered to the child by name.
    char url[160];
    snprintf(url, sizeof(url), "%s/%s", FILES_URL, file_id);

    char     *resp = NULL;
    esp_err_t err  = openai_delete(url, UPLOAD_CAP, INDEX_TIMEOUT_MS, &resp, NULL);
    free(resp);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not remove %s from the index", file_id);
    }
    return err;
}

// A few words of what a matching show is about, so the model can say why it
// suits what was just asked for instead of reading out a bare name.
//
// Taken from the matched chunk, skipping the name and service lines the entry
// starts with. Cut at a word boundary - a sentence chopped mid-word gets read
// aloud exactly as chopped.
static void hit_snippet(const cJSON *hit, char *out, size_t cap)
{
    out[0] = '\0';

    const cJSON *content = cJSON_GetObjectItemCaseSensitive(hit, "content");
    const cJSON *first   = cJSON_IsArray(content) ? cJSON_GetArrayItem(content, 0) : NULL;
    const cJSON *text    = cJSON_GetObjectItemCaseSensitive(first, "text");
    if (!cJSON_IsString(text)) {
        return;
    }

    // Line 1 is the name, line 2 the service; the description follows
    const char *p = text->valuestring;
    for (int line = 0; line < 2 && p != NULL; line++) {
        p = strchr(p, '\n');
        if (p != NULL) {
            p++;
        }
    }
    if (p == NULL || *p == '\0') {
        return;
    }

    char raw[SNIPPET_LEN];
    size_t n = 0;
    while (p[n] != '\0' && p[n] != '\n' && n + 1 < sizeof(raw)) {
        raw[n] = p[n];
        n++;
    }
    raw[n] = '\0';
    if (n + 1 >= sizeof(raw)) {
        char *space = strrchr(raw, ' ');
        if (space != NULL) {
            *space = '\0';
        }
    }
    tv_sanitise(raw, out, cap);
}

// Is this show already in the store, according to the store itself
static bool listed(const cJSON *files, const char *name)
{
    const cJSON *f = NULL;
    cJSON_ArrayForEach(f, files) {
        // A file still being chunked is not searchable yet, but it is on its way
        // and re-uploading would only duplicate it
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(f, "status");
        if (cJSON_IsString(status) && strcmp(status->valuestring, "failed") == 0) {
            continue;
        }
        const cJSON *attrs = cJSON_GetObjectItemCaseSensitive(f, "attributes");
        const cJSON *have  = cJSON_GetObjectItemCaseSensitive(attrs, "name");
        if (cJSON_IsString(have) && strcasecmp(have->valuestring, name) == 0) {
            return true;
        }
    }
    return false;
}

int show_index_sync(char *msg, size_t msg_len)
{
    if (!store_configured()) {
        snprintf(msg, msg_len, "No search index is configured.");
        return -1;
    }

    char url[160];
    snprintf(url, sizeof(url), "%s/%s/files?limit=%d", STORES_URL,
             SHOWS_VECTOR_STORE_ID, LIST_PAGE);

    char     *resp = NULL;
    esp_err_t err  = openai_get(url, LIST_CAP, INDEX_TIMEOUT_MS, &resp, NULL);
    if (err != ESP_OK) {
        free(resp);
        snprintf(msg, msg_len, "Could not read the search index.");
        return -1;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        snprintf(msg, msg_len, "The search index answered in a form I could not read.");
        return -1;
    }
    const cJSON *files = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "has_more"))) {
        // Only matters if the store holds more entries than the catalogue can,
        // which means something else has been putting things in it
        ESP_LOGW(TAG, "The index holds more than %d files; only the first page was "
                      "checked", LIST_PAGE);
    }

    // Opened once around the whole batch rather than per show: it parses the
    // description file, which is the largest thing on the card.
    tv_desc_t *desc = tv_desc_open();

    int added = 0, failed = 0, enriched = 0, remaining = 0;
    for (int i = 0; i < tv_catalog_count(); i++) {
        const tv_show_t *show = tv_catalog_at(i);
        if (show == NULL) {
            break;
        }
        if (listed(files, show->name)) {
            continue;
        }

        // Copied before uploading: tv_catalog_set_file_id() rewrites the
        // catalogue and the entry can move. The description pointers are into
        // static storage and survive it.
        char name[TV_NAME_LEN];
        char app[24];
        snprintf(name, sizeof(name), "%s", show->name);
        snprintf(app, sizeof(app), "%s", tv_app_name(show->app));

        const char *synopsis = "";
        const char *tags     = "";
        tv_desc_get(desc, name, &synopsis, &tags);

        // No description on the card: fetch one, once, and keep it. This is the
        // only way a description comes into existence - the same call AddShow
        // makes - so the seed carries none and there is nothing to disagree.
        char *fetched_syn  = NULL;
        char *fetched_tags = NULL;
        if (synopsis[0] == '\0') {
            if (enriched >= ENRICH_PER_RUN) {
                // A web search a show is slow. Leave the rest for the next pass
                // rather than holding the thread for half an hour.
                remaining++;
                continue;
            }
            fetched_syn  = (char *)malloc(SHOW_SYNOPSIS_LEN);
            fetched_tags = (char *)malloc(SHOW_TAGS_LEN);
            if (fetched_syn == NULL || fetched_tags == NULL) {
                free(fetched_syn);
                free(fetched_tags);
                remaining++;
                continue;
            }
            enriched++;
            if (show_finder_describe(name, app, fetched_syn, SHOW_SYNOPSIS_LEN,
                                     fetched_tags, SHOW_TAGS_LEN) == ESP_OK) {
                tv_desc_save(name, fetched_syn, fetched_tags);
                synopsis = fetched_syn;
                tags     = fetched_tags;
            } else {
                ESP_LOGW(TAG, "Could not describe \"%s\"; indexing it by name alone",
                         name);
            }
        }

        char file_id[SHOW_FILE_ID_LEN];
        if (show_index_add(name, app, synopsis, tags, file_id, sizeof(file_id)) == ESP_OK) {
            tv_catalog_set_file_id(name, file_id);
            added++;
        } else {
            failed++;
            remaining++;
        }
        free(fetched_syn);
        free(fetched_tags);
    }
    tv_desc_close(desc);
    cJSON_Delete(root);

    if (added || failed) {
        ESP_LOGI(TAG, "Index sync: %d added, %d failed", added, failed);
    }
    snprintf(msg, msg_len, "Search index: %d added, %d failed, %d still to do.",
             added, failed, remaining);
    return remaining;
}

// Pulls a show name out of one search hit.
//
// The attribute is the reliable path and the reason it is set: a description long
// enough to be split carries its name only in the first chunk, and `content`
// holds the chunks that matched, in no guaranteed order. The first line is a
// fallback for short single-chunk entries.
//
// Both ultimately came from a web search, so both are cleaned before they can be
// quoted at the model. A name that does not match the catalogue exactly cannot
// play anything either way, but it can still be read out to a child.
static void hit_name(const cJSON *hit, char *out, size_t cap)
{
    out[0] = '\0';

    const cJSON *attrs = cJSON_GetObjectItemCaseSensitive(hit, "attributes");
    const cJSON *name  = cJSON_GetObjectItemCaseSensitive(attrs, "name");
    if (cJSON_IsString(name) && name->valuestring[0] != '\0') {
        tv_sanitise(name->valuestring, out, cap);
        return;
    }

    const cJSON *content = cJSON_GetObjectItemCaseSensitive(hit, "content");
    const cJSON *first   = cJSON_IsArray(content) ? cJSON_GetArrayItem(content, 0) : NULL;
    const cJSON *text    = cJSON_GetObjectItemCaseSensitive(first, "text");
    if (!cJSON_IsString(text)) {
        return;
    }
    char        line[TV_NAME_LEN];
    const char *nl = strchr(text->valuestring, '\n');
    size_t      n  = nl != NULL ? (size_t)(nl - text->valuestring) : strlen(text->valuestring);
    if (n >= sizeof(line)) {
        n = sizeof(line) - 1;
    }
    memcpy(line, text->valuestring, n);
    line[n] = '\0';
    tv_sanitise(line, out, cap);
}

int show_index_search(const char *query, char *msg, size_t msg_len)
{
    if (query == NULL || query[0] == '\0') {
        snprintf(msg, msg_len, "Ask the child what the show is about, in their words.");
        return -1;
    }
    if (!store_configured()) {
        snprintf(msg, msg_len,
                 "Searching by description is not set up on this device. Pass the name to "
                 "PlayShow exactly as the child said it, and if that misses, say so - do "
                 "not guess at show names.");
        return -1;
    }

    cJSON *req = cJSON_CreateObject();
    if (req == NULL) {
        snprintf(msg, msg_len, "Out of memory.");
        return -1;
    }
    cJSON_AddStringToObject(req, "query", query);
    cJSON_AddNumberToObject(req, "max_num_results", SEARCH_RESULTS);

    // Let the server drop weak matches rather than shipping them here to be
    // discarded. The client-side check below stays as well: this is the number
    // that decides whether a child is told "we do not have one like that", and
    // it should not depend on a parameter being honoured.
    cJSON *ranking = cJSON_AddObjectToObject(req, "ranking_options");
    if (ranking != NULL) {
        cJSON_AddNumberToObject(ranking, "score_threshold", SEARCH_MIN_SCORE);
    }

    // rewrite_query is deliberately NOT set. Measured against this catalogue it
    // returned the query unchanged in three cases out of four, and where it did
    // rewrite ("a show about a blue puppy" -> "TV show about a blue puppy") the
    // best match scored lower, 0.827 against 0.862.
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (body == NULL) {
        snprintf(msg, msg_len, "Out of memory.");
        return -1;
    }

    char url[128];
    snprintf(url, sizeof(url), "%s/%s/search", STORES_URL, SHOWS_VECTOR_STORE_ID);

    char     *resp = NULL;
    esp_err_t err  = openai_post_json(url, body, SEARCH_CAP, INDEX_TIMEOUT_MS, &resp, NULL);
    free(body);
    if (err != ESP_OK) {
        free(resp);
        snprintf(msg, msg_len,
                 "The search did not work. Try matching the name against the list "
                 "yourself.");
        return -1;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        snprintf(msg, msg_len, "The search came back in a form I could not read.");
        return -1;
    }

    char   names[SEARCH_RESULTS * (TV_NAME_LEN + SNIPPET_LEN + 8)] = "";
    size_t o     = 0;
    int    count = 0;

    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *hit  = NULL;
    cJSON_ArrayForEach(hit, data) {
        const cJSON *score = cJSON_GetObjectItemCaseSensitive(hit, "score");
        if (!cJSON_IsNumber(score) || score->valuedouble < SEARCH_MIN_SCORE) {
            // Sorted best first, so the first weak hit ends the useful results
            break;
        }
        char name[TV_NAME_LEN];
        hit_name(hit, name, sizeof(name));
        if (name[0] == '\0') {
            continue;
        }
        // A few words of what it is about travel with the name. The model can
        // describe these shows perfectly well itself, but the snippet is what
        // ties the description to why this one came back for this request.
        char about[SNIPPET_LEN];
        hit_snippet(hit, about, sizeof(about));
        int w = snprintf(names + o, sizeof(names) - o, "%s\"%s\"%s%s%s",
                         o ? "; " : "", name, about[0] ? " - " : "", about,
                         about[0] ? "" : "");
        if (w < 0 || (size_t)w >= sizeof(names) - o) {
            break;
        }
        o += (size_t)w;
        count++;
    }
    cJSON_Delete(root);

    if (count == 0) {
        snprintf(msg, msg_len,
                 "Nothing on the approved list is about that. Tell the child warmly that we "
                 "have not got one like that. Then ask what sort of thing they feel like - "
                 "animals, something funny, something gentle - and call FindShow again with "
                 "their answer so you can offer real shows. Do NOT name shows from memory: "
                 "only what FindShow returns is really on this device. Do not offer to "
                 "search the internet and do not suggest fetching a grown-up unless the "
                 "child asks for something specific twice.");
        return 0;
    }

    snprintf(msg, msg_len,
             "Approved shows that match, best first: %s.\n"
             "Offer the child the best TWO, BY NAME, each with one short sentence "
             "saying why it suits what they just asked for - name them, do not be coy "
             "about it. Then play whichever they pick with PlayShow, using the exact "
             "name as written above. If they do not like either, offer the next one. "
             "Only these names may be offered; do not add shows of your own.", names);
    return count;
}
