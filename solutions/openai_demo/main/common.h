/* Common header

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "settings.h"
#include "media_sys.h"
#include "network.h"
#include "sys_state.h"
#include "esp_webrtc.h"

/**
 * @brief  Initialize board
 */
void init_board(void);

/**
 * @brief  OpenAI signaling configuration
 *
 * @note   Details see: https://platform.openai.com/docs/guides/realtime-webrtc
 */
typedef struct {
   char *token; /*!< OpenAI token */
   char *voice; /*!< Voice to select */
} openai_signaling_cfg_t;

/**
 * @brief  Get OpenAI signaling implementation
 *
 * @return
 *      - NULL    Not enough memory
 *      - Others  OpenAI signaling implementation
 */
const esp_peer_signaling_impl_t *esp_signaling_get_openai_signaling(void);

/**
 * @brief  Start WebRTC
 *
 * @return
 *      - 0       On success
 *      - Others  Fail to start
 */
int start_webrtc(void);

/**
 * @brief  Send text to OpenAI server
 *
 * @param[in]  text  Text to be sent
 *
 * @return
 *      - 0       On success
 *      - Others  Fail to start
 */
int openai_send_text(char *text);

/**
 * @brief  Trigger OpenAI response
 *
 * @return
 *      - 0       On success
 *      - Others  Fail to trigger response
 */
int openai_trigger_response(void);

#if PTT_MODE_ON
/**
 * @brief  Notify OpenAI that the PTT button was pressed
 *
 * @note   Clears buffered input audio and cancels any in-progress response
 *
 * @return
 *      - 0       On success
 *      - Others  Fail to send
 */
int openai_ptt_press(void);

/**
 * @brief  Notify OpenAI that the PTT button was released
 *
 * @note   Commits the captured audio as a turn and triggers a response
 *
 * @return
 *      - 0       On success
 *      - Others  Fail to send
 */
int openai_ptt_release(void);
#endif

/**
 * @brief  Query WebRTC status
 */
void query_webrtc(void);

/**
 * @brief  Keep the show search index in step with the approved list
 *
 * @note   Call from the main loop. Cheap and non-blocking - it only decides
 *         whether to spawn the work on the `shows` thread, and does nothing at
 *         all once the index agrees with the catalogue.
 */
void show_index_tick(void);

/**
 * @brief  Start WebRTC
 *
 * @param[in]  url  Signaling URL
 *
 * @return
 *      - 0       On success
 *      - Others  Fail to start
 */
int stop_webrtc(void);

#ifdef __cplusplus
}
#endif
