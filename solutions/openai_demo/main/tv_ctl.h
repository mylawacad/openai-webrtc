/* Google TV control - televisions, the approved shows, and the player
 *
 * Three things live here: finding and pairing televisions, the catalogue of
 * approved shows, and driving playback.
 *
 * The catalogue is exact-match only and is the enforcement point: a name that is
 * not on the list resolves to nothing and nothing is launched.
 *
 * Two channels reach the television and they answer different questions. The
 * paired remote channel can launch and press buttons but cannot see anything.
 * The Cast channel can see what is playing and pause it, and needs no pairing.
 * Launch on the first, confirm on the second.
 *
 * Everything here that touches the TV is BLOCKING for tens of seconds. It must
 * run on a named thread pinned to core 0 (see thread_scheduler() in main.c),
 * never on the peer connection task - that task carries the audio, and blocking
 * it makes the decoder loop its last frame.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>

/**
 * @brief  Streaming services a show can live on
 *
 * @note   Compiled in on purpose. No voice command can add one, which is what
 *         makes "no YouTube" a property of the build rather than of the prompt.
 */
typedef enum {
    TV_APP_DISNEY = 0,
    TV_APP_NETFLIX,
    TV_APP_PRIME,
    TV_APP_HULU,
    TV_APP_MAX,
} tv_app_t;

/**
 * @brief  Which services are switched on
 *
 * @note   A service is only enabled once its deep link form has been opened on
 *         real hardware and seen to play. Until then it stays off: a link form
 *         that is merely documented fails in front of a child, which is the one
 *         audience with no patience for it and no way to work around it.
 *
 *         Disney+ is proven - `/browse/entity-<uuid>` plays, and the older
 *         `/series/<slug>/<id>` returns error 41. The other three follow current
 *         provider documentation and are unverified, so they are off.
 *
 *         Turning one on is the last step of verifying it, not the first: prove
 *         the link form end to end, then set the flag, then rebuild.
 *
 *         Shows on a disabled service are still loaded and still written back to
 *         the card, just flagged unplayable - so switching a service on brings
 *         its shows back with nothing to re-enter. Dropping them at load instead
 *         meant the next card write erased them, which is a one-way loss.
 */
#define TV_ENABLE_DISNEY  1
#define TV_ENABLE_NETFLIX 0
#define TV_ENABLE_PRIME   0
#define TV_ENABLE_HULU    0

/**
 * @brief  Is this service switched on
 *
 * @note   Compiled in. No voice command can change it, which is what keeps "only
 *         what has been proven" a property of the build.
 */
bool tv_app_enabled(tv_app_t app);

/**
 * @brief  Comma-separated names of the enabled services, for tool descriptions
 *
 * @return  Bytes written, or -1 if it did not fit
 */
int tv_app_enabled_names(char *out, size_t cap);

#define TV_NAME_LEN  48
// 16 visible characters plus the terminator: the OLED content line is 128px at
// font 14, so anything longer is clipped rather than wrapped
#define TV_SHORT_LEN 17
#define TV_URL_LEN   160
// Must agree with SHOW_FILE_ID_LEN; show_index.c asserts that it does
#define TV_FILE_ID_LEN 40

/**
 * @brief  Where the catalogue lives
 *
 * @note   SD card, not internal flash - see CLAUDE.md rule 6. `.jsn` because
 *         CONFIG_FATFS_LFN_NONE limits the card to 8.3 names.
 *
 *         Written from the built-in seed on first boot, then edited as data. A
 *         file that exists but cannot be read is left untouched.
 */
#define TV_CATALOG_PATH "/sdcard/shows.jsn"

/**
 * @brief  One approved show
 *
 * @note   Owned character arrays rather than pointers, because entries are
 *         loaded from the SD card at boot.
 */
