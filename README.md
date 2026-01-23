# ESP32-S3 OpenAI WebRTC Demo

> **Forked from**: [Espressif esp-webrtc-solution](https://github.com/espressif/esp-webrtc-solution)

This repository contains a customized ESP32-S3 implementation of webrtc openai realtime agents suite for MAX98357A/SPH0645 audio hardware

## Hardware Configuration

- **MCU**: ESP32-S3 (4MB Flash, PSRAM)
- **Audio Amplifier**: MAX98357A (I2S)
- **Microphone**: SPH0645 (I2S MEMS)
- **Display**: SH110X OLED (128x64, I2C)

## Features

- Real-time voice chat with OpenAI
- AI-generated image display on OLED
- Push-to-Talk (PTT) and Hands-Free modes
- Acoustic Echo Cancellation (AEC)
- Voice-controlled functions (lights, volume, door)

## Documentation

For complete setup instructions, wiring diagrams, and usage details, see:

**[OpenAI Demo README](solutions/openai_demo/README.md)**

## Quick Start

1. Install ESP-IDF v5.5 VS Code Extension
2. Clone this repository
3. Copy `solutions/openai_demo/main/settings.h.example` to `settings.h`
4. Add your OpenAI API key and WiFi credentials
5. Build and flash using the ESP-IDF extension

## Credits

Based on [Espressif esp-webrtc-solution](https://github.com/espressif/esp-webrtc-solution)

Customized for MAX98357A/SPH0645 audio hardware by mylawacad
