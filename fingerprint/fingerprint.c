#define _POSIX_C_SOURCE 200809L
/*
 * Fingerprint authentication via fprintd D-Bus API.
 *
 * Based on fprintd verify utility.
 * Copyright (C) 2008 Daniel Drake <dsd@gentoo.org>
 * Copyright (C) 2020 Marco Trevisan <marco.trevisan@canonical.com>
 * Adapted for swaylock-effects by the swaylock-effects-fprintd project.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <gio/gio.h>

#include "fingerprint.h"

/* Internal state for the GLib thread */
struct fp_thread_ctx {
	struct fingerprint_state *state;
	GDBusConnection *connection;
	GDBusProxy *manager;
	GDBusProxy *device;
	GMainLoop *loop;
	gboolean verify_started;
	gboolean verify_completed;
	gboolean stop_requested;
};

static void send_event(struct fp_thread_ctx *ctx, enum fp_event event,
		const char *detail) {
	struct fp_message msg = { .event = event };
	if (detail) {
		snprintf(msg.detail, sizeof(msg.detail), "%s", detail);
	}

	/* Non-blocking write — if pipe is full, drop the message.
	 * This can't block the fingerprint thread. */
	ssize_t ret;
	do {
		ret = write(ctx->state->pipe_fd[1], &msg, sizeof(msg));
	} while (ret == -1 && errno == EINTR);
}

static GDBusProxy *get_manager(GDBusConnection *connection, GError **error) {
	return g_dbus_proxy_new_sync(connection,
		G_DBUS_PROXY_FLAGS_NONE,
		NULL, /* GDBusInterfaceInfo */
		"net.reactivated.Fprint",
		"/net/reactivated/Fprint/Manager",
		"net.reactivated.Fprint.Manager",
		NULL, /* GCancellable */
		error);
}

static char *get_default_device_path(GDBusProxy *manager, GError **error) {
	GVariant *result = g_dbus_proxy_call_sync(manager,
		"GetDefaultDevice",
		NULL,
		G_DBUS_CALL_FLAGS_NONE,
		-1, NULL, error);
	if (!result) {
		return NULL;
	}

	char *path = NULL;
	g_variant_get(result, "(o)", &path);
	char *ret = g_strdup(path);
	g_variant_unref(result);
	return ret;
}

static GDBusProxy *open_device(GDBusConnection *connection,
		const char *path, GError **error) {
	return g_dbus_proxy_new_sync(connection,
		G_DBUS_PROXY_FLAGS_NONE,
		NULL,
		"net.reactivated.Fprint",
		path,
		"net.reactivated.Fprint.Device",
		NULL, error);
}

static gboolean claim_device(GDBusProxy *device, const char *username,
		GError **error) {
	GVariant *result = g_dbus_proxy_call_sync(device,
		"Claim",
		g_variant_new("(s)", username),
		G_DBUS_CALL_FLAGS_NONE,
		-1, NULL, error);
	if (result) {
		g_variant_unref(result);
		return TRUE;
	}
	return FALSE;
}

static gboolean release_device(GDBusProxy *device) {
	GError *error = NULL;
	GVariant *result = g_dbus_proxy_call_sync(device,
		"Release",
		NULL,
		G_DBUS_CALL_FLAGS_NONE,
		5000, NULL, &error);
	if (error) {
		g_error_free(error);
		return FALSE;
	}
	if (result) {
		g_variant_unref(result);
	}
	return TRUE;
}

static gboolean verify_stop(GDBusProxy *device) {
	GError *error = NULL;
	GVariant *result = g_dbus_proxy_call_sync(device,
		"VerifyStop",
		NULL,
		G_DBUS_CALL_FLAGS_NONE,
		5000, NULL, &error);
	if (error) {
		g_error_free(error);
		return FALSE;
	}
	if (result) {
		g_variant_unref(result);
	}
	return TRUE;
}

static void start_verify(struct fp_thread_ctx *ctx);

