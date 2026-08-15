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
4. Keep the activity name ≤ 7 characters (`ACTIVITY_CHARS`); longer names are truncated silently on the panel.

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

Every Google TV tool is shaped the same way — one required argument each. Where a
tool had nothing meaningful to take, it was folded into a sibling rather than
given a dummy flag: that is why `TvPlayer` takes `pause`/`resume`/`status`
instead of there being a separate `WhatsOn`.

| Tool | Argument | |
| --- | --- | --- |
| `PlayShow` | exact show name | opens it and confirms it is playing |
| `FindShow` | what the child said | searches by description, proposes names |
| `TvPlayer` | pause / resume / status | real transport commands, not button guesses |
| `TvKey` | ok / up / down / left / right / back / home | moving around the screen only |
| `DiscoverTvs` | force_rescan | finds televisions |
| `PairTv` | television name | puts a code on its screen |
| `PairTvCode` | the six characters | finishes pairing |
| `SelectTv` | television name | chooses which one to drive |
| `UnlockParent` | the passphrase | opens the grown-up window |
| `AddShow` | show name | web search, validate, add, index |
| `RemoveShow` | exact show name | takes it off the list |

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
successfully are kept in `/sdcard/printers.jsn` (compact JSON, 5 entries max)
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

## Google TV

Approved cartoons go on the television by voice. Everything runs on the `tv_ctl`
thread (core 0, one at a time via `tv_busy`) except the parent tools, which use
`shows`, and all report back through `tool_report()` — the same path printing and
image generation use.

| File | Role |
| --- | --- |
| `components/atv_remote/atv_remote.c` | Remote v2 (6466): launch and keypresses |
| `components/atv_remote/atv_pair.c` | pairing (6467): identify, code exchange |
| `components/atv_remote/cast_client.c` | Cast (8009): what is playing, pause, resume |
| `components/atv_remote/atv_tls.c` | the TLS all three share |
| `main/tv_ctl.c` | discovery, pairing window, the play recipe, the player |
| `main/tv_devices.c` | televisions we know, keyed on MAC |
| `main/tv_catalog.c` | the approved shows |
| `main/show_finder.c` | web search, for a parent adding a show |
| `main/show_index.c` | the vector store, for a child describing one |
| `main/parent_lock.c` | the grown-up passphrase window |
| `/sdcard/shows.jsn` | the list; written from the seed on first boot |
| `/sdcard/tvs.jsn` | the televisions; written as they are found |
| `main/certs/` | client certificate, one for all TVs, gitignored |

Full protocol findings, including everything that does **not** work, are in
[google-tv-voice-control.md](google-tv-voice-control.md).

### Two channels, because neither is enough alone

The remote protocol on 6466 is effectively **write-only**. Every content-bearing
message in `remotemessage.proto` is outbound; the only inbound ones are configure,
set_active, error, ping, ime_show and start. There is **no playback state at all**
— Home Assistant's own integration, which speaks this exact protocol, documents
its media player as having "assumed playback state since the Android TV Remote API
doesn't provide playback status".

The Cast channel on **8009** does report it, for apps launched natively on the
device rather than cast to it. Measured on the Chromecast with Google TV with
Disney+ open:

```
appId       AndroidNativeApp
displayName Disney+
title       101 Dalmatians (Series)
subtitle    S1:E1 You Slipped a Disk / Chow About That?
playerState PLAYING   currentTime 870.288 / 1381   supportedMediaCommands 79
```

So: **launch on 6466, confirm on 8009.** `PlayShow` opens the deep link, then
watches the Cast channel until the television says it is really playing, pressing
OK itself when the app stops on its details page. The child is no longer the
sensor, and `TvPlayer` pauses with a real transport command instead of guessing a
button.

Two conditions gate that OK press, and both are safety rather than tidiness:

- **Only while the show's own service is in front.** If the deep link did not take,
  the TV is on its launcher, and OK there opens whatever the home row has focused
  — which on a Google TV includes YouTube. Blind presses would break the one
  guarantee that is meant to be structural rather than prompted.
- **Only a new media session counts as started.** The session of whatever was on
  before outlives the HOME press by seconds, so `PLAYING` alone would let an
  unrelated film be reported as the requested one. `PlayShow` samples the session
  id before launching and requires a different one after.

Cast has **no authentication**: no client certificate, no pairing, and the server
certificate is unverified. Anything on the LAN can read playback state and press
pause. That is how the television behaves, not a shortcut — which is why launching
still goes through the paired channel, and why nothing on this channel can decide
what plays.

