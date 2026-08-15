# Voice-controlled Google TV — design, verified against real hardware

Scope: **Android TV Remote protocol v2** to the TVs, **OpenAI Realtime** for conversation,
**ESP32-S3 + OLED + one PTT button** as the device. Approved cartoons only, no YouTube.

## Status

**Implemented and building** as of 2026-08-09. See
[architecture.md](architecture.md) for how it fits the rest of the firmware; this
document is the protocol record, including the dead ends, and is what to read
before changing the recipe or the link formats.

| Piece | Where |
| --- | --- |
| Protocol client | `components/atv_remote/` |
| Recipe, mDNS lookup, session reuse | `main/tv_ctl.c` |
| Cast channel — what is playing | `components/atv_remote/src/cast_client.c` |
| Pairing on the device | `components/atv_remote/src/atv_pair.c`, `atv_polo.c` |
| Approved shows (36 seeded, 16 active) | `/sdcard/shows.jsn`, seeded from `main/tv_catalog.c`, curated in [approved-shows.md](approved-shows.md) |
| Adding and searching shows | `main/show_finder.c`, `main/show_index.c` |
| Tools | `main/webrtc.c`, threads `tv_ctl` and `shows` |

Differences from the plan below, all deliberate:

- **Recipe B (Assistant voice) is not built.** It works — it is recorded in §1
  because it was measured — but the deep-link path is deterministic and needs no
  TTS, so it is the one in the firmware.
- **No television is configured anywhere.** They are found over mDNS
  (`_androidtvremote2._tcp`), identified from their own certificates, and paired
  on the device — §8 below. `/sdcard/tvs.jsn` remembers them by MAC. Any number
  can be paired; `SelectTv` chooses between them.
- **The catalogue is data on the SD card**, seeded from firmware on first boot,
  so a show is added by voice or by editing `shows.jsn`, not by rebuilding. No
  card means no approved shows and no television tools.
- **Playback state comes from the Cast channel**, not from the remote protocol —
  §10. This is what removed the "ask the child what is on screen" step the plan
  below assumes throughout.
- **List editing is built, including launch-and-confirm (§4.2).** `AddShow`
  resolves the deep link with a hosted web search, then **plays it on the
  television and checks the title the Cast channel reports** before keeping it.
  `RemoveShow` takes one off; both sit behind `UnlockParent` and the passphrase in
  `settings.h`. `FindShow` searches an OpenAI vector store by description. The
  request queue (§6) is still unbuilt.
- **Only Disney+ is switched on.** `TV_ENABLE_*` in `tv_ctl.h`. Disney+ is the
  only form opened on hardware and seen to play; Netflix, Prime and Hulu follow
  current provider documentation and are **unverified**, so they are compiled out.
  Their shows stay in `shows.jsn` and are skipped at load, so enabling one later
  costs a rebuild and nothing else. Enable a service only after proving its link
  form end to end.

Everything below marked ✅/❌ was measured on a **Chromecast with Google TV**
(`sw 6.9.906821247`, `192.168.0.187`) on 2026-08-08, not inferred from documentation.

---

## 1. The two proven recipes

Both end in the show actually playing. Both were run end to end and confirmed on screen.

### Recipe A — deep link (deterministic, 1 press)

```
KEYCODE_HOME
  ↓  wait 5 s
launch  https://www.disneyplus.com/browse/entity-<uuid>
  ↓  wait 12 s          → Disney+ opens on the title page, "Continue" focused
KEYCODE_DPAD_CENTER
  ↓                      → PLAYING
```

### Recipe B — Assistant voice (no IDs at all, 2 presses)

```
KEYCODE_HOME
  ↓  wait 8 s
start_voice()  → stream 8 kHz PCM: "play Mickey Mouse Clubhouse on Disney Plus"
  ↓  wait 14 s          → Google TV's own entity page, "Watch on Disney+" focused
KEYCODE_DPAD_CENTER
  ↓  wait 10 s          → Disney+ title page, "Play" focused
KEYCODE_DPAD_CENTER
  ↓                      → PLAYING
```

**The single most important implementation detail: both recipes must run inside ONE
connection.** Early attempts failed purely because each step used a fresh connection and the
TV had drifted back to the launcher by the time the keypress arrived. The keypress was landing
on the home screen.

### Which to use

