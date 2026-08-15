/* One JSON round trip to the OpenAI REST API
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "openai_api.h"
#include "settings.h"

#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

#define TAG "OPENAI"

static esp_err_t request(esp_http_client_method_t method, const char *url,
                         const char *content_type, const void *body, size_t body_len,
                         size_t cap, int timeout_ms, char **out, int *status);

esp_err_t openai_post_json(const char *url, const char *body, size_t cap,
                           int timeout_ms, char **out, int *status)
{
    if (body == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return openai_post(url, "application/json", body, strlen(body), cap, timeout_ms,
                       out, status);
}

esp_err_t openai_get(const char *url, size_t cap, int timeout_ms, char **out,
                     int *status)
{
    return request(HTTP_METHOD_GET, url, "application/json", "", 0, cap, timeout_ms,
                   out, status);
}

esp_err_t openai_delete(const char *url, size_t cap, int timeout_ms, char **out,
                        int *status)
{
    return request(HTTP_METHOD_DELETE, url, "application/json", "", 0, cap,
                   timeout_ms, out, status);
}

esp_err_t openai_post(const char *url, const char *content_type, const void *body,
                      size_t body_len, size_t cap, int timeout_ms, char **out,
                      int *status)
{
    return request(HTTP_METHOD_POST, url, content_type, body, body_len, cap,
                   timeout_ms, out, status);
}

static esp_err_t request(esp_http_client_method_t method, const char *url,
                         const char *content_type, const void *body, size_t body_len,
                         size_t cap, int timeout_ms, char **out, int *status)
{
    if (url == NULL || content_type == NULL || body == NULL || out == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (status != NULL) {
        *status = 0;
    }

    char auth[512];
    snprintf(auth, sizeof(auth), "Bearer %s", OPENAI_API_KEY);

    esp_http_client_config_t config = {
        .url               = url,
        .method            = method,
        .timeout_ms        = timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "could not create the HTTP client");
        return ESP_FAIL;
    }
    esp_http_client_set_header(client, "Content-Type", content_type);
    esp_http_client_set_header(client, "Authorization", auth);

    esp_err_t ret  = ESP_FAIL;
    char     *resp = NULL;

    do {
        if (esp_http_client_open(client, body_len) != ESP_OK) {
            ESP_LOGE(TAG, "could not reach %s", url);
            ret = ESP_ERR_NOT_FOUND;
            break;
        }
        if (esp_http_client_write(client, (const char *)body, body_len) != (int)body_len) {
            ESP_LOGE(TAG, "could not send the request body");
            break;
        }

        int content_length = esp_http_client_fetch_headers(client);
        int code           = esp_http_client_get_status_code(client);
        if (status != NULL) {
            *status = code;
        }
        if (content_length > 0 && (size_t)content_length >= cap) {
            ESP_LOGE(TAG, "response of %d bytes is larger than the %u byte limit",
                     content_length, (unsigned)cap);
            ret = ESP_ERR_INVALID_SIZE;
            break;
        }

        resp = (char *)malloc(cap);
        if (resp == NULL) {
            ret = ESP_ERR_NO_MEM;
            break;
        }

        /* Chunked replies report -1, so read until the peer stops rather than
         * trusting Content-Length */
        size_t got      = 0;
        bool   overflow = false;
        for (;;) {
            if (got + 1 >= cap) {
                /* Filling the buffer is not the same as finishing. Half a JSON
                 * document parses to nothing, and reporting it as a malformed
                 * reply would send the caller looking in the wrong place. */
                overflow = true;
                break;
            }
            int r = esp_http_client_read(client, resp + got, (int)(cap - got - 1));
            if (r < 0) {
                ESP_LOGE(TAG, "read failed after %u bytes", (unsigned)got);
                got = 0;
                break;
            }
            if (r == 0) {
                break;
            }
            got += (size_t)r;
        }
        resp[got] = '\0';

        if (overflow) {
            ESP_LOGE(TAG, "response exceeded the %u byte limit", (unsigned)cap);
            free(resp);
            resp = NULL;
            ret  = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (got == 0) {
            free(resp);
            resp = NULL;
            break;
        }
        if (code < 200 || code >= 300) {
            /* Hand the body back anyway: the error JSON names the real problem */
            ESP_LOGE(TAG, "%s returned %d: %.200s", url, code, resp);
            ret = ESP_FAIL;
            break;
        }
        ret = ESP_OK;
    } while (0);

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    *out = resp;
    return ret;
}