**The whole recipe must run inside one connection.** HOME, wait 5 s, launch the
deep link, wait 12 s. Early attempts used a fresh connection per step and failed
every time: the TV drifts back to its launcher within seconds, so the keypress
landed on the home screen instead of in the app. This is also why `TvKey` refuses
to press anything on a session it had to reopen — OK on the launcher home row
opens whatever happens to be focused. The settle times are measured minimums with
headroom; shortening them is how presses start landing on the wrong screen.

**The transport is raw mbedTLS, not `esp_tls`.** The TV presents a self-signed
certificate. `esp_tls` in IDF v5.x refuses to connect without a CA unless
`CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY` is set, and that flag is **global** — it
would also disable verification on the OpenAI HTTPS calls. Owning the mbedTLS
config keeps `MBEDTLS_SSL_VERIFY_NONE` scoped to this one socket. Our client
certificate is what authenticates this end, and it only works on TVs it was
paired with, so an unverified server certificate grants nobody anything.

**Read and write timeouts are asymmetric on purpose.** `mbedtls_net_connect`
leaves the socket blocking, and `net_would_block()` returns 0 for blocking
sockets, so lwIP's `EWOULDBLOCK`-on-timeout surfaces as a hard
`MBEDTLS_ERR_NET_RECV_FAILED`. `SO_RCVTIMEO` therefore makes every slow handshake
flight or split TLS record fatal — read timeouts must come from
`mbedtls_ssl_conf_read_timeout` plus a `mbedtls_net_recv_timeout` bio, which
yield a retryable `MBEDTLS_ERR_SSL_TIMEOUT`. `SO_SNDTIMEO` is the opposite case
and is used: a stalled write *should* fail, because a partial write desynchronises
the TV's varint framer for the rest of the connection.

Both are also load-bearing for teardown. `atv_close()` performs a real join on an
event group and, if the task will not exit, **leaks deliberately rather than
freeing memory a live task is reading**. A `_Static_assert` ties the join window
to the read and send timeouts so the constants cannot be retuned into a leak.

