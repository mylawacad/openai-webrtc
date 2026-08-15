/* Known televisions
 *
 * Found over mDNS, identified from their own certificates, remembered on the SD
 * card by MAC. The friendly name is editable in the TV's settings, so it is a
 * hint; the MAC is the key.
 *
 * Nothing here records whether pairing succeeded. Only the television knows
 * that, and it answers in one second by accepting or rejecting our certificate
 * during the TLS handshake - see tv_ctl.c.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "tv_devices.h"
#include "sdcard.h"
#include "tv_ctl.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <cJSON.h>
#include "esp_log.h"

#define TAG "TV_DEV"

#define TV_DEVICES_JSON_MAX 4096

static tv_device_t s_devs[TV_MAX_DEVICES];
static int         s_count;
static char        s_selected[TV_MAC_LEN];

int tv_devices_count(void)
{
    return s_count;
}

/* Lowercase, alphanumerics only, so "the bedroom tv" and "Bedroom TV" match */
static void normalise(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (isalnum((unsigned char)*p)) {
            out[o++] = (char)tolower((unsigned char)*p);
        }
    }
    out[o] = '\0';
}

const tv_device_t *tv_devices_find(const char *name)
{
    if (name == NULL || *name == '\0') {
        return NULL;
    }
    char want[TV_DEV_NAME_LEN * 2];
    normalise(name, want, sizeof(want));
    if (want[0] == '\0') {
        return NULL;
    }

    for (int i = 0; i < s_count; i++) {
        char have[TV_DEV_NAME_LEN * 2];
        normalise(s_devs[i].name, have, sizeof(have));
        if (strcmp(want, have) == 0) {
            return &s_devs[i];
        }
    }
    /* A single television needs no name: "put it on the telly" should work */
    if (s_count == 1) {
        return &s_devs[0];
    }
    return NULL;
}

const tv_device_t *tv_devices_selected(void)
{
    if (s_count == 0) {
        return NULL;
    }
    if (s_selected[0] != '\0') {
        for (int i = 0; i < s_count; i++) {
            if (strcasecmp(s_devs[i].mac, s_selected) == 0) {
                return &s_devs[i];
            }
        }
    }
    /* Nothing chosen, or the chosen one is gone: with exactly one television
     * there is no choice to make, so do not force the child to make it. */
    return s_count == 1 ? &s_devs[0] : NULL;
}

void tv_devices_select(const tv_device_t *dev)
{
    if (dev == NULL) {
        return;
    }
    snprintf(s_selected, sizeof(s_selected), "%s", dev->mac);
    tv_devices_save();
}

/* Merges by MAC so a renamed or re-addressed television updates in place rather
 * than appearing twice. Returns the stored entry. */
tv_device_t *tv_devices_remember(const char *mac, const char *name, const char *ip)
{
    if (mac == NULL || mac[0] == '\0') {
        return NULL;
    }
    // The name arrives from an mDNS advertisement, which anything on the network
    // can publish, and ends up quoted into what the model is told. Cleaned here,
    // once, rather than at each of the places that print it.
    char clean[TV_DEV_NAME_LEN] = "";
    if (name != NULL) {
        tv_sanitise(name, clean, sizeof(clean));
    }

    for (int i = 0; i < s_count; i++) {
        if (strcasecmp(s_devs[i].mac, mac) == 0) {
            if (clean[0] != '\0') {
                snprintf(s_devs[i].name, TV_DEV_NAME_LEN, "%s", clean);
            }
            if (ip != NULL && ip[0] != '\0') {
                snprintf(s_devs[i].ip, TV_IP_LEN, "%s", ip);
            }
            return &s_devs[i];
        }
    }
    if (s_count >= TV_MAX_DEVICES) {
        ESP_LOGW(TAG, "Already know %d televisions; ignoring %s", TV_MAX_DEVICES, mac);
        return NULL;
    }
    tv_device_t *d = &s_devs[s_count++];
    memset(d, 0, sizeof(*d));
    snprintf(d->mac, TV_MAC_LEN, "%s", mac);
    snprintf(d->name, TV_DEV_NAME_LEN, "%s", clean);
    snprintf(d->ip, TV_IP_LEN, "%s", ip != NULL ? ip : "");
    return d;
}

int tv_devices_names(char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return -1;
    }
    // Terminated before any early return: callers print this buffer on paths
    // that ignore the return value, and an uninitialised one would put stack
    // bytes in front of the model.
    out[0] = '\0';
    if (s_count == 0) {
        return -1;
    }
    size_t o = 0;
    for (int i = 0; i < s_count; i++) {
        int w = snprintf(out + o, cap - o, "%s%s", o ? ", " : "", s_devs[i].name);
        if (w < 0 || (size_t)w >= cap - o) {
            out[o] = '\0';
            return -1;
        }
        o += (size_t)w;
    }
    return (int)o;
}

/* ------------------------------------------------------------------ store */

int tv_devices_load(void)
{
    s_count = 0;
    s_selected[0] = '\0';

    if (!sdcard_is_mounted()) {
        ESP_LOGW(TAG, "No SD card, so televisions will not be remembered across boots");
        return -1;
    }

    char *json = (char *)malloc(TV_DEVICES_JSON_MAX);
    if (json == NULL) {
        return -1;
    }
    size_t len = 0;
    int    ret = -1;

    if (sdcard_read_file(TV_DEVICES_PATH, (uint8_t *)json, TV_DEVICES_JSON_MAX - 1, &len) == 0) {
        json[len] = '\0';
        cJSON *root = cJSON_Parse(json);
        if (root != NULL) {
            const cJSON *sel = cJSON_GetObjectItemCaseSensitive(root, "selected");
            if (cJSON_IsString(sel)) {
                snprintf(s_selected, sizeof(s_selected), "%s", sel->valuestring);
            }
            const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "tvs");
            const cJSON *e    = NULL;
            cJSON_ArrayForEach(e, list) {
                const cJSON *mac  = cJSON_GetObjectItemCaseSensitive(e, "mac");
                const cJSON *name = cJSON_GetObjectItemCaseSensitive(e, "name");
                const cJSON *ip   = cJSON_GetObjectItemCaseSensitive(e, "ip");
                if (cJSON_IsString(mac)) {
                    tv_devices_remember(mac->valuestring,
                                        cJSON_IsString(name) ? name->valuestring : "",
                                        cJSON_IsString(ip) ? ip->valuestring : "");
                }
            }
            cJSON_Delete(root);
            ret = 0;
        } else {
            ESP_LOGE(TAG, "%s is not valid JSON; starting with no televisions",
                     TV_DEVICES_PATH);
        }
    }
    free(json);

    ESP_LOGI(TAG, "%d television(s) remembered", s_count);
    return ret;
}

int tv_devices_save(void)
{
    if (!sdcard_is_mounted()) {
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return -1;
    }
    cJSON_AddStringToObject(root, "selected", s_selected);
    cJSON *list = cJSON_AddArrayToObject(root, "tvs");
    for (int i = 0; i < s_count; i++) {
        cJSON *e = cJSON_CreateObject();
        if (e == NULL) {
            continue;
        }
        cJSON_AddStringToObject(e, "mac", s_devs[i].mac);
        cJSON_AddStringToObject(e, "name", s_devs[i].name);
        cJSON_AddStringToObject(e, "ip", s_devs[i].ip);
        cJSON_AddItemToArray(list, e);
    }
    char *json = cJSON_Print(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return -1;
    }
    int ret = sdcard_write_file(TV_DEVICES_PATH, (const uint8_t *)json, strlen(json));
    free(json);
    return ret;
}
