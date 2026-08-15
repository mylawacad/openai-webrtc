# openai_demo — agent guide

ESP32-S3 voice assistant: WebRTC to OpenAI's Realtime API, push-to-talk button,
128x64 SH1107 OLED, MAX98357A speaker + SPH0645 mic. Forked from Espressif's
`esp-webrtc-solution`.

Read [docs/architecture.md](docs/architecture.md) before changing signaling, audio,
threading, or the display. The rules below are the ones that have already caused
real breakage — each is here because something shipped broken.

## Hard rules

### 1. `components/` is the real code. `_components_(for_reference)/` is not built.

`CMakeLists.txt` has `list(APPEND EXTRA_COMPONENT_DIRS "../../components")`, which
resolves to `esp-webrtc-solution/components/` — **one level above this project**.
That is a tracked, hand-maintained tree shared by every solution in the repo.

`solutions/openai_demo/_components_(for_reference)/` contains near-identical copies
that are **compiled into nothing**. Editing them looks right and does nothing.

Before editing anything under a `components` path, confirm which tree you are in.

Because `components/` is shared, a change there affects other solutions in the repo.
`components/esp_peer/` is a vendored binary-plus-source component (precompiled
`libpeer_default.a` per chip target) — upgrade it wholesale from the ESP Component
Registry, do not hand-patch it.

### 2. Never block the data channel callback or the WiFi event callback.

`webrtc_data_handler()` runs on the peer connection task, which also carries audio.
Any slow work there (HTTPS, TLS, JPEG decode) starves the audio pipeline and the
decoder audibly loops its last frame. This is what caused the "screeching/cycling
voice" bug during image generation.

Tools must run on their own thread. Pattern in `webrtc.c` (`handle_draw_image`):
spawn via `media_lib_thread_create_from_scheduler()`, answer the tool call
immediately so the model keeps talking, do the work in the background.

Thread affinity is assigned by `thread_scheduler()` in `main.c` **by thread name**:

| Thread | Core | Why |
| --- | --- | --- |
| `pc_task`, `pc_send`, `Adec`, `rec2play` | 1 | audio/WebRTC — keep this core clear |
| `img_gen` | 0 | blocking HTTPS + JPEG decode |
| `printer` | 0 | mDNS scan + IPP upload |
| `tv_ctl` | 0 | mDNS discovery, pairing, two mbedTLS sessions to the TV, multi-second settles |
| `shows` | 0 | web search + vector store uploads for the parent tools |

New blocking tools: add a named entry pinned to **core 0**, priority ≤ 5.

`network_event_handler()` in `main.c` has an explicit "do not block" comment. Only
call non-blocking things there — `oled_display_status()` is safe (bounded 50 ms lock,
no forced redraw); an unbounded LVGL lock plus `lv_refr_now()` is not.

### 3. The display: LVGL owns the screen, images fight it.

`esp_lvgl_port` sets `LV_DISPLAY_RENDER_MODE_FULL` for monochrome
(`esp_lvgl_port_disp.c:362`). **Every LVGL refresh repaints the entire 128x64 from
the LVGL object tree.** Images are blitted straight to the panel with
`esp_lcd_panel_draw_bitmap()`, bypassing LVGL, so LVGL does not know they exist and
the next repaint erases them.

Current resolution: while an image is up, `image_showing` suppresses LVGL repaints
and status changes are recorded in variables only. `oled_display_release_image()`
(called on PTT press, and implicitly by `oled_display_text()`) hands the screen back
and repaints. If you want image + live status simultaneously, the image must become
an LVGL canvas widget — there is no other way with full-refresh mode.

`oled_display_text()` must not call `lv_obj_clean(screen)`. It once did, which
destroyed the status labels. It now updates a persistent `content_label`.

**Do not call `av_render_reset()` to stop audio.** Per `av_render.h` it tears the
stream down and requires `av_render_add_audio_stream()` before anything plays again.
Calling it on `output_audio_buffer.stopped` silently killed all playback after the
first response. To stop model speech, send `response.cancel` instead.

