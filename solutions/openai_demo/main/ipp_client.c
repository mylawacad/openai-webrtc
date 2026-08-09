/* Minimal IPP client - see ipp_client.h
 *
 * Wire format (RFC 8010), validated against an HP Smart Tank Plus 650:
 *
 *   version 0x02 0x00 | operation-id (2) | request-id (4)
 *   0x01                                   operation-attributes-tag
 *   <attr> ...                             tag | name-len (2) | name | val-len (2) | val
 *   0x03                                   end-of-attributes-tag
 *   <document bytes>                       Print-Job only, appended raw
 *
 * All multi-byte integers are big-endian. The whole thing is the body of an
 * HTTP POST with Content-Type: application/ipp.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "ipp_client.h"

#define TAG "IPP"

// Operation ids
#define IPP_OP_PRINT_JOB              0x0002
#define IPP_OP_GET_PRINTER_ATTRIBUTES 0x000B

// Delimiter tags
#define IPP_TAG_OPERATION 0x01
#define IPP_TAG_JOB       0x02
#define IPP_TAG_END       0x03

// Value tags
#define IPP_TAG_KEYWORD  0x44
#define IPP_TAG_URI      0x45
#define IPP_TAG_CHARSET  0x47
#define IPP_TAG_LANGUAGE 0x48
#define IPP_TAG_MIMETYPE 0x49

// Status codes worth naming; everything below 0x0100 is a success
#define IPP_STATUS_MAX_SUCCESS   0x0100
#define IPP_STATUS_BAD_FORMAT    0x040A
#define IPP_STATUS_UNKNOWN       0xFFFF

// Requests are small and bounded (a URI plus four short attributes)
#define IPP_REQUEST_MAX  512
// Print-Job replies are tiny; a Get-Printer-Attributes reply for a single
// requested attribute is a few hundred bytes
#define IPP_RESPONSE_MAX 2048

#define IPP_WRITE_CHUNK  4096
// Probes run in a loop over every candidate printer, and a switched-off printer
// costs the full timeout each time, so keep it to what a LAN round trip needs.
// Printing gets much longer: it uploads the whole image and waits for the
// printer to commit the job.
#define IPP_PROBE_TIMEOUT_MS 2000
#define IPP_PRINT_TIMEOUT_MS 30000

static int ipp_put(uint8_t *buf, size_t cap, size_t *len, const void *data, size_t n)
{
    if (*len + n > cap) {
        return -1;
    }
    memcpy(buf + *len, data, n);
    *len += n;
    return 0;
}

static int ipp_put_u8(uint8_t *buf, size_t cap, size_t *len, uint8_t v)
{
    return ipp_put(buf, cap, len, &v, 1);
}

static int ipp_put_u16(uint8_t *buf, size_t cap, size_t *len, uint16_t v)
{
    uint8_t be[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xFF) };
    return ipp_put(buf, cap, len, be, sizeof(be));
}

// One attribute: tag, name (length-prefixed), value (length-prefixed)
static int ipp_put_attr(uint8_t *buf, size_t cap, size_t *len, uint8_t tag,
                        const char *name, const char *value)
{
    size_t name_len = strlen(name);
    size_t value_len = strlen(value);
    if (ipp_put_u8(buf, cap, len, tag) != 0 ||
        ipp_put_u16(buf, cap, len, (uint16_t)name_len) != 0 ||
        ipp_put(buf, cap, len, name, name_len) != 0 ||
        ipp_put_u16(buf, cap, len, (uint16_t)value_len) != 0 ||
        ipp_put(buf, cap, len, value, value_len) != 0) {
        return -1;
    }
    return 0;
}

// The printer-uri the printer expects to see, which is its own ipp:// URI.
// Port 631 is the IPP default and is left implicit - that is the exact form the
// HP reports in printer-uri-supported.
static void ipp_format_uri(const ipp_target_t *target, char *out, size_t out_len)
{
    if (target->port == 0 || target->port == 631) {
        snprintf(out, out_len, "ipp://%s%s", target->host, target->path);
    } else {
        snprintf(out, out_len, "ipp://%s:%u%s", target->host, target->port, target->path);
    }
}

// Header shared by every operation, up to and including printer-uri
static int ipp_build_prologue(uint8_t *buf, size_t cap, size_t *len, uint16_t operation,
                              const ipp_target_t *target)
{
    char uri[IPP_HOST_LEN + IPP_PATH_LEN + 16];
    ipp_format_uri(target, uri, sizeof(uri));

    *len = 0;
    if (ipp_put_u16(buf, cap, len, 0x0200) != 0 ||  // IPP version 2.0
        ipp_put_u16(buf, cap, len, operation) != 0 ||
        ipp_put_u16(buf, cap, len, 0) != 0 ||       // request-id, high half
        ipp_put_u16(buf, cap, len, 1) != 0 ||       // request-id, low half
        ipp_put_u8(buf, cap, len, IPP_TAG_OPERATION) != 0 ||
        ipp_put_attr(buf, cap, len, IPP_TAG_CHARSET, "attributes-charset", "utf-8") != 0 ||
        ipp_put_attr(buf, cap, len, IPP_TAG_LANGUAGE, "attributes-natural-language", "en") != 0 ||
        ipp_put_attr(buf, cap, len, IPP_TAG_URI, "printer-uri", uri) != 0) {
        return -1;
    }
    return 0;
}

// Reply layout matches the request: version, then the status code
static uint16_t ipp_response_status(const uint8_t *resp, int len)
{
    if (len < 4) {
        return IPP_STATUS_UNKNOWN;
    }
    return (uint16_t)((resp[2] << 8) | resp[3]);
}

// The reply is binary and may contain NUL bytes, so this cannot be strstr
static bool ipp_response_contains(const uint8_t *buf, int len, const char *needle)
{
    int needle_len = (int)strlen(needle);
    if (needle_len == 0 || len < needle_len) {
        return false;
    }
    for (int i = 0; i <= len - needle_len; i++) {
        if (memcmp(buf + i, needle, needle_len) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * @brief  Walk the attributes of a response, handing each one to the caller
 *
 * @note   Layout after the 8-byte header is a sequence of groups, each a
 *         delimiter tag (0x01-0x05) followed by attributes encoded exactly as
 *         requests are. A zero-length name means "another value for the
 *         previous attribute", which never matches a lookup by name.
 */
