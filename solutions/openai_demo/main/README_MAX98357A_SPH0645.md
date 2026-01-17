# MAX98357A and SPH0645 Configuration

This directory contains replacement files for using MAX98357A (I2S audio amplifier) and SPH0645 (I2S MEMS microphone) instead of the default ES7210 codec in the OpenAI WebRTC demo.

## Files Created

1. **media_sys_max98357a_sph0645.c** - Replacement for `media_sys.c`
2. **board_max98357a_sph0645.c** - Replacement for `board.c`
3. **media_sys.h** - Header file for media system functions

## Hardware Configuration

### MAX98357A I2S Audio Amplifier
- **BCLK**: GPIO 15
- **LRCLK/WS**: GPIO 7
- **DIN**: GPIO 16
- **SD**: Not connected (always enabled - single speaker setup)

### SPH0645 I2S MEMS Microphone
- **BCLK**: GPIO 4
- **LRCLK/WS**: GPIO 5
- **DOUT**: GPIO 6
- **SEL**: Not connected (defaults to left channel)

## Audio Configuration
- **Sample Rate**: 16 kHz
- **Bit Depth**: 16 bits
- **Channels**: Mono input, Mono output (single speaker setup)
- **Format**: I2S Phillips standard

## Usage Instructions

### To replace the existing files:

1. **Backup original files:**
   ```
   copy main\media_sys.c main\media_sys_original.c
   copy main\board.c main\board_original.c
   ```

2. **Replace with new files:**
   ```
   copy main\media_sys_max98357a_sph0645.c main\media_sys.c
   copy main\board_max98357a_sph0645.c main\board.c
   ```

3. **Update CMakeLists.txt if needed:**
   Ensure the new files are included in the build.

### To use alongside existing files:

1. **Update CMakeLists.txt:**
   ```cmake
   idf_component_register(SRCS "webrtc.c" "main.c" "board_max98357a_sph0645.c" "media_sys_max98357a_sph0645.c"
                          INCLUDE_DIRS "."
                          REQUIRES esp_http_client
                                   esp_timer
                                   nvs_flash
                                   esp-tls
                                   esp_websocket_client
                                   esp_webrtc
                                   esp_audio_enc_default
                                   esp_audio_dec_default
                                   av_render
                                   esp_capture)
   ```

2. **Update includes in main.c:**
   Change any references from the original files to the new ones.

## Pin Configuration Notes

### MAX98357A Connections:
- Connect VIN to 3.3V or 5V
- Connect GND to ground
- Connect speaker between OUT+ and OUT-
- GAIN pin controls amplification:
  - Float: 12dB
  - Low: 9dB
  - High: 15dB

### SPH0645 Connections:
- Connect VDD to 3.3V
- Connect GND to ground
- SEL pin determines channel:
  - GND: Left channel
  - VDD: Right channel
- 3V pin should be left unconnected

## Key Features

1. **Direct I2S Control**: Uses ESP-IDF I2S drivers directly for better control
2. **Mono Input**: Optimized for single microphone input
3. **Stereo Output**: Provides stereo output for MAX98357A (left channel active)
4. **No AEC**: Simplified without acoustic echo cancellation
5. **Configurable Pins**: Easy to modify GPIO assignments
6. **Error Handling**: Comprehensive error checking and logging

## Testing

Use the `test_capture_to_player()` function to verify the audio path works correctly:
- Captures audio from SPH0645
- Encodes to OPUS
- Decodes and plays through MAX98357A
- Runs for 20 seconds

## Troubleshooting

1. **No Audio Output**: Check MAX98357A wiring and power supply
2. **No Audio Input**: Verify SPH0645 connections and SEL pin
3. **Distorted Audio**: Check sample rate and bit depth configuration
4. **Build Errors**: Ensure all required ESP-IDF components are available

## Modifications Needed

You may need to adjust:
- GPIO pin assignments based on your hardware
- Audio sample rate or bit depth
- Buffer sizes for your specific application
- Gain settings for optimal audio levels
