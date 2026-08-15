/* What a Google TV is actually playing, over the Cast channel (port 8009)
 *
 * The remote channel on 6466 can launch things and press buttons but reports no
 * playback state at all. This one reports it and can pause: between them the
 * device can open a show AND know it started, instead of asking a child whether
 * it did.
 *
 * Measured on a Chromecast with Google TV (sw 6.9.906821247) with Disney+ opened
 * natively - not cast to it. The television bridges the foreground app's media
 * session onto this channel, so `appId` reads "AndroidNativeApp" and the app is
 * named in `displayName`.
 *
 * There is NO authentication here: no client certificate, no pairing, and the
 * server certificate is not verified. Anything on the LAN can read this and
 * press pause. That is how the television behaves, not a shortcut taken here -
 * so this channel is used for observation and playback control only. Launching
 * a show still goes through the paired remote channel.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAST_APP_LEN   40
#define CAST_TITLE_LEN 96

typedef enum {
    CAST_STATE_UNKNOWN = 0, /*!< No media session; the app may still be open */
    CAST_STATE_IDLE,
    CAST_STATE_BUFFERING,
    CAST_STATE_PLAYING,
    CAST_STATE_PAUSED,
} cast_state_t;

/**
 * @brief  A snapshot of what the television is doing
 */
typedef struct {
    char         app[CAST_APP_LEN];        /*!< "Disney+", "Netflix"; empty when idle */
    char         title[CAST_TITLE_LEN];    /*!< "101 Dalmatians (Series)" */
    char         subtitle[CAST_TITLE_LEN]; /*!< "S1:E1 You Slipped a Disk" */
    cast_state_t state;
    int          position_s;  /*!< How far in, seconds; -1 when unknown */
    int          duration_s;  /*!< Total length, seconds; -1 when unknown or live */
    bool         has_media;   /*!< False when an app is open but nothing is loaded */
    bool         can_pause;
    /* Changes when a new thing starts. A caller that launched something can
     * compare it against what was playing before, and so tell "the new show
     * started" from "the previous one is still going". -1 when there is none. */
    int session_id;
} cast_status_t;

typedef struct cast_s *cast_handle_t;

/**
 * @brief  Open a Cast session
 *
 * @note   BLOCKING for up to about fifteen seconds. Never call from the peer
 *         connection task.
 *
 * @return
 *      - ESP_OK             Connected
 *      - ESP_ERR_NOT_FOUND  The television did not answer
 *      - Others             Connected but the handshake failed
 */
esp_err_t cast_open(const char *host, cast_handle_t *out);

/**
 * @brief  Close a Cast session. Safe with NULL.
 */
void cast_close(cast_handle_t h);

/**
 * @brief  Ask what is playing
 *
 * @note   BLOCKING for a few seconds. Answers the television's keepalives while
 *         it waits, so a session survives repeated polling.
 *
 *         Reports ESP_OK with state CAST_STATE_UNKNOWN and has_media false when
 *         an app is open but has loaded nothing - that is a real answer, not a
 *         failure, and it is what "the app opened but did not start" looks like.
 *
 * @return
 *      - ESP_OK  *out is filled in
 *      - Others  The session is dead; close it and open a new one
 */
esp_err_t cast_get_status(cast_handle_t h, cast_status_t *out);

/**
 * @brief  Pause whatever is playing
 *
 * @note   Requires a cast_get_status() first in the same session: the command
 *         carries the media session id, which only that reply supplies.
 *
 * @return
 *      - ESP_OK               Sent and acknowledged
 *      - ESP_ERR_INVALID_STATE Nothing is loaded, so there is nothing to pause
 */
esp_err_t cast_pause(cast_handle_t h);

/**
 * @brief  Resume after a pause. Same requirement as cast_pause().
 */
esp_err_t cast_resume(cast_handle_t h);

/**
 * @brief  Spoken form of a playback state, for logs and model reports
 */
const char *cast_state_name(cast_state_t state);

#ifdef __cplusplus
}
#endif
