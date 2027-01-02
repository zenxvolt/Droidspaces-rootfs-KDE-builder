/*
 * ds-app-proxy: network for apps when the phone's firewall blocks them.
 *
 * The phone's Android filters packets by the user ID of their socket, and that
 * filter also sees the sockets of this container. Recent versions drop traffic
 * of every app UID that is not on the phone's own list, so apps in Waydroid
 * get no answer while root and system services work. Loopback is exempt.
 *
 * This program runs as root inside Android. Policy routing sends what apps
 * send to other machines to the loopback interface, TPROXY hands it to this
 * program, and it goes out again from a socket of root. TCP and UDP, IPv4 and
 * IPv6. The routes only exist inside the container's network namespace.
 *
 *   ds-app-proxy [--config FILE]     net.app_proxy=auto | on | off
 *
 * auto (default): starts only after an app UID gets no answer from the
 * container's gateway while root does. The result is remembered, so that apps
 * have a network from the beginning of the next start.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PORT 47180
#define TABLE "5180"
#define PRIORITY "5180"          /* before all of Android's own rules (10000+) */
#define APP_UIDS "10000-19997"
#define PROBE_UID 19998          /* an app UID that neither Android hands out; not proxied */
#define BLOCKED_PATH "/data/ds-app-proxy.blocked"
#define IFACE "eth0"
#define BUF 65536
#define CONNECT_TIMEOUT 20
#define TCP_IDLE 7200
#define HALF_IDLE 120
#define UDP_IDLE 120
#define MAX_REPLY 16

#ifndef IPV6_TRANSPARENT
#define IPV6_TRANSPARENT 75
#endif
#ifndef IPV6_RECVORIGDSTADDR
#define IPV6_RECVORIGDSTADDR 74
#endif
#ifndef IP_RECVORIGDSTADDR
#define IP_RECVORIGDSTADDR 20
#endif

typedef union {
    struct sockaddr sa;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
} addr_t;

enum kind { K_TCP_LISTEN, K_UDP_LISTEN, K_CLIENT, K_SERVER, K_UDP_OUT };

struct conn;
struct end {
    enum kind kind;
    int fd;
    uint32_t events;
    struct conn *conn;
    void *session;
};

struct flow { char *data; size_t off, len; bool eof, shut; };

struct conn {
    struct end client, server;
    struct flow up, down;
    bool connecting, dead, is6;
    time_t last;
    struct conn *next, **link;
};

struct reply { addr_t from; int fd; time_t last; };
struct session {
    struct end out;
    addr_t client;
    struct reply replies[MAX_REPLY];
    time_t last;
    struct session *next;
};

static int g_ep;
static struct conn *g_conns;
static struct session *g_sessions[256];
static time_t g_now;
static time_t g_v6_ok, g_v6_off_until;
static int g_v6_failures;
static bool g_v6_enabled, g_tried_rules;
static volatile sig_atomic_t g_stop;

static FILE *g_log;

