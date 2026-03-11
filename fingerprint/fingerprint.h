#ifndef _SWAYLOCK_FINGERPRINT_H
#define _SWAYLOCK_FINGERPRINT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <pthread.h>

/*
 * Fingerprint authentication module for swaylock-effects.
 *
 * Runs fprintd verification in a dedicated thread with its own GLib main loop.
 * Communicates results back to swaylock's poll-based event loop via a pipe fd,
 * so there's zero coupling to GLib in the main swaylock code.
 *
 * The fingerprint thread automatically restarts verification after a non-match,
 * so the user can keep retrying without any interaction from the password side.
 */

/* Events sent from the fingerprint thread to the main loop via pipe */
enum fp_event {
	FP_EVENT_STARTED,     /* Fingerprint listener is active */
	FP_EVENT_MATCH,       /* Fingerprint matched — unlock */
	FP_EVENT_NO_MATCH,    /* Fingerprint didn't match — will auto-retry */
	FP_EVENT_RETRY,       /* Sensor needs retry (e.g. swipe too short) */
	FP_EVENT_ERROR,       /* Unrecoverable error — fingerprint disabled */
};

struct fp_message {
	enum fp_event event;
	char detail[128];     /* Human-readable status for the indicator */
};

struct fingerprint_state {
	pthread_t thread;
	int pipe_fd[2];       /* [0] = read (main loop), [1] = write (fp thread) */
	atomic_bool running;
	bool thread_started;
	char *username;
};

/*
 * Initialize fingerprint auth. Returns the fd to poll for fp_message events,
 * or -1 if fingerprint is unavailable (no fprintd, no enrolled fingers, etc.)
 *
 * This spawns the fingerprint thread which immediately begins listening.
 */
int fingerprint_init(struct fingerprint_state *state);

/*
 * Read a pending fp_message from the pipe fd. Non-blocking.
 * Returns true if a message was read, false if pipe is empty/error.
 */
bool fingerprint_read_event(struct fingerprint_state *state, struct fp_message *msg);

/*
 * Cleanly shut down the fingerprint thread and release the device.
 */
void fingerprint_destroy(struct fingerprint_state *state);

#endif