Recipe B is the product default — it needs **only the show's name**, works identically across
Netflix / Disney+ / Prime / Hulu, and pinning `"on <service>"` in the phrase both selects the
provider and keeps Assistant away from YouTube.

Recipe A is faster and fully deterministic (no Assistant in the loop), so use it whenever the
entity URL is known. Treat the URL as a **cache populated when a parent adds a show**, never as
something a human maintains.

---

## 2. What was measured

### Works ✅

| | Detail |
|---|---|
| Pairing off-device | 6-char hex code (**not** 6 digits) shown on TV; cert reusable, same cert pairs with both TVs |
| `async_get_name_and_mac` | requires auth — returns `Chromecast` / `DC:E5:5B:9F:E8:AB` |
| App launch by https link | Netflix, Disney+, Hulu, Prime all opened |
| Key injection | `HOME`, `DPAD_CENTER` all confirmed working |
| Voice channel | `start_voice()` → session id, 8 kHz PCM accepted, Assistant understood synthesized speech |
| Title deep link | with the **correct** URL form — opens the right title page |
| State readback | `is_on`, `current_app`, `device_info` all reported |

### Doesn't work ❌

| | Detail |
|---|---|
| Disney+ search links | `/search` opens, but **`?q=` is dropped** — empty search box |
| Netflix search links | `https://netflix.com/search…` rejected outright (no-op) |
| `send_text` / IME | Disney+ never opens an IME session — `ime_counter`/`field_counter` stayed **0** through 10 s of polling. Typing wrote junk (a stray `a`) against counter 0 |
| Keycode typing into app search | Disney+ search is an on-screen letter grid, not a text field — nothing landed |
| `intent://…#Intent;…` | no-op. No `GLOBAL_SEARCH`, no `ASSIST` |
| `android-app://{pkg}/{scheme}/{path}` | **no-op** — despite being Google's documented Media Actions format |
| `?autoplay=true` | **no-op** on Disney+ — documented, but the app ignores it |
| Volume via protocol | reports `level 0 / max 0` → volume rides CEC, not this protocol |
| `com.amazon.amazonvideo.livingroom` | bounced to Play Store; the Prime **https** link opened the app fine |

### The error-41 red herring

`https://www.disneyplus.com/series/bluey/7EPWKMkKuJZE` returned **Disney+ error 41**
(rights/availability). That was a stale URL *format*, not a rights problem. The current form is:

```
https://www.disneyplus.com/browse/entity-<uuid>
```

Once switched to `/browse/entity-…`, the same mechanism worked first time. Any catalogue entry
using the old `/series/<slug>/<id>` shape is dead.

---

## 3. Firmware implications — all learned the hard way

1. **One session per user action.** Connect, do the whole sequence, then keep the socket briefly.
   Never reconnect mid-recipe.
2. **~6 s warm-up after connect** before the first command, or it gets dropped.
3. **The voice handshake needs retrying.** `start_voice()` timed out on the first attempt in *both*
   runs and succeeded on the second. Retry 3–4 times with ~5 s between.
4. **`current_app` is a lagging hint, not a state feed.** It reported `launcherx` while Disney+ was
   demonstrably on screen, and needed ~8 s to settle after a real transition. Never gate the
   sequence on it — use fixed delays and verify with the human.
5. **The TV drifts back to the launcher on its own.** Any plan that leaves the TV parked somewhere
   and returns later will fail.
6. **Timings that worked:** 5 s after HOME, 12 s after a deep link, 14 s after speech, 8–10 s
   between the two presses in Recipe B. Treat as minimums.
7. **Netflix shows the profile picker on every launch**; Disney+ never did. Netflix needs an extra
   press, position unverified.

### TTS for Recipe B

The voice channel needs **16-bit mono 8 kHz PCM**, chunks ≥ 8 KB (smaller are zero-padded), fed at
roughly real time, with trailing silence so Assistant detects end-of-speech.

On device: `POST /v1/audio/speech` with `response_format: pcm` returns 24 kHz mono — decimate 3:1
to 8 kHz. The project already does authenticated HTTPS POSTs to OpenAI for image generation, so
this is the same pattern. Don't cache the audio: ~3 s of 8 kHz 16-bit is ~48 KB, and the partition
table only has a 3 MB app slot in 4 MB flash.

---

