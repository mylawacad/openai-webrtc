# Voice-controlled Google TV — design, verified against real hardware

Scope: **Android TV Remote protocol v2** to the TVs, **OpenAI Realtime** for conversation,
**ESP32-S3 + OLED + one PTT button** as the device. Approved cartoons only, no YouTube.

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

The model's answer is never trusted. It is checked, then **demonstrated**:

```
Parent  "Add Bluey"
ESP32   find_show_url("Bluey")  → Responses API + web_search → URL
ESP32   validate: host ∈ whitelist, path matches that provider's shape
ESP32   launch it on the TV
Model   "Is Bluey on the screen?"
Parent  "yes"
ESP32   save to NVS
```

A hallucinated or stale URL fails visibly at the launch step and is discarded. Every entry that
reaches NVS has been seen working on the actual TV, which is a stronger guarantee than any
resolver could give — and it makes the list self-repairing when a provider changes URL formats
again, as Disney+ already has once.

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
appears on every launch. The child is the sensor the protocol refuses to be.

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
| **3** | `find_show_url` (§4.1) + validation + launch-and-confirm (§4.2); NVS list. | 1 day |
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

## 8. Pairing, once, off-device

The client certificate *is* the identity. Pair the same cert with both TVs from a PC; the firmware
then never implements port 6467.

```bash
pip install androidtvremote2      # needs a Python with pip — 3.12 here, 3.10 had none
python -m androidtvremote2 --host 192.168.0.187    # 6-char HEX code on the TV
```

Working scripts from this session are in the scratchpad: `pair.py`, `play.py`, `voice_cmd.py`,
`launch.py`, `press.py`, `scan_atv.py`.

```cmake
EMBED_TXTFILES "certs/client.crt" "certs/client.key"
```

Gitignore `main/certs/`. The client name (`openai-esp32`) is what appears under
*Settings → Remotes & Accessories*, which is also where it gets revoked.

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

Entity URLs therefore come from `find_show_url` (§4.1) — a device-side function tool calling the
Responses API with `web_search` — never from the model's memory, never from a human typing.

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
