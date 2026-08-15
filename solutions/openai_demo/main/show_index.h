/* The searchable index of approved shows
 *
 * A six-year-old does not ask for a show by its title. He asks for "the one with
 * the balloons", "a show about a sofa", "the puppies that help people". Matching
 * that against a list of names does not work, and once the list passes a hundred
 * entries it cannot be put in front of the model either.
 *
 * So each show is also stored in an OpenAI vector store with a short synopsis and
 * a handful of keywords, and searched by meaning. The device needs the network
 * for the Realtime voice anyway, so nothing is lost by the index living there.
 *
 * The index only ever PROPOSES names. Whatever it returns still has to survive
 * tv_catalog_find(), which is exact-match and is the enforcement point - so a
 * stale or wrong entry in the index can waste a turn but can never play
 * something that is not approved.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include "esp_err.h"

/**
 * @brief  Identifier of an indexed show, as returned by the upload
 */
#define SHOW_FILE_ID_LEN 40

/**
 * @brief  Add one show to the index
 *
 * @note   BLOCKING for several seconds - two HTTPS round trips, an upload and an
 *         attach. Never call from the peer connection task.
 *
 *         The show's name is written as the first line of the indexed text as
 *         well as into the file attributes, because search hands back the
 *         matching chunk and only the text is guaranteed to come with it.
 *
 * @param[out]  file_id  Identifier to keep, so the entry can be removed later
 *
 * @return  ESP_OK when the show is in the index
 */
esp_err_t show_index_add(const char *name, const char *app, const char *synopsis,
                         const char *tags, char *file_id, size_t file_id_len);

/**
 * @brief  Take a show out of the index
 *
 * @note   BLOCKING. Failing is not fatal to removing a show: the catalogue is
 *         what decides what can play, so an orphan in the index only ever costs
 *         a wasted suggestion.
 */
esp_err_t show_index_remove(const char *file_id);

/**
 * @brief  Index every approved show that is not in the index yet
 *
 * @note   BLOCKING - one listing call, then two calls per show that is missing.
 *         Never call from the peer connection task.
 *
 *         Asks the vector store what it already holds rather than trusting local
 *         bookkeeping, so it repairs itself: a store emptied by hand, a card
 *         swapped between devices, or an upload that failed half way all end up
 *         corrected on the next run. When nothing is missing it costs one GET.
 *
 *         A show with no description on the card gets one fetched here, once,
 *         by web search - the same call AddShow makes. That is why the seed
 *         carries no descriptions: there is one way they come into existence.
 *         Fetching is slow, so only a few run per pass.
 *
 * @return  Shows still missing from the index - 0 when everything is in step,
 *          so a caller can simply run again while it is non-zero. -1 if the
 *          index could not be read at all
 */
int show_index_sync(char *msg, size_t msg_len);

/**
 * @brief  Find shows that match how a child described one
 *
 * @note   BLOCKING for a few seconds.
 *
 *         Fills msg with the names that matched well enough, phrased for the
 *         model, or with an honest "nothing here is close" - which matters,
 *         because inventing a near miss puts the wrong cartoon on the screen.
 *
 * @return
 *      - >0      Number of candidates named in msg
 *      - 0       Nothing matched well enough
 *      - -1      The search itself failed, and msg says so
 */
int show_index_search(const char *query, char *msg, size_t msg_len);

#ifdef __cplusplus
}
#endif
