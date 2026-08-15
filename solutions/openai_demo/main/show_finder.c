/* Looking a show up on the internet so a parent can add it
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "show_finder.h"
#include "openai_api.h"

#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include "esp_log.h"

#define TAG "FINDER"

#define FINDER_URL "https://api.openai.com/v1/responses"

// Needs a model with the hosted web_search tool; the Realtime model on the data
// channel has no such thing, which is the whole reason this file exists.
#define FINDER_MODEL "gpt-5"

// One lookup runs several searches and returns the reasoning items alongside the
// answer, so the envelope is far larger than the JSON we want out of it.
#define FINDER_RESPONSE_CAP 49152
#define FINDER_TIMEOUT_MS   90000

#define FINDER_PROMPT_CAP 2048

// The url forms are pinned because they were measured, not guessed. Disney+ is
// the one proven on hardware: /browse/entity-<uuid> plays, while the older
// /series/<slug>/<id> form returns error 41. The others follow each service's
// current documented deep link and are marked unproven in
// docs/google-tv-voice-control.md.
static const char *k_prompt =
    "A parent is adding a children's show to a home device that can open shows on "
    "%s and nothing else.\n\n"
    "Find the show called \"%s\", on one of those services.\n\n"
    "Reply with ONLY a JSON object, no prose and no code fence:\n"
    "{\"found\":true,\"name\":\"proper title\",\"short_name\":\"at most 16 characters\","
    "\"service\":\"disney|netflix|prime|hulu\",\"url\":\"deep link\","
    "\"synopsis\":\"900-1600 characters, see below\","
    "\"tags\":\"25-40 lowercase comma separated keywords\",\"age\":6}\n\n"
    "The synopsis is text for a search index, not a description anyone reads. A "
    "child finds shows by describing them - \"the one with the balloons\", \"a "
    "show about a sofa\" - so pack it with what they would latch onto: every main "
    "character with their name and what they ARE, where it happens, the recurring "
    "objects and vehicles, what typically happens in an episode, and the feel of "
    "it. The tags are concrete nouns that appear in it: animals and their species, "
    "vehicles, objects, places, weather, foods, activities. No vague words like "
    "fun, adventure or learning unless they are literally the subject.\n\n"
    "The url MUST be exactly one of these forms:\n"
    "  disney  https://www.disneyplus.com/browse/entity-<uuid>\n"
    "  netflix https://www.netflix.com/title/<digits>\n"
    "  prime   https://app.primevideo.com/detail?gti=<id>\n"
    "  hulu    https://www.hulu.com/series/<uuid> or https://www.hulu.com/movie/<uuid>\n\n"
    "If you cannot find a real deep link of that exact form on a service that "
    "actually carries it, set found to false. Never invent an id. Never return a "
    "YouTube link. Only suggest something suitable for a child of six.";

// Describing a show we already have is a different question from finding one:
// the service and name are known, only the retrieval text is missing.
static const char *k_describe_prompt =
    "Write a description of the children's show \"%s\" on %s, for a search index "
    "used by a 6 year old and an 8 year old. They ask by describing a show, not "
    "by naming it: \"the one with the balloons\", \"a show about a sofa\", \"the "
    "puppies that help people\".\n\n"
    "Reply with ONLY a JSON object, no prose and no code fence:\n"
    "{\"synopsis\":\"900-1600 characters\",\"tags\":\"25-40 lowercase comma "
    "separated keywords\"}\n\n"
    "The synopsis is retrieval text, not marketing copy. Pack it with what a "
    "child would latch onto: every main character with their name and what they "
    "ARE (a blue heeler puppy, a talking house), where it happens, the recurring "
    "objects and vehicles, what typically happens in an episode, and the feel of "
    "it. The tags are concrete nouns that appear in it - animals and their "
    "species, vehicles, objects, places, weather, foods, activities. Do not "
    "include the show's title, and no vague words like fun, adventure or "
    "learning unless they are literally the subject. Search for it; be accurate.";

static bool app_from_service(const char *service, tv_app_t *out)
{
    if (service == NULL) {
        return false;
    }
    if (strcasecmp(service, "disney") == 0)  { *out = TV_APP_DISNEY;  return true; }
    if (strcasecmp(service, "netflix") == 0) { *out = TV_APP_NETFLIX; return true; }
    if (strcasecmp(service, "prime") == 0)   { *out = TV_APP_PRIME;   return true; }
    if (strcasecmp(service, "hulu") == 0)    { *out = TV_APP_HULU;    return true; }
    return false;
}

// The answer is the text of the last `message` item; everything before it is the
// model's own search and reasoning traffic.
static char *answer_text(const cJSON *root)
{
    const cJSON *output = cJSON_GetObjectItemCaseSensitive(root, "output");
    const cJSON *item   = NULL;

    cJSON_ArrayForEach(item, output) {
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(item, "type");
        if (!cJSON_IsString(type) || strcmp(type->valuestring, "message") != 0) {
            continue;
        }
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(item, "content");
        const cJSON *part    = NULL;
        cJSON_ArrayForEach(part, content) {
            const cJSON *text = cJSON_GetObjectItemCaseSensitive(part, "text");
            if (cJSON_IsString(text)) {
                return text->valuestring;
            }
        }
    }
    return NULL;
}

// Models are asked for bare JSON and mostly comply, but a stray ``` fence would
// otherwise throw away a perfectly good answer.
static cJSON *parse_answer(char *text)
{
    while (*text == '`' || *text == '\n' || *text == '\r' || *text == ' ') {
        text++;
    }
    if (strncasecmp(text, "json", 4) == 0) {
        text += 4;
    }
    char *end = strrchr(text, '}');
    if (end != NULL) {
        end[1] = '\0';
    }
    return cJSON_Parse(text);
}

// Everything here originated in pages a web search read, so it is cleaned on the
// way in rather than trusted. The URL is deliberately not put through this: it
// is checked far more strictly by tv_url_valid_for_app().
static void copy_field(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        tv_sanitise(item->valuestring, dst, cap);
    }
}

// Shared tail of both calls: post the prompt, dig the JSON out of the answer.
// Returns the parsed object, which the caller frees, or NULL.
static cJSON *ask_with_search(const char *prompt)
{
    cJSON *req = cJSON_CreateObject();
    if (req == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(req, "model", FINDER_MODEL);
    cJSON_AddStringToObject(req, "input", prompt);
    cJSON *tools = cJSON_AddArrayToObject(req, "tools");
    cJSON *tool  = cJSON_CreateObject();
    if (tool != NULL) {
        cJSON_AddStringToObject(tool, "type", "web_search");
        cJSON_AddItemToArray(tools, tool);
    }
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (body == NULL) {
        return NULL;
    }

    char *resp = NULL;
    esp_err_t err = openai_post_json(FINDER_URL, body, FINDER_RESPONSE_CAP,
                                     FINDER_TIMEOUT_MS, &resp, NULL);
    free(body);
    if (err != ESP_OK) {
        free(resp);
        return NULL;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        return NULL;
    }
    char *text = answer_text(root);
    cJSON *found = text != NULL ? parse_answer(text) : NULL;
    cJSON_Delete(root);
    return found;
}

esp_err_t show_finder_describe(const char *name, const char *service, char *synopsis,
                               size_t synopsis_len, char *tags, size_t tags_len)
{
    if (name == NULL || synopsis == NULL || tags == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    synopsis[0] = '\0';
    tags[0]     = '\0';

    char *prompt = (char *)malloc(FINDER_PROMPT_CAP);
    if (prompt == NULL) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(prompt, FINDER_PROMPT_CAP, k_describe_prompt, name,
             service != NULL ? service : "a streaming service");

    ESP_LOGI(TAG, "Describing \"%s\"", name);
    cJSON *got = ask_with_search(prompt);
    free(prompt);
    if (got == NULL) {
        return ESP_FAIL;
    }

    copy_field(synopsis, synopsis_len, got, "synopsis");
    copy_field(tags, tags_len, got, "tags");
    cJSON_Delete(got);

    if (synopsis[0] == '\0' && tags[0] == '\0') {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t show_finder_lookup(const char *name, show_found_t *out, char *why,
                             size_t why_len)
{
    if (name == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    char *prompt = (char *)malloc(FINDER_PROMPT_CAP);
    if (prompt == NULL) {
        snprintf(why, why_len, "Out of memory.");
        return ESP_ERR_NO_MEM;
    }
    // Only the services that are switched on are offered. Asking about one that
    // is off wastes a search and ends in a refusal the parent cannot act on.
    char services[128];
    if (tv_app_enabled_names(services, sizeof(services)) <= 0) {
        free(prompt);
        snprintf(why, why_len,
                 "No streaming services are switched on in this build, so nothing can "
                 "be added.");
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(prompt, FINDER_PROMPT_CAP, k_prompt, services, name);

    // cJSON does the escaping, so a show name with quotes in it cannot break the
    // request body
    cJSON *req = cJSON_CreateObject();
    if (req == NULL) {
        free(prompt);
        snprintf(why, why_len, "Out of memory.");
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(req, "model", FINDER_MODEL);
    cJSON_AddStringToObject(req, "input", prompt);
    cJSON *tools = cJSON_AddArrayToObject(req, "tools");
    cJSON *tool  = cJSON_CreateObject();
    if (tool != NULL) {
        cJSON_AddStringToObject(tool, "type", "web_search");
        cJSON_AddItemToArray(tools, tool);
    }
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    free(prompt);
    if (body == NULL) {
        snprintf(why, why_len, "Out of memory.");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Looking up \"%s\"", name);
    char     *resp   = NULL;
    int       status = 0;
    esp_err_t err = openai_post_json(FINDER_URL, body, FINDER_RESPONSE_CAP,
                                     FINDER_TIMEOUT_MS, &resp, &status);
    free(body);

    if (err != ESP_OK) {
        free(resp);
        snprintf(why, why_len,
                 "The internet search did not work (error %d). Tell the grown-up to try "
                 "again in a moment.", status);
        return err;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        snprintf(why, why_len, "The search came back in a form I could not read.");
        return ESP_FAIL;
    }

    char *text = answer_text(root);
    if (text == NULL) {
        cJSON_Delete(root);
        snprintf(why, why_len, "The search came back empty.");
        return ESP_FAIL;
    }

    cJSON *found = parse_answer(text);
    cJSON_Delete(root);
    if (found == NULL) {
        snprintf(why, why_len, "The search came back in a form I could not read.");
        return ESP_FAIL;
    }

    esp_err_t    ret = ESP_ERR_NOT_FOUND;
    const cJSON *ok  = cJSON_GetObjectItemCaseSensitive(found, "found");
    do {
        if (!cJSON_IsTrue(ok)) {
            snprintf(why, why_len,
                     "\"%s\" is not on Netflix, Disney+, Prime Video or Hulu, or it is "
                     "not suitable for a small child. Nothing was added.", name);
            break;
        }

        const cJSON *service = cJSON_GetObjectItemCaseSensitive(found, "service");
        if (!cJSON_IsString(service) ||
            !app_from_service(service->valuestring, &out->app)) {
            snprintf(why, why_len,
                     "\"%s\" is only on a service this device cannot open. Nothing was "
                     "added.", name);
            break;
        }
        // The prompt asked for an enabled service; this is what makes it true
        // regardless of what came back
        if (!tv_app_enabled(out->app)) {
            snprintf(why, why_len,
                     "\"%s\" is on %s, which is switched off on this device until it has "
                     "been tested. Tell the grown-up that, and that only %s works for "
                     "now.", name, tv_app_name(out->app), services);
            break;
        }

        copy_field(out->name, sizeof(out->name), found, "name");
        copy_field(out->short_name, sizeof(out->short_name), found, "short_name");
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(found, "url");
        if (cJSON_IsString(url) && url->valuestring != NULL) {
            snprintf(out->url, sizeof(out->url), "%s", url->valuestring);
        }
        copy_field(out->synopsis, sizeof(out->synopsis), found, "synopsis");
        copy_field(out->tags, sizeof(out->tags), found, "tags");

        const cJSON *age = cJSON_GetObjectItemCaseSensitive(found, "age");
        out->min_age = cJSON_IsNumber(age) ? age->valueint : 0;

        if (out->name[0] == '\0' || out->url[0] == '\0') {
            snprintf(why, why_len, "The search did not come back with enough to add.");
            ret = ESP_FAIL;
            break;
        }
        // The one check that cannot be skipped: whatever the model said, the link
        // has to point at the service it claims. A hallucinated YouTube URL dies
        // here rather than reaching the catalogue.
        if (!tv_url_valid_for_app(out->app, out->url)) {
            ESP_LOGW(TAG, "rejected link for \"%s\": %s", out->name, out->url);
            snprintf(why, why_len,
                     "The link that came back for \"%s\" did not point at %s, so nothing "
                     "was added.", out->name, tv_app_name(out->app));
            ret = ESP_FAIL;
            break;
        }
        if (out->short_name[0] == '\0') {
            // Clipped on purpose: the OLED content line is 16 characters, and a
            // long title with no short form is better cut than missing
            snprintf(out->short_name, sizeof(out->short_name), "%.*s",
                     (int)(sizeof(out->short_name) - 1), out->name);
        }
        ESP_LOGI(TAG, "Found \"%s\" on %s", out->name, tv_app_name(out->app));
        ret = ESP_OK;
    } while (0);

    cJSON_Delete(found);
    return ret;
}