typedef struct {
    char     name[TV_NAME_LEN];        /*!< Match key, and what is spoken back */
    char     short_name[TV_SHORT_LEN]; /*!< OLED content line */
    tv_app_t app;                      /*!< Which service it is on */
    char     url[TV_URL_LEN];          /*!< Deep link, proven form for that service */
    /*!< Its entry in the search index, empty when it has never been indexed.
     *   Kept so the entry can be removed with the show rather than orphaned. */
    char file_id[TV_FILE_ID_LEN];
    /*!< False for a show on a service that is switched off. It stays in memory
     *   and stays on the card - it is simply not playable or searchable - so
     *   switching the service on brings it back with nothing to re-enter. */
    bool enabled;
} tv_show_t;

/**
 * @brief  Load the catalogue from the SD card
 *
 * @note   Reads the card, seeding it from the built-in list when no file is
 *         there. With no card there are no approved shows and the caller must
 *         not register the television tools, so the model is never told the TV
 *         exists.
 *
 *         Does file I/O. Call once at boot, before anything can reach
 *         build_classes(), and never from the peer connection task. Every other
 *         function here only reads memory and is safe anywhere.
 *
 * @return
 *      - 0       At least one approved show is loaded
 *      - Others  None, so the television must not be offered to the model
 */
int tv_catalog_init(void);

/**
 * @brief  Number of approved shows, 0 when the catalogue failed to load
 */
int tv_catalog_count(void);

/**
 * @brief  Resolve a spoken show name to a catalogue entry
 *
 * @note   Exact match after normalisation - case, punctuation, '&' as "and" and
 *         a leading "the" are folded, nothing looser. A miss costs one turn in
 *         which the model offers alternatives; a false positive plays the wrong
 *         thing to a child.
 *
 *         The returned pointer is valid only until the next tv_catalog_add(),
 *         which can move the whole list as it grows. Copy the entry if it has to
 *         outlive that - tv_play_thread() does exactly this.
 *
 * @param[in]  name  Name as the model supplied it
 *
 * @return
 *      - NULL    Not on the list, so nothing may be launched
 *      - Others  The show
 */
const tv_show_t *tv_catalog_find(const char *name);

/**
 * @brief  Where the show descriptions live
 *
 * @note   Separate from the catalogue on purpose. The catalogue decides what can
 *         play and is read at every boot, so it stays small. Descriptions are
 *         long, are never spoken or displayed, and are read only when something
 *         is being indexed - so they are not carried in memory or reloaded at
 *         boot. `.jsn` for the 8.3 limit; "showdesc" is exactly eight.
 */
#define TV_DESC_PATH "/sdcard/showdesc.jsn"

typedef struct tv_desc_s tv_desc_t;

/**
 * @brief  Open the descriptions for reading
 *
 * @note   Does file I/O and holds the parsed file until closed, so open it once
 *         around a batch of lookups rather than per show. Never call from the
 *         peer connection task.
 *
 *         Returns a usable handle even when the card has no file: lookups then
 *         fall back to the descriptions compiled in with the seed.
 */
tv_desc_t *tv_desc_open(void);

/**
 * @brief  Description of one show
 *
 * @note   Looks in the card's file first, then the built-in seed. Both outputs
 *         are set to "" when neither has it, which indexes the show by name and
 *         service alone rather than failing.
 *
 *         The returned pointers are valid until tv_desc_close().
 */
void tv_desc_get(tv_desc_t *d, const char *name, const char **synopsis,
                 const char **tags);

/**
 * @brief  Release the descriptions
 */
void tv_desc_close(tv_desc_t *d);

/**
 * @brief  Record a show's description on the card
 *
 * @note   Does file I/O. Called when a show is added by voice, so that its
 *         description survives - without this a re-index would put it back with
 *         nothing to search on, which is the whole point of the entry.
 *
 *         Replaces the entry when the name is already there.
 */
int tv_desc_save(const char *name, const char *synopsis, const char *tags);

/**
 * @brief  Do two titles name the same thing
 *
 * @note   For checking that a deep link opened what it claimed. Deliberately
 *         looser than tv_catalog_find(): the television reports "101 Dalmatians
 *         (Series)" for a show catalogued as "101 Dalmatians". It is never used
 *         to choose what to play, only to confirm what did.
 */
