# Architecture and subsystem notes

Companion to [../CLAUDE.md](../CLAUDE.md). That file is the short list of rules;
this one explains the machinery behind them.

## Where the code lives

| Path | Built? | Notes |
| --- | --- | --- |
| `solutions/openai_demo/main/` | yes | app code |
| `esp-webrtc-solution/components/` | yes | shared components, via `EXTRA_COMPONENT_DIRS "../../components"` |
| `solutions/openai_demo/managed_components/` | yes | fetched by the IDF Component Manager from `main/idf_component.yml`; gitignored, regenerated |
| `solutions/openai_demo/_components_(for_reference)/` | **no** | inert copies, easy to edit by mistake |

`components/` is a sibling of `solutions/`, shared by every example in the repo.
It is tracked by git and hand-maintained — nothing regenerates it, and edits there
are visible to other solutions.

### esp_peer is vendored, partly binary

`components/esp_peer/` ships headers + some source + a precompiled
`libs/<target>/libpeer_default.a` per chip. The ICE agent itself is inside that
archive, so ICE behavior cannot be patched from this repo.

Upgraded 2026-08-08 from **v1.2.2 → v1.5.3**. The reason matters: **v1.5.0 added
TCP and TURNS support to the agent.** OpenAI's Realtime relay offers both UDP:3478
and TCP:443 candidates; browsers fall back to TCP:443 when UDP is filtered, which is
common. v1.2.2 had no ICE-TCP at all, so it formed only the 3 UDP candidate pairs,
retried, and ended in `ESP_PEER_STATE_CONNECT_FAILED` (state 7) on a network where a
browser connected fine.

To upgrade: fetch into a scratch IDF project with an `idf_component.yml` requiring
`espressif/esp_peer`, then copy `include/ src/ libs/ examples/` and the root files
over the vendored tree. Diff the public headers first — the v1.2.2 → v1.5.3 jump
added only new optional APIs (RTP transformer, `esp_peer_get_paired_addr`,
`esp_peer_pre_generate_cert`) and removed nothing.

## Signaling and the Realtime protocol

`main/openai_signaling.c` implements `esp_peer_signaling_impl_t`:

1. `openai_signaling_start()` → `POST /v1/realtime/client_secrets` with
   `{"session": {type, model, output_modalities, audio:{...}}}`, parses `value` from
   the response as the ephemeral key.
2. `openai_signaling_send_msg()` on `ESP_PEER_SIGNALING_MSG_SDP` → `POST
   /v1/realtime/calls` with `Content-Type: application/sdp` and the ephemeral key as
   bearer, returning the SDP answer.

Session config for a session is fixed at step 1. `session.update` over the data
channel (`send_function_desc()` in `webrtc.c`) can refine it later, and must repeat
`session.type` and `output_modalities`.

### Beta → GA differences that bit us

| Concern | Beta (retired, 404s) | GA |
| --- | --- | --- |
| Mint credential | `POST /v1/realtime/sessions` | `POST /v1/realtime/client_secrets` |
| SDP exchange | `POST /v1/realtime?model=...` | `POST /v1/realtime/calls` |
| Body shape | flat | `{"session": {...}}`, `type` required |
| Modalities | `modalities` | `output_modalities` |
| Voice | `voice` | `audio.output.voice` |
| Key in response | `client_secret.value` | `value` (top level) |
| `response.create` | accepted a `response` override | must be bare |

Espressif made the same migration upstream in commit `560e139`
("feat(openai_demo): migrate Realtime signaling to GA", 2026-05-27). That commit also
rewrote `https_client.c` with manual redirect handling and larger buffers; **we did
not take that part** — it was not needed, and the auth failure that motivated looking
at it turned out to be a revoked API key.

### HTTP client quirk

ESP-IDF's `esp_http_client` aborts with `ESP_ERR_NOT_SUPPORTED` and logs
`This authentication method is not supported: Bearer realm="OpenAI API"` when the
server returns 401. It only auto-negotiates Basic/Digest, so a Bearer challenge kills
the request instead of surfacing the 401 body. **That error means "your key was
rejected", not "the code is wrong".**

## Audio pipeline

`main/media_sys.c` builds capture and render around custom I2S data interfaces
(`custom_mic_read` / `custom_speaker_write`) wrapping a dummy codec, since the
MAX98357A and SPH0645 need no I2C control.

- SPH0645 delivers 32-bit frames; the mic path takes `sample32 >> 14` and clamps.
- **PTT mode**: single channel, AEC disabled, and when the button is up the mic path
  writes zeros — it keeps streaming silence rather than stopping. The speaker path
  writes silence while the button is down (half duplex).
- **Hands-free mode**: 2-channel interleaved (mic + speaker reference) for AEC.