### 4. Status line API (bottom 16px, two independent zones)

Left = conversation state, right = background tools. They never overwrite each other.

```c
oled_display_status("Talking");        // left zone, conversation state
int a = oled_activity_begin("Print");  // right zone, returns id (-1 if full)
oled_activity_end(a);                  // pair it in the same thread
```

4 concurrent slots; extras collapse to `Draw+2`. **Keep names ≤ 7 chars** —
`ACTIVITY_CHARS` is 7 and `oled_activity_begin()` truncates silently, so an
8-character name reaches the panel with its last letter missing.
The state zone widens to the full line when no tool is running, so long boot
messages fit. Truth lives in `state_text` / `activities[]`, not in the labels, so
the line can be repainted after an image releases the screen.

### 5. Long-running tools must refuse to overlap, not cancel

`DrawImage` used to "cancel" a previous run by calling
`esp_http_client_cleanup()` on the handle from the *new* call's task while the
old `img_gen` thread was still parked inside `esp_http_client_read()` on it —
a use-after-free, then a double free when that thread cleaned up too.

`DrawImage`, the printer tools and the TV tools now hold a plain busy flag
(`image_generation_in_progress`, `printer_busy`, `tv_busy`) and refuse a second
call while one is running. For the TV there is a second reason: the play recipe
and the keypress that follows it must run on one connection, so overlapping them
would land the press on whatever the other request just put on screen. **Clear the flag in the worker thread, not on each failure path
inside the work function** — `draw_image_blocking()` has thirteen of them, and
missing one wedges the tool off permanently.

A handle owned by another thread cannot be freed from outside it. If a tool ever
genuinely needs cancelling, it has to cooperate.

### 6. Do not write internal flash while a call is up. Use the SD card.

A flash write disables the cache and halts the other core. With WiFi, I2S and
WebRTC live that is enough to hard-freeze the device — and you get **no panic
output**, because the panic handler deadlocks against whatever `printf` the peer
task was already in the middle of. The tell is the speaker looping the last few
notes: that is the I2S DMA replaying its buffer because the CPU stopped.

This cost hours. The trigger was `nvs_open(..., NVS_READWRITE)` on a namespace
that did not exist yet — opening for write *creates* it, which is a flash write.
Even `NVS_READONLY` only avoids it by accident of there being nothing to write.

Runtime state belongs on the SD card (`/sdcard/...`), not in NVS. NVS is for
things written once at boot, like the WiFi credentials in `network.c`.

`sdcard_init()` (`board.c`) mounts the Freenove board's microSD on GPIO39/38/40
(1-bit SDMMC, clear of the audio and display pins) and **never formats it**.
Every user checks `sdcard_is_mounted()` and degrades gracefully — pulling the
card must not break a feature, only make it slower or use more memory.

**Paths must be 8.3.** `CONFIG_FATFS_LFN_NONE=y`, so eight characters of name and
**three** of extension. `printers.json` cannot be created — `fopen` just returns
NULL with no other symptom. It is `printers.jsn` for that reason; `img0.jpg` is
fine.

### 7. Secrets

`main/settings.h` holds the API key and WiFi credentials and is gitignored
(`**/settings.h`). `main/settings.h.example` is the tracked template.

**`CMakeLists.txt` is tracked and previously carried a hardcoded
`add_compile_definitions(OPENAI_API_KEY=...)` that was pushed to GitHub.** That key
was leaked and has been rotated; the line is now a commented placeholder. Never put
a key there again — `settings.h` is the only place.

## Build

`export.ps1` fails on this machine: it looks for the venv at
`C:\Espressif\python_env\...` but it lives under `C:\Espressif\tools\python_env\...`.
Set the environment explicitly instead:

