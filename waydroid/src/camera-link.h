/*
 * How the camera provider gets to the Anland app's cameras.
 *
 * The app offers them to whoever draws its picture, which is the bridge: one
 * control socket, and a socket per camera. The bridge does not use them. It
 * passes them on over a Unix socket, which only Android's system user may open,
 * and the provider then talks to the app directly (Anland's camera_service.h).
 *
 * Each message is one struct camera_link_msg, with 1 + cameras descriptors when
 * cameras is not 0. A new message replaces the one before: cameras = 0 means
 * the app is gone.
 */
#ifndef CAMERA_LINK_H
#define CAMERA_LINK_H

#include <stdint.h>

#define CAMERA_LINK_PATH "/run/xdg/ds-camera"
#define CAMERA_LINK_VERSION 1
#define CAMERA_LINK_MAX 8

struct camera_link_msg {
    uint32_t version;
    uint32_t cameras;
};

#endif
