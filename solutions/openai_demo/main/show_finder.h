/* Looking a show up on the internet so a parent can add it
 *
 * The Realtime model on the data channel cannot search the web - that API takes
 * only `function` and `mcp` tools. So the device asks the Responses API, which
 * does have a hosted web_search, from a background thread.
 *
 * Whatever comes back is treated as a suggestion, never as an instruction. The
 * service must be one of the four compiled into tv_app_t and the deep link must
 * match that service's proven form, both checked in C. A model that hallucinated
 * a YouTube link, or an id in the wrong shape, gets rejected here.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include "esp_err.h"
#include "tv_ctl.h"

/* Retrieval text, not prose anyone reads. Long on purpose: the store chunks it
 * itself and returns every chunk of one show as a single result, so length costs
 * nothing and buys recall. Sized to match what the seeded shows carry. */
#define SHOW_SYNOPSIS_LEN 1800
#define SHOW_TAGS_LEN     720

/**
 * @brief  A show as the internet describes it, after validation
 */
typedef struct {
    char     name[TV_NAME_LEN];
    char     short_name[TV_SHORT_LEN];
    tv_app_t app;
    char     url[TV_URL_LEN];
    /* Not shown to anyone. They exist so the search index can answer "a show
     * about balloons", which is how a six-year-old asks for things. */
    char synopsis[SHOW_SYNOPSIS_LEN];
    char tags[SHOW_TAGS_LEN];
    int  min_age;
} show_found_t;

/**
 * @brief  Look a show up by name
 *
 * @note   BLOCKING for up to a minute - it runs a web search. Never call from
 *         the peer connection task.
 *
 * @param[in]   name     What the parent called it
 * @param[out]  out      Filled in only on ESP_OK
 * @param[out]  why      Why it failed, for the model to relay
 * @param[in]   why_len  Capacity of why
 *
 * @return
 *      - ESP_OK             Found, and every field passed validation
 *      - ESP_ERR_NOT_FOUND  No such show on a service this device can use
 *      - Others             The lookup itself failed
 */
esp_err_t show_finder_lookup(const char *name, show_found_t *out, char *why,
                             size_t why_len);

/**
 * @brief  Write a description for a show that is already on the list
 *
 * @note   BLOCKING for up to a minute - it runs a web search. Never call from
 *         the peer connection task.
 *
 *         The seed carries no descriptions: it says what a show is and where it
 *         lives, and this fills in what it is about, once, for the search index.
 *         Same path AddShow uses, so there is one way a description comes into
 *         existence rather than two that can disagree.
 *
 * @param[in]   name          Show name, exactly as the catalogue holds it
 * @param[in]   service       Which service it is on, to disambiguate remakes
 * @param[out]  synopsis      Retrieval text
 * @param[in]   synopsis_len  Capacity of synopsis
 * @param[out]  tags          Comma-separated keywords
 * @param[in]   tags_len      Capacity of tags
 */
esp_err_t show_finder_describe(const char *name, const char *service, char *synopsis,
                               size_t synopsis_len, char *tags, size_t tags_len);

#ifdef __cplusplus
}
#endif
