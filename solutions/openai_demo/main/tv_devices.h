/* Known televisions, remembered on the SD card
 *
 * Internal to the TV control code. The model-facing operations - discover, pair,
 * select - are in tv_ctl.h.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include "atv_pair.h"

#define TV_MAC_LEN      ATV_MAC_LEN
#define TV_DEV_NAME_LEN ATV_NAME_LEN
#define TV_IP_LEN       40

/* Four is more televisions than a house has; the list is a fixed array so that
 * discovery cannot grow it without bound. */
#define TV_MAX_DEVICES 4

/**
 * @brief  Buffer size tv_devices_names() always fits in
 *
 * @note   Every name, plus ", " between each, plus the terminator. Sizing this
 *         as name*count is three bytes short of a full list, and the shortfall
 *         surfaces as "no televisions are set up" while four of them are.
 */
#define TV_NAMES_CAP (TV_MAX_DEVICES * (TV_DEV_NAME_LEN + 2))

/**
 * @brief  Where the television list lives
 *
 * @note   `.jsn` because CONFIG_FATFS_LFN_NONE limits the card to 8.3 names.
 */
#define TV_DEVICES_PATH "/sdcard/tvs.jsn"

/**
 * @brief  A television we have met
 *
 * @note   Being listed does not mean being paired. Only the TV knows that, and
 *         it says so by accepting or rejecting our certificate.
 */
typedef struct {
    char mac[TV_MAC_LEN];       /*!< From its certificate. The key */
    char name[TV_DEV_NAME_LEN]; /*!< What it calls itself. Editable, so a hint */
    char ip[TV_IP_LEN];         /*!< Last known address, refreshed by discovery */
} tv_device_t;

/**
 * @brief  Read the list from the SD card
 *
 * @note   Does file I/O; call once at boot.
 */
int tv_devices_load(void);

/**
 * @brief  Write the list back to the SD card
 */
int tv_devices_save(void);

/**
 * @brief  How many televisions are known
 */
int tv_devices_count(void);

/**
 * @brief  Add a television, or update the one with this MAC
 *
 * @note   Keyed on MAC, so a renamed or re-addressed television updates in place
 *         instead of appearing twice. Does not save; call tv_devices_save().
 *
 * @return  The stored entry, or NULL if the list is full
 */
tv_device_t *tv_devices_remember(const char *mac, const char *name, const char *ip);

/**
 * @brief  Resolve a spoken television name
 *
 * @note   Case and punctuation are folded. With exactly one television known,
 *         any name matches it - a child saying "the telly" means the only one
 *         there is.
 *
 * @return  NULL when the name matches nothing
 */
const tv_device_t *tv_devices_find(const char *name);

/**
 * @brief  The television commands go to
 *
 * @note   NULL when none is known, or when several are and none has been chosen.
 */
const tv_device_t *tv_devices_selected(void);

/**
 * @brief  Choose the television commands go to, and remember the choice
 */
void tv_devices_select(const tv_device_t *dev);

/**
 * @brief  Names of known televisions, comma separated
 *
 * @return  Bytes written, or -1 if none are known or it did not fit
 */
int tv_devices_names(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