typedef void (*ipp_attr_fn)(const char *name, uint16_t name_len, uint8_t tag,
                            const uint8_t *value, uint16_t value_len, void *ctx);

static void ipp_walk_attributes(const uint8_t *buf, int len, ipp_attr_fn visit, void *ctx)
{
    int i = 8;  // past version, status-code and request-id
    while (i < len) {
        uint8_t tag = buf[i];
        if (tag == IPP_TAG_END) {
            break;
        }
        if (tag <= 0x05) {  // group delimiter, carries no name or value
            i++;
            continue;
        }
        i++;
        if (i + 2 > len) {
            break;
        }
        uint16_t name_len = (uint16_t)((buf[i] << 8) | buf[i + 1]);
        i += 2;
        if (i + name_len > len) {
            break;
        }
        const char *name = (const char *)&buf[i];
        i += name_len;
        if (i + 2 > len) {
            break;
        }
        uint16_t value_len = (uint16_t)((buf[i] << 8) | buf[i + 1]);
        i += 2;
        if (i + value_len > len) {
            break;
        }
        visit(name, name_len, tag, &buf[i], value_len, ctx);
        i += value_len;
    }
}

typedef struct {
    const char *want;
    int32_t    *out_int;
    char       *out_str;
    size_t      out_str_cap;
    bool        found;
} ipp_lookup_t;

static void ipp_lookup_visit(const char *name, uint16_t name_len, uint8_t tag,
                             const uint8_t *value, uint16_t value_len, void *ctx)
{
    ipp_lookup_t *lookup = (ipp_lookup_t *)ctx;
    if (lookup->found || name_len == 0 || strlen(lookup->want) != name_len ||
        memcmp(name, lookup->want, name_len) != 0) {
        return;
    }
    if (lookup->out_int != NULL && value_len == 4) {
        // Integers and enums are 4-byte signed big-endian
        *lookup->out_int = (int32_t)(((uint32_t)value[0] << 24) | ((uint32_t)value[1] << 16) |
                                     ((uint32_t)value[2] << 8) | value[3]);
        lookup->found = true;
    } else if (lookup->out_str != NULL) {
        size_t copy = value_len < lookup->out_str_cap - 1 ? value_len : lookup->out_str_cap - 1;
        memcpy(lookup->out_str, value, copy);
        lookup->out_str[copy] = '\0';
        lookup->found = true;
    }
    (void)tag;
}

