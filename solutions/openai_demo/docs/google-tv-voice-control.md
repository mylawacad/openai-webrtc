# Voice-controlled Google TV — design proposal

Scope, fixed: **Android TV Remote protocol v2** to the TVs, **OpenAI Realtime** for the
conversation, **ESP32-S3 + OLED + one PTT button** as the device. No Home Assistant, no Cast, no
Matter, no bridge server.

The list of allowed shows is managed **by voice, by name** — never by editing C arrays or URLs.

---

## Part 1 — The interaction design

### 1.1 The one rule

> **A child never navigates, and never hears "no" without an alternative.
> A parent never edits a file.**

Everything below follows from that. If a flow makes a five-year-old wait, choose, or read, it's
wrong. If it makes an adult remember an ID, it's wrong.

### 1.2 Three things anyone can say

| Intent | Said as | Who |
|---|---|---|
| Play | *"Put on Bluey"* | anyone |
| Ask | *"What can I watch?"* / *"something with dinosaurs"* | child |
| Change the list | *"Add PAW Patrol"* / *"Remove Peppa"* | parent, gated |

Three verbs. That's the whole surface. Everything else is conversation the model handles on its own.

### 1.3 Flow A — an approved show (the 95% case)

```
Kid   (holds button)  "Put on Bluey"
OLED                   Bluey                      status: → Living rm
Bot                    "Bluey, coming up!"
TV                     Disney+ opens on Bluey
```

**This path must never ask for confirmation.** Not "are you sure?", not "which TV?", not "which
episode?". One utterance, ~2 seconds, done. The moment it needs a second turn, it's worse than the
remote it replaces and the child goes back to the remote.

Two mechanisms keep it fast — both detailed in §2.4:
- **Optimistic ack**: `play_show` returns in <50 ms and the launch happens on a worker thread, so
  the model starts speaking immediately instead of after the TLS handshake.
- **Pre-warm on button press**: the PTT press is a 1–2 s early warning. Open the TLS session to the
  default TV the moment the button goes down, while the child is still talking.

### 1.4 Flow B — not on the list

```
Kid    "Put on PAW Patrol"
OLED    Not on list:              status: Ask a grown-up
        PAW Patrol
Bot    "PAW Patrol isn't on your list. You've got Bluey, Octonauts and Dino Ranch —
        want one of those? Or I can ask a grown-up about PAW Patrol."
Kid    "Ask a grown-up"
OLED    Asked for:                status: Saved
        PAW Patrol
Bot    "Okay, I'll tell them."
```

The refusal is never bare. It always carries **alternatives from the approved list** and **a path
forward**. The child's "no" becomes a request in a queue that a parent clears later (§1.7), so
being told no still feels like progress.

Picking the alternatives is where the model earns its place: *"you asked for puppies — Bluey is a
dog, want that?"* That is pure world knowledge, no lookup, no API, no latency.

### 1.5 Flow C — a vague request

```
Kid    "I want something with dinosaurs"
Bot    "You've got Dino Ranch! Want that one?"
Kid    "Yeah"
```

Zero tool calls until the final `play_show`. The model already has the approved list in context and
already knows what the shows are about. Don't build a genre index — it exists in the model.

### 1.6 Flow D — YouTube

```
Kid    "Put on YouTube"
Bot    "YouTube isn't on this TV. But Bluey is — want that?"
```

Nothing to enforce at runtime. YouTube is absent from the app whitelist, which is compiled in and
not reachable by any voice command (§3.2). The model can't emit it because it isn't in the enum.

### 1.7 Flow E — a parent changes the list

The interesting one, because it must be *convenient enough to actually use* and *loud enough to
never be covert*.

```
Parent  "Add PAW Patrol"
Bot     "That needs the grown-up word."
Parent  "<passphrase>"
OLED     PARENT MODE               status: 60s          ♪ chime
Bot     "Grown-up mode. PAW Patrol — I think that's on Prime Video. Add it?"
Parent  "Yes"
OLED     Added:                    status: Parent 48s
         PAW Patrol
Bot     "Added. Anything else?"
Parent  "Also add Octonauts, and take off Peppa Pig"
Bot     "Octonauts added, Peppa Pig removed. Anything else?"
Parent  "That's it"
OLED     (clears)                  status: Ready
```