## 4. What this means for the product

Recipe A is the build path. Recipe B is recorded above because it was measured and works, but it
is **not being built** — reaching the media screen is done by deep link, and getting from there to
playing is done by the model asking the child what they see (§4.3).

The stored entry:

```c
typedef struct {
    char     name[40];        /* "Mickey Mouse Clubhouse" — the key, matched loosely */
    char     short_name[17];  /* OLED budget, see §6                                 */
    uint8_t  app;             /* index into the compiled-in provider whitelist       */
    char     url[160];        /* https://www.disneyplus.com/browse/entity-<uuid>     */
    uint16_t play_count;
} show_t;
```

### 4.1 Where the URL comes from — `find_show_url`

A human never types a URL, and the model is never trusted to recall one. Entity UUIDs are opaque;
asking a model to remember them produces confident nonsense — that is precisely what generated the
error-41 red herring in §2.

**The Realtime API cannot search the web itself.** Verified against current docs (Aug 2026):
`session.tools` accepts only `function` and `mcp`; hosted tools such as `web_search` reach Realtime
only via `mcp` + `connector_id`, and there is no search connector. The 2026 web-search improvements
are Responses-API-only. Developers who put `web_search` into a Realtime `session.update` report the
model announcing a lookup and then hanging.

So the lookup is a **device-side function tool** backed by one HTTPS POST to the Responses API,
which *does* have first-party web search:

```
POST https://api.openai.com/v1/responses
{
  "model": "<responses model>",
  "tools": [{"type": "web_search"}],
  "input": "Find the US Disney+ watch page for the series Bluey.
            Reply with ONLY the URL, in the form
            https://www.disneyplus.com/browse/entity-<uuid>"
}
```

This is the same code shape as `handle_draw_image()` — auth header, JSON body, chunked read, cJSON
parse — so the new work is the prompt and the parsing. It runs only when a parent adds a show, so
several seconds of latency costs nothing. Region is **en-us** (California).

Rejected alternatives: a remote MCP search server (second vendor, second key, and the device
can't constrain the reply format); Watchmode or similar aggregators (API key, quota, and their
Android deep-link format is unverified); a parent pasting URLs (the device has one button and a
128×64 screen, so it would need a web form — a workaround, not a product).

### 4.2 Nothing enters the list unproven

The model's answer is never trusted. It is checked, then **demonstrated** — and as
built, the television is what confirms it, not the parent:

```
Parent  "Add Bluey"
ESP32   show_finder_lookup("Bluey")  → Responses API + web_search → URL
ESP32   validate: service enabled, host + path match that provider's shape
ESP32   tv_ctl_verify()  → HOME, launch, press ok, watch the Cast channel
TV      MEDIA_STATUS: playerState PLAYING, title "Bluey"
ESP32   tv_titles_match("Bluey", "Bluey")  → save to /sdcard/shows.jsn
```

The title check is the point. A hallucinated or stale URL usually fails at the
launch step, but the nastier case is a **well-formed link with a wrong id**: it
opens, it plays, and it plays something else entirely. Only reading the title back
catches that, and only the Cast channel (§8b) can supply it — which is why this
step was impossible before that channel was found, and why the earlier design
asked the parent instead.

Every entry that reaches the approved list has therefore been seen playing the
right thing on the actual TV. That also makes the list self-repairing when a
provider changes URL formats again, as Disney+ already has once.

### 4.3 From media screen to playing

No timed presses — that was measured as fragile and was the wrong instinct. The model asks a short,
concrete question and sends a single key based on the answer:

```c
tv_key(key: enum["ok","up","down","left","right","back"], times: int = 1)
```

```
Bot   "Do you see a play button?"
Kid   "yes"
Bot   → tv_key("ok")
```

`ok` alone is expected to cover most cases — Disney+ landed on Continue/Play both times it was
tested. The direction keys exist for the cases it doesn't, notably Netflix's profile picker, which
appears on every launch.

**Superseded by §10.** This exchange is what the design looked like before the
Cast channel was found. `PlayShow` now presses OK itself and checks the result, so
the child is asked only when the television could not be read — and `TvPlayer`
answers "what are we watching" without asking anyone.

### Enforcement, unchanged and still structural