static bool ipp_find_int(const uint8_t *buf, int len, const char *name, int32_t *out)
{
    ipp_lookup_t lookup = { .want = name, .out_int = out };
    ipp_walk_attributes(buf, len, ipp_lookup_visit, &lookup);
    return lookup.found;
}

static bool ipp_find_string(const uint8_t *buf, int len, const char *name, char *out, size_t cap)
{
    ipp_lookup_t lookup = { .want = name, .out_str = out, .out_str_cap = cap };
    ipp_walk_attributes(buf, len, ipp_lookup_visit, &lookup);
    return lookup.found;
}

// job-state enum, RFC 8011 section 5.3.7
#define IPP_JOB_PENDING       3
#define IPP_JOB_PENDING_HELD  4
#define IPP_JOB_PROCESSING    5
#define IPP_JOB_STOPPED       6
#define IPP_JOB_CANCELED      7
#define IPP_JOB_ABORTED       8
#define IPP_JOB_COMPLETED     9

static void ipp_set_result(ipp_result_t *result, bool http_ok, uint16_t status, const char *message)
{
    if (result == NULL) {
        return;
    }
    result->http_ok = http_ok;
    result->ipp_status = status;
    // Always defined, so a caller reading these after a failure sees 0 rather
    // than whatever was on its stack
    result->job_id = 0;
    result->job_state = 0;
    snprintf(result->message, sizeof(result->message), "%s", message);
}

/**
 * @brief  POST an IPP request, optionally with a document appended, and read the reply
 *
 * @note   The document may be supplied either as a buffer (doc) or as an open
 *         file to stream (doc_file); pass NULL for whichever is not used.
 *         Streaming keeps a large image out of RAM entirely.
 *
 * @return  Number of reply bytes on success, negative on transport failure
 */
static int ipp_transact(const ipp_target_t *target, const uint8_t *header, size_t header_len,
                        const uint8_t *doc, FILE *doc_file, size_t doc_len,
                        uint8_t *reply, size_t reply_cap, int timeout_ms)
{
    char url[IPP_HOST_LEN + IPP_PATH_LEN + 24];
    snprintf(url, sizeof(url), "http://%s:%u%s", target->host,
             target->port ? target->port : 631, target->path);

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to init HTTP client for %s", url);
        return -1;
    }
    esp_http_client_set_header(client, "Content-Type", "application/ipp");

    int result = -1;
    do {
        esp_err_t err = esp_http_client_open(client, header_len + doc_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot reach %s: %s", url, esp_err_to_name(err));
            break;
        }
        if (esp_http_client_write(client, (const char *)header, header_len) != (int)header_len) {
            ESP_LOGE(TAG, "Failed to write IPP header");
            break;
        }
        // The document follows the header in the same body, no framing between them
        size_t sent = 0;
        bool write_failed = false;
        // Only the streaming path needs a staging buffer, and it is deliberately
        // heap rather than stack: this runs several frames deep on the printer
        // thread
        uint8_t *stage = NULL;
        if (doc_file != NULL && doc_len > 0) {
            stage = (uint8_t *)malloc(IPP_WRITE_CHUNK);
            if (stage == NULL) {
                ESP_LOGE(TAG, "Out of memory for the upload buffer");
                break;
            }
        }
        while (sent < doc_len) {
            size_t remain = doc_len - sent;
            int chunk = (int)(remain > IPP_WRITE_CHUNK ? IPP_WRITE_CHUNK : remain);
            const char *src;
            if (doc_file != NULL) {
                size_t got = fread(stage, 1, (size_t)chunk, doc_file);
                if (got == 0) {
                    // Short file: Content-Length promised more than exists, so
                    // the request is already malformed - fail rather than hang
                    ESP_LOGE(TAG, "File ended early at %zu/%zu bytes", sent, doc_len);
                    write_failed = true;
                    break;
                }
                chunk = (int)got;
                src = (const char *)stage;
            } else {
                src = (const char *)doc + sent;
            }
            // Drain the whole chunk before reading more: a partial write of
            // staged file data cannot be retried, the file has already advanced
            int done = 0;
            while (done < chunk) {
                int written = esp_http_client_write(client, src + done, chunk - done);
                if (written <= 0) {
                    ESP_LOGE(TAG, "Failed to write document at %zu/%zu bytes", sent + done, doc_len);
                    write_failed = true;
                    break;
                }
                done += written;
            }
            if (write_failed) {
                break;
            }
            sent += done;
        }
        free(stage);
        if (write_failed) {
            break;
        }

        esp_http_client_fetch_headers(client);
        int status_code = esp_http_client_get_status_code(client);
        if (status_code != 200) {
            ESP_LOGE(TAG, "Printer returned HTTP %d", status_code);
            break;
        }

        int total = 0;
        while (total < (int)reply_cap) {
            int read_len = esp_http_client_read(client, (char *)reply + total, (int)reply_cap - total);
            if (read_len <= 0) {
                break;  // EOF or error; whatever arrived is what we parse
            }
            total += read_len;
        }
        result = total;
    } while (0);

    esp_http_client_cleanup(client);
    return result;
}