Design decisions in there, each load-bearing:

- **The parent says a name, not a link.** The model proposes the service from its own knowledge and
  the parent corrects it if wrong (*"no, we have it on Netflix"*). One confirmation, no research.
- **Parent mode stays open ~60 s and batches.** Parents don't add one show, they sit down and fix
  the whole list. Re-authenticating per item would make it unusable.
- **It is impossible to do quietly.** OLED banner for the full duration, an audible chime on entry,
  and the assistant says it out loud. Whatever else is true of the passphrase, a child cannot use
  it while an adult is in the room without being noticed.
- **Every change is spoken back.** No silent writes.

### 1.8 Flow F — the request queue

```
Parent  "What have the kids been asking for?"
Bot     "PAW Patrol twice, and Gigantosaurus once."
Parent  "Add both"           →  passphrase  →  confirm  →  done
```

Read-only, so no gate. This closes the loop from §1.4 and is the reason the child's refusal is
tolerable.

### 1.9 The passphrase: a speed bump, not a lock

**A word spoken aloud in a room with children is compromised the first time it is used.** They
repeat everything and they are motivated. Any design that depends on the word staying secret is
already broken. So bound the damage instead:

| Guarantee | How |
|---|---|
| A leaked word can't reach YouTube or any other app | The four allowed apps are compiled in. No voice command changes them, in parent mode or out. |
| A leaked word can't be used covertly | OLED banner + chime + spoken confirmation, for the whole 60 s. |
| Any change is reversible | Every add/remove is journaled to NVS. *"Undo the last change"* always works; *"what changed this week?"* is answerable. |
| The word is cheap to rotate | *"Change the grown-up word to ..."* — in parent mode. Rotate whenever it leaks. |

Worst realistic case: a child adds a cartoon. That is recoverable and visible, not catastrophic.
That is the right security posture for this device — **fail safe, not fail secret.**

Optional hardening if wanted: require the PTT button held 3 s *as well as* the phrase. A child can
do that too, so it only prevents casual triggering. Worth offering, not worth requiring.

### 1.10 What the OLED says, at all times

128×64: content is ~3 lines × 16 chars, status strip ~14 chars, clipped. That's the budget.

| State | Content | Status |
|---|---|---|
| Idle | — | `Ready` |
| Listening / thinking / talking | — | existing behaviour |
| Playing | `Bluey` / `Disney+` | `→ Living rm` |
| Not on list | `Not on list:` / `PAW Patrol` | `Ask a grown-up` |
| Request saved | `Asked for:` / `PAW Patrol` | `Saved` |
| Parent mode | `PARENT MODE` | `60s` counting down |
| Changed | `Added:` / `PAW Patrol` | `Parent 48s` |
| TV unreachable | `TV not` / `answering` | `Error` |

Deliberately **not** on the OLED: the list of shows. Three lines of sixteen characters is not a
browsable catalogue, and the child is talking, not reading. `list_shows` returns to the *model*,
which offers two or three options aloud.

### 1.11 Which TV

The device lives in one room. That room's TV is the default and is never spoken about. *"on the
bedroom TV"* overrides it. The child is never asked which TV — being asked is the failure mode.

---

## Part 2 — What the machine does

### 2.1 The honest limit: the protocol is write-only