static void on_verify_status(GDBusProxy *proxy, const gchar *sender_name,
		const gchar *signal_name, GVariant *parameters,
		gpointer user_data) {
	struct fp_thread_ctx *ctx = user_data;

	if (!ctx->verify_started || ctx->stop_requested) {
		return;
	}

	if (g_strcmp0(signal_name, "VerifyStatus") != 0) {
		return;
	}

	const gchar *result;
	gboolean done;
	g_variant_get(parameters, "(&sb)", &result, &done);

	if (g_str_equal(result, "verify-match")) {
		ctx->verify_completed = TRUE;
		verify_stop(ctx->device);
		send_event(ctx, FP_EVENT_MATCH, "Fingerprint match");
		/* Stop the loop — we're done */
		g_main_loop_quit(ctx->loop);
		return;
	}

	if (g_str_equal(result, "verify-retry-scan")) {
		send_event(ctx, FP_EVENT_RETRY, "Retry finger");
		return;
	} else if (g_str_equal(result, "verify-swipe-too-short")) {
		send_event(ctx, FP_EVENT_RETRY, "Swipe too short");
		return;
	} else if (g_str_equal(result, "verify-finger-not-centered")) {
		send_event(ctx, FP_EVENT_RETRY, "Not centered");
		return;
	} else if (g_str_equal(result, "verify-remove-and-retry")) {
		send_event(ctx, FP_EVENT_RETRY, "Lift and retry");
		return;
	}

	/* Terminal non-match or unknown status */
	ctx->verify_completed = TRUE;
	verify_stop(ctx->device);

	if (g_str_equal(result, "verify-no-match")) {
		send_event(ctx, FP_EVENT_NO_MATCH, "No match");
	} else if (g_str_equal(result, "verify-disconnected")) {
		send_event(ctx, FP_EVENT_ERROR, "Reader disconnected");
		g_main_loop_quit(ctx->loop);
		return;
	} else {
		send_event(ctx, FP_EVENT_NO_MATCH, result);
	}

	/* Auto-restart verification after a failed attempt */
	if (!ctx->stop_requested) {
		ctx->verify_started = FALSE;
		ctx->verify_completed = FALSE;
		start_verify(ctx);
	}
}

static void on_verify_start_ready(GObject *source, GAsyncResult *res,
		gpointer user_data) {
	struct fp_thread_ctx *ctx = user_data;
	GError *error = NULL;

	GVariant *result = g_dbus_proxy_call_finish(G_DBUS_PROXY(source),
		res, &error);
	if (error) {
		send_event(ctx, FP_EVENT_ERROR, error->message);
		g_error_free(error);
		ctx->stop_requested = TRUE;
		return;
	}
	if (result) {
		g_variant_unref(result);
	}

	ctx->verify_started = TRUE;
}

static void start_verify(struct fp_thread_ctx *ctx) {
	ctx->verify_started = FALSE;
	ctx->verify_completed = FALSE;

	/* Use async start to avoid blocking signal dispatch.
	 * Connect signal first to avoid race conditions. */
	g_dbus_proxy_call(ctx->device,
		"VerifyStart",
		g_variant_new("(s)", "any"),
		G_DBUS_CALL_FLAGS_NONE,
		-1, NULL,
		on_verify_start_ready,
		ctx);

	/* Spin the GLib context until VerifyStart completes */
	while (!ctx->verify_started && !ctx->stop_requested &&
			atomic_load(&ctx->state->running)) {
		g_main_context_iteration(NULL, TRUE);
	}
}

