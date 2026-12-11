#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Leave room for dhcpcd's default 64-second backoff plus its 1s jitter. */
#define RENEW_INTERVAL 65
#define MAX_RETRY_INTERVAL 32

enum renew_result {
    RENEW_COMPLETE,
    RENEW_NO_LISTENER,
    RENEW_RETRY
};

static enum renew_result
renew_error(int error, const char *operation)
{
    switch (error) {
    case EAGAIN:
    case EINTR:
    case EMFILE:
    case ENFILE:
    case ENOBUFS:
    case ENOMEM:
    case ETIMEDOUT:
        errno = error;
        return RENEW_RETRY;
    default:
        warnc(error, "DHCP renewal %s", operation);
        return RENEW_COMPLETE;
    }
}

static enum renew_result
renew_at(const char *path)
{
    static const char request[] = "dhcpcd\0-N\0wifibox0";
    struct sockaddr_un addr = {0};
    const struct timeval timeout = { .tv_sec = 3 };
    int fd, error, response;
    ssize_t n;

    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    addr.sun_len = SUN_LEN(&addr);

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == -1)
        return renew_error(errno, "socket");

    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
        sizeof(timeout)) == -1 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
        sizeof(timeout)) == -1) {
        error = errno;
        close(fd);
        return renew_error(error, "socket timeout");
    }

    if (connect(fd, (struct sockaddr *)&addr, addr.sun_len) == -1) {
        error = errno;
        close(fd);
        if (error == ENOENT || error == ECONNREFUSED)
            return RENEW_NO_LISTENER;
        return renew_error(error, "connect");
    }

    n = send(fd, request, sizeof(request), MSG_NOSIGNAL);
    if (n != (ssize_t)sizeof(request)) {
        warnc(n == -1 ? errno : EIO, "DHCP renewal send (delivery unknown)");
    } else {
        n = recv(fd, &response, sizeof(response), MSG_WAITALL);
        if (n != (ssize_t)sizeof(response)) {
            warnc(n == -1 ? errno : EPROTO,
                "DHCP renewal acknowledgment (delivery unknown)");
        } else if (response != 0) {
            warnc(response, "DHCP renewal rejected");
        } else {
            puts("DHCP renewal request sent");
            fflush(stdout);
        }
    }

    close(fd);
    return RENEW_COMPLETE;
}

static struct timespec
monotime(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        err(EXIT_FAILURE, "clock_gettime");
    return now;
}

static bool
marker_changed(int fd, struct timespec *mtime)
{
    struct stat st;
    bool changed;

    if (fstat(fd, &st) == -1)
        err(EXIT_FAILURE, "fstat marker");
    if (st.st_nlink == 0)
        errx(EXIT_FAILURE, "Marker invalidated");
    changed = timespeccmp(mtime, &st.st_mtim, !=);
    *mtime = st.st_mtim;
    return changed;
}

int
main(int argc, char **argv)
{
    struct kevent ev;
    struct stat st;
    struct timespec mtime, now, remaining, next = {0};
    int fd, kq, dirfd, n, retry_interval = 1;
    enum renew_result result;
    bool pending;

    if (argc != 2)
        errx(EXIT_FAILURE, "Usage: wifibox-dhcp-watch directory");

    dirfd = open(argv[1],
        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirfd == -1)
        err(EXIT_FAILURE, "open directory");

    fd = openat(dirfd, "wifibox-dhcp-marker",
        O_RDONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC,
        0644);
    if (fd == -1)
        err(EXIT_FAILURE, "open marker");

    close(dirfd);

    if (fstat(fd, &st) == -1)
        err(EXIT_FAILURE, "fstat");

    if (!S_ISREG(st.st_mode))
        errx(EXIT_FAILURE, "Invalid marker");

    kq = kqueue();
    if (kq == -1)
        err(EXIT_FAILURE, "kqueue");

    EV_SET(&ev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
        NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE,
        0, NULL);

    if (kevent(kq, &ev, 1, NULL, 0, NULL) == -1)
        err(EXIT_FAILURE, "kevent");

    mtime = st.st_mtim;
    pending = marker_changed(fd, &mtime);
    for (;;) {
        if (pending) {
            now = monotime();
            if (timespeccmp(&next, &now, >))
                timespecsub(&next, &now, &remaining);
            else
                timespecclear(&remaining);
        }

        n = kevent(kq, NULL, 0, &ev, 1, pending ? &remaining : NULL);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            err(EXIT_FAILURE, "kevent");
        }
        if (n != 0) {
            if (ev.flags & EV_ERROR)
                errc(EXIT_FAILURE, (int)ev.data, "Marker event");
            if (ev.fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))
                errx(EXIT_FAILURE, "Marker invalidated");
            if ((ev.fflags & NOTE_ATTRIB) && marker_changed(fd, &mtime))
                pending = true;
        }
        if (!pending)
            continue;

        now = monotime();
        if (timespeccmp(&now, &next, <))
            continue;

        /* Include marker changes already visible before this attempt. */
        marker_changed(fd, &mtime);
        result = renew_at("/var/run/dhcpcd/wifibox0.sock");
        if (result == RENEW_NO_LISTENER)
            result = renew_at("/var/run/dhcpcd/wifibox0-4.sock");
        if (result == RENEW_NO_LISTENER)
            result = renew_at("/var/run/dhcpcd/sock");
        if (result != RENEW_COMPLETE) {
            if (retry_interval == 1) {
                if (result == RENEW_NO_LISTENER)
                    warnx("DHCP renewal deferred (no dhcpcd listener)");
                else
                    warnc(errno, "DHCP renewal deferred before sending");
            }
            next = monotime();
            next.tv_sec += retry_interval;
            if (retry_interval < MAX_RETRY_INTERVAL)
                retry_interval *= 2;
        } else {
            pending = false;
            retry_interval = 1;
            next = monotime();
            next.tv_sec += RENEW_INTERVAL;
        }
    }
}
