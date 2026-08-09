/* OpenAI signaling

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "https_client.h"
#include "common.h"
#include "esp_log.h"
#include "oled_display.h"
#include <cJSON.h>

#define TAG                   "OPENAI_SIGNALING"

// GA Realtime API (https://platform.openai.com/docs/guides/realtime)
// Prefer to use mini model currently
#define OPENAI_REALTIME_MODEL     "gpt-realtime-mini"
#define OPENAI_CLIENT_SECRET_URL  "https://api.openai.com/v1/realtime/client_secrets"
#define OPENAI_REALTIME_CALLS_URL "https://api.openai.com/v1/realtime/calls"

#define SAFE_FREE(p) if (p) {   \
    free(p);                    \
    p = NULL;                   \
}

#define GET_KEY_END(str, key) get_key_end(str, key, sizeof(key) - 1)

typedef struct {
    esp_peer_signaling_cfg_t cfg;
    uint8_t                 *remote_sdp;
    int                      remote_sdp_size;
    char                    *ephemeral_token;
} openai_signaling_t;

static char *get_key_end(char *str, char *key, int len)
{
    char *p = strstr(str, key);
    if (p == NULL) {
        return NULL;
    }
    return p + len;
}

static void session_answer(http_resp_t *resp, void *ctx)
{
    openai_signaling_t *sig = (openai_signaling_t *)ctx;
    // GA /v1/realtime/client_secrets response has "value" as a top-level field
    // (the old beta /v1/realtime/sessions response nested it under "client_secret").
    char *secret = GET_KEY_END((char *)resp->data, "\"value\"");
    if (secret == NULL) {
        return;
    }
    char *s = strchr(secret, '"');
    if (s == NULL) {
        return;
    }
    s++;
    char *e = strchr(s, '"');
    *e = 0;
    sig->ephemeral_token = strdup(s);
    *e = '"';
}

static void get_ephemeral_token(openai_signaling_t *sig, char *token, char *voice)
{
    char content_type[32] = "Content-Type: application/json";
    int len = strlen("Authorization: Bearer ") + strlen(token) + 1;
    char auth[len];
    snprintf(auth, len, "Authorization: Bearer %s", token);
    char *header[] = {
        content_type,
        auth,
        NULL,
    };
    // GA session object: POST /v1/realtime/client_secrets, body is { "session": {...} }
    cJSON *root = cJSON_CreateObject();
    cJSON *session = cJSON_CreateObject();
    cJSON_AddStringToObject(session, "type", "realtime");
    cJSON_AddStringToObject(session, "model", OPENAI_REALTIME_MODEL);
    cJSON *modalities = cJSON_CreateArray();
    cJSON_AddItemToArray(modalities, cJSON_CreateString("audio"));
    cJSON_AddItemToObject(session, "output_modalities", modalities);
    cJSON *audio = cJSON_CreateObject();
#if PTT_MODE_ON
    // PTT drives turn-taking from the button (see openai_ptt_press/release), so
    // server VAD must be off. Hands-free mode leaves it at the default (VAD on).
    cJSON *audio_input = cJSON_CreateObject();
    cJSON_AddNullToObject(audio_input, "turn_detection");
    cJSON_AddItemToObject(audio, "input", audio_input);
#endif
    cJSON *audio_output = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_output, "voice", voice);
    cJSON_AddItemToObject(audio, "output", audio_output);
    cJSON_AddItemToObject(session, "audio", audio);
    cJSON_AddItemToObject(root, "session", session);
    char *json_string = cJSON_Print(root);
    if (json_string) {
        https_post(OPENAI_CLIENT_SECRET_URL, header, json_string, NULL, session_answer, sig);
        free(json_string);
    }
    cJSON_Delete(root);
}

static int openai_signaling_start(esp_peer_signaling_cfg_t *cfg, esp_peer_signaling_handle_t *h)
{
    openai_signaling_t *sig = (openai_signaling_t *)calloc(1, sizeof(openai_signaling_t));
    if (sig == NULL) {
        return ESP_PEER_ERR_NO_MEM;
    }
    openai_signaling_cfg_t *openai_cfg = (openai_signaling_cfg_t *)cfg->extra_cfg;
    sig->cfg = *cfg;
    // alloy, ash, ballad, coral, echo sage, shimmer and verse
    oled_display_status("Auth...");
    get_ephemeral_token(sig, openai_cfg->token, openai_cfg->voice ? openai_cfg->voice : "alloy");
    if (sig->ephemeral_token == NULL) {
        // No client secret: bad/expired API key, or the request was rejected
        oled_display_status("ERR: Auth");
        free(sig);
        return ESP_PEER_ERR_NOT_SUPPORT;
    }
    oled_display_status("Signaling");
    *h = sig;
    esp_peer_signaling_ice_info_t ice_info = {
        .is_initiator = true,
    };
    sig->cfg.on_ice_info(&ice_info, sig->cfg.ctx);
    sig->cfg.on_connected(sig->cfg.ctx);
    return ESP_PEER_ERR_NONE;
}

static void openai_sdp_answer(http_resp_t *resp, void *ctx)
{
    openai_signaling_t *sig = (openai_signaling_t *)ctx;
    printf("Get remote SDP %s\n", (char *)resp->data);
    SAFE_FREE(sig->remote_sdp);
    sig->remote_sdp = (uint8_t *)malloc(resp->size);
    if (sig->remote_sdp == NULL) {
        ESP_LOGE(TAG, "No enough memory for remote sdp");
        return;
    }
    memcpy(sig->remote_sdp, resp->data, resp->size);
    sig->remote_sdp_size = resp->size;
}

static int openai_signaling_send_msg(esp_peer_signaling_handle_t h, esp_peer_signaling_msg_t *msg)
{
    openai_signaling_t *sig = (openai_signaling_t *)h;
    if (msg->type == ESP_PEER_SIGNALING_MSG_BYE) {

    } else if (msg->type == ESP_PEER_SIGNALING_MSG_SDP) {
        printf("Receive local SDP\n");
        char content_type[32] = "Content-Type: application/sdp";
        char *token = sig->ephemeral_token;
        int len = strlen("Authorization: Bearer ") + strlen(token) + 1;
        char auth[len];
        snprintf(auth, len, "Authorization: Bearer %s", token);
        char *header[] = {
            content_type,
            auth,
            NULL,
        };
        int ret = https_post(OPENAI_REALTIME_CALLS_URL, header, (char *)msg->data, NULL, openai_sdp_answer, h);
        if (ret != 0 || sig->remote_sdp == NULL) {
            ESP_LOGE(TAG, "Fail to post data to %s", OPENAI_REALTIME_CALLS_URL);
            oled_display_status("ERR: SDP");
            return -1;
        }
        oled_display_status("ICE...");
        esp_peer_signaling_msg_t sdp_msg = {
            .type = ESP_PEER_SIGNALING_MSG_SDP,
            .data = sig->remote_sdp,
            .size = sig->remote_sdp_size,
        };
        sig->cfg.on_msg(&sdp_msg, sig->cfg.ctx);
    }
    return 0;
}

static int openai_signaling_stop(esp_peer_signaling_handle_t h)
{
    openai_signaling_t *sig = (openai_signaling_t *)h;
    sig->cfg.on_close(sig->cfg.ctx);
    SAFE_FREE(sig->remote_sdp);
    SAFE_FREE(sig->ephemeral_token);
    SAFE_FREE(sig);
    return 0;
}

const esp_peer_signaling_impl_t *esp_signaling_get_openai_signaling(void)
{
    static const esp_peer_signaling_impl_t impl = {
        .start = openai_signaling_start,
        .send_msg = openai_signaling_send_msg,
        .stop = openai_signaling_stop,
    };
    return &impl;
}
