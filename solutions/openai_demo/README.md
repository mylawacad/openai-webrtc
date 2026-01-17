# OpenAI Real-Time Chat Demo

> **Note**: This project is forked from [Espressif esp-webrtc-solution](https://github.com/espressif/esp-webrtc-solution) and customized for ESP32-S3 with MAX98357A/SPH0645 audio hardware.

## Overview

This demo showcases the use of `esp_webrtc` to establish a real-time chat connection with OpenAI. It also demonstrates how to utilize voice commands for device control through function calls.

## Comparison with OpenAI Realtime Embedded SDK

This demo provides functionality similar to the [OpenAI Realtime Embedded SDK](https://github.com/openai/openai-realtime-embedded-sdk), with several enhancements:

1. **Integrated Solution**: Eliminates the need to build media system components from scratch, offering a ready-to-use implementation.
2. **Optimized Codec**: Leverages `esp_audio_codec` for efficient OPUS encoding and decoding.
3. **Enhanced Interaction**: Includes Acoustic Echo Cancellation (AEC) for better voice interaction quality.
4. **Improved Peer Connection**: Utilizes an enhanced version of `esp_peer` for better performance and reliability.

## Hardware Requirements

### ESP32-S3 Development Board
This project is configured for **ESP32-S3** with:
- 4MB Flash
- PSRAM (Octal mode, 120MHz)
- 240MHz CPU frequency

### Audio Hardware
- **MAX98357A** - I2S Audio Amplifier (for speaker output)
- **SPH0645** - I2S MEMS Microphone (for audio input)

### Display
- **SH110X OLED Display (128x64)** - Displays text messages and AI-generated images
  - Connected via I2C (GPIO 13 SDA, GPIO 14 SCL)
  - Supports text output from OpenAI responses
  - Can display AI-generated images from OpenAI's image generation API

### Wiring Connections

#### MAX98357A I2S Audio Amplifier
| MAX98357A Pin | ESP32-S3 GPIO | Description |
|---------------|---------------|-------------|
| BCLK | GPIO 7 | Bit Clock |
| LRC/WS | GPIO 15 | Word Select / Left-Right Clock |
| DIN | GPIO 16 | Data Input |
| GAIN | GPIO 21 | Gain Control (15dB when HIGH) |
| SD | Not Connected | Shutdown (always enabled) |
| VIN | 3.3V or 5V | Power Supply |
| GND | GND | Ground |

**Speaker Connection:**
- Connect speaker between OUT+ and OUT- terminals

#### SPH0645 I2S MEMS Microphone
| SPH0645 Pin | ESP32-S3 GPIO | Description |
|-------------|---------------|-------------|
| BCLK | GPIO 4 | Bit Clock |
| LRCLK/WS | GPIO 5 | Word Select / Left-Right Clock |
| DOUT | GPIO 6 | Data Output |
| SEL | Not Connected | Channel Select (defaults to left) |
| VDD | 3.3V | Power Supply |
| GND | GND | Ground |

#### PTT (Push-to-Talk) Button
| Component | ESP32-S3 GPIO | Description |
|-----------|---------------|-------------|
| PTT Button | GPIO 18 | Push button (active low with pull-up) |

Connect button between GPIO 18 and GND. When PTT_MODE_ON is enabled in [settings.h](main/settings.h), press to transmit.

#### SH110X OLED Display
| SH110X Pin | ESP32-S3 GPIO | Description |
|------------|---------------|-------------|
| SCL | GPIO 14 | I2C Clock |
| SDA | GPIO 13 | I2C Data |
| VCC | 3.3V | Power Supply |
| GND | GND | Ground |

The display shows text messages and AI-generated images from OpenAI responses.

## Getting Started

### Prerequisites

#### ESP-IDF VS Code Extension
This project uses the **ESP-IDF v5.5** extension for Visual Studio Code.

**Installation:**
1. Install [Visual Studio Code](https://code.visualstudio.com/)
2. Install the [ESP-IDF Extension](https://marketplace.visualstudio.com/items?itemName=espressif.esp-idf-extension)
3. Follow the extension's setup wizard to install ESP-IDF v5.5
   - The extension will automatically install Python, ESP-IDF v5.5, and required tools
   - Select ESP32-S3 as your target during setup

### Setup Instructions

#### 1. Clone the Repository
```bash
git clone https://github.com/mylawacad/openai-webrtc.git
```

#### 2. Configure Settings (WiFi & OpenAI API Key)
All sensitive configuration is stored in one file that's not committed to git.

1. Navigate to `main/` directory
2. Copy the example file:
   ```bash
   cp main/settings.h.example main/settings.h
   ```
3. Edit `main/settings.h` and update:
   - **OPENAI_API_KEY**: Get your key from [https://platform.openai.com/api-keys](https://platform.openai.com/api-keys)
   - **WIFI_SSID**: Your WiFi network name
   - **WIFI_PASSWORD**: Your WiFi password
4. Save the file (it's in `.gitignore` and won't be committed)

#### 3. Build and Flash Using ESP-IDF Extension

1. **Open the Project Folder in VS Code:**
   - Open VS Code with `solutions/openai_demo` as the workspace folder
   - Go to File → Open Folder
   - Navigate to and select `openai-webrtc/solutions/openai_demo` (NOT the root `openai-webrtc` folder)
   - Click "Select Folder" to open it
   - The ESP-IDF extension will only work correctly if you open this specific folder
   - Once opened correctly, you should see ESP-IDF buttons (Build, Flash, Monitor) in the **status bar** at the bottom of VS Code
   - If you don't see these buttons, you've opened the wrong folder - close VS Code and reopen at `solutions/openai_demo`

2. **Set Espressif Device Target:**
   - In the VS Code status bar at the bottom, click the **Set Espressif Device Target** button
   - Select `esp32s3`
   - Select `JTAG` as the flash method

3. **Select COM Port:**
   - Click the ESP-IDF button in the status bar
   - Select your ESP32-S3's COM port (e.g., COM4)

4. **Build the Project:**
   - Press `Ctrl+E` then `B` (or use the Build button in the status bar)
   - Or click the ESP-IDF Build icon in the left sidebar
   - Wait for the build to complete

5. **Flash to Device:**
   - Connect your ESP32-S3 via USB
   - Press `Ctrl+E` then `F` (or use the Flash button in the status bar)
   - The extension will build and flash automatically

6. **Monitor Serial Output:**
   - Press `Ctrl+E` then `M` (or use the Monitor button in the status bar)
   - You'll see boot messages, WiFi connection status, and OpenAI connection logs

**Alternative: All-in-One Command**
- Press `Ctrl+E` then `D` to Build, Flash, and Monitor in one step

### Dependencies
This demo depends on **ESP-IDF v5.5**. All other required modules will be automatically downloaded from the [ESP-IDF Component Registry](https://components.espressif.com/) during the build process.

## Audio Configuration

This project uses the following audio settings:
- **Sample Rate**: 16 kHz
- **Bit Depth**: 16 bits
- **Channels**: Mono (single microphone input, single speaker output)
- **Codec**: OPUS (for WebRTC transmission)
- **I2S Mode**: Standard Phillips I2S

### PTT (Push-to-Talk) Mode

The project supports two audio modes configured in [settings.h](main/settings.h):

**PTT Mode** (`PTT_MODE_ON = true`):
- Press and hold GPIO 18 button to transmit
- AEC (Acoustic Echo Cancellation) disabled
- Clearest audio quality
- Best for quiet environments

**Hands-Free Mode** (`PTT_MODE_ON = false`):
- Continuous communication
- AEC enabled to reduce echo
- Slightly lower audio quality due to echo cancellation
- Best for environments with echo

## Testing

After the board boots up, it will attempt to connect to the configured Wi-Fi SSID. 
Once the Wi-Fi is connected successfully, it will try to connect to OpenAI server automatically.  
User can also use following console command to control the session.
1. `start`: start chat
2. `stop`: stop chat
3. `i`: Show system loadings
4. `wifi`: Connect to a new wifi ssid with password
The demo code add some predefined function call for light on off, light color, speaker volume and door open control.
User can use voice command to trigger the function call.

## Technical Details
  To connect to OpenAI, this example adds a customized signaling realization `esp_signaling_get_openai_signaling`. It does not use a STUN/TURN server, and thus the `on_ice_info` will have `stun_url` set to `NULL`. The SDP information is exchanged through http posts through `https_post` API. All other steps follow the typical call flow of `esp_webrtc`.  
  For more details on the standard connection build flow, refer to the [Connection Build Flow](../../components/esp_webrtc/README.md#typical-call-sequence-of-esp_webrtc).
