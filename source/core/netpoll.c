#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>

#include <3ds.h>

#include "appinfo.h"
#include "netpoll.h"
#include "xferturn.h"

u32 net_nap_ms(u32 waitedMs) {
    return waitedMs < 5 ? 1 : waitedMs < 50 ? 5 : waitedMs < 1000 ? 20 : 50;
}

void net_set_buffers(int fd) {
    int size = NET_SOCKET_BUFFER;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
}

void net_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, (flags < 0 ? 0 : flags) | O_NONBLOCK);
}

ssize_t net_recv(int fd, void* buffer, size_t size, u32 timeoutMs) {
    u32 waited = 0;
    while(true) {
        ssize_t r = recv(fd, buffer, size, 0);
        if(r >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            return r;
        }

        if(waited >= timeoutMs) {
            return -1;
        }

        u32 nap = net_nap_ms(waited);
        svcSleepThread((s64) nap * 1000000);
        waited += nap;
    }
}

void net_close_gently(int fd) {
    if(fd < 0) {
        return;
    }

    shutdown(fd, SHUT_WR);

    char rest[512];
    u32 waited = 0;
    while(waited < 2000) {
        ssize_t r = recv(fd, rest, sizeof(rest), 0);
        if(r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            break;
        }

        if(r < 0) {
            u32 nap = net_nap_ms(waited);
            svcSleepThread((s64) nap * 1000000);
            waited += nap;
        }
    }

    close(fd);
}

Thread net_server_thread(ThreadFunc entry, size_t stackSize) {
    bool isNew = false;
    Thread thread = NULL;
    if(R_SUCCEEDED(APT_CheckNew3DS(&isNew)) && isNew) {
        thread = threadCreate(entry, NULL, stackSize, 0x31, 2, false);
    }

    if(thread == NULL) {
        thread = threadCreate(entry, NULL, stackSize, 0x31, -2, false);
    }

    return thread;
}

int __real_poll(struct pollfd* fds, nfds_t nfds, int timeout);

static volatile net_wait_mode net_wait = NET_WAIT_POLL;

void net_set_wait_mode(net_wait_mode mode) {
    net_wait = mode;
}

net_wait_mode net_get_wait_mode() {
    return net_wait;
}

bool net_owner_polls(u32 waitedMs) {
    net_wait_mode mode = net_wait;
    return mode == NET_WAIT_POLL || (mode == NET_WAIT_HYBRID && waitedMs >= NET_HYBRID_NAP_MS);
}

int net_poll_owner(struct pollfd* fds, u32 count, u32 timeoutMs) {
    return __real_poll(fds, (nfds_t) count, (int) (timeoutMs < NET_OWNER_POLL_MS ? timeoutMs : NET_OWNER_POLL_MS));
}

static Thread net_watch_thread = NULL;
static volatile bool net_watch_run = false;
static volatile bool net_watch_paused = false;
static LightEvent net_watch_wake;
static volatile u32 net_watch_ip = 0;
static volatile u32 net_watch_asked = 0;   // osGetTime() (its low half) of the question under way, 0 for none.

static void net_watch_main(void* arg) {
    while(net_watch_run) {
        if(!net_watch_paused) {
            u32 now = (u32) osGetTime();
            net_watch_asked = now != 0 ? now : 1;
            net_watch_ip = (u32) gethostid();
            net_watch_asked = 0;
        }

        // Seldom during a transfer, whose own calls go through the same session.
        xferturn_status turn;
        xferturn_get(&turn);
        LightEvent_WaitTimeout(&net_watch_wake, (turn.busy ? 10000 : net_watch_ip != 0 ? 2000 : 500) * 1000000LL);
    }
}

void net_watch_start() {
    LightEvent_Init(&net_watch_wake, RESET_ONESHOT);
    net_watch_run = true;
    net_watch_thread = threadCreate(net_watch_main, NULL, 0x1000, 0x31, -2, false);
    if(net_watch_thread == NULL) {
        net_watch_run = false;
    }
}

bool net_watch_stop() {
    if(net_watch_thread == NULL) {
        return true;
    }

    net_watch_run = false;
    LightEvent_Signal(&net_watch_wake);
    // Not R_SUCCEEDED: a timeout's code is a positive number.
    if(threadJoin(net_watch_thread, 1000 * 1000000ULL) != 0) {
        return false;
    }

    threadFree(net_watch_thread);
    net_watch_thread = NULL;
    return true;
}

void net_watch_pause(bool paused) {
    net_watch_paused = paused;
    if(!paused && net_watch_thread != NULL) {
        LightEvent_Signal(&net_watch_wake);
    }
}

u32 net_host_id() {
    return net_watch_thread != NULL ? net_watch_ip : (u32) gethostid();
}

u32 net_held_ms() {
    u32 asked = net_watch_asked;
    return asked != 0 ? (u32) osGetTime() - asked : 0;
}

static u32 net_stuck_ms = 0;

void net_poll_main() {
    // Counted by frames, not by the clock: the time the console sleeps with a question under way is not the network's.
    static u64 last = 0;
    static u32 question = 0;
    u64 now = osGetTime();
    u32 frame = now - last < 100 ? (u32) (now - last) : 100;
    last = now;
    u32 asked = net_watch_asked;
    net_stuck_ms = asked != 0 && asked == question ? net_stuck_ms + frame : 0;
    question = asked;
}

bool net_stuck() {
    return net_stuck_ms >= NET_STUCK_MS;
}

void net_wait_begin() {
    if(net_watch_thread != NULL) {
        LightEvent_Signal(&net_watch_wake);
    }
}

bool net_wait_more(u32 waitedMs) {
    return waitedMs < 10000 && net_held_ms() < 1000;
}

#if NSA_DEBUG
static void net_hang_thread(void* arg) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    struct pollfd p = {.fd = fd, .events = POLLIN, .revents = 0};
    __real_poll(&p, 1, (int) (uintptr_t) arg);
    close(fd);
}

bool net_hang(u32 ms) {
    return threadCreate(net_hang_thread, (void*) (uintptr_t) ms, 0x1000, 0x30, -2, true) != NULL;
}
#endif

int __wrap_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
    if(nfds == 0) {
        // How curl sleeps when it has no socket to watch; libctru turns that
        // down with EINVAL, and curl would spin.
        if(timeout > 0) {
            svcSleepThread((s64) timeout * 1000000);
        }

        return 0;
    }

    if(timeout == 0) {
        return __real_poll(fds, nfds, 0);
    }

    u64 start = osGetTime();
    while(true) {
        int ready = __real_poll(fds, nfds, 0);
        if(ready != 0) {
            return ready;
        }

        u32 waited = (u32) (osGetTime() - start);
        if(timeout > 0 && waited >= (u32) timeout) {
            return 0;
        }

        u32 nap = net_nap_ms(waited);
        if(timeout > 0 && nap > (u32) timeout - waited) {
            nap = (u32) timeout - waited;
        }

        svcSleepThread((s64) nap * 1000000);
    }
}