// Shared by the buffer and streaming entry points: only the document source differs
static int ipp_print_common(const ipp_target_t *target, const uint8_t *jpeg, FILE *jpeg_file,
                            size_t jpeg_len, ipp_result_t *result)
{
    // Heap, not stack: this runs several frames down the printer thread, under
    // esp_http_client and lwIP, and 2.5K of buffers there is how stacks overflow
    uint8_t *header = (uint8_t *)malloc(IPP_REQUEST_MAX);
    uint8_t *reply = (uint8_t *)malloc(IPP_RESPONSE_MAX);
    if (header == NULL || reply == NULL) {
        free(header);
        free(reply);
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN, "Out of memory talking to the printer.");
        return -1;
    }

    size_t header_len = 0;
    // print-scaling lives in the job-attributes group, not the operation group.
    // Without it the printer uses its default of "auto", which fills the sheet
    // and crops whatever overflows - a 2:3 image on 8.5x11 paper loses a strip
    // off the top and bottom. "fit" scales the whole image inside the page
    // instead, and adapts to whatever paper is actually loaded.
    if (ipp_build_prologue(header, IPP_REQUEST_MAX, &header_len, IPP_OP_PRINT_JOB, target) != 0 ||
        ipp_put_attr(header, IPP_REQUEST_MAX, &header_len, IPP_TAG_MIMETYPE,
                     "document-format", "image/jpeg") != 0 ||
        ipp_put_u8(header, IPP_REQUEST_MAX, &header_len, IPP_TAG_JOB) != 0 ||
        ipp_put_attr(header, IPP_REQUEST_MAX, &header_len, IPP_TAG_KEYWORD,
                     "print-scaling", "fit") != 0 ||
        ipp_put_u8(header, IPP_REQUEST_MAX, &header_len, IPP_TAG_END) != 0) {
        free(header);
        free(reply);
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN, "Printer address is too long.");
        return -1;
    }

    ESP_LOGI(TAG, "Print-Job to %s:%u%s, %zu bytes of JPEG",
             target->host, target->port, target->path, jpeg_len);

    int reply_len = ipp_transact(target, header, header_len, jpeg, jpeg_file, jpeg_len,
                                 reply, IPP_RESPONSE_MAX, IPP_PRINT_TIMEOUT_MS);
    free(header);
    if (reply_len < 0) {
        free(reply);
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN,
                       "Could not reach the printer. It may be off or on another network.");
        return -1;
    }

    uint16_t status = ipp_response_status(reply, reply_len);
    if (status < IPP_STATUS_MAX_SUCCESS) {
        // The reply carries the job the printer created, so we can say more than
        // "it was accepted" - a job that is already held or stopped means
        // something is wrong with the printer even though the upload worked
        int32_t job_id = 0;
        int32_t job_state = 0;
        char reasons[40] = { 0 };
        ipp_find_int(reply, reply_len, "job-id", &job_id);
        ipp_find_int(reply, reply_len, "job-state", &job_state);
        ipp_find_string(reply, reply_len, "job-state-reasons", reasons, sizeof(reasons));
        free(reply);

        ESP_LOGI(TAG, "Job accepted: id=%ld state=%ld reasons=%s",
                 (long)job_id, (long)job_state, reasons[0] ? reasons : "(none)");

        const char *summary;
        switch (job_state) {
            case IPP_JOB_COMPLETED:  summary = "The printer has finished it."; break;
            case IPP_JOB_PROCESSING: summary = "The printer is printing it now."; break;
            case IPP_JOB_PENDING:    summary = "The printer has queued it."; break;
            case IPP_JOB_PENDING_HELD:
            case IPP_JOB_STOPPED:
                summary = "The printer took the job but is not printing it - check for paper, "
                          "ink, or a jam.";
                break;
            case IPP_JOB_CANCELED:
            case IPP_JOB_ABORTED:
                summary = "The printer took the job and then dropped it.";
                break;
            // Older or terser printers may not report job-state at all
            default: summary = "The printer accepted the job."; break;
        }

        ipp_set_result(result, true, status, summary);
        result->job_id = job_id;
        result->job_state = job_state;
        // A held or dropped job is not a print, even though the upload worked
        if (job_state == IPP_JOB_PENDING_HELD || job_state == IPP_JOB_STOPPED ||
            job_state == IPP_JOB_CANCELED || job_state == IPP_JOB_ABORTED) {
            if (reasons[0] != '\0' && strcmp(reasons, "none") != 0) {
                snprintf(result->message, sizeof(result->message),
                         "%s (%s)", summary, reasons);
            }
            return -1;
        }
        return 0;
    }
    free(reply);

    ESP_LOGE(TAG, "Printer rejected the job, IPP status 0x%04X", status);
    if (status == IPP_STATUS_BAD_FORMAT) {
        ipp_set_result(result, true, status, "The printer refused the image format.");
    } else {
        char message[sizeof(((ipp_result_t *)0)->message)];
        snprintf(message, sizeof(message), "The printer rejected the job (code 0x%04X).", status);
        ipp_set_result(result, true, status, message);
    }
    return -1;
}