Because the mic never stops streaming, server VAD *appears* to work in PTT mode even
with no explicit config — it simply never hears anything outside a press. That
accident is why PTT worked before `turn_detection` was ever set, and why it also
occasionally responded to room noise or speaker bleed ("talking to itself").

### Threading

`thread_scheduler()` in `main.c` assigns stack/priority/core **by thread name**.
Audio and WebRTC live on core 1. Anything blocking belongs on core 0.

The data channel callback chain is
`webrtc_data_handler() → process_json() → match_and_execute() → attr->control()`,
all synchronous on the peer task. A tool that blocks there blocks audio.

`handle_draw_image()` is the reference async tool:

```c
static int handle_draw_image(attribute_t *attr)
{
    char *prompt = strdup(attr->s_value);
    media_lib_thread_create_from_scheduler(&thread, "img_gen", image_gen_thread, prompt);
    set_function_output("Image generation started, ...");  // answer now
    return 0;
}
```

The thread owns the copied prompt, brackets the work with
`oled_activity_begin/end("Draw")`, and calls `media_lib_thread_destroy(NULL)` on exit.
`draw_image_blocking()` only reads `attr->s_value`, so the thread rebuilds a stack
`attribute_t` rather than keeping the original alive.

Answering the tool call immediately matters: the model keeps speaking instead of
stalling mid-sentence waiting on a multi-second image fetch.

## Display

SH1107 128x64 mono over I2C, driven through `esp_lcd` + LVGL (`esp_lvgl_port`).

Layout: content = top 48px, status = bottom 16px (`CONTENT_H` / `STATUS_H`).

Three persistent LVGL labels created once at init:

- `content_label` — top area, updated by `oled_display_text()`
- `state_label` — status left zone, conversation state
- `activity_label` — status right zone, running tools, right-aligned

Both status labels have opaque black backgrounds. `render_status_locked()` paints
both zones from `state_text` / `activities[]`; callers hold the LVGL lock.
`refresh_status()` wraps it with a **bounded** 50 ms lock and no `lv_refr_now()`,
so it is safe from callbacks that must not block.

### Why images and LVGL conflict

`esp_lvgl_port_disp.c:362` uses `LV_DISPLAY_RENDER_MODE_FULL` for monochrome
displays: any refresh redraws the whole screen from the object tree. Direct
`esp_lcd_panel_draw_bitmap()` output is therefore erased by the next LVGL repaint.

Current behavior: `image_showing` blocks repaints while an image is up; status
changes still update the variables, so nothing is lost, just deferred.
`oled_display_release_image()` clears the flag, repaints, and invalidates the screen.

The full fix, if ever needed, is an LVGL canvas widget (`LV_COLOR_FORMAT_I1`) holding
the image so it participates in the object tree — at the cost of fitting the image
into the 48px content area.

### Failure modes already hit

- `lv_obj_clean(screen)` inside `oled_display_text()` destroyed the status labels.
- `av_render_reset()` on `output_audio_buffer.stopped` killed playback permanently:
  it stops the stream and requires `av_render_add_audio_stream()` to resume. Since
  that event fires at the end of *every* response, only the first reply ever played.

## Push-to-talk turn taking

OpenAI documents PTT as a first-class pattern: disable VAD, gate audio in the app,
and drive turns manually. Sessions default to **VAD enabled**, so it must be turned
off explicitly.

`ptt_edge_task` (`media_sys.c`, 20 ms poll, started from `init_ptt_button()`) watches
`read_ptt_button_state()` and calls into `webrtc.c`. It exists because the I2S
callbacks must not send data-channel JSON.

| Edge | Events |
| --- | --- |
| press | `input_audio_buffer.clear`, then `response.cancel` if `response_active` |
| release | `input_audio_buffer.commit`, then `response.create` |

`response.cancel` with no response in flight is an API error — that was the `ERR: API`
on every button press. `response_active` is set on `response.created` and cleared on
`response.done`, and cleared again when a cancel is sent.

`response.cancel` on press is also the correct barge-in: it stops model speech at the
source, which is the right way to handle the model interrupting itself for a tool
call — not resetting the local render pipeline.

## Adding a tool

1. Register it in `build_classes()` in `webrtc.c` with its attributes.
2. If it does **anything** blocking (network, decode, slow I/O):
   - spawn a named thread via `media_lib_thread_create_from_scheduler()`
   - add that name to `thread_scheduler()` in `main.c` pinned to **core 0**, priority ≤ 5
   - answer the tool call immediately with `set_function_output()`
   - copy any strings you need — the `attribute_t` does not outlive the callback
3. Bracket the work with `oled_activity_begin("Name")` / `oled_activity_end(id)` in
   the same thread so a failure path cannot leak the slot.
4. Keep the activity name ≤ 9 characters.