| Layer | Strength |
|---|---|
| Provider whitelist compiled in, unreachable by any voice command | absolute |
| `play_show` takes a **closed enum** built from the saved names | very strong |
| ESP32 composes the spoken phrase — the model never supplies text sent to the TV | very strong |
| `"on <service>"` pinned in every phrase, so Assistant can't drift to YouTube | strong |
| Denylist on `youtube.com` / `youtu.be` / `com.google.android.youtube*` for Recipe A URLs | belt-and-braces |

Recipe B is *safer* than the link approach, not less safe: the model picks a name from a closed
list, and the device — not the model — turns that name into speech.

---

## 5. Revised build order

| Phase | Work | Est. |
|---|---|---|
| **0** | Framework: class-level `invoke`, `enum_vals` on `attribute_t`, tool worker task, `oled_display_clear_content()` (§7). | ½ day |
| **1** | `components/atv_remote/`: TLS + varint framing + configure/set_active/ping + `launch()` + `send_key()` + **persistent session**. Pair off-device (§8). Console `tv play <name>`. | 2 days |
| **2** | Recipe A end to end from the console: launch entity URL, then `tv_key`. | ½ day |
| **3** | `find_show_url` (§4.1) + validation + launch-and-confirm (§4.2); SD card list. **Built** — `show_finder.c`, `tv_ctl_verify()`. | 1 day |
| **4** | `play_show`/`list_shows`/`tv_key` as Realtime tools, OLED states, optimistic ack, PTT pre-warm. **Flow A works end to end.** | 1 day |
| **5** | `request_show`, `manage_list`, passphrase parent mode, journal, `session.update` refresh. | 1 day |

The voice channel (Recipe B) is **not in the build plan** — it stays in §1 as a measured result in
case the deep-link path ever needs a fallback.

Netflix's profile picker needs its own timing pass — do it once Disney+ is solid.

---

## 6. The interaction design

Unchanged by the testing, and now backed by a mechanism that actually plays.

> **A child never navigates, and never hears "no" without an alternative.
> A parent never edits a file.**

- **On the list** → plays immediately, no confirmation, ever. OLED shows `Mickey Mouse` / `Disney+`,
  status `→ Bedroom`. Optimistic ack: `play_show` returns in <50 ms and the ~25 s recipe runs on a
  worker, so the model speaks at once. PTT press pre-warms the TLS session.
- **Not on the list** → never a bare no. Alternatives from the list, then *"I can ask a grown-up"* →
  queued request. OLED: `Not on list:` / name, status `Ask a grown-up`.
- **Vague ask** ("something with dinosaurs") → zero tool calls until the final `play_show`; the
  model already knows what the shows are.
- **YouTube** → *"YouTube isn't on this TV, but Bluey is."* Structural, not prompt-based.
- **Parent edits** → passphrase → **loud** parent mode (OLED banner, chime, spoken), 60 s, batched,
  every change journalled and reversible.

**On the passphrase:** a word said aloud near children is compromised on first use. Don't design for
secrecy, design to bound damage — a leaked word can't reach a non-whitelisted app, can't be used
covertly, and every change is undoable. Worst case: a child adds a cartoon.

**OLED budget** (128×64, measured from the code): content ~3 lines × 16 chars, status ~14 chars
clipped. Show `short_name`, never the full title. Don't render the show list — three lines is not a
catalogue, and the child is talking, not reading.

---

## 7. Changes needed in the existing code

