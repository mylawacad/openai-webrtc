/* The grown-up lock
 *
 * Changing the approved list is a parent's job, and the device is in a room with
 * children in it. A fixed passphrase is burned the first time it is said out
 * loud, so there is not one: the device puts four random digits on its screen
 * and the parent answers with their digital root.
 *
 *   screen 3 4 5 6  ->  3+4+5+6 = 18  ->  1+8 = 9  ->  say "nine"
 *
 * Casting out nines makes that quick - ignore any 9, ignore pairs that sum to 9.
 *
 * ONE answer per challenge. A wrong answer does not get a second guess at the
 * same number, it gets a new number. A try counter would be the wrong control
 * here - it only means anything against a fixed secret, and there is no fixed
 * secret to attack.
 *
 * Wrong answers are counted and read back to the parent next time they get in,
 * but nothing is throttled. Every attempt already costs a spoken exchange in
 * front of whoever is in the room, which is a better deterrent than a wait that
 * would mostly annoy someone who fumbled the arithmetic.
 *
 * The honest limit: a digital root has nine outcomes, and the rule is arithmetic
 * anyone might guess. This is a lock on a cupboard, not a safe. What stops it
 * mattering is on the other side - no unlock reaches a service outside the
 * compiled-in four, and adding a show plays it on the television for two
 * minutes, so nothing can be added quietly.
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
 * @brief  How long a successful unlock lasts
 */
#define PARENT_WINDOW_MS 300000

/**
 * @brief  Digits shown on screen, not counting the terminator
 */
#define PARENT_CHALLENGE_DIGITS 4

/**
 * @brief  Put a fresh challenge on the screen
 *
 * @note   Cheap and non-blocking - it writes the status line, which takes a
 *         bounded lock and forces no redraw, so it is safe from a tool handler
 *         on the peer connection task.
 *
 * @param[out]  out  Receives the digits as text, for logging. May be NULL.
 * @param[in]   cap  Capacity of out
 */
void parent_lock_challenge(char *out, size_t cap);

/**
 * @brief  Answer the challenge that is on the screen
 *
 * @note   Cheap and non-blocking, for the same reason.
 *
 *         Accepts digits or words - "9", "nine" - because this arrives through
 *         speech recognition, which renders spoken numbers inconsistently.
 *
 *         Whatever the answer, the challenge is consumed. A wrong one starts a
 *         wait that doubles, so guessing at nine outcomes stops being free.
 *
 * @return  True when the window is now open
 */
bool parent_lock_answer(const char *said);

/**
 * @brief  Is the window open right now
 */
bool parent_lock_open(void);

/**
 * @brief  Wrong answers since the last time this was asked, and reset
 *
 * @note   Reported to the parent when they get in. Someone else having tried
 *         eleven times is worth knowing, and is a better defence than pretending
 *         nine outcomes are unguessable.
 *
 *         Reading clears it, so the count always means "since you were last
 *         told" rather than growing for the life of the device.
 */
int parent_lock_failures_take(void);

/**
 * @brief  Close the window immediately
 */
void parent_lock_close(void);

/**
 * @brief  Expire an open window
 *
 * @note   Call from the main loop, roughly once a second.
 */
void parent_lock_tick(void);

#ifdef __cplusplus
}
#endif