```powershell
$env:IDF_TOOLS_PATH   = "C:\Espressif\tools"
$env:IDF_PATH         = "C:\Espressif\v5.5\esp-idf"
# optional: only silences a gdbinit-generation warning
$env:ESP_ROM_ELF_DIR  = "C:\Espressif\tools\tools\esp-rom-elfs\20241011"
$py = "C:\Espressif\tools\python_env\idf5.5_py3.11_env\Scripts\python.exe"
$env:PATH = "C:\Espressif\tools\tools\xtensa-esp-elf\esp-14.2.0_20241119\xtensa-esp-elf\bin;$env:PATH"
& $py "$env:IDF_PATH\tools\idf.py" build
```

Ninja and CMake also need to be on `PATH`; they live under
`C:\Espressif\tools\tools\ninja\` and `C:\Espressif\tools\tools\cmake\`.

Target esp32s3. The toolchain occasionally dies with `internal compiler error:
Segmentation fault` on an unrelated IDF file — it is flaky, just rebuild.

Two pre-existing warnings are not yours: `board.c:52` negative shift, and unused
`run_blink_test` in `main.c`.

**When a log looks impossible, check you are running the firmware you just built.**
`Warning: Checksum mismatch between flashed and built applications`, plus an
`App version` / `Compile time` older than your change, means the device is running
stale firmware — several confusing debugging rounds were spent on this.

## OpenAI Realtime API — GA, not beta

The beta endpoints are retired and return 404. Current wiring
(`main/openai_signaling.c`, `main/webrtc.c`):

| | Value |
| --- | --- |
| Mint credential | `POST https://api.openai.com/v1/realtime/client_secrets` |
| SDP exchange | `POST https://api.openai.com/v1/realtime/calls` |
| Model | `gpt-realtime-mini` |

- Request body is wrapped: `{"session": {...}}`, with `"type": "realtime"` required.
- Modalities field is **`output_modalities`**, not `modalities`.
- Voice lives at `audio.output.voice`.
- The ephemeral key is **`value` at the top level** of the response (beta nested it
  under `client_secret`).
- `session.update` needs `session.type` and `output_modalities` too.
- `response.create` must be sent **bare** — `{"type": "response.create"}`. Any
  `response.modalities` is rejected as an unknown parameter.

Reference implementation that actually works against this API:
`C:\DriveD\JavaScript\grand-memoir\app\frontend\web\app\src\hooks\useRealtimeSpeech.tsx`
(raw Realtime protocol over a WebRTC data channel). Note that grand-memoir's *chat*
lane (`RealtimeCoreV2.tsx`, `chatTransport.ts`) is **not** a reference — it POSTs to
its own backend and folds into AWS Bedrock, only borrowing OpenAI's event names.

## Push-to-talk

`PTT_MODE_ON` in `settings.h` selects the mode. It gates both the local audio path
and the session config.

- **PTT (`true`)**: server VAD is disabled (`audio.input.turn_detection: null`) and
  turns are driven manually from the button. AEC off, mic zeroed when not pressed.
- **Hands-free (`false`)**: leaves server VAD at its default. AEC on.

Button edges are detected by `ptt_edge_task` in `media_sys.c` (20 ms poll) — *not*
in the I2S callbacks, which must not send data-channel JSON. Edges emit the
documented sequence:

- press → `input_audio_buffer.clear`, then `response.cancel` **only if a response is
  in flight** (`response_active`). Cancelling with nothing active is an API error and
  was showing up as `ERR: API` on every press.
- release → `input_audio_buffer.commit`, then `response.create`.

`response_active` is tracked from `response.created` / `response.done`.

## Status vocabulary

Boot walks: `Booting → Board OK → Audio init → Console init → WiFi... → Connecting
→ Auth... → Signaling → ICE... → Peer OK → Ready`. Where it stalls is where it broke.

Errors name their stage: `ERR: Audio`, `No WiFi`, `ERR: Open`, `ERR: Start`,
`ERR: Auth` (bad/expired key), `ERR: SDP`, `ERR: Peer` (ICE/DTLS failed),
`ERR: API`, `Disconnected`, `Chan closed`.

Anything failing before `oled_display_init()` cannot display — a blank screen means
early board init or the OLED itself. Serial is the only view there.
