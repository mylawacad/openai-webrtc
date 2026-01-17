/* Media system header for MAX98357A and SPH0645

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "esp_webrtc.h"

/**
 * @brief  Build up media system
 *
 * @return
 *      - 0       On success
 *      - Others  On fail
 */
int media_sys_buildup(void);

/**
 * @brief  Get media provider for WebRTC
 *
 * @param[out] provide   Media provider structure to fill
 *
 * @return
 *      - 0       On success
 *      - Others  On fail
 */
int media_sys_get_provider(esp_webrtc_media_provider_t *provide);

/**
 * @brief  Test capture to player functionality
 *
 * @return
 *      - 0       On success
 *      - Others  On fail
 */
int test_capture_to_player(void);
int test_audio_hardware_diagnostics(void);

/**
 * @brief  Independent audio hardware smoke test
 *         Tests audio hardware directly without media system dependencies
 */
void independent_audio_smoke_test(void);

/**
 * @brief  Improved I2S loopback test with frame-based processing
 *
 * @return
 *      - 0       On success
 *      - Others  On fail
 */
int independent_audio_loopback_test_v2(void);

/**
 * @brief  Test WebRTC media system integration
 *         Verifies that the media system is properly configured for WebRTC
 *
 * @return
 *      - 0       On success  
 *      - Others  On fail
 */
int test_webrtc_media_integration(void);

/**
 * @brief  Clean up media system resources
 */
void media_sys_cleanup(void);

/**
 * @brief  Initialize PTT (Push-to-Talk) button
 *
 * @return
 *      - 0       On success
 *      - Others  On fail
 */
int init_ptt_button(void);

/**
 * @brief  Read current PTT button state
 *
 * @return
 *      - true    Button is pressed (talk mode)
 *      - false   Button is released (listen mode)
 */
bool read_ptt_button_state(void);

#ifdef __cplusplus
}
#endif