static void say(const char *fmt, ...)
{
    va_list ap;
    if (g_log) {
        struct timespec ts;
        clock_gettime(CLOCK_BOOTTIME, &ts);
        fprintf(g_log, "[%ld] ", (long)ts.tv_sec);
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    va_start(ap, fmt);
    fprintf(stderr, "ds-app-proxy: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static socklen_t addr_len(const addr_t *a)
{
    return a->sa.sa_family == AF_INET6 ? sizeof(a->v6) : sizeof(a->v4);
}

static bool addr_same(const addr_t *a, const addr_t *b)
{
    if (a->sa.sa_family != b->sa.sa_family)
        return false;
    if (a->sa.sa_family == AF_INET)
        return a->v4.sin_port == b->v4.sin_port && a->v4.sin_addr.s_addr == b->v4.sin_addr.s_addr;
    return a->v6.sin6_port == b->v6.sin6_port &&
           !memcmp(&a->v6.sin6_addr, &b->v6.sin6_addr, sizeof(a->v6.sin6_addr));
}

static bool addr_is_loopback(const addr_t *a)
{
    return a->sa.sa_family == AF_INET ? (ntohl(a->v4.sin_addr.s_addr) >> 24) == 127
                                      : IN6_IS_ADDR_LOOPBACK(&a->v6.sin6_addr);
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

static int run(bool quiet, const char *const *argv)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (quiet) {
            int null = open("/dev/null", O_RDWR);
            dup2(null, 1);
            dup2(null, 2);
        }
        signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#define RUN(...)   run(false, (const char *const[]){ __VA_ARGS__, NULL })
#define QUIET(...) run(true, (const char *const[]){ __VA_ARGS__, NULL })

static bool iface_addr(int family, char *out, size_t size)
{
    struct ifaddrs *list, *i;
    bool found = false;
    if (getifaddrs(&list) < 0)
        return false;
    for (i = list; i && !found; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != family || strcmp(i->ifa_name, IFACE))
            continue;
        const void *raw = &((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        if (family == AF_INET6) {
            const struct in6_addr *a6 = &((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr;
            if (IN6_IS_ADDR_LINKLOCAL(a6))
                continue;
            raw = a6;
        }
        found = inet_ntop(family, raw, out, (socklen_t)size) != NULL;
    }
    freeifaddrs(list);
    return found;
}

static void rules_remove(const char *v)
{
    const char *ipt = v[1] == '4' ? "iptables" : "ip6tables";
    while (QUIET("ip", v, "rule", "del", "priority", PRIORITY) == 0) { }
    QUIET("ip", v, "route", "flush", "table", TABLE);
    while (QUIET(ipt, "-w", "-t", "mangle", "-D", "PREROUTING", "-j", "ds_app_proxy") == 0) { }
    QUIET(ipt, "-w", "-t", "mangle", "-F", "ds_app_proxy");
    QUIET(ipt, "-w", "-t", "mangle", "-X", "ds_app_proxy");
}

/* src: the container's address. Without it the kernel would pick the
 * destination's own address as the source for a "local" route. */
static bool rules_add(const char *v, const char *src)
{
    bool six = v[1] == '6';
    const char *ipt = six ? "ip6tables" : "iptables", *on = six ? "::1" : "127.0.0.1";
    char port[8];
    snprintf(port, sizeof(port), "%d", PORT);
    rules_remove(v);
    int bad = 0;
    bad |= RUN(ipt, "-w", "-t", "mangle", "-N", "ds_app_proxy");
    static const char *const protocols[] = { "tcp", "udp" };
    for (int i = 0; i < 2; i++)
        bad |= RUN(ipt, "-w", "-t", "mangle", "-A", "ds_app_proxy", "-i", "lo", "-p", protocols[i],
                   "-m", "addrtype", "!", "--dst-type", "LOCAL", "-j", "TPROXY",
                   "--on-ip", on, "--on-port", port);
    bad |= RUN(ipt, "-w", "-t", "mangle", "-I", "PREROUTING", "-j", "ds_app_proxy");
    bad |= RUN("ip", v, "route", "add", "local", "default", "dev", "lo", "src", src, "table", TABLE);
    /* Neighbours on the link are not reached through a proxy. */
    if (six) {
        bad |= RUN("ip", v, "route", "add", "throw", "ff00::/8", "table", TABLE);
        bad |= RUN("ip", v, "route", "add", "throw", "fe80::/10", "table", TABLE);
    } else {
        bad |= RUN("ip", v, "route", "add", "throw", "224.0.0.0/4", "table", TABLE);
        bad |= RUN("ip", v, "route", "add", "throw", "255.255.255.255/32", "table", TABLE);
    }
    bad |= RUN("ip", v, "rule", "add", "priority", PRIORITY, "uidrange", APP_UIDS, "lookup", TABLE);
    if (bad)
        rules_remove(v);
    return !bad;
}

/* Apps must fail at once on an address family that leads nowhere, so that
 * they try the other one: through the proxy every connection seems to open. */
static void v6_refuse(void)
{
    rules_remove("-6");
    RUN("ip", "-6", "route", "add", "unreachable", "default", "table", TABLE);
    RUN("ip", "-6", "rule", "add", "priority", PRIORITY, "uidrange", APP_UIDS, "lookup", TABLE);
    g_v6_enabled = false;
}

/* ------------------------------------------------------------------------- */
/* Is there anything to work around?                                         */
/* ------------------------------------------------------------------------- */

/* 1: some answer (even a refusal), 0: none, -1: could not try. */
static int answers(const addr_t *to, uid_t uid, int timeout_ms)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        gid_t inet = 3003; /* AID_INET: some kernels want it for any socket */
        if (uid && (setgroups(1, &inet) < 0 || setresgid(uid, uid, uid) < 0 || setresuid(uid, uid, uid) < 0))
            _exit(2);
        int fd = socket(to->sa.sa_family, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (fd < 0)
            _exit(errno == EPERM || errno == EACCES ? 1 : 2);
        int err = 0;
        if (connect(fd, &to->sa, addr_len(to)) < 0)
            err = errno;
        if (err == EINPROGRESS) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            if (poll(&p, 1, timeout_ms) <= 0)
                _exit(1);
            socklen_t len = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        }
        _exit(err == 0 || err == ECONNREFUSED ? 0 : 1);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    if (!WIFEXITED(status) || WEXITSTATUS(status) > 1)
        return -1;
    return WEXITSTATUS(status) == 0;
}

/* The gateway answers by itself, so nothing outside has to be contacted. If
 * the phone drops such packets, public resolvers Android uses anyway decide. */
static int apps_blocked(void)
{
    addr_t to[3];
    int n = 0;
    char own[INET6_ADDRSTRLEN];
    if (!iface_addr(AF_INET, own, sizeof(own)))
        return -1;
    memset(to, 0, sizeof(to));
    for (int i = 0; i < 3; i++)
        to[i].v4.sin_family = AF_INET;
    inet_pton(AF_INET, own, &to[n].v4.sin_addr);
    to[n].v4.sin_addr.s_addr = htonl((ntohl(to[n].v4.sin_addr.s_addr) & 0xffff0000u) | 1);
    to[n++].v4.sin_port = htons(1);
    inet_pton(AF_INET, "1.1.1.1", &to[n].v4.sin_addr);
    to[n++].v4.sin_port = htons(443);
    inet_pton(AF_INET, "8.8.8.8", &to[n].v4.sin_addr);
    to[n++].v4.sin_port = htons(443);
    for (int i = 0; i < n; i++) {
        int timeout = i == 0 ? 700 : 2500; /* the gateway is this phone */
        if (answers(&to[i], 0, timeout) == 1) {
            int app = answers(&to[i], PROBE_UID, timeout);
            if (app == 0)
                app = answers(&to[i], PROBE_UID, timeout); /* a lost packet is not a filter */
            return app < 0 ? -1 : !app;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/* TCP                                                                       */
/* ------------------------------------------------------------------------- */

static void watch(struct end *e, uint32_t events)
{
    if (e->fd < 0 || e->events == events)
        return;
    struct epoll_event ev = { .events = events, .data.ptr = e };
    epoll_ctl(g_ep, EPOLL_CTL_MOD, e->fd, &ev);
    e->events = events;
}

static bool watch_new(struct end *e, uint32_t events)
{
    struct epoll_event ev = { .events = events, .data.ptr = e };
    e->events = events;
    return epoll_ctl(g_ep, EPOLL_CTL_ADD, e->fd, &ev) == 0;
}

/* Memory is freed after the current batch of events, which may mention it. */
static void conn_kill(struct conn *c, bool reset)
{
    if (c->dead)
        return;
    c->dead = true;
    if (reset) {
        struct linger l = { 1, 0 };
        setsockopt(c->client.fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    }
    close(c->client.fd);
    if (c->server.fd >= 0)
        close(c->server.fd);
    c->client.fd = c->server.fd = -1;
}

static void conns_reap(void)
{
    for (struct conn **p = &g_conns; *p;) {
        struct conn *c = *p;
        if (!c->dead) {
            p = &c->next;
            continue;
        }
        *p = c->next;
        free(c->up.data);
        free(c->down.data);
        free(c);
    }
}

/* Moves what it can from one side to the other. False on a broken socket. */
static bool pump(struct flow *f, int from, int to)
{
    for (int round = 0; round < 8; round++) {
        if (f->len == 0 && !f->eof) {
            if (!f->data && !(f->data = malloc(BUF)))
                return false;
            ssize_t n = recv(from, f->data, BUF, MSG_DONTWAIT);
            if (n == 0)
                f->eof = true;
            else if (n < 0)
                return errno == EAGAIN || errno == EINTR;
            else {
                f->off = 0;
                f->len = (size_t)n;
            }
        }
        if (f->len) {
            ssize_t n = send(to, f->data + f->off, f->len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0)
                return errno == EAGAIN || errno == EINTR;
            f->off += (size_t)n;
            f->len -= (size_t)n;
            if (f->len)
                return true;
        }
        if (f->eof) {
            if (!f->shut)
                shutdown(to, SHUT_WR);
            f->shut = true;
            return true;
        }
    }
    return true;
}

static void conn_update(struct conn *c)
{
    if (c->up.shut && c->down.shut) {
        conn_kill(c, false);
        return;
    }
    if (c->connecting) {
        watch(&c->client, 0);
        watch(&c->server, EPOLLOUT);
        return;
    }
    watch(&c->client, (!c->up.eof && !c->up.len ? EPOLLIN : 0) | (c->down.len ? EPOLLOUT : 0));
    watch(&c->server, (!c->down.eof && !c->down.len ? EPOLLIN : 0) | (c->up.len ? EPOLLOUT : 0));
}

static void v6_result(bool ok)
{
    if (ok) {
        g_v6_ok = g_now;
        g_v6_failures = 0;
    } else if (++g_v6_failures >= 2 && g_now - g_v6_ok > 60 && g_v6_enabled) {
        say("IPv6 leads nowhere; apps use IPv4 for the next five minutes");
        v6_refuse();
        g_v6_off_until = g_now + 300;
        g_v6_failures = 0;
    }
}

static void conn_event(struct end *e, uint32_t events)
{
    struct conn *c = e->conn;
    if (c->dead)
        return;
    c->last = g_now;
    if (c->connecting) {
        if (e->kind == K_CLIENT) {          /* only an error or hangup gets here */
            conn_kill(c, true);
            return;
        }
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(c->server.fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (c->is6 && err != ECONNREFUSED)
            v6_result(err == 0);
        if (err) {
            conn_kill(c, true);
            return;
        }
        c->connecting = false;
    } else if (events & EPOLLERR) {
        conn_kill(c, true);
        return;
    }
    if (!pump(&c->up, c->client.fd, c->server.fd) || !pump(&c->down, c->server.fd, c->client.fd)) {
        conn_kill(c, true);
        return;
    }
    conn_update(c);
}

static void tcp_accept(int listener)
{
    for (int i = 0; i < 64; i++) {
        addr_t to;
        socklen_t len = sizeof(to);
        int fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            return;
        struct conn *c = calloc(1, sizeof(*c));
        /* TPROXY leaves the destination in place: it is our local address. */
        if (!c || getsockname(fd, &to.sa, &len) < 0 || addr_is_loopback(&to)) {
            free(c);
            close(fd);
            continue;
        }
        int one = 1;
        int out = socket(to.sa.sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        c->client = (struct end){ .kind = K_CLIENT, .fd = fd, .conn = c };
        c->server = (struct end){ .kind = K_SERVER, .fd = out, .conn = c };
        c->is6 = to.sa.sa_family == AF_INET6;
        c->connecting = true;
        c->last = g_now;
        c->next = g_conns;
        g_conns = c;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (out >= 0)
            setsockopt(out, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (out < 0 || (connect(out, &to.sa, len) < 0 && errno != EINPROGRESS)) {
            if (c->is6)
                v6_result(false);
            conn_kill(c, true);
            continue;
        }
        if (!watch_new(&c->client, 0) || !watch_new(&c->server, EPOLLOUT))
            conn_kill(c, true);
    }
}

/* ------------------------------------------------------------------------- */
/* UDP: one outgoing socket per app socket, so peers see one stable port     */
/* ------------------------------------------------------------------------- */

static unsigned session_slot(const addr_t *a)
{
    return (a->sa.sa_family == AF_INET ? ntohs(a->v4.sin_port) : ntohs(a->v6.sin6_port)) & 255;
}

static int transparent_socket(int family, int type)
{
    int fd = socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), one = 1;
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int rc = family == AF_INET ? setsockopt(fd, IPPROTO_IP, IP_TRANSPARENT, &one, sizeof(one))
                               : setsockopt(fd, IPPROTO_IPV6, IPV6_TRANSPARENT, &one, sizeof(one));
    if (family == AF_INET6)
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    if (rc < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static struct session *session_get(const addr_t *client)
{
    struct session **head = &g_sessions[session_slot(client)], *s;
    for (s = *head; s; s = s->next)
        if (addr_same(&s->client, client))
            return s;
    s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->client = *client;
    s->out = (struct end){ .kind = K_UDP_OUT, .session = s,
        .fd = socket(client->sa.sa_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0) };
    if (s->out.fd < 0 || !watch_new(&s->out, EPOLLIN)) {
        if (s->out.fd >= 0)
            close(s->out.fd);
        free(s);
        return NULL;
    }
    for (int i = 0; i < MAX_REPLY; i++)
        s->replies[i].fd = -1;
    s->next = *head;
    *head = s;
    return s;
}

static void udp_from_app(int listener)
{
    static char buf[BUF];
    for (int i = 0; i < 64; i++) {
        addr_t from, to;
        char control[256];
        struct iovec iov = { buf, sizeof(buf) };
        struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov,
                            .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
        memset(&from, 0, sizeof(from));
        ssize_t n = recvmsg(listener, &m, MSG_DONTWAIT);
        if (n < 0)
            return;
        bool have = false;
        memset(&to, 0, sizeof(to));
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVORIGDSTADDR) {
                memcpy(&to.v4, CMSG_DATA(c), sizeof(to.v4));
                have = true;
            } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_RECVORIGDSTADDR) {
                memcpy(&to.v6, CMSG_DATA(c), sizeof(to.v6));
                have = true;
            }
        }
        if (!have || addr_is_loopback(&to))
            continue;
        struct session *s = session_get(&from);
        if (!s)
            continue;
        s->last = g_now;
        sendto(s->out.fd, buf, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL, &to.sa, addr_len(&to));
    }
}

/* The app expects the answer from the address it wrote to. */
static int reply_socket(struct session *s, const addr_t *from)
{
    struct reply *slot = &s->replies[0];
    for (int i = 0; i < MAX_REPLY; i++) {
        struct reply *r = &s->replies[i];
        if (r->fd >= 0 && addr_same(&r->from, from)) {
            r->last = g_now;
            return r->fd;
        }
        if (slot->fd >= 0 && (r->fd < 0 || r->last < slot->last))
            slot = r;
    }
    if (slot->fd >= 0)
        close(slot->fd);
    slot->fd = transparent_socket(from->sa.sa_family, SOCK_DGRAM);
    if (slot->fd < 0)
        return -1;
    int small = 1; /* it only sends */
    setsockopt(slot->fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    if (bind(slot->fd, &from->sa, addr_len(from)) < 0) {
        close(slot->fd);
        slot->fd = -1;
        return -1;
    }
    slot->from = *from;
    slot->last = g_now;
    return slot->fd;
}

static void udp_from_net(struct session *s)
{
    static char buf[BUF];
    for (int i = 0; i < 64; i++) {
        addr_t from;
        socklen_t len = sizeof(from);
        memset(&from, 0, sizeof(from));
        ssize_t n = recvfrom(s->out.fd, buf, sizeof(buf), MSG_DONTWAIT, &from.sa, &len);
        if (n < 0) {
            if (errno == EAGAIN)
                return;
            continue; /* an ICMP error for an earlier packet */
        }
        int fd = reply_socket(s, &from);
        if (fd >= 0)
            sendto(fd, buf, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL, &s->client.sa,
                   addr_len(&s->client));
        s->last = g_now;
    }
}

static void expire(bool all)
{
    for (struct conn *c = g_conns; c; c = c->next) {
        long idle = (long)(g_now - c->last);
        bool half = c->up.shut || c->down.shut;
        if (!c->dead && (all || idle > (c->connecting ? CONNECT_TIMEOUT : half ? HALF_IDLE : TCP_IDLE))) {
            if (c->connecting && c->is6)
                v6_result(false);
            conn_kill(c, true);
        }
    }
    conns_reap();
    for (int i = 0; i < 256; i++)
        for (struct session **p = &g_sessions[i]; *p;) {
            struct session *s = *p;
            if (!all && g_now - s->last <= UDP_IDLE) {
                p = &s->next;
                continue;
            }
            *p = s->next;
            close(s->out.fd);
            for (int r = 0; r < MAX_REPLY; r++)
                if (s->replies[r].fd >= 0)
                    close(s->replies[r].fd);
            free(s);
        }
}

/* ------------------------------------------------------------------------- */

static bool listen_on(struct end *e, int family, int type)
{
    int one = 1;
    addr_t a;
    memset(&a, 0, sizeof(a));
    a.sa.sa_family = (sa_family_t)family;
    if (family == AF_INET) {
        a.v4.sin_port = htons(PORT);
        a.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else {
        a.v6.sin6_port = htons(PORT);
        a.v6.sin6_addr = in6addr_loopback;
    }
    e->kind = type == SOCK_STREAM ? K_TCP_LISTEN : K_UDP_LISTEN;
    e->fd = transparent_socket(family, type);
    if (e->fd < 0)
        return false;
    if (type == SOCK_DGRAM) {
        if (family == AF_INET)
            setsockopt(e->fd, IPPROTO_IP, IP_RECVORIGDSTADDR, &one, sizeof(one));
        else
            setsockopt(e->fd, IPPROTO_IPV6, IPV6_RECVORIGDSTADDR, &one, sizeof(one));
        int size = 1 << 20;
        setsockopt(e->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    }
    if (bind(e->fd, &a.sa, addr_len(&a)) < 0 || (type == SOCK_STREAM && listen(e->fd, 256) < 0) ||
        !watch_new(e, EPOLLIN)) {
        close(e->fd);
        e->fd = -1;
        return false;
    }
    return true;
}

static void remember(bool blocked)
{
    if (!blocked) {
        unlink(BLOCKED_PATH);
        return;
    }
    int fd = open(BLOCKED_PATH, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0)
        close(fd);
}

/* In a child, because it waits for answers. */
static void recheck(void)
{
    if (fork() == 0) {
        if (apps_blocked() == 0)
            remember(false); /* the next start goes without the proxy */
        _exit(0);
    }
}

static void on_signal(int signo)
{
    (void)signo;
    g_stop = 1;
}

static char g_mode[8] = "auto";

static void read_config(const char *path)
{
    char line[512];
    FILE *f = fopen(path, "re");
    while (f && fgets(line, sizeof(line), f))
        sscanf(line, " net.app_proxy = %7[a-z]", g_mode);
    if (f)
        fclose(f);
}

static void refresh(char *src4, char *src6, bool six)
{
    char now4[INET6_ADDRSTRLEN] = "", now6[INET6_ADDRSTRLEN] = "";
    if (iface_addr(AF_INET, now4, sizeof(now4)) && strcmp(now4, src4)) {
        bool ok = rules_add("-4", now4);
        if (ok)
            say("apps reach IPv4 through the proxy (from %s)", now4);
        else if (!g_tried_rules)
            say("cannot set up the IPv4 redirection");
        g_tried_rules = !ok;
        if (ok)
            strcpy(src4, now4);
    }
    if (!six || g_now < g_v6_off_until)
        return;
    if (!iface_addr(AF_INET6, now6, sizeof(now6))) {
        if (*src6 || !g_v6_off_until)
            v6_refuse();
        *src6 = 0;
        g_v6_off_until = g_now + 30;
    } else if (strcmp(now6, src6) || !g_v6_enabled) {
        g_v6_enabled = rules_add("-6", now6);
        if (g_v6_enabled) {
            say("apps reach IPv6 through the proxy (from %s)", now6);
            strcpy(src6, now6);
        } else {
            v6_refuse();
            g_v6_off_until = g_now + 300;
        }
    }
}

int main(int argc, char **argv)
{
    const char *config = "/system/etc/droidspaces-waydroid.conf";
    if (argc == 3 && !strcmp(argv[1], "--config"))
        config = argv[2];
    read_config(config);
    g_log = fopen("/ds-app-proxy.log", "we");
    setenv("PATH", "/system/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    struct rlimit files = { 16384, 16384 };
    if (setrlimit(RLIMIT_NOFILE, &files) < 0 && getrlimit(RLIMIT_NOFILE, &files) == 0) {
        files.rlim_cur = files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }

    rules_remove("-4"); /* left over from a crash */
    rules_remove("-6");
    if (!strcmp(g_mode, "off")) {
        say("turned off with net.app_proxy=off");
        while (!g_stop)
            pause();
        return 0;
    }

    int last = -2;
    bool remembered = !strcmp(g_mode, "auto") && access(BLOCKED_PATH, F_OK) == 0;
    if (remembered)
        say("apps were blocked last time; starting the proxy right away");
    while (!g_stop && !remembered && strcmp(g_mode, "on")) {
        int blocked = apps_blocked();
        if (blocked == 1) {
            say("the phone's firewall blocks apps in this container; starting the proxy");
            remember(true);
            break;
        }
        if (blocked != last && blocked == 0)
            say("apps reach the network directly; no proxy needed");
        last = blocked;
        /* No network yet: soon again. Otherwise the phone may change its mind. */
        sleep(blocked < 0 ? 1 : 60);
    }
    if (g_stop)
        return 0;

    g_ep = epoll_create1(EPOLL_CLOEXEC);
    struct end tcp4, udp4, tcp6, udp6;
    memset(&tcp4, 0, sizeof(tcp4));
    udp4 = tcp6 = udp6 = tcp4;
    if (!listen_on(&tcp4, AF_INET, SOCK_STREAM) || !listen_on(&udp4, AF_INET, SOCK_DGRAM)) {
        say("cannot open the proxy sockets: %s", strerror(errno));
        return 1;
    }
    bool six = listen_on(&tcp6, AF_INET6, SOCK_STREAM) && listen_on(&udp6, AF_INET6, SOCK_DGRAM);

    char src4[INET6_ADDRSTRLEN] = "", src6[INET6_ADDRSTRLEN] = "";
    time_t next = 0, check = 0;
    while (!g_stop) {
        struct epoll_event events[128];
        struct timespec ts;
        int n = epoll_wait(g_ep, events, 128, *src4 ? 5000 : 500);
        clock_gettime(CLOCK_BOOTTIME, &ts);
        g_now = ts.tv_sec;
        for (int i = 0; i < n; i++) {
            struct end *e = events[i].data.ptr;
            switch (e->kind) {
            case K_TCP_LISTEN: tcp_accept(e->fd); break;
            case K_UDP_LISTEN: udp_from_app(e->fd); break;
            case K_UDP_OUT:    udp_from_net(e->session); break;
            default:           conn_event(e, events[i].events); break;
            }
        }
        conns_reap();
        if (g_now >= next) {
            next = g_now + (*src4 ? 5 : 1);
            expire(false);
            refresh(src4, src6, six);
            while (waitpid(-1, NULL, WNOHANG) > 0) { }
            if (!check)
                check = g_now + 60;
            if (remembered && g_now >= check) {
                remembered = false;
                recheck();
            }
        }
    }
    rules_remove("-4");
    rules_remove("-6");
    expire(true);
    return 0;
}
