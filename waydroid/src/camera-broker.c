/* See camera-broker.h. */
#define _GNU_SOURCE
#include "camera-broker.h"
#include "camera-link.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <wayland-server-core.h>

void logmsg(const char *level, const char *fmt, ...);

#define MAX_FDS (1 + CAMERA_LINK_MAX)
#define ANDROID_SYSTEM 1000

struct camera_broker {
    struct wl_event_loop *loop;
    char path[108];
    int listen_fd, client;
    struct wl_event_source *listen_source, *client_source;
    int fds[MAX_FDS], count;
};

static void drop_client(struct camera_broker *b)
{
    if (b->client_source)
        wl_event_source_remove(b->client_source);
    b->client_source = NULL;
    if (b->client >= 0)
        close(b->client);
    b->client = -1;
}

static void send_state(struct camera_broker *b)
{
    if (b->client < 0)
        return;
    struct camera_link_msg m = { .version = CAMERA_LINK_VERSION,
                                 .cameras = b->count > 1 ? (uint32_t)b->count - 1 : 0 };
    union {
        char buf[CMSG_SPACE(sizeof(int) * MAX_FDS)];
        struct cmsghdr align;
    } control;
    memset(&control, 0, sizeof(control));
    struct iovec iov = { &m, sizeof(m) };
    struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (m.cameras) {
        size_t bytes = sizeof(int) * (size_t)b->count;
        h.msg_control = control.buf;
        h.msg_controllen = CMSG_SPACE(bytes);
        struct cmsghdr *c = CMSG_FIRSTHDR(&h);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(bytes);
        memcpy(CMSG_DATA(c), b->fds, bytes);
    }
    if (sendmsg(b->client, &h, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
        logmsg("W", "camera: cannot reach the camera provider: %s", strerror(errno));
        drop_client(b);
    }
}

/* The provider never sends anything; readable means it is gone. */
static int on_client(int fd, uint32_t mask, void *data)
{
    struct camera_broker *b = data;
    char buf[64];
    (void)mask;
    ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
        drop_client(b);
    return 0;
}

static int on_listen(int fd, uint32_t mask, void *data)
{
    struct camera_broker *b = data;
    (void)mask;
    int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0)
        return 0;
    struct ucred who;
    socklen_t len = sizeof(who);
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &who, &len) < 0 ||
        (who.uid != 0 && who.uid != ANDROID_SYSTEM && who.uid != geteuid())) {
        close(client);
        return 0;
    }
    drop_client(b); /* a restarted provider replaces the old one */
    b->client = client;
    b->client_source = wl_event_loop_add_fd(b->loop, client, WL_EVENT_READABLE, on_client, b);
    if (!b->client_source) {
        drop_client(b);
        return 0;
    }
    send_state(b);
    return 0;
}

static void close_fds(struct camera_broker *b)
{
    for (int i = 0; i < b->count; i++)
        close(b->fds[i]);
    b->count = 0;
}

struct camera_broker *camera_broker_new(struct wl_event_loop *loop, const char *path)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(a.sun_path)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    struct camera_broker *b = calloc(1, sizeof(*b));
    if (!b)
        return NULL;
    b->loop = loop;
    b->client = -1;
    strcpy(a.sun_path, path);
    strcpy(b->path, path);
    unlink(path);
    b->listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    mode_t old = umask(0177);
    int rc = b->listen_fd < 0 ? -1 : bind(b->listen_fd, (struct sockaddr *)&a, sizeof(a));
    umask(old);
    if (rc == 0 && (chown(path, 0, ANDROID_SYSTEM) < 0 || chmod(path, 0660) < 0) && geteuid() == 0)
        rc = -1;
    if (rc == 0)
        rc = listen(b->listen_fd, 4);
    if (rc == 0)
        b->listen_source = wl_event_loop_add_fd(loop, b->listen_fd, WL_EVENT_READABLE, on_listen, b);
    if (rc < 0 || !b->listen_source) {
        int e = errno;
        if (b->listen_fd >= 0)
            close(b->listen_fd);
        unlink(path);
        free(b);
        errno = e;
        return NULL;
    }
    return b;
}

void camera_broker_set(struct camera_broker *b, const int *fds, int count)
{
    if (!b || count > MAX_FDS) {
        for (int i = 0; i < count; i++)
            close(fds[i]);
        return;
    }
    if (!count && !b->count)
        return;
    close_fds(b);
    for (int i = 0; i < count; i++)
        b->fds[i] = fds[i];
    b->count = count;
    send_state(b);
}

void camera_broker_destroy(struct camera_broker *b)
{
    if (!b)
        return;
    drop_client(b);
    close_fds(b);
    wl_event_source_remove(b->listen_source);
    close(b->listen_fd);
    unlink(b->path);
    free(b);
}
