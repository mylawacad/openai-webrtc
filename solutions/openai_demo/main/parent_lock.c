/* The grown-up lock
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "parent_lock.h"
#include "oled_display.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#define TAG "PARENT"

static int64_t s_open_until_us;
static int     s_failures;

// The challenge on screen, and its answer. Zero when nothing is showing.
static int s_answer = -1;

bool parent_lock_open(void)
{
    return s_open_until_us != 0 && esp_timer_get_time() < s_open_until_us;
}

int parent_lock_failures_take(void)
{
    int n      = s_failures;
    s_failures = 0;
    return n;
}

void parent_lock_close(void)
{
    if (s_open_until_us != 0) {
        s_open_until_us = 0;
        s_answer        = -1;
        oled_display_unpin();
        ESP_LOGI(TAG, "Grown-up mode closed");
        // Nothing is written to the screen: this runs from the main loop five
        // minutes after the unlock, by which time the status line belongs to
        // whatever is happening now.
    }
}

void parent_lock_tick(void)
{
    if (s_open_until_us != 0 && esp_timer_get_time() >= s_open_until_us) {
        parent_lock_close();
    }
}

// Repeated digit sum. Defined so that 0 stays 0 - the device and the parent have
// to agree about 0000, and nine would be the wrong answer there.
static int digital_root(const int *digits, int n)
{
    int sum = 0;
    for (int i = 0; i < n; i++) {
        sum += digits[i];
    }
    while (sum > 9) {
        int next = 0;
        while (sum > 0) {
            next += sum % 10;
            sum /= 10;
        }
        sum = next;
    }
    return sum;
}

void parent_lock_challenge(char *out, size_t cap)
{
    if (out != NULL && cap > 0) {
        out[0] = '\0';
    }
    int  digits[PARENT_CHALLENGE_DIGITS];
    char text[PARENT_CHALLENGE_DIGITS + 1];
    for (int i = 0; i < PARENT_CHALLENGE_DIGITS; i++) {
        digits[i] = (int)(esp_random() % 10);
        text[i]   = (char)('0' + digits[i]);
    }
    text[PARENT_CHALLENGE_DIGITS] = '\0';

    s_answer = digital_root(digits, PARENT_CHALLENGE_DIGITS);

    // Pinned, not merely displayed: the model answers this call by speaking,
    // and "Talking" reaches the status line about a second later. Writing the
    // digits with oled_display_status() meant the parent walked over to a screen
    // that said "Ready" and the whole unlock was unusable.
    //
    // Still the status line rather than oled_display_text(): this runs on the
    // peer connection task, which carries the audio, and a full LVGL repaint
    // there is what CLAUDE.md rule 2 forbids.
    oled_display_pin(text);
    ESP_LOGI(TAG, "Challenge %s", text);

    if (out != NULL) {
        snprintf(out, cap, "%s", text);
    }
}

// Speech recognition renders a spoken digit as a word about as often as a
// numeral, so both are accepted. Anything else is simply not a digit.
static int spoken_digit(const char *said)
{
    static const char *words[] = { "zero", "one", "two", "three", "four",
                                   "five", "six", "seven", "eight", "nine" };
    if (said == NULL) {
        return -1;
    }
    while (*said != '\0' && !isalnum((unsigned char)*said)) {
        said++;
    }
    if (isdigit((unsigned char)*said)) {
        // A single digit only: "18" is the sum, not the root, and accepting it
        // would let a wrong method look right
        return (said[1] == '\0' || !isdigit((unsigned char)said[1]))
                   ? *said - '0' : -1;
    }
    for (int i = 0; i < 10; i++) {
        size_t n = strlen(words[i]);
        if (strncasecmp(said, words[i], n) == 0) {
            return i;
        }
    }
    return -1;
}

bool parent_lock_answer(const char *said)
{
    int64_t now = esp_timer_get_time();

    if (s_answer < 0) {
        return false; // nothing on screen to answer
    }

    int got = spoken_digit(said);
    int want = s_answer;

    // Consumed either way. The next attempt gets a new number, so there is never
    // a second guess at the same one.
    s_answer = -1;

    if (got != want) {
        // Counted, not punished. Every attempt already costs a fresh number and
        // a spoken exchange in front of whoever is in the room, and the count is
        // read back to the parent next time they get in - which is worth more
        // than a wait that would mostly annoy someone who fumbled the sum.
        s_failures++;
        ESP_LOGW(TAG, "Wrong answer (%d, wanted %d); %d since last unlock", got, want,
                 s_failures);
        oled_display_unpin();
        return false;
    }

    s_open_until_us = now + (int64_t)PARENT_WINDOW_MS * 1000;
    ESP_LOGI(TAG, "Grown-up mode open for %d s", PARENT_WINDOW_MS / 1000);

    // Conspicuous on purpose, and pinned for the same reason: a window that
    // opened quietly, or whose banner the next spoken word painted over, could
    // be left open in front of the children it exists to keep out.
    oled_display_pin("Parent");
    return true;
}