Worth stating plainly, because it shapes everything above. From
[remotemessage.proto](https://github.com/tronikos/androidtvremote2/blob/main/src/androidtvremote2/remotemessage.proto),
every content-bearing message is outbound: `remote_key_inject` (10), `remote_ime_batch_edit` (21),
`remote_voice_begin/payload/end` (30/31/32), `remote_app_link_launch_request` (90). Inbound there is
only `remote_configure`, `remote_set_active`, `remote_error`, `remote_ping_request`,
`remote_ime_show_request`, `remote_start`.

**There is no way to ask the TV what it has, and no way to read what is on screen.** Google TV's
search index is server-side (Assistant + provider Watch Actions), not on the LAN. So:

- the device can never *verify* a show exists before launching;
- the device can never *browse* on the user's behalf;
- the only confirmation that a launch worked is a human looking at the TV.

The interaction design above is built around that rather than fighting it: the model's knowledge
does the "does this exist / where is it" work, and the human eye does the verification.

### 2.2 Launching: three tiers, best first

| Tier | Link | Result |
|---|---|---|
| 1 | Title deep link — `https://www.disneyplus.com/series/bluey/7EPWKMkKuJZE` | The show starts. |
| 2 | In-app **search** link — `https://www.netflix.com/search?q=paw+patrol` | The results grid appears **on the TV**. The human reads it; D-pad selects. |
| 3 | Bare package name — `com.amazon.amazonvideo.livingroom` | *"It's on Prime, I've opened it for you."* |

Tier 2 is the answer to "search by name and show me what's possible" — the reporting surface is the
TV, not the ESP32. Note this deliberately uses **per-app search**, not Google TV global search:
global search would work and would even span apps, but its results include YouTube, which puts the
forbidden thing on screen in front of the child. Per-app search stays inside an approved app.

A new entry starts at tier 2 or 3. When someone confirms it played, the working link can be cached
into the entry and it becomes tier 1 next time. **Links are a cache, never something a human types.**

> Verify early: that Netflix/Disney+/Hulu accept a `?q=` search link on their *Android TV* builds is
> the main unproven assumption in this design. Test it by hand with the console command in §4 before
> building anything on top. If an app rejects it, that app degrades to tier 3.

### 2.3 The list lives in NVS, keyed by name

No IDs anywhere — not in the schema, not in the storage, not in speech.

```c
typedef struct {
    char     name[40];        /* "PAW Patrol" — the key, matched case/space-insensitively */
    char     short_name[17];  /* OLED budget from §1.10                                   */
    uint8_t  app;             /* index into the compiled-in whitelist                     */
    char     link[128];       /* tier-1 deep link if known, else tier-2 search URL        */
    uint16_t play_count;
} show_t;
```

Stored as one NVS blob (`shows`), plus `requests` and a `journal` for §1.8/§1.9. The current
partition table gives NVS `0x6000` (24 KB) at [partitions.csv](../partitions.csv) — roughly 100
entries with room for the journal. Fine as-is; no repartition needed.

Name matching normalises case, whitespace and a leading "the", which absorbs the small spelling
differences between what the model emits and what was stored.

### 2.4 Making it feel instant

Two things, both cheap, both worth more than any protocol optimisation:

**Optimistic ack.** `play_show` validates against the list, paints the OLED, queues the launch and
returns `"launching"` in well under 50 ms. The model starts speaking immediately. If the launch
later fails, the worker pushes a follow-up — the primitives already exist in
[webrtc.c](../main/webrtc.c):

```c
openai_send_text("The TV didn't answer. Tell the user briefly.");
openai_trigger_response();
```

**Pre-warm on PTT press.** `openai_ptt_press()` fires 1–2 seconds before the request is even
finished being spoken. Use it: kick off the TLS connect to the default TV right there, in the
background. By the time `play_show` runs, the socket is usually already up and the launch is a
single write.

Together these turn a 2 s cold path into a perceived-instant one, without touching the protocol.

### 2.5 Tool surface — four functions

Small enough that the model uses them reliably in a kid-facing conversation.

| Tool | Parameters | Notes |
|---|---|---|
| `play_show` | `show` *(enum: current list)*, `tv` *(enum, optional)* | The enum is the guardrail. |
| `list_shows` | — | Returns names so the model can offer options aloud. |
| `request_show` | `name` *(free text)* | Queues only. Touches nothing. |
| `manage_list` | `action` *(add/remove/undo/rotate_word)*, `name`, `app`, `phrase` | Gated. Never launches anything. |

Optional fifth: `tv_control(action: stop | pause | louder | quieter)` → `RemoteKeyInject`.
This also replaces today's `SetVolume` stub at [webrtc.c:124](../main/webrtc.c#L124).

**The critical asymmetry:** `play_show` takes a **closed enum** generated from the saved list, so
the model cannot launch anything unapproved. `manage_list` takes **free text**, which is safe
precisely because it never touches the TV — it only writes a row that a human just confirmed aloud.

The enum stays correct as the list changes by re-sending `session.update` after every write —
`send_function_desc()` already builds that payload, it just needs calling again.

### 2.6 One change to the tool framework

`attribute_t` has no way to express an enum, and `class_t` dispatches per-attribute rather than
per-call. Both need fixing before any of this:

```c
struct attribute_t {
    ...
    const char **enum_vals;   /* NULL = free-form; rendered as JSON-Schema "enum" */
    int          enum_num;
};

struct class_t {
    ...
    int (*invoke)(class_t *cls, cJSON *args);   /* called once, after all args are parsed */
};
```

Per-attribute callbacks can't work for `play_show(show, tv)` — `match_and_execute()` fires them in
schema order, so `show` would run before `tv` was parsed
([webrtc.c:894-931](../main/webrtc.c#L894-L931)). Existing tools keep working with `invoke == NULL`.

Tool execution also has to move off the data-channel callback onto a worker task —
`handle_draw_image()` already blocks that thread for up to 60 s
([webrtc.c:229](../main/webrtc.c#L229)), and OLED updates take `lvgl_port_lock()`.

And the two OLED draw paths don't compose: `oled_display_image*()` writes straight to the panel
behind LVGL's back (hence `restore_status_line()` at
[oled_display.c:237-246](../main/oled_display.c#L237-L246)), so LVGL still thinks the screen is
clean and the next `oled_display_text()` only repaints its own rectangle, leaving image pixels
around it. Needs an `oled_display_clear_content()` doing a full-screen invalidate.

---

## Part 3 — The guardrails

### 3.1 Where enforcement actually lives

| Layer | Strength |
|---|---|
| Four allowed apps, **compiled in**, unreachable by any voice command | absolute |
| `play_show` takes a closed enum built from the saved list | very strong |
| On-device name lookup — an unmatched name launches nothing | very strong |
| Launch refuses any link whose host doesn't match its declared app | strong |
| Unconditional denylist on `youtube.com`, `youtu.be`, `com.google.android.youtube*` | belt-and-braces |
| System prompt | tone only — **not** enforcement |

The prompt shapes *how* the assistant says no. It is never what makes no happen.

### 3.2 Why "no YouTube" is structural

There is no YouTube row, no free-form URL parameter on any tool that reaches the TV, and the app
whitelist is a compile-time array. A leaked passphrase, a confused model, and a determined
seven-year-old all hit the same wall: the only thing `play_show` can emit is a name that is already
in NVS, and the only thing NVS entries can point at is one of four apps.

### 3.3 Prompt (tone, not policy)

> You help children pick cartoons. Use `play_show` for anything on their list — do it straight
> away, don't ask them to confirm. If they ask for something not on the list, never just say no:
> suggest two or three from their list that are close to what they wanted, and offer to ask a
> grown-up. YouTube isn't available on this TV. Changing the list needs a grown-up. Keep answers to
> one or two short sentences — you're talking to a small child.

---

## Part 4 — Build order

| Phase | Work | Est. |
|---|---|---|
| **0** | Framework: class-level `invoke`, `enum_vals`, tool worker task, `oled_display_clear_content()` (§2.6). | ½ day |
| **1** | `components/atv_remote/`: TLS + varint framing + configure/set_active/ping + `launch()` + `send_key()`. Pair off-device (§5). Console: `tv launch <url>` — **use it to settle the tier-2 search-link question before anything else** (§2.2). | 1–2 days |
| **2** | NVS list + name matching + `play_show`/`list_shows` + OLED states + optimistic ack + PTT pre-warm (§2.3–2.4). **Flow A works end to end.** | 1 day |
| **3** | `request_show`, `manage_list`, passphrase + parent mode + journal + `session.update` refresh (§1.7–1.9). | 1 day |
| **4** *(optional)* | `tv_control`, per-show OLED icons via the existing 1 KB bitmap path, quiet hours, mDNS instead of static IPs. | 1–2 days |

Ship after phase 2 and live with it for a week before building phase 3. Flow A is 95% of the value;
if it isn't delightful, nothing else matters.

---

## Part 5 — Pairing, once, off-device

The client certificate *is* the identity. Pair the same cert with both TVs from a PC, then embed it
— the firmware never implements the pairing channel (port 6467), so there's no PIN UI and no cert
generation on-device.

```bash
pip install androidtvremote2
python -m androidtvremote2 --host 192.168.1.42    # PIN shown on TV 1
python -m androidtvremote2 --host 192.168.1.57    # same cert, TV 2
```

```cmake
EMBED_TXTFILES "certs/client.crt" "certs/client.key"
```

Gitignore `main/certs/` alongside `settings.h`. This matters extra here because the only input is
one button and a 128×64 screen: on-device PIN entry would be a hold-to-cycle digit picker, six
times, for something that happens twice in the device's life.

> Anyone who can read the flash can control the TVs. Enable flash encryption if that matters;
> re-pairing from *Settings → Remotes & Accessories* revokes.

---

## Part 6 — Protocol reference

**Ports.** 6466 remote (used), 6467 pairing (not implemented on-device).
**TLS.** 1.2, client certificate required, server cert self-signed → skip verification (leave
`cacert_buf` NULL in `esp_tls_cfg_t`).
**Framing.** varint length prefix, then the `RemoteMessage`.
**Handshake.** TV sends `remote_configure` → echo it (`code1 = 622`,
`device_info{unknown1=1, unknown2="1", package_name, app_version}`) → TV sends `remote_set_active`
→ echo (`active = 622`) → live. Answer every `remote_ping_request` with a matching
`remote_ping_response`.

Messages used: `remote_configure` (1), `remote_set_active` (2), `remote_ping_request/response`
(8/9), `remote_key_inject` (10), `remote_app_link_launch_request` (**90**, one string field).

**No nanopb needed.** Every message emitted is one string or one varint:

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

Decoding only needs to spot tag `0x42` (field 8, ping) and echo `val1`; skip everything else
generically. [nanopb](https://components.espressif.com/components/nikas-belogolov/nanopb) is in the
ESP registry if the full proto is ever wanted.

**Keycodes** for `tv_control`: HOME 3, DPAD_CENTER 23, VOLUME_UP 24, VOLUME_DOWN 25, POWER 26,
MEDIA_PLAY_PAUSE 85.

**RAM.** `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` + PSRAM is already set, so session buffers land in
PSRAM. Add `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=4096` / `OUT_CONTENT_LEN=2048` — these messages are
tiny and it saves ~26 KB per session. One warm session to the default TV is enough (§2.4).

---

## Part 7 — Things to verify early

1. **Tier-2 search links on Android TV builds** (§2.2) — the one unproven assumption. Test first.
2. **Deep links often land on a detail page rather than autoplaying.** Budget for an optional
   `DPAD_CENTER` a few seconds after launch, per entry.
3. **Profile pickers intercept deep links.** Set each app to the Kids profile manually, once.
4. **Static DHCP reservations** for both TVs until mDNS lands in phase 4.
5. **Flash headroom** — 3 MB factory app in a 4 MB flash ([partitions.csv](../partitions.csv)).
   The new code is small, but check before adding icon bitmaps.

---

## Sources

- [tronikos/androidtvremote2](https://github.com/tronikos/androidtvremote2) — reference implementation; the pairing tool in §5
- [remotemessage.proto](https://github.com/tronikos/androidtvremote2/blob/main/src/androidtvremote2/remotemessage.proto) — field numbers in §2.1 / §6
- [louis49/androidtv-remote](https://github.com/louis49/androidtv-remote) — source of the `622` handshake constant
- [nguyluky/ESP32_android_tv_remote_v2](https://github.com/nguyluky/ESP32_android_tv_remote_v2) — existing ESP32 port (pairing/commands still TODO); useful for keycodes
- [HA deep-linking guide](https://community.home-assistant.io/t/android-tv-remote-app-links-deep-linking-guide/567921) — deep-link and package-name formats
- [XDA: ESP32 Google TV remote](https://www.xda-developers.com/replaced-google-tv-remote-esp32-display-controls-home-assistant/) — proof native ATV v2 runs on an ESP32-S3
