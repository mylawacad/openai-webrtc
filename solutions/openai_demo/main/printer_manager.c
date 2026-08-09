/* Network printer discovery and shortlist - see printer_manager.h
 *
 * Printers are found over mDNS (_ipp._tcp) and then probed with a real IPP
 * request before being offered. The probe matters: an mDNS record outlives the
 * printer being switched off, so answering the query is the only proof that a
 * printer is actually there and will take a JPEG.
 *
 * Targets hold a numeric IP rather than a ".local" name, so nothing depends on
 * mDNS hostname resolution inside the HTTP client. A DHCP move therefore makes
 * the stored address stale - handled by falling back to a rescan when no
 * shortlisted printer answers.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "mdns.h"
#include <cJSON.h>
#include "printer_manager.h"
#include "sdcard.h"

#define TAG "PRINTER"

// ".jsn", not ".json": CONFIG_FATFS_LFN_NONE is set, so the card is 8.3 only
// and a four-character extension cannot be created at all
#define PRINTER_SHORTLIST_PATH SDCARD_MOUNT_POINT "/printers.jsn"

// A handful of printers is all a room ever has
#define PRINTER_SHORTLIST_MAX 5
#define PRINTER_JSON_MAX      1024

// mDNS replies arrive over a few hundred ms; this is the ceiling, not the cost
#define PRINTER_SCAN_TIMEOUT_MS 3000

#define PRINTER_DEFAULT_PATH "/ipp/print"
#define PRINTER_DEFAULT_PORT 631

static bool           s_initialized = false;
// Results of the most recent discover(), so resolve() can map what the model
// says back to a printer. Only ever touched from the printer worker thread,
// which is serialized by the caller.
static printer_info_t s_last[PRINTER_MAX_RESULTS];
static int            s_last_count = 0;

static void printer_set_defaults(printer_info_t *info)
{
    memset(info, 0, sizeof(*info));
    info->target.port = PRINTER_DEFAULT_PORT;
    snprintf(info->target.path, IPP_PATH_LEN, "%s", PRINTER_DEFAULT_PATH);
}

// ---------------------------------------------------------------- shortlist

// Kept on the SD card, not in NVS, on purpose. Writing internal flash disables
// the cache and halts the other core; doing that mid-conversation with WiFi and
// I2S live is enough to wedge the device. An SD write is an ordinary peripheral
// transfer with no such side effect. The cost is that with no card inserted
// nothing is remembered and every request rescans.
static cJSON *shortlist_load(void)
{
    cJSON *list = NULL;

    if (sdcard_is_mounted()) {
        // Heap: the discovery chain below this is deep and runs on one stack
        char *json = (char *)malloc(PRINTER_JSON_MAX);
        if (json != NULL) {
            size_t len = 0;
            if (sdcard_read_file(PRINTER_SHORTLIST_PATH, (uint8_t *)json,
                                 PRINTER_JSON_MAX - 1, &len) == 0) {
                json[len] = '\0';
                list = cJSON_Parse(json);
            }
            free(json);
        }
    }
    if (list == NULL || !cJSON_IsArray(list)) {
        cJSON_Delete(list);
        list = cJSON_CreateArray();
    }
    return list;
}

static int shortlist_store(cJSON *list)
{
    if (!sdcard_is_mounted()) {
        ESP_LOGW(TAG, "No SD card, so this printer will not be remembered");
        return -1;
    }
    char *json = cJSON_PrintUnformatted(list);
    if (json == NULL) {
        return -1;
    }
    int ret = sdcard_write_file(PRINTER_SHORTLIST_PATH, (const uint8_t *)json, strlen(json));
    free(json);
    return ret;
}

static void shortlist_entry_to_info(const cJSON *entry, printer_info_t *info)
{
    printer_set_defaults(info);
    info->known_good = true;

    const cJSON *name = cJSON_GetObjectItem(entry, "n");
    const cJSON *ip = cJSON_GetObjectItem(entry, "ip");
    const cJSON *port = cJSON_GetObjectItem(entry, "p");
    const cJSON *path = cJSON_GetObjectItem(entry, "rp");

    if (cJSON_IsString(name) && name->valuestring) {
        snprintf(info->name, PRINTER_NAME_LEN, "%s", name->valuestring);
    }
    if (cJSON_IsString(ip) && ip->valuestring) {
        snprintf(info->target.host, IPP_HOST_LEN, "%s", ip->valuestring);
    }
    if (cJSON_IsNumber(port) && port->valueint > 0) {
        info->target.port = (uint16_t)port->valueint;
    }
    if (cJSON_IsString(path) && path->valuestring) {
        snprintf(info->target.path, IPP_PATH_LEN, "%s", path->valuestring);
    }
}

// Name is the shortlist key: it is stable across DHCP moves, unlike the address
static cJSON *shortlist_find(cJSON *list, const char *name)
{
    cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, list) {
        const cJSON *n = cJSON_GetObjectItem(entry, "n");
        if (cJSON_IsString(n) && n->valuestring && strcmp(n->valuestring, name) == 0) {
            return entry;
        }
    }
    return NULL;
}

// ------------------------------------------------------------------ probing

// Confirms the printer is powered on, reachable at this address, and willing to
// take a JPEG. Anything that fails here is not worth offering to the model.
static bool printer_probe(printer_info_t *info)
{
    bool jpeg_ok = false;
    if (ipp_query_jpeg_support(&info->target, &jpeg_ok) != 0) {
        ESP_LOGW(TAG, "%s did not answer at %s", info->name, info->target.host);
        return false;
    }
    if (!jpeg_ok) {
        ESP_LOGW(TAG, "%s does not accept image/jpeg", info->name);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- discovery

static void mdns_result_to_info(const mdns_result_t *result, printer_info_t *info)
{
    printer_set_defaults(info);

    if (result->instance_name) {
        snprintf(info->name, PRINTER_NAME_LEN, "%s", result->instance_name);
    } else if (result->hostname) {
        snprintf(info->name, PRINTER_NAME_LEN, "%s", result->hostname);
    } else {
        snprintf(info->name, PRINTER_NAME_LEN, "Printer");
    }
    if (result->port) {
        info->target.port = result->port;
    }
    // TXT "rp" carries the resource path, without its leading slash
    for (size_t i = 0; i < result->txt_count; i++) {
        if (result->txt[i].key && strcmp(result->txt[i].key, "rp") == 0 && result->txt[i].value) {
            snprintf(info->target.path, IPP_PATH_LEN, "/%s", result->txt[i].value);
            break;
        }
    }
    for (mdns_ip_addr_t *addr = result->addr; addr != NULL; addr = addr->next) {
        if (addr->addr.type == ESP_IPADDR_TYPE_V4) {
            snprintf(info->target.host, IPP_HOST_LEN, IPSTR, IP2STR(&addr->addr.u_addr.ip4));
            break;
        }
    }
}

static int discover_from_shortlist(printer_info_t *out, int max_out)
{
    cJSON *list = shortlist_load();
    int count = 0;

    cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, list) {
        if (count >= max_out) {
            break;
        }
        printer_info_t info;
        shortlist_entry_to_info(entry, &info);
        if (info.name[0] == '\0' || info.target.host[0] == '\0') {
            continue;
        }
        if (!printer_probe(&info)) {
            continue;  // moved or switched off; a rescan will find it again
        }
        out[count++] = info;
    }
    cJSON_Delete(list);
    return count;
}

static int discover_from_mdns(printer_info_t *out, int max_out)
{
    mdns_result_t *results = NULL;
    ESP_LOGI(TAG, "discover: mdns_query_ptr enter");
    esp_err_t err = mdns_query_ptr("_ipp", "_tcp", PRINTER_SCAN_TIMEOUT_MS,
                                   PRINTER_MAX_RESULTS, &results);
    ESP_LOGI(TAG, "discover: mdns_query_ptr returned %d", err);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mDNS query failed: %s", esp_err_to_name(err));
        return 0;
    }

    cJSON *list = shortlist_load();
    int count = 0;
    for (mdns_result_t *result = results; result != NULL && count < max_out; result = result->next) {
        printer_info_t info;
        mdns_result_to_info(result, &info);
        if (info.target.host[0] == '\0') {
            continue;  // advertised but no IPv4 address to reach it on
        }
        if (!printer_probe(&info)) {
            continue;
        }
        info.known_good = (shortlist_find(list, info.name) != NULL);
        out[count++] = info;
    }
    cJSON_Delete(list);
    mdns_query_results_free(results);
    return count;
}

// ------------------------------------------------------------------ public

int printer_manager_init(void)
{
    if (s_initialized) {
        return 0;
    }
    // Loud, because reaching this from the printer thread rather than from boot
    // means mdns_init() failed earlier and is being retried mid-conversation
    ESP_LOGW(TAG, "mdns_init() running now");
    // esp_netif_init() is already done by network_init()
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start mDNS: %s", esp_err_to_name(err));
        return -1;
    }
    s_initialized = true;
    ESP_LOGI(TAG, "Printer discovery ready");
    return 0;
}

int printer_manager_discover(bool force_rescan, printer_info_t *out, int max_out, int *found)
{
    if (out == NULL || found == NULL || max_out <= 0) {
        return -1;
    }
    *found = 0;
    ESP_LOGI(TAG, "discover: init");
    if (printer_manager_init() != 0) {
        return -1;
    }
    if (max_out > PRINTER_MAX_RESULTS) {
        max_out = PRINTER_MAX_RESULTS;
    }

    int count = 0;
    if (!force_rescan) {
        ESP_LOGI(TAG, "discover: reading shortlist");
        count = discover_from_shortlist(out, max_out);
        ESP_LOGI(TAG, "discover: shortlist gave %d", count);
        if (count > 0) {
            ESP_LOGI(TAG, "%d known printer(s), skipping scan", count);
        }
    }
    // Also covers the case where every shortlisted printer has moved or gone
    if (count == 0) {
        ESP_LOGI(TAG, "Scanning for _ipp._tcp printers...");
        count = discover_from_mdns(out, max_out);
        ESP_LOGI(TAG, "Scan found %d printer(s)", count);
    }

    memcpy(s_last, out, sizeof(printer_info_t) * count);
    s_last_count = count;
    *found = count;
    return 0;
}

static bool name_matches(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

int printer_manager_resolve(const char *printer_id, printer_info_t *out)
{
    if (printer_id == NULL || out == NULL || s_last_count == 0) {
        return -1;
    }

    // The model is offered 1-based positions, so that is the common case
    char *end = NULL;
    long index = strtol(printer_id, &end, 10);
    if (end != printer_id && *end == '\0' && index >= 1 && index <= s_last_count) {
        *out = s_last[index - 1];
        return 0;
    }
    // ...but it may echo the name back instead
    for (int i = 0; i < s_last_count; i++) {
        if (name_matches(s_last[i].name, printer_id)) {
            *out = s_last[i];
            return 0;
        }
    }
    // A single printer and an unrecognised id almost always means "that one"
    if (s_last_count == 1) {
        *out = s_last[0];
        return 0;
    }
    return -1;
}

int printer_manager_record_success(const printer_info_t *printer)
{
    if (printer == NULL || printer->name[0] == '\0') {
        return -1;
    }

    cJSON *list = shortlist_load();
    cJSON *entry = shortlist_find(list, printer->name);
    if (entry == NULL) {
        // Make room by dropping the least-used entry
        while (cJSON_GetArraySize(list) >= PRINTER_SHORTLIST_MAX) {
            int worst_index = 0;
            int worst_count = -1;
            for (int i = 0; i < cJSON_GetArraySize(list); i++) {
                const cJSON *candidate = cJSON_GetArrayItem(list, i);
                const cJSON *uses = cJSON_GetObjectItem(candidate, "sc");
                int value = cJSON_IsNumber(uses) ? uses->valueint : 0;
                if (worst_count < 0 || value < worst_count) {
                    worst_count = value;
                    worst_index = i;
                }
            }
            cJSON_DeleteItemFromArray(list, worst_index);
        }
        entry = cJSON_CreateObject();
        if (entry == NULL) {
            cJSON_Delete(list);
            return -1;
        }
        cJSON_AddStringToObject(entry, "n", printer->name);
        cJSON_AddNumberToObject(entry, "sc", 0);
        cJSON_AddItemToArray(list, entry);
    }

    // Refresh the address every time - this is what tracks a printer across a
    // DHCP move once it has been rediscovered
    cJSON_DeleteItemFromObject(entry, "ip");
    cJSON_DeleteItemFromObject(entry, "p");
    cJSON_DeleteItemFromObject(entry, "rp");
    cJSON_AddStringToObject(entry, "ip", printer->target.host);
    cJSON_AddNumberToObject(entry, "p", printer->target.port);
    cJSON_AddStringToObject(entry, "rp", printer->target.path);

    cJSON *uses = cJSON_GetObjectItem(entry, "sc");
    int next = (cJSON_IsNumber(uses) ? uses->valueint : 0) + 1;
    cJSON_DeleteItemFromObject(entry, "sc");
    cJSON_AddNumberToObject(entry, "sc", next);

    int stored = shortlist_store(list);
    cJSON_Delete(list);
    if (stored != 0) {
        // The job still printed; it just will not be remembered next time
        ESP_LOGW(TAG, "%s printed but could not be added to the shortlist", printer->name);
        return -1;
    }
    ESP_LOGI(TAG, "Remembered %s at %s (%d successful job(s))",
             printer->name, printer->target.host, next);
    return 0;
}