bool tv_titles_match(const char *a, const char *b);

/**
 * @brief  Prove a deep link opens the show it claims to
 *
 * @note   BLOCKING for up to a minute - it runs the whole play recipe. Never
 *         call from the peer connection task.
 *
 *         This is the only check that can catch a well-formed link with the
 *         wrong id: it opens correctly, plays a real title, and the title is the
 *         wrong one. Nothing short of playing it can see that.
 *
 * @param[out]  title      What the television said it was playing
 * @param[in]   title_len  Capacity of title
 * @param[out]  msg        Why it could not be checked, when it could not
 *
 * @return  0 when it played and *title names it
 */
int tv_ctl_verify(const tv_show_t *show, char *title, size_t title_len, char *msg,
                  size_t msg_len);

/**
 * @brief  Show by index, NULL when out of range
 *
 * @note   For walking the whole catalogue, which only the reindex does.
 */
const tv_show_t *tv_catalog_at(int idx);

/**
 * @brief  Add a show and write the catalogue back to the card
 *
 * @note   Does file I/O. Never call from the peer connection task.
 *
 *         Refuses a duplicate name and a link that does not point at the service
 *         it claims, so the two things that would make the catalogue lie cannot
 *         get in.
 *
 * @return
 *      - 0                     Added and saved
 *      - -1                    Rejected; nothing changed
 */
int tv_catalog_add(const tv_show_t *show);

/**
 * @brief  Remove a show by name and write the catalogue back
 *
 * @note   Does file I/O. Matches the same way tv_catalog_find() does.
 *
 * @param[out]  file_id  Index entry of the removed show, so the caller can
 *                       delete it too. May be NULL.
 *
 * @return  0 when a show was removed
 */
int tv_catalog_remove(const char *name, char *file_id, size_t file_id_len);

/**
 * @brief  Record that a show is now in the search index, and save
 */
int tv_catalog_set_file_id(const char *name, const char *file_id);

/**
 * @brief  Spoken name of a service
 */
const char *tv_app_name(tv_app_t app);

/**
 * @brief  Does this deep link point at the service it claims to
 *
 * @note   Checks the host only - the id formats differ per service and change,
 *         the host does not. This is what stops an entry on the SD card, or a
 *         suggestion from a web search, from claiming to be Disney+ while
 *         pointing somewhere else entirely.
 */
bool tv_url_valid_for_app(tv_app_t app, const char *url);

/**
 * @brief  Strip control characters and quotes out of third-party text
 *
 * @note   Names and titles that came from a television, an mDNS advertisement or
 *         a web search are data, not instruction. This stops them looking like
 *         the end of one field and the start of another once they reach the
 *         model. Callers should also say where the text came from.
 */
void tv_sanitise(const char *in, char *out, size_t cap);

/* ----------------------------------------------------------- televisions --- */

/**
 * @brief  Load remembered televisions from the SD card
 *
 * @note   Does file I/O. Call once at boot alongside tv_catalog_init().
 */
int tv_ctl_init(void);

/**
 * @brief  Is a television waiting for its pairing code
 *
 * @note   Cheap and non-blocking, so a tool handler can refuse without starting
 *         a thread. Everything else that touches a TV must refuse while this is
 *         true: launching a show at a television showing a pairing dialog helps
 *         nobody, and the two would fight over the connection.
 */
bool tv_ctl_pairing_open(void);

/**
 * @brief  Expire an abandoned pairing window
 *
 * @note   Call from the main loop, roughly once a second. Nothing in the polo
 *         protocol polls the connection, so if the code never arrives this is
 *         the only thing that frees the socket and its TLS buffers.
 *
 *         Blocks briefly when a window does expire, so it belongs on a task with
 *         nothing time-critical to do - not in a timer callback.
 */
void tv_ctl_tick(void);

/**
 * @brief  Find televisions on the network
 *
 * @note   BLOCKING for several seconds. Asks each TV for its own name and MAC,
 *         which needs no pairing and puts nothing on screen.
 *
 * @param[in]   rescan   Search the network even if some are already known
 * @param[out]  msg      What to report to the model
 * @param[in]   msg_len  Capacity of msg
 *
 * @return  Number of televisions known afterwards, or -1
 */