- `class_t` needs `int (*invoke)(class_t*, cJSON *args)` called **once** after all args are parsed.
  Per-attribute callbacks can't express `play_show(show, tv)` — `match_and_execute()` fires them in
  schema order ([webrtc.c:894-931](../main/webrtc.c#L894-L931)).
- `attribute_t` needs `enum_vals`/`enum_num` rendered as JSON-Schema `enum`, re-sent via
  `send_function_desc()` whenever the list changes.
- Tool execution must move off the data-channel callback — `handle_draw_image()` already blocks it
  for up to 60 s ([webrtc.c:229](../main/webrtc.c#L229)), and a play recipe blocks for ~25 s.
- `oled_display_image*()` bypasses LVGL (hence `restore_status_line()` at
  [oled_display.c:237-246](../main/oled_display.c#L237-L246)), so LVGL thinks the screen is clean
  and the next `oled_display_text()` leaves image pixels around it. Needs a full-screen invalidate.

---

## 8. Pairing, on the device

The client certificate *is* the identity, and one certificate pairs with any
number of televisions. It is generated off-device and embedded:

```cmake
EMBED_TXTFILES "certs/client.crt" "certs/client.key"
```

Gitignore `main/certs/` — whoever holds it holds every TV the device has been
given. The client name (`Kids Voice Remote`) is what appears under
*Settings → Remotes & Accessories*, which is also where it gets revoked.

**Pairing itself runs on the device**, over polo on port 6467
(`components/atv_remote/atv_pair.c`). The television shows a six-character code
and a grown-up reads it out — which works precisely because this device has the
Realtime model listening. Having one button is no obstacle when the code arrives
by voice.

The ladder, all `OuterMessage` with a `status` and a `type`:

| # | Message | type |
| --- | --- | --- |
| 1 | pairing_request (client name) | 10 |
| 2 | pairing_request_ack | 11 |
| 3 | options (hex, 6 symbols) | 20 |
| 4 | configuration | 30 |
| 5 | configuration_ack | 31 |
| 6 | secret | 40 |
| 7 | secret_ack | 41 |

The secret is `SHA-256(client_modulus ‖ client_exponent ‖ server_modulus ‖
server_exponent ‖ code_bytes[1..2])`, over **minimal-length big-endian** RSA
values — not DER, which prepends `0x00`, and not `mbedtls_rsa_export_raw()`,
which zero-pads. `atv_tls_rsa_bytes()` uses `mbedtls_mpi_size()` +
`mbedtls_mpi_write_binary()` for exactly this reason.

The **first byte of the code is a checksum over the digest**, so a misheard code
is rejected locally with nothing sent and the session left open — the model just
asks for it again, and the code on screen is still valid. That matters when the
code arrives by speech recognition.

⚠ **The tags collide with the remote channel.** `c2 02` is `remote_start` on 6466
and `secret` on 6467. Decoding polo with the remote decoder silently mistakes one
for the other, which is why `atv_polo.c` is a separate decoder with its own
regression test rather than a few extra cases in `atv_proto.c`.

`atv_identify()` uses the same port to read a television's name and MAC out of its
certificate **without pairing** — the certificate is presented before anything is
checked — and puts nothing on screen. That is what makes discovery safe to run at
any time.

---

## 8b. The Cast channel — what is actually playing

The remote protocol reports **no playback state at all**. Home Assistant's
integration, which speaks this exact protocol, documents its media player as
having *"assumed playback state since the Android TV Remote API doesn't provide
playback status"*. Everything it does expose:

| Data | Message |
| --- | --- |
| power on/off | `remote_start.started` |
| volume level / max / muted | `remote_set_volume_level` |
| foreground app package | `remote_ime_key_inject.app_info.app_package` |
| make, model, software version | `remote_configure.device_info` |

Port **8009** is a different story. Google TV bridges the foreground app's media
session onto the Cast channel, so apps launched **natively** — not cast to the
device — report full status. Measured against a Chromecast with Google TV with
Disney+ open on the device:

```
appId       AndroidNativeApp
displayName Disney+
title       101 Dalmatians (Series)
subtitle    S1:E1 You Slipped a Disk / Chow About That?
playerState PLAYING   currentTime 870.288 / 1381
supportedMediaCommands 79   (PAUSE|SEEK|STREAM_VOLUME|STREAM_MUTE|SKIP_FORWARD)
```

✅ This works for natively launched Netflix/Disney+/Prime/Hulu. Netflix removing
Google Cast *sender* support is about sending content **to** the device and does
not affect reading status back.

**Wire format.** A `CastMessage` is a protobuf envelope around a JSON payload:

| # | Field | |
| --- | --- | --- |
| 1 | protocol_version | varint, CASTV2_1_0 = 0 |
| 2 | source_id | string, `sender-0` |
| 3 | destination_id | string, `receiver-0` or the app's transport id |
| 4 | namespace | string |
| 5 | payload_type | varint, STRING = 0 |
| 6 | payload_utf8 | string, the JSON |

⚠ Framed with a **4-byte big-endian length**, not the varint the remote channel
uses. All fields are proto2 `required`, so fields 1 and 5 are on the wire even
though both are zero.

The handshake, verified byte-exact against a real television and kept as golden
vectors in the host tests:

1. TLS to 8009 — **no client certificate, no server verification, no pairing**
2. `CONNECT` → `receiver-0` on `…tp.connection`
3. `GET_STATUS` → `receiver-0` on `…receiver` → `RECEIVER_STATUS`, giving
   `displayName` and the app's `transportId`
4. `CONNECT` → that transport id
5. `GET_STATUS` → transport id on `…media` → `MEDIA_STATUS`
6. answer every `PING` with `PONG`, or the television closes the channel

⚠ The transport id is a UUID that **changes on every relaunch**, so it is re-read
on each status call; a stale one is silently ignored rather than refused.

⚠ There is **no authentication on this channel**. Anything on the LAN can read
what a television is playing and press pause on it. That is a property of the
television. It is why launching still goes through the paired channel, and why
nothing read here decides what may play.

### ⚠ Cast names an app only once media is loaded

Measured on the Bedroom TV, walking the whole recipe and reading `RECEIVER_STATUS`
at each step:

| Step | `displayName` | `playerState` |
|---|---|---|
| idle | `None` | — |
| after `HOME` | `None` | — |
| **after the deep link, on the show's details page** | **`None`** | — |
| after `DPAD_CENTER` | `Disney+` | `PLAYING` |

There is **no `applications` array at all** until something is playing. A details
page is therefore indistinguishable from the launcher on this channel, and the
remote channel is no help either — `current_app` read `''` throughout.

This broke the OK-press guard on real hardware: it required Cast to name an
approved app before allowing `DPAD_CENTER`, so the press was refused every time,
in exactly the state the button exists for. Left and right were unaffected and
worked, which is the tell.

So "is it safe to press OK" cannot be answered by looking. It is answered by
remembering: `tv_ctl.c` keeps `s_opened`, set when a deep link goes out on a live
session and cleared by `HOME` or a dropped session. OK is allowed when Cast names
an approved app **or** when Cast names nothing and we opened one. It is refused
when Cast names something else, or when nothing was opened - which is still the
case on the launcher, so the guard against opening an arbitrary home-row app
(YouTube among them) is intact.

---

## 9. Protocol reference

**Ports** 6466 remote / 6467 pairing. **TLS 1.2**, client cert required, server cert self-signed →
skip verification. **Framing** varint length prefix + `RemoteMessage`.

**Handshake** TV sends `remote_configure` → echo (`code1 = 622`) → TV sends `remote_set_active` →
echo (`active = 622`) → live. Answer every `remote_ping_request`.

Messages used: `remote_configure` (1), `remote_set_active` (2), `ping_request/response` (8/9),
`remote_key_inject` (10), `remote_voice_begin/payload/end` (30/31/32),
`remote_app_link_launch_request` (**90**).

Feature bits: `VOICE = 2**3`, `VOLUME = 2**6`, `APP_LINK = 2**9`. The TV reports supported features
during configure — check `APP_LINK` before relying on it.

**No nanopb needed** — every message emitted is one string or one varint:

```c
/* RemoteMessage{ field 90: RemoteAppLinkLaunchRequest{ field 1: app_link } } */
static int encode_launch(uint8_t *out, size_t cap, const char *link)
{
    uint8_t inner[3 + 512];
    size_t  n = strlen(link);
    size_t  i = 0, j = 0;

    inner[i++] = 0x0A;                  /* field 1, wire type 2 */
    i += varint(inner + i, n);
    memcpy(inner + i, link, n); i += n;

    out[j++] = 0xD2;                    /* field 90, wire type 2: (90<<3)|2 = 722 */
    out[j++] = 0x05;                    /* -> varint bytes D2 05                  */
    j += varint(out + j, i);
    memcpy(out + j, inner, i); j += i;
    return (int)j;                      /* caller prepends the outer length varint */
}
```

### Pairing, port 6467 (polo)

A different protobuf from the remote channel, same varint length framing. Every
message is an `OuterMessage` carrying `protocol_version = 2` (field 1) and
`status` (field 2, `STATUS_OK = 200`), plus one payload:

| # | Field | Direction |
|---|---|---|
| 10 | `pairing_request` `{service_name, client_name}` | out |
| 11 | `pairing_request_ack` `{server_name}` | in |
| 20 | `options` `{input_encodings[], output_encodings[], preferred_role}` | both |
| 30 | `configuration` `{encoding, client_role}` | out |
| 31 | `configuration_ack` | in |
| 40 | `secret` `{secret: bytes}` | out |
| 41 | `secret_ack` `{secret: bytes}` | in |

`Options.Encoding` is `{type, symbol_length}`; `ENCODING_TYPE_HEXADECIMAL = 3`,
`ROLE_TYPE_INPUT = 1`, and the code is 6 symbols. Other statuses to expect:
`STATUS_ERROR = 400`, `STATUS_BAD_CONFIGURATION = 401`, `STATUS_BAD_SECRET = 402`.

Golden encodings, verified against the reference implementation:

```
pairing_request("atvremote", "openai-esp32")
  08 02 10 c8 01 52 19 0a 09 61 74 76 72 65 6d 6f 74 65
  12 0c 6f 70 65 6e 61 69 2d 65 73 70 33 32
options(hex, 6, input)
  08 02 10 c8 01 a2 01 08 0a 04 08 03 10 06 18 01
configuration(hex, 6, input)
  08 02 10 c8 01 f2 01 08 0a 04 08 03 10 06 10 01
secret(32 bytes)
  08 02 10 c8 01 c2 02 22 0a 20 <32 bytes>
```

**The secret** is
`SHA-256(client_modulus ‖ client_exponent ‖ server_modulus ‖ server_exponent ‖ code[2:])`,
where each part is the raw bytes of its hex representation — the reference builds
them as `f"{modulus:X}"` and `f"0{exponent:X}"`, so the exponent is zero-padded to
an even length and the modulus is not. The first two characters of the displayed
code are a checksum and are **not** hashed; only the last four are.

**No certificate generation is needed.** Pairing registers whichever client
certificate the TLS connection presented, so one cert can be paired with any
number of TVs.

Keycodes: HOME 3, DPAD_CENTER 23, POWER 26, MEDIA_PLAY_PAUSE 85.

**RAM** `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` + PSRAM already set. Add
`CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=4096` / `OUT_CONTENT_LEN=2048` — but note voice payloads are
20 KB chunks, so size the out buffer for those.

---

## 10. Dead ends — do not re-litigate

There is **no way to search the TV and get results back.** Every content-bearing message in
`remotemessage.proto` is outbound; the only inbound ones are configure, set_active, error, ping,
ime_show and start. Google TV's search index is server-side, not on the LAN.

Also ruled out by measurement, not opinion: in-app search links (`?q=` dropped), IME typing (no
session), keycode typing (letter grid), `intent://` (unparsed), `android-app://` (no-op),
`autoplay=true` (ignored). And no streamer offers a public API — **Netflix shut its public API down
on 14 Nov 2014**; Amazon's own docs say deep-link structure is *"known only to the app"*; Disney+
and Hulu never had one.

Entity URLs in the shipped list were resolved by hand from each provider's own site. `find_show_url`
(§4.1) is the design for doing that on the device; it is **built** as `show_finder.c`, and `tv_ctl_verify()` plays each candidate before it is kept. What is certain either way:
the URL never comes from the model's memory.

Also ruled out: **`web_search` as a Realtime tool type.** Realtime accepts only `function` and
`mcp`; there is no search connector, and the 2026 web-search work was Responses-API-only. Don't
re-check this every time it's suggested — check the changelog date instead.

---

## Sources

- [tronikos/androidtvremote2](https://github.com/tronikos/androidtvremote2) — reference implementation used for all testing
- [remotemessage.proto](https://github.com/tronikos/androidtvremote2/blob/main/src/androidtvremote2/remotemessage.proto) — field numbers
- [louis49/androidtv-remote](https://github.com/louis49/androidtv-remote) — source of the `622` constant
- [Google Media Actions: identify the deep links](https://developers.google.com/actions/media/collect-information/identify-the-deep-links?hl=en) — `android-app://` format and `autoplay=true` (both measured as no-ops here)
- [Amazon Fire TV deep linking](https://developer.amazon.com/docs/fire-tv/deep-linking-featured-content.html) — "known only to the app"
- [Netflix API shutdown](https://techcrunch.com/2014/06/13/netflix-api-shutdown) — 14 Nov 2014
- [Watchmode API](https://api.watchmode.com/) — deep-link aggregator, optional
