/* One JSON round trip to the OpenAI REST API
 *
 * The Realtime session on the data channel is a different thing entirely; this
 * is for the ordinary request/response endpoints the tools need - web search
 * when a parent adds a show, and the vector store when a child asks for one.
 *
 * BLOCKING for tens of seconds. Every caller must be on a named thread pinned to
 * core 0 (see thread_scheduler() in main.c), never on the peer connection task.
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
 * @brief  POST a body of any content type and return the response body
 *
 * @note   Takes an explicit length so a multipart body containing NUL bytes
 *         works. Everything else is as openai_post_json() below.
 */
esp_err_t openai_post(const char *url, const char *content_type, const void *body,
                      size_t body_len, size_t cap, int timeout_ms, char **out,
                      int *status);

/**
 * @brief  GET a resource
 */
esp_err_t openai_get(const char *url, size_t cap, int timeout_ms, char **out,
                     int *status);

/**
 * @brief  DELETE a resource
 *
 * @note   A real DELETE, because these endpoints do not accept a POST to the
 *         same path - one that did would look like it worked and change nothing.
 */
esp_err_t openai_delete(const char *url, size_t cap, int timeout_ms, char **out,
                        int *status);

/**
 * @brief  POST a JSON body and return the response body
 *
 * @note   Sends the API key from settings.h. The response is read into a heap
 *         buffer that the caller must free, and is NUL-terminated so it can go
 *         straight to cJSON_Parse().
 *
 *         A non-200 status still fills *out when the server sent a body, because
 *         the OpenAI error JSON says what is actually wrong and that is worth
 *         logging rather than discarding.
 *
 * @param[in]   url        Full https URL
 * @param[in]   body       JSON request body
 * @param[in]   cap        Largest response to accept; bigger ones fail rather
 *                         than truncate, since half a JSON document parses to
 *                         nothing useful anyway
 * @param[in]   timeout_ms Whole-request timeout
 * @param[out]  out        Receives the response body; freed by the caller. Set
 *                         to NULL when there was no body
 * @param[out]  status     HTTP status code, may be NULL
 *
 * @return
 *      - ESP_OK    A 2xx response, and *out holds its body
 *      - Others    Nothing usable came back; *out may still hold an error body
 */
esp_err_t openai_post_json(const char *url, const char *body, size_t cap,
                           int timeout_ms, char **out, int *status);

#ifdef __cplusplus
}
#endif