int tv_ctl_discover(bool rescan, char *msg, size_t msg_len);

/**
 * @brief  Start pairing a television; it displays a code
 *
 * @note   BLOCKING for several seconds. `name` is resolved against the
 *         discovered list, never used as an address - this is the one path that
 *         would otherwise open a socket to a host the model named.
 */
int tv_ctl_pair_begin(const char *name, char *msg, size_t msg_len);

/**
 * @brief  Finish pairing with the code read off the screen
 *
 * @note   BLOCKING. A misheard code is rejected locally without contacting the
 *         TV and leaves the window open, so the model can simply ask again.
 */
int tv_ctl_pair_code(const char *code, char *msg, size_t msg_len);

/**
 * @brief  Choose which television to drive
 *
 * @note   Cheap and non-blocking. Only needed when more than one is paired.
 */
int tv_ctl_select(const char *name, char *msg, size_t msg_len);

/* ------------------------------------------------------------ the remote --- */

/**
 * @brief  Is this a key name tv_ctl_press_key() will accept
 *
 * @note   Cheap and non-blocking, so a tool handler can reject a bad name
 *         without starting a thread.
 *
 * @param[in]  key_name  One of ok, up, down, left, right, back, home
 */
bool tv_ctl_key_valid(const char *key_name);

/**
 * @brief  Open the show on the TV and get it playing
 *
 * @note   BLOCKING for up to about a minute. Never call from the peer connection
 *         task.
 *
 *         Opens the deep link over the paired remote channel, then watches the
 *         Cast channel until the television reports it is really playing,
 *         pressing OK itself when the app stops on its details page. The whole
 *         recipe runs inside one remote session - the TV returns to its launcher
 *         between connections, and a keypress would land there.
 *
 *         msg says whether it was confirmed playing. It never claims success
 *         that was not observed: a child told "it's starting" in front of a
 *         stopped television stops believing the device.
 *
 * @param[in]   show     Entry from tv_catalog_find(), never a raw model string
 * @param[out]  msg      Filled with what to report to the model
 * @param[in]   msg_len  Capacity of msg
 *
 * @return
 *      - 0       The recipe ran; msg says whether it is playing
 *      - Others  It did not run at all, and msg says why
 */
int tv_ctl_play(const tv_show_t *show, char *msg, size_t msg_len);

/**
 * @brief  Is this something tv_ctl_playback() will accept
 *
 * @param[in]  action  One of pause, resume, status
 */
bool tv_ctl_playback_valid(const char *action);

/**
 * @brief  Pause, resume, or say what is playing
 *
 * @note   BLOCKING for a few seconds. Goes over the Cast channel rather than the
 *         remote, so pausing is a real transport command and not a guess at
 *         which button the current app has focused, and "status" is the
 *         television's own answer rather than a child's description of it.
 *
 *         Cast needs no pairing, so status works on a television that has never
 *         been paired, as long as one is selected.
 *
 * @param[in]   action   One of pause, resume, status
 * @param[out]  msg      Filled with what to report to the model
 * @param[in]   msg_len  Capacity of msg
 */
int tv_ctl_playback(const char *action, char *msg, size_t msg_len);

/**
 * @brief  Press one button on the TV remote
 *
 * @note   BLOCKING - may open a session first. Never call from the peer task.
 *
 *         Refuses if the session had dropped and had to be reopened: the TV
 *         returns to its launcher while disconnected, so the press would land on
 *         the home row and could open an arbitrary app.
 *
 * @param[in]   key_name  One of ok, up, down, left, right, back, home
 * @param[out]  msg       Filled with what to report to the model
 * @param[in]   msg_len   Capacity of msg
 *
 * @return
 *      - 0       Press was sent
 *      - Others  It was not, and msg says so
 */
int tv_ctl_press_key(const char *key_name, char *msg, size_t msg_len);

#ifdef __cplusplus
}
#endif