**A handler answers with `set_function_output()` and nothing else.** `process_json()`
already sends the `function_call_output` and then one `response.create`. A handler
that also asks for a response produces two, and the API rejects the second with
`conversation_already_has_active_response` — the model's reply dies mid-turn.
`DisplayText` did exactly this until it was fixed, and the old `send_response()`
helper was deleted rather than left around to be reused.

Work that finishes after the handler returns reports with `tool_report()`, which
is guarded by `response_active` for the same reason.

**A control callback only fires when its own key is present in the arguments**, and
it is handed only that one attribute — never its siblings. So a tool whose
arguments are all optional can match its class and then silently do nothing, and a
tool cannot read two arguments together. Both printer tools are shaped around
this: `DiscoverPrinters` marks its only argument `required` even though it has a
sensible default, and printing takes its image from the `DrawImage` cache rather
than as a second argument.

Planned tools: Google TV remote (see
[google-tv-voice-control.md](google-tv-voice-control.md)).

## Printing

`DiscoverPrinters` and `PrintToPrinter` (`webrtc.c`) print the picture `DrawImage`
last generated, on an IPP / AirPrint printer found on the LAN. Both run on the
`printer` thread (core 0, one at a time via `printer_busy`) and report back through
`tool_report()`, the same durable-system-item path image generation uses.

| File | Role |
| --- | --- |
| `main/ipp_client.c` | builds the IPP requests, POSTs them with `esp_http_client` |
| `main/printer_manager.c` | mDNS discovery, the NVS shortlist, id → printer |
| `main/sdcard.c` | mounts the microSD card used to stage images |

**Why IPP is hand-rolled.** There is no embeddable IPP library for ESP-IDF — the
ESP Component Registry has none, and CUPS `libcups` / ChromiumOS `libipp` are
desktop-sized with POSIX build dependencies. Only two operations are needed and
each is a short binary header in front of an HTTP POST, so `ipp_client.c` writes
them directly. The wire format is in the file header; it was validated against the
real printer before any firmware was written.

**JPEG goes to the printer unmodified.** An HP Smart Tank Plus 650 reports
`image/jpeg` in `document-format-supported`, so no rasterizing is needed. This is
why `draw_image_blocking()` no longer frees the downloaded JPEG: the OLED gets a
128x64 monochrome reduction, the printer gets the original 1536x1024 bytes.

**The image is staged on the SD card, not in RAM.** `cache_generated_jpeg()`
writes it to `/sdcard/img0.jpg` / `img1.jpg` and `ipp_print_jpeg_file()` streams
it back out a chunk at a time, so a print costs a 4 KB staging buffer instead of
the image's own size twice over (cache plus a copy). It alternates between two
filenames so a `DrawImage` finishing mid-print cannot overwrite the file being
streamed.

With no card inserted the JPEG stays in a mutex-owned PSRAM buffer and
`ipp_print_jpeg()` sends it from memory — same behaviour, higher watermark. The
mutex matters either way because `img_gen` writes this state and `printer` reads
it.

**Discovery prefers memory over scanning.** Printers that have printed
successfully are kept in `/sdcard/printers.json` (compact JSON, 5 entries max)
and returned without any mDNS wait. Everything offered to the model is first
probed with a real `Get-Printer-Attributes` request — an mDNS record outlives a
printer being switched off, so answering is the only proof it is there. When no
shortlisted printer answers, discovery falls back to a full scan, which is also
what recovers a printer that moved to a new DHCP address.

**The shortlist is on the SD card and not in NVS, deliberately.** Writing internal
flash disables the cache and halts the other core. `nvs_open(..., NVS_READWRITE)`
on a namespace that does not exist yet *creates* it — a flash write — and doing
that mid-conversation with WiFi and I2S live hard-froze the device: no panic
output (the handler deadlocked against a `printf` already in progress on the peer
task) and the I2S DMA looping the last audio buffer, which is what "cycling the
last few notes" sounds like. An SD write is an ordinary peripheral transfer with
no cache side effect. **Do not put runtime writes on internal flash while a call
is up.** With no card the shortlist simply is not kept and every request rescans.

Probe and print use different timeouts (2 s vs 30 s) on purpose: probes run in a
loop over every candidate and a switched-off printer costs the full timeout each
time, while printing has to upload the whole image.

## Debugging checklist

1. **Is the flashed firmware yours?** Checksum mismatch warning or an old
   `Compile time` means no.
2. **Where did the status line stop?** That is the stage that failed.
3. `ERR: Auth` / `Bearer realm` → the API key, not the code.
4. HTTP 404 on signaling → beta endpoint, i.e. pre-GA firmware.
5. `PeerConnectionState: 7` (`CONNECT_FAILED`) → ICE. Check candidate pairs in the
   log: only UDP pairs forming on a network that blocks UDP means TCP fallback is
   missing (esp_peer < v1.5.0).
6. Choppy/looping audio during a tool → something blocking the peer task.
7. Display blank after boot → failed before `oled_display_init()`; use serial.