static gboolean check_stop_requested(gpointer user_data) {
	struct fp_thread_ctx *ctx = user_data;

	/* The main thread signals shutdown by setting state->running = false */
	if (!atomic_load(&ctx->state->running)) {
		ctx->stop_requested = TRUE;
	}

	if (ctx->stop_requested) {
		if (ctx->verify_started && !ctx->verify_completed) {
			verify_stop(ctx->device);
		}
		g_main_loop_quit(ctx->loop);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void *fingerprint_thread(void *arg) {
	struct fingerprint_state *state = arg;
	struct fp_thread_ctx ctx = {
		.state = state,
		.stop_requested = FALSE,
	};

	GError *error = NULL;

	/* Connect to system bus */
	ctx.connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
	if (!ctx.connection) {
		send_event(&ctx, FP_EVENT_ERROR,
			error ? error->message : "D-Bus connection failed");
		g_clear_error(&error);
		return NULL;
	}

	/* Get fprintd manager */
	ctx.manager = get_manager(ctx.connection, &error);
	if (!ctx.manager) {
		send_event(&ctx, FP_EVENT_ERROR,
			error ? error->message : "fprintd not available");
		g_clear_error(&error);
		g_object_unref(ctx.connection);
		return NULL;
	}

	/* Get default device */
	char *device_path = get_default_device_path(ctx.manager, &error);
	if (!device_path) {
		send_event(&ctx, FP_EVENT_ERROR,
			error ? error->message : "No fingerprint device");
		g_clear_error(&error);
		g_object_unref(ctx.manager);
		g_object_unref(ctx.connection);
		return NULL;
	}

	/* Open device proxy */
	ctx.device = open_device(ctx.connection, device_path, &error);
	g_free(device_path);
	if (!ctx.device) {
		send_event(&ctx, FP_EVENT_ERROR,
			error ? error->message : "Cannot open device");
		g_clear_error(&error);
		g_object_unref(ctx.manager);
		g_object_unref(ctx.connection);
		return NULL;
	}

	/* Claim the device — retry a few times in case it's busy */
	gboolean claimed = FALSE;
	for (int attempt = 0; attempt < 10; attempt++) {
		error = NULL;
		claimed = claim_device(ctx.device,
			state->username ? state->username : "", &error);
		if (claimed) {
			break;
		}
		g_clear_error(&error);
		if (ctx.stop_requested || !atomic_load(&state->running)) {
			break;
		}
		/* Sleep 500ms before retry */
		g_usleep(500000);
	}

	if (!claimed) {
		send_event(&ctx, FP_EVENT_ERROR, "Cannot claim fingerprint device");
		g_object_unref(ctx.device);
		g_object_unref(ctx.manager);
		g_object_unref(ctx.connection);
		return NULL;
	}

	/* Connect to VerifyStatus signal */
	g_signal_connect(ctx.device, "g-signal",
		G_CALLBACK(on_verify_status), &ctx);

	/* Start verification */
	start_verify(&ctx);
	if (ctx.stop_requested) {
		/* VerifyStart failed — don't enter the main loop */
		g_signal_handlers_disconnect_by_func(ctx.device,
			on_verify_status, &ctx);
		release_device(ctx.device);
		g_object_unref(ctx.device);
		g_object_unref(ctx.manager);
		g_object_unref(ctx.connection);
		return NULL;
	}
	send_event(&ctx, FP_EVENT_STARTED, "Touch sensor");

	/* Run GLib main loop with periodic stop-check */
	ctx.loop = g_main_loop_new(NULL, FALSE);
	g_timeout_add(200, check_stop_requested, &ctx);
	g_main_loop_run(ctx.loop);

	/* Cleanup */
	g_signal_handlers_disconnect_by_func(ctx.device,
		on_verify_status, &ctx);
	release_device(ctx.device);
	g_main_loop_unref(ctx.loop);
	g_object_unref(ctx.device);
	g_object_unref(ctx.manager);
	g_object_unref(ctx.connection);

	return NULL;
}

int fingerprint_init(struct fingerprint_state *state) {
	memset(state, 0, sizeof(*state));
	state->pipe_fd[0] = -1;
	state->pipe_fd[1] = -1;

	/* Get current username */
	struct passwd *pw = getpwuid(getuid());
	state->username = pw ? strdup(pw->pw_name) : NULL;

	/* Create pipe for communication */
	if (pipe(state->pipe_fd) != 0) {
		return -1;
	}

	/* Make read end non-blocking */
	int flags = fcntl(state->pipe_fd[0], F_GETFL, 0);
	fcntl(state->pipe_fd[0], F_SETFL, flags | O_NONBLOCK);

	/* Make write end non-blocking to prevent thread from blocking */
	flags = fcntl(state->pipe_fd[1], F_GETFL, 0);
	fcntl(state->pipe_fd[1], F_SETFL, flags | O_NONBLOCK);

	atomic_store(&state->running, true);
	if (pthread_create(&state->thread, NULL, fingerprint_thread, state) != 0) {
		close(state->pipe_fd[0]);
		close(state->pipe_fd[1]);
		state->pipe_fd[0] = -1;
		state->pipe_fd[1] = -1;
		free(state->username);
		return -1;
	}
	state->thread_started = true;

	return state->pipe_fd[0];
}

bool fingerprint_read_event(struct fingerprint_state *state,
		struct fp_message *msg) {
	if (state->pipe_fd[0] < 0) {
		return false;
	}

	ssize_t n = read(state->pipe_fd[0], msg, sizeof(*msg));
	return n == sizeof(*msg);
}

void fingerprint_destroy(struct fingerprint_state *state) {
	if (!state->thread_started) {
		goto cleanup_pipe;
	}

	atomic_store(&state->running, false);

	/* Wait for thread to finish (it checks stop_requested via the ctx) */
	/* We rely on the GLib timeout callback to notice and quit the loop.
	 * Set a generous join timeout using pthread_timedjoin if available. */
	pthread_join(state->thread, NULL);
	state->thread_started = false;

cleanup_pipe:
	if (state->pipe_fd[0] >= 0) {
		close(state->pipe_fd[0]);
	}
	if (state->pipe_fd[1] >= 0) {
		close(state->pipe_fd[1]);
	}
	state->pipe_fd[0] = -1;
	state->pipe_fd[1] = -1;
	free(state->username);
	state->username = NULL;
}