**Connect is bounded by hand.** `mbedtls_net_connect` blocks with no timeout, and
this project sets `CONFIG_LWIP_TCP_SYNMAXRTX=12` (lwIP's default is 6) against a
backoff table that left-shifts the RTO — so connecting to a TV that is switched
off parks the thread for minutes. `connect_bounded()` does a non-blocking connect
plus `select()` with a 5 s budget per address, then restores blocking
mode. A child asking for a cartoon with the TV unplugged is ordinary, not exotic.

**No television is configured anywhere.** They are found over mDNS
(`_androidtvremote2._tcp`) and paired on the device: a grown-up says "find the
TV", the television shows a six-character code, and they read it out. That is
only possible because the device has the Realtime model — the code arrives by
voice, so one button is no obstacle. `mdns_init()` returns `ESP_OK` when it is
already running, so `tv_ctl.c` stays independent of `printer_manager_init()`.

**MAC is the key, not the name.** `atv_identify()` reads both out of the
television's own certificate on port 6467, without pairing and without putting
anything on screen. The friendly name is editable in the TV's settings, so a list
keyed on it orphans the day someone renames the television. `/sdcard/tvs.jsn`
holds MAC, name and last address.

**Being listed is not being paired.** Nothing records pairing state, because only
the television knows it, and it answers in one second by accepting or rejecting
our certificate during the TLS handshake. `ESP_ERR_INVALID_STATE` (fatal alert →
not paired) and `ESP_ERR_NOT_FOUND` (unreachable, asleep, or moved) get opposite
responses: one asks a grown-up to pair, the other rescans and offers to retry.
Only `MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE` means "not paired" — a TV in standby
accepts TCP and then resets, and calling that "not paired" sends a parent to
re-pair a television that is merely asleep.

**The pairing window is owned by the main loop.** Nothing in the polo protocol
polls the connection, so an abandoned code would hold a socket and its TLS buffers
until reboot. `tv_ctl_tick()` runs from the existing 2 s loop and expires it after
three minutes. It takes the lock with a zero timeout, because a launch holds that
lock for twenty seconds and the main loop must never wait on it.

**The catalogue is data on the SD card.** `tv_catalog_init()` reads
`/sdcard/shows.jsn` at boot, and writes the built-in seed there when no file
exists. With no card there are no approved shows and no television tools are
registered at all, so the model is never told the television exists.

### Finding a show, and adding one

A six-year-old asks for "the one with the balloons", not a title. Names alone
cannot match that, and past about a hundred shows the list cannot be put in front
of the model either. So each show is also held in an OpenAI vector store with a
synopsis and keywords, and `FindShow` searches it by meaning.

Measured against the real 16 Disney+ entries, asking the way a child does:

| Query | Top result | Score |
| --- | --- | --- |
| "the one with a talking house" | Mickey Mouse Funhouse | 0.946 |
| "a sea monster boy in italy" | Luca | 0.925 |
| "the one where they fix toys" | Doc McStuffins | 0.861 |
| "the friendly vampire girl" | Vampirina | 0.823 |
| "cats that sing in paris" | The Aristocats | 0.803 |
| "a show about wolfs" | — | nothing above threshold |
| "something about dinosaurs and lasers" | — | nothing above threshold |

Eight of nine queries with an expected answer hit. `SEARCH_MIN_SCORE` sits at 0.30
in the gap between real matches (0.48–0.95) and nothing-to-match (0.15 at best),
and anything below it is reported honestly as "we do not have one like that"
rather than rounded up to a near miss. It is applied twice on purpose — as
`ranking_options.score_threshold` so the server never sends weak matches, and
again on arrival, because that number decides what a child is told and should not
depend on a parameter being honoured.

The one miss was "the blue dog one", which returned Bluey Minisodes and left Bluey
itself at 0.29. That is query terseness rather than an index fault — "a show about
a blue puppy" scores 0.862 for Bluey. Lowering the threshold to catch it pulls in
"Bear in the Big Blue House" at 0.32, which is worse, so the threshold stays and
`FindShow` tells the model its results are suggestions that the startup show list
may override.

`rewrite_query` is **off**, having been measured rather than assumed: against this
catalogue it returned the query unchanged in three cases out of four, and the one
time it did rewrite ("a show about a blue puppy" → "TV show about a blue puppy")
the best match scored *lower* — 0.827 against 0.862.

**Descriptions are written to be searched, not read.** Each entry carries a long
descriptive paragraph — characters and what they are, settings, recurring objects
and vehicles, what happens in an episode, the mood — plus 25–40 concrete-noun
tags. A file may exceed the 800-token chunk size and be split; that is fine and
even helpful, because each chunk is matched independently while **all chunks of
one file come back as a single result** with the chunks in its `content` array.
So a long description costs nothing in result slots. The per-file ceiling is
512 MB / 5M tokens, nowhere near reachable here.

Because a split entry's name appears only in its first chunk, and `content` holds
whichever chunks matched, **`attributes.name` is the identifier** — the first line
of the text is only a fallback for short single-chunk entries.

### The index keeps itself in step

`show_index_tick()` runs from the main loop. It asks the vector store what it
already holds (`GET /v1/vector_stores/{id}/files`, whose entries carry
`attributes.name`), diffs that against the catalogue, and uploads whatever is
missing. Nothing is reported to the model — it is housekeeping, and narrating it
to a child waiting for a cartoon helps nobody.

Asking the store rather than trusting the `fid` recorded in `shows.jsn` is what
makes it self-repairing: a store emptied by hand, a card moved between devices, or
an upload that failed half way all get corrected on the next run. When nothing is
missing it costs one request. First attempt is 20 s after boot, retried every five
minutes until it succeeds, and re-armed when an add could not index directly.

**Search only ever proposes names.** Whatever comes back still has to survive
`tv_catalog_find()`, which is exact-match and is the enforcement point — so a
stale or wrong entry in the index can waste a turn but can never play something
unapproved.

`AddShow` is the parent path. The Realtime model cannot search the web (that API
takes only `function` and `mcp` tools), so `show_finder.c` asks the Responses API,
which has a hosted `web_search`, for the deep link plus a synopsis and tags.

What comes back is a suggestion, never an instruction, and it passes three gates
before it is kept:

1. **The service must be enabled** — one of `tv_app_t`, and switched on (below).
2. **`tv_url_valid_for_app()`** — host *and* path shape. A hallucinated YouTube
   link, or a Disney+ link pointing at the home page, dies here. The same check
   runs on every entry loaded from the SD card, so hand-editing cannot smuggle
   one in either.
3. **It is played on the television** — `tv_ctl_verify()` runs the full recipe and
   reads back what the Cast channel says is playing. `tv_titles_match()` compares
   that to the name the parent asked for.

Gate 3 is the only one that can catch the interesting failure: a link with the
right host and the right shape but a wrong id. It opens fine, it plays a real
title, and the title is not the one anyone asked for. Nothing short of playing it
can see that. The cost is that `AddShow` takes over the television for a minute
or two, which is acceptable for something a parent does deliberately and watches
happen.

`tv_titles_match()` is deliberately looser than `tv_catalog_find()` — containment
after normalisation, because a TV reports "101 Dalmatians (Series)" for a show
catalogued as "101 Dalmatians". It only ever confirms a link the parent already
named, so a near miss costs a retry, while the case that matters has no overlap
at all.

### Services are enabled one at a time, after proving them

`TV_ENABLE_DISNEY` / `_NETFLIX` / `_PRIME` / `_HULU` in `tv_ctl.h`. Only Disney+
is on, because only Disney+ has been opened on real hardware and seen to play. The
other three follow current provider documentation, which is not the same thing —
and a link form that is merely documented fails in front of a child, who has no
patience for it and no way around it.

Turning one on is the **last** step of verifying it, not the first.

Shows on a disabled service stay in `shows.jsn` and are skipped at load, so
enabling a service later brings its shows back with nothing to re-enter. That is
why the seed is written to the card in full and filtered afterwards: writing the
filtered list would lose them permanently, since the file exists from then on.

Of the 36 seeded shows, 16 are on Disney+ and load today; 20 are dormant.

`AddShow` and `RemoveShow` need `UnlockParent` first — a passphrase from
`settings.h`, normalised for speech, five wrong guesses buying a five minute
lockout, and a five minute window that `parent_lock_tick()` closes. It is a lock
on a cupboard door, not a secret: it is spoken aloud in a room with children in
it. What it cannot do matters more than what it can — no phrase reaches a service
outside the compiled four, so none of it makes YouTube playable.

A file that exists but cannot be read — a hand-edited typo, or one larger than
the read buffer — is **never overwritten**; the seed runs in memory until it is
fixed. `stat()` distinguishes that from an absent file, because
`sdcard_read_file()` returns -1 for both.

**`.jsn`, not `.json`.** `CONFIG_FATFS_LFN_NONE=y`, so the card is 8.3 only and a
four-character extension cannot be opened *or created* — `fopen()` just fails,
with no hint as to why. `sdcard.h` documents this, and `printers.jsn` follows the
same rule. Switching to `CONFIG_FATFS_LFN_HEAP` would allow normal names at the
cost of a little RAM per open file.

Formatted rather than compact JSON, because unlike `printers.jsn` a person is
expected to open it. Services are words (`"disney"`, `"netflix"`) so no lookup
table is needed to hand-edit an entry, and a malformed entry is skipped with its
name logged rather than failing the file: one bad line costs that show, not every
show, and never overwrites what is on the card.

It must load **before** `network_init()`. That call returns as soon as
`esp_wifi_start()` is issued, and association then reaches `build_classes()`,
which bakes the show names into the tool description; `build_once` latches, so
losing that race would advertise an empty list for the entire session.

**The catalogue is exact-match, and that is the enforcement point.** The model
picks a name from a list built into its tool description; `tv_catalog_find()`
normalises case, punctuation, `&` as "and" and a leading "the", then requires an
exact hit. Nothing looser survived review: prefix matching sent "Hilda and the
Mountain King" — a film that is not on the list — to the series "Hilda", and
tolerating a trailing plural sent "Lucas" to Pixar's "Luca". A miss costs one
turn in which the model offers alternatives; a false positive plays the wrong
thing to a child. **"No YouTube" is structural**: the provider list is a
compile-time array no voice command can reach, and the only thing `PlayShow` can
emit is a catalogue entry.

**Deep-link formats are per-provider and one of them is a trap.** Disney+ uses
`/browse/entity-<uuid>`; the older `/series/<slug>/<id>` form returns **error 41**,
which reads like a rights problem and is not. Netflix uses `/title/<id>`. Prime
has no series-level link at all — every ASIN is one season. In-app search links,
IME typing, `intent://` and `android-app://` URIs were all measured as dead ends;
do not re-litigate them without reading section 10 of the protocol doc.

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
8. TV says "did not answer" → check `ATV` log lines. A TLS failure right after
   `connecting to` is usually the client certificate no longer being paired
   (TV factory reset, or revoked under *Settings → Remotes & Accessories*).
9. Disney+ **error 41** on screen → the deep link uses the legacy
   `/series/<slug>/<id>` form. It is not a rights problem. Use
   `/browse/entity-<uuid>`.
10. The show opens but never plays → `PlayShow` presses OK itself, but only while
    the show's own service is in front. Check the `CAST` log: no `displayName`
    match means the deep link did not take (app not installed, not signed in, or
    a stale entity id), and nothing is pressed on purpose.
