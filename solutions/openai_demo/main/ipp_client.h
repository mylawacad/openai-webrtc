/* Minimal IPP (Internet Printing Protocol) client
 *
 * Enough of IPP to submit one JPEG to a driverless / AirPrint printer and to ask
 * a printer whether it accepts JPEG at all. There is no embeddable IPP library
 * for ESP-IDF (CUPS and ChromiumOS libipp are desktop-sized), but only two
 * operations are needed and each is a short binary header in front of an HTTP
 * POST, so they are built by hand here.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define IPP_HOST_LEN 40
// Queue-named printers advertise paths well past HP's short "/ipp/print" -
// a CUPS share can be "/printers/HP_LaserJet_Pro_MFP_M428fdw". Truncating one
// produces a 404 that looks like a discovery failure, so leave real headroom.
#define IPP_PATH_LEN 64

/**
 * @brief  Where to send a print job
 */
typedef struct {
    char     host[IPP_HOST_LEN]; /*!< Dotted-quad IP, or a resolvable hostname */
    uint16_t port;               /*!< IPP port, 631 unless the printer says otherwise */
    char     path[IPP_PATH_LEN]; /*!< Resource path including leading slash, e.g. "/ipp/print" */
} ipp_target_t;

/**
 * @brief  Outcome of an IPP operation
 *
 * @note   http_ok says the request reached the printer; ipp_status is what the
 *         printer thought of it. Both must be good for a job to be queued.
 */
typedef struct {
    bool     http_ok;      /*!< Transport succeeded (HTTP 200) */
    uint16_t ipp_status;   /*!< IPP status-code, anything below 0x0100 is success */
    int32_t  job_id;       /*!< Printer's job id, 0 if it reported none */
    int32_t  job_state;    /*!< IPP job-state enum (5 processing, 9 completed), 0 if absent */
    char     message[128]; /*!< Short summary, safe to read aloud */
} ipp_result_t;

/**
 * @brief  Submit a JPEG image as a print job (IPP Print-Job)
 *
 * @note   Blocking network call - never run this on the peer connection task.
 *
 * @param[in]   target    Printer to print to
 * @param[in]   jpeg      Raw JPEG bytes, sent to the printer unmodified
 * @param[in]   jpeg_len  Length of jpeg in bytes
 * @param[out]  result    Filled in on both success and failure, may be NULL
 *
 * @return
 *      - 0       Job accepted by the printer
 *      - Others  Job not accepted, see result->message
 */
int ipp_print_jpeg(const ipp_target_t *target, const uint8_t *jpeg, size_t jpeg_len,
                   ipp_result_t *result);

/**
 * @brief  Submit a JPEG file as a print job, streaming it from storage
 *
 * @note   Same as ipp_print_jpeg() but the image is read a chunk at a time
 *         instead of being held in memory, so a multi-megabyte photo costs a
 *         few kilobytes of RAM rather than its own size. Blocking.
 *
 * @param[in]   target  Printer to print to
 * @param[in]   path    File to send, e.g. "/sdcard/img0.jpg"
 * @param[out]  result  Filled in on both success and failure, may be NULL
 *
 * @return
 *      - 0       Job accepted by the printer
 *      - Others  Job not accepted, see result->message
 */
int ipp_print_jpeg_file(const ipp_target_t *target, const char *path, ipp_result_t *result);

/**
 * @brief  Check whether a printer is reachable and accepts image/jpeg
 *
 * @note   Blocking network call. Doubles as a liveness probe: an mDNS record can
 *         outlive a printer being switched off, a reply cannot.
 *
 * @param[in]   target     Printer to query
 * @param[out]  supported  true if the printer lists image/jpeg
 *
 * @return
 *      - 0       Printer answered
 *      - Others  Printer unreachable or refused the query
 */
int ipp_query_jpeg_support(const ipp_target_t *target, bool *supported);

#ifdef __cplusplus
}
#endif
