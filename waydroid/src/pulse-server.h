/*
 * A minimal PulseAudio server for Waydroid's audio HAL.
 *
 * Waydroid's Android plays sound through ALSA's "pulse" plugin, which is a
 * PulseAudio client: it connects to $PULSE_RUNTIME_PATH/native (the directory
 * comes from the waydroid.pulse_runtime_path property). There is no PulseAudio
 * daemon in this rootfs, so the bridge answers on that socket itself. It
 * speaks the part of the native protocol such clients need, mixes the playback
 * streams in real time and hands the result to a callback, which sends it to
 * the Anland app. Recording clients get the app's microphone.
 *
 * Everything runs on the bridge's Wayland event loop; there are no threads.
 */
#ifndef PULSE_SERVER_H
#define PULSE_SERVER_H

#include <stddef.h>
#include <stdint.h>

struct wl_event_loop;
struct pulse_server;

/* Receives mixed, interleaved signed 16-bit PCM in the current output format.
 * Called about every 10 ms while at least one stream is playing. */
typedef void (*pulse_output_fn)(void *data, const int16_t *pcm, size_t frames,
                                uint32_t channels);

/* Creates the socket at socket_path (its directory is created as well) and
 * starts accepting clients. Returns NULL and sets errno on failure. */
struct pulse_server *pulse_server_new(struct wl_event_loop *loop, const char *socket_path,
                                      pulse_output_fn output, void *data);

/* The format the receiver wants. Streams are converted to it. */
void pulse_server_set_output_format(struct pulse_server *srv, uint32_t rate, uint32_t channels);

/* Delay between handing PCM to the output and it being heard, reported to the
 * clients so they can keep video in sync. */
void pulse_server_set_output_latency_us(struct pulse_server *srv, uint64_t usec);

/* The microphone: its rate, and interleaved PCM as it arrives. Only kept for
 * about a second, and only passed on while a client records. Rate 0: the
 * microphone is gone; what was kept is dropped. */
void pulse_server_set_input_format(struct pulse_server *srv, uint32_t rate);
/* Loudness of the microphone: a factor, or 0 to raise quiet sound by itself. */
void pulse_server_set_input_gain(struct pulse_server *srv, float gain);
void pulse_server_input(struct pulse_server *srv, const int16_t *pcm, size_t frames,
                        uint32_t channels);

void pulse_server_destroy(struct pulse_server *srv);

#endif
