/* Network printer discovery and shortlist
 *
 * Finds IPP printers over mDNS, and remembers the ones that have actually
 * printed so a later request can skip the multi-second scan.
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
#include "ipp_client.h"

#define PRINTER_NAME_LEN    48
#define PRINTER_MAX_RESULTS 6

/**
 * @brief  A printer the model can be offered
 */
typedef struct {
    char         name[PRINTER_NAME_LEN]; /*!< Friendly name, spoken to the user */
    ipp_target_t target;                 /*!< Where to send the job */
    bool         known_good;             /*!< Has printed successfully before */
} printer_info_t;

/**
 * @brief  Bring up mDNS and the shortlist store
 *
 * @note   Cheap and non-blocking - starts no scan. Call after network_init(),
 *         which owns esp_netif and NVS initialization.
 *
 * @return
 *      - 0       On success
 *      - Others  On failure
 */
int printer_manager_init(void);

/**
 * @brief  List printers available to print to
 *
 * @note   Blocking - a scan waits seconds for mDNS replies. Never call this
 *         from the peer connection task.
 *
 *         Without force_rescan a non-empty shortlist is returned as-is, which
 *         is the whole point of keeping one: no scan on the common path.
 *
 * @param[in]   force_rescan  Scan the network even if a shortlist exists
 * @param[out]  out           Caller-provided array to fill
 * @param[in]   max_out       Capacity of out
 * @param[out]  found         Number of entries written
 *
 * @return
 *      - 0       On success, including "nothing found"
 *      - Others  On failure
 */
int printer_manager_discover(bool force_rescan, printer_info_t *out, int max_out, int *found);

/**
 * @brief  Turn what the model said into a printer
 *
 * @note   Resolves against the most recent printer_manager_discover() results,
 *         by 1-based position or by name.
 *
 * @param[in]   printer_id  Position ("1") or name, as offered to the model
 * @param[out]  out         The matched printer
 *
 * @return
 *      - 0       Matched
 *      - Others  No match
 */
int printer_manager_resolve(const char *printer_id, printer_info_t *out);

/**
 * @brief  Record that a printer accepted a job, promoting it in the shortlist
 *
 * @param[in]  printer  Printer that printed
 *
 * @return
 *      - 0       On success
 *      - Others  On failure
 */
int printer_manager_record_success(const printer_info_t *printer);

#ifdef __cplusplus
}
#endif