int ipp_print_jpeg(const ipp_target_t *target, const uint8_t *jpeg, size_t jpeg_len,
                   ipp_result_t *result)
{
    if (target == NULL || jpeg == NULL || jpeg_len == 0) {
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN, "Nothing to print.");
        return -1;
    }
    return ipp_print_common(target, jpeg, NULL, jpeg_len, result);
}

int ipp_print_jpeg_file(const ipp_target_t *target, const char *path, ipp_result_t *result)
{
    if (target == NULL || path == NULL) {
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN, "Nothing to print.");
        return -1;
    }

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        ESP_LOGE(TAG, "Cannot open %s", path);
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN, "The saved picture could not be read.");
        return -1;
    }

    // IPP needs an up-front Content-Length, so the size has to be known before
    // the first byte goes out
    long size = -1;
    if (fseek(file, 0, SEEK_END) == 0) {
        size = ftell(file);
    }
    if (size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        ESP_LOGE(TAG, "Cannot size %s (got %ld)", path, size);
        fclose(file);
        ipp_set_result(result, false, IPP_STATUS_UNKNOWN, "The saved picture is empty or unreadable.");
        return -1;
    }

    int ret = ipp_print_common(target, NULL, file, (size_t)size, result);
    fclose(file);
    return ret;
}

int ipp_query_jpeg_support(const ipp_target_t *target, bool *supported)
{
    if (target == NULL || supported == NULL) {
        return -1;
    }
    *supported = false;

    // Heap for the same reason as ipp_print_common: this is called in a loop
    // from deep inside the discovery chain
    uint8_t *header = (uint8_t *)malloc(IPP_REQUEST_MAX);
    uint8_t *reply = (uint8_t *)malloc(IPP_RESPONSE_MAX);
    if (header == NULL || reply == NULL) {
        free(header);
        free(reply);
        return -1;
    }

    size_t header_len = 0;
    if (ipp_build_prologue(header, IPP_REQUEST_MAX, &header_len,
                           IPP_OP_GET_PRINTER_ATTRIBUTES, target) != 0 ||
        ipp_put_attr(header, IPP_REQUEST_MAX, &header_len, IPP_TAG_KEYWORD,
                     "requested-attributes", "document-format-supported") != 0 ||
        ipp_put_u8(header, IPP_REQUEST_MAX, &header_len, IPP_TAG_END) != 0) {
        free(header);
        free(reply);
        return -1;
    }

    int reply_len = ipp_transact(target, header, header_len, NULL, NULL, 0,
                                 reply, IPP_RESPONSE_MAX, IPP_PROBE_TIMEOUT_MS);
    free(header);
    if (reply_len < 0 || ipp_response_status(reply, reply_len) >= IPP_STATUS_MAX_SUCCESS) {
        free(reply);
        return -1;
    }

    *supported = ipp_response_contains(reply, reply_len, "image/jpeg");
    free(reply);
    ESP_LOGI(TAG, "%s%s reports JPEG %s", target->host, target->path,
             *supported ? "supported" : "unsupported");
    return 0;
}
