/* The bridge's side of camera-link.h. */
#ifndef CAMERA_BROKER_H
#define CAMERA_BROKER_H

struct wl_event_loop;
struct camera_broker;

/* NULL (with errno) when the socket cannot be created. */
struct camera_broker *camera_broker_new(struct wl_event_loop *loop, const char *path);

/* Takes ownership of the descriptors: control socket first, then one per
 * camera. count = 0: the app is gone. */
void camera_broker_set(struct camera_broker *b, const int *fds, int count);

void camera_broker_destroy(struct camera_broker *b);

#endif
