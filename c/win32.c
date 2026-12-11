/*
 * Winsock for libhttp: the contract of c/posix.c, on Windows.
 *
 * Handles cross into Echo as int32, the same as a POSIX fd. A SOCKET and
 * a wepoll handle are kernel handles: multiples of 4, far below 2^31. A
 * file is a UCRT fd, what std::io::file::fd() hands out. A UCRT fd can
 * have the same number as a live socket, which is why a file and an event
 * set each have a close of their own (http_close_file, http_ev_close).
 *
 * The event set is wepoll (c/wepoll, epoll over AFD), compiled into this
 * file with its entry points renamed to http__epoll_*, so a program that
 * also links libtcp's copy sees no duplicate. It is safe to
 * arm from a worker while the reactor waits: wepoll submits the new poll
 * at once. It has no EPOLLEXCLUSIVE, so every reactor hears of every
 * connection, as on kqueue.
 *
 * Differences from posix.c, each where it happens:
 * - no MSG_DONTWAIT: a read that must not wait asks WSAPoll first, and
 *   http_dontwait_sends says no, so a send that must not wait has
 *   FIONBIO on the socket (darwin's path).
 * - no sendfile: http_sendfile reads the file at the offset and sends it.
 * - a send takes at most SEND_STEP. Winsock buffers the whole of one send
 *   whenever its queue has room, however big the send is, so a client that
 *   reads nothing would never fill it and never be handed to the reactor.
 * - close of a socket drops it from every event set first, as close does
 *   for epoll on linux. wepoll would otherwise keep a stale entry for a
 *   handle value the next accept may reuse.
 * - a timed-out blocking send or receive (WSAETIMEDOUT) is a failure,
 *   never RECV_AGAIN: Winsock leaves the socket in an unknown state and
 *   part of the buffer may have gone, so a retry could send bytes twice.
 * - a UCRT call given an fd that is not open fails with EBADF rather than
 *   ending the process through the invalid-parameter handler.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

/* Windows 8: WaitOnAddress. wepoll lowers this after windows.h is already in */
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>

#include <io.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

#define epoll_create http__epoll_create
#define epoll_create1 http__epoll_create1
#define epoll_close http__epoll_close
#define epoll_ctl http__epoll_ctl
#define epoll_wait http__epoll_wait
#include "wepoll/wepoll.c"

#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

/* UCRT's stdlib.h has it; declared again for headers that leave it out */
_invalid_parameter_handler __cdecl _set_thread_local_invalid_parameter_handler(_invalid_parameter_handler handler);

/* the MSVC headers have no ssize_t */
#define ssize_t SSIZE_T

#define DRAIN_MS 2000
#define IO_TIMEOUT_MS 10000
#define RECV_AGAIN (-3)
#define DRAIN_CAP (4 * 1024 * 1024)
#define DRAIN_STEP (256 * 1024)

/*
 * The most one send hands Winsock. Its queue takes a whole send while it is
 * below the send buffer, so bounding each one bounds what a client that
 * reads nothing can make the kernel hold, as the send buffer does on POSIX.
 * About a MiB, as a POSIX kernel holds a few: much less, and what is left
 * of a response of a few MiB passes OUTBOUND_CAP, so the worker writes it
 * itself, blocked, instead of handing it to the reactor. The same size as
 * the Echo side's FILE_CHUNK.
 */
#define SEND_STEP (1024 * 1024)

/* the send buffer of an accepted connection: see sendbuf */
#define SEND_BUF (512 * 1024)

/* the last failure of this thread: a WSA or Win32 code, what errno is in posix.c */
static _Thread_local int g_code;
static _Thread_local char g_err[128];

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static int g_startup;

/* every open event set, for http_close to drop a socket from */
static SRWLOCK g_evs_lock = SRWLOCK_INIT;
static HANDLE *g_evs;
static int g_nevs;
static int g_capevs;

static BOOL CALLBACK startup(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    WSADATA data;

    (void)once;
    (void)param;
    (void)ctx;

    g_startup = WSAStartup(MAKEWORD(2, 2), &data);
    return TRUE;
}

/* 0 once Winsock is up */
static int ready(void)
{
    if (!InitOnceExecuteOnce(&g_once, startup, NULL, NULL)) {
        g_code = (int)GetLastError();
        return -1;
    }

    if (g_startup != 0) {
        g_code = g_startup;
        return -1;
    }

    return 0;
}

/*
 * The UCRT ends the process when _get_osfhandle, _dup or _close is given an
 * fd that is not open. With this handler on the thread they return their
 * failure (EBADF) instead, as the POSIX calls do.
 */
static void ignore_invalid(const wchar_t *expr, const wchar_t *func, const wchar_t *file, unsigned int line, uintptr_t reserved)
{
    (void)expr;
    (void)func;
    (void)file;
    (void)line;
    (void)reserved;
}

/* the Win32 or WSA code for a UCRT errno, for http_errstr and http_is_fd_limit */
static int code_of_errno(int err)
{
    if (err == EMFILE) {
        return WSAEMFILE;
    }

    if (err == EBADF) {
        return ERROR_INVALID_HANDLE;
    }

    return ERROR_GEN_FAILURE;
}

static HANDLE os_handle(int fd)
{
    _invalid_parameter_handler old = _set_thread_local_invalid_parameter_handler(ignore_invalid);
    HANDLE h = (HANDLE)_get_osfhandle(fd);

    _set_thread_local_invalid_parameter_handler(old);
    return h;
}

/* -1, with the socket call's failure kept for http_errstr */
static int sock_fail(void)
{
    g_code = WSAGetLastError();
    return -1;
}

static int would_block(void)
{
    return g_code == WSAEWOULDBLOCK;
}

static SOCKET as_socket(int fd)
{
    return (SOCKET)(uintptr_t)(unsigned int)fd;
}

/* the socket as an int32, or -1 (closed) when a handle ever came out larger */
static int as_fd(SOCKET s)
{
    if (s > (SOCKET)INT_MAX) {
        closesocket(s);
        g_code = WSAEMFILE;
        return -1;
    }

    return (int)s;
}

static int no_inherit(SOCKET s)
{
    /* an accepted socket does not reliably carry WSA_FLAG_NO_HANDLE_INHERIT over */
    return SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0) ? 0 : -1;
}

static int blocking(SOCKET s, int on)
{
    u_long mode = on ? 0 : 1;

    return ioctlsocket(s, FIONBIO, &mode) == 0 ? 0 : sock_fail();
}

/*
 * Overlapped, as socket() makes them: SO_RCVTIMEO and SO_SNDTIMEO only work
 * on a WSASocket socket that has the flag.
 */
static SOCKET open_socket(int family, int type, int protocol)
{
    return WSASocketW(family, type, protocol, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

static int iotimeout(SOCKET s)
{
    DWORD ms = IO_TIMEOUT_MS;

    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms) != 0) {
        return sock_fail();
    }

    return setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof ms) == 0 ? 0 : sock_fail();
}

/*
 * A fixed send buffer, below SEND_STEP. Left alone, Windows sizes it from
 * the ideal send backlog and can grow it past a whole response, which then
 * goes into the kernel at once for a client that reads nothing. Fixed, the
 * queue takes one send (the one that finds it empty) and no more until the
 * client reads. It costs the tuning: one connection on a long, fast path
 * moves at most SEND_BUF per round trip.
 */
static int sendbuf(SOCKET s)
{
    int size = SEND_BUF;

    return setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&size, sizeof size) == 0 ? 0 : sock_fail();
}

static int nodelay(SOCKET s)
{
    BOOL one = TRUE;

    return setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one) == 0 ? 0 : sock_fail();
}

static int family_of(const char *host)
{
    if (host != NULL && strchr(host, ':') != NULL) {
        return AF_INET6;
    }

    return AF_INET;
}

static int clamp_len(size_t n)
{
    return n > (size_t)INT_MAX ? INT_MAX : (int)n;
}

/* a send's length: at most SEND_STEP, see there */
static int send_len(size_t n)
{
    return n > (size_t)SEND_STEP ? SEND_STEP : (int)n;
}

/* 1 when a read on s would not wait, 0 when it would, -1 on an error */
static int readable_now(SOCKET s)
{
    WSAPOLLFD pfd;
    int rc;

    pfd.fd = s;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;

    rc = WSAPoll(&pfd, 1, 0);
    if (rc < 0) {
        return sock_fail();
    }

    return rc > 0 ? 1 : 0;
}

int http_listen(const char *host, int port, int backlog)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *it;
    char portstr[16];
    SOCKET s = INVALID_SOCKET;

    if (ready() != 0) {
        return -1;
    }

    if (port < 0 || port > 65535) {
        g_code = WSAEINVAL;
        return -1;
    }

    if (backlog < 1) {
        backlog = 1;
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;

    snprintf(portstr, sizeof portstr, "%d", port);

    if (host != NULL && host[0] == '\0') {
        host = NULL;
    }

    hints.ai_family = family_of(host);
    g_code = 0;

    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        g_code = WSAEINVAL;
        return -1;
    }

    for (it = res; it != NULL; it = it->ai_next) {
        s = open_socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == INVALID_SOCKET) {
            sock_fail();
            continue;
        }

        /*
         * No address option at all. SO_REUSEADDR on Windows lets a second
         * socket bind a port in use. SO_EXCLUSIVEADDRUSE keeps the port
         * while connections this one accepted wait out TIME_WAIT, so a
         * stopped server could not listen on it again for minutes. With
         * neither, a port in TIME_WAIT binds again, and one that is
         * listening does not.
         */
        if (blocking(s, 0) != 0) {
            closesocket(s);
            s = INVALID_SOCKET;
            continue;
        }

        if (bind(s, it->ai_addr, (int)it->ai_addrlen) != 0 || listen(s, backlog) != 0) {
            sock_fail();
            closesocket(s);
            s = INVALID_SOCKET;
            continue;
        }

        break;
    }

    freeaddrinfo(res);

    if (s == INVALID_SOCKET) {
        if (g_code == 0) {
            g_code = WSAEADDRNOTAVAIL;
        }

        return -1;
    }

    return as_fd(s);
}

int http_port(int fd)
{
    struct sockaddr_storage addr;
    int len = (int)sizeof addr;

    memset(&addr, 0, sizeof addr);
    if (getsockname(as_socket(fd), (struct sockaddr *)&addr, &len) != 0) {
        return sock_fail();
    }

    if (addr.ss_family == AF_INET6) {
        return (int)ntohs(((struct sockaddr_in6 *)&addr)->sin6_port);
    }

    if (addr.ss_family == AF_INET) {
        return (int)ntohs(((struct sockaddr_in *)&addr)->sin_port);
    }

    return -1;
}

/* a UDP socket on loopback that reports no ICMP resets, non-blocking, or INVALID_SOCKET */
static SOCKET wake_socket(void)
{
    SOCKET s = open_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL off = FALSE;
    DWORD got = 0;

    if (s == INVALID_SOCKET) {
        sock_fail();
        return INVALID_SOCKET;
    }

    /* a wake sent after the other end closed must not fail the next receive */
    (void)WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);

    if (blocking(s, 0) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    return s;
}

/*
 * The wake pipe: two loopback UDP sockets, each bound and connected to the
 * other, so `rd` hears only `wr` and no other local process can wake it.
 * Two handles, not one connected to itself, so each end closes alone.
 */
int http_pipe_open(int *rd, int *wr)
{
    struct sockaddr_in addr;
    struct sockaddr_in waddr;
    int len = (int)sizeof addr;
    int wlen = (int)sizeof waddr;
    SOCKET r;
    SOCKET w;

    if (rd == NULL || wr == NULL) {
        g_code = WSAEINVAL;
        return -1;
    }

    if (ready() != 0) {
        return -1;
    }

    r = wake_socket();
    if (r == INVALID_SOCKET) {
        return -1;
    }

    w = wake_socket();
    if (w == INVALID_SOCKET) {
        closesocket(r);
        return -1;
    }

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    waddr = addr;

    if (bind(r, (struct sockaddr *)&addr, len) != 0
        || getsockname(r, (struct sockaddr *)&addr, &len) != 0
        || bind(w, (struct sockaddr *)&waddr, wlen) != 0
        || getsockname(w, (struct sockaddr *)&waddr, &wlen) != 0
        || connect(r, (struct sockaddr *)&waddr, wlen) != 0
        || connect(w, (struct sockaddr *)&addr, len) != 0) {
        sock_fail();
        closesocket(r);
        closesocket(w);
        return -1;
    }

    if (r > (SOCKET)INT_MAX || w > (SOCKET)INT_MAX) {
        closesocket(r);
        closesocket(w);
        g_code = WSAEMFILE;
        return -1;
    }

    *rd = (int)r;
    *wr = (int)w;
    return 0;
}

int http_wake(int wr)
{
    char b = 1;

    // a full queue already holds a wake the reactor has not read
    if (send(as_socket(wr), &b, 1, 0) < 0) {
        sock_fail();

        if (!would_block()) {
            return -1;
        }
    }

    return 0;
}

int http_drain(int rd)
{
    char buf[256];

    while (recv(as_socket(rd), buf, sizeof buf, 0) > 0) {
    }

    return 0;
}

static void format_peer(const struct sockaddr_storage *addr, char *peer, int peerlen)
{
    char ip[INET6_ADDRSTRLEN];

    if (addr->ss_family == AF_INET6) {
        const struct sockaddr_in6 *six = (const struct sockaddr_in6 *)addr;

        if (inet_ntop(AF_INET6, &six->sin6_addr, ip, sizeof ip) == NULL) {
            snprintf(peer, (size_t)peerlen, "[::]:0");
        } else {
            snprintf(peer, (size_t)peerlen, "[%s]:%u", ip, (unsigned)ntohs(six->sin6_port));
        }

        return;
    }

    {
        const struct sockaddr_in *four = (const struct sockaddr_in *)addr;

        if (inet_ntop(AF_INET, &four->sin_addr, ip, sizeof ip) == NULL) {
            snprintf(peer, (size_t)peerlen, "0.0.0.0:0");
        } else {
            snprintf(peer, (size_t)peerlen, "%s:%u", ip, (unsigned)ntohs(four->sin_port));
        }
    }
}

/*
 * One pending connection off the non-blocking listen socket, or RECV_AGAIN
 * when there is none left. An accepted socket takes the listener's
 * non-blocking mode, so it is made blocking explicitly.
 */
int http_accept_one(int listen_fd, char *peer, int peerlen)
{
    struct sockaddr_storage addr;
    int len = (int)sizeof addr;
    SOCKET s;
    int fd;

    if (peer != NULL && peerlen > 0) {
        peer[0] = '\0';
    }

    memset(&addr, 0, sizeof addr);

    s = accept(as_socket(listen_fd), (struct sockaddr *)&addr, &len);
    if (s == INVALID_SOCKET) {
        sock_fail();

        // a client that reset between the readiness and the accept is no failure here
        if (would_block() || g_code == WSAECONNRESET || g_code == WSAECONNABORTED) {
            return RECV_AGAIN;
        }

        return -1;
    }

    if (no_inherit(s) != 0 || blocking(s, 1) != 0) {
        closesocket(s);
        return RECV_AGAIN;
    }

    (void)iotimeout(s);
    (void)nodelay(s);
    (void)sendbuf(s);

    fd = as_fd(s);
    if (fd < 0) {
        return -1;
    }

    if (peer != NULL && peerlen > 0) {
        format_peer(&addr, peer, peerlen);
    }

    return fd;
}

int http_connect(const char *host, int port)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *it;
    char portstr[16];
    SOCKET s = INVALID_SOCKET;

    if (ready() != 0) {
        return -1;
    }

    if (host == NULL || port < 0 || port > 65535) {
        g_code = WSAEINVAL;
        return -1;
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_family = family_of(host);
    hints.ai_socktype = SOCK_STREAM;

    snprintf(portstr, sizeof portstr, "%d", port);

    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        g_code = WSAEHOSTUNREACH;
        return -1;
    }

    for (it = res; it != NULL; it = it->ai_next) {
        s = open_socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == INVALID_SOCKET) {
            sock_fail();
            continue;
        }

        (void)iotimeout(s);

        if (connect(s, it->ai_addr, (int)it->ai_addrlen) != 0) {
            sock_fail();
            closesocket(s);
            s = INVALID_SOCKET;
            continue;
        }

        break;
    }

    freeaddrinfo(res);

    if (s == INVALID_SOCKET) {
        return -1;
    }

    return as_fd(s);
}

ssize_t http_recv(int fd, void *buf, size_t n)
{
    int got = recv(as_socket(fd), (char *)buf, clamp_len(n), 0);

    if (got < 0) {
        return sock_fail();
    }

    return got;
}

/* the darwin send: it waits for room on a blocking socket, under SO_SNDTIMEO */
ssize_t http_send(int fd, const void *buf, size_t n)
{
    int put = send(as_socket(fd), (const char *)buf, send_len(n), 0);

    if (put < 0) {
        return sock_fail();
    }

    return put;
}

/*
 * Up to `count` bytes of the file `file` from `offset` onto `sock`. No
 * sendfile here (TransmitFile serves two at a time on a client Windows and
 * does not stop part way on a non-blocking socket), so this reads up to
 * SEND_STEP at the offset and sends it: what the socket took, which
 * may be less than was read (the next call reads from where it stopped),
 * 0 when the file ended first, RECV_AGAIN when the socket took nothing,
 * -1 on an error. A positional read moves the file's own pointer on
 * Windows; nothing here reads by it.
 */
ssize_t http_sendfile(int sock, int file, long long offset, size_t count)
{
    HANDLE h = os_handle(file);
    OVERLAPPED ov;
    DWORD got = 0;
    size_t want = count > SEND_STEP ? SEND_STEP : count;
    char *buf;
    int put;

    if (h == INVALID_HANDLE_VALUE) {
        g_code = ERROR_INVALID_HANDLE;
        return -1;
    }

    if (want == 0) {
        return 0;
    }

    buf = (char *)malloc(want);
    if (buf == NULL) {
        g_code = ERROR_NOT_ENOUGH_MEMORY;
        return -1;
    }

    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)((unsigned long long)offset & 0xffffffffULL);
    ov.OffsetHigh = (DWORD)((unsigned long long)offset >> 32);

    if (!ReadFile(h, buf, (DWORD)want, &got, &ov)) {
        DWORD err = GetLastError();

        free(buf);

        if (err == ERROR_HANDLE_EOF) {
            return 0;
        }

        g_code = (int)err;
        return -1;
    }

    if (got == 0) {
        free(buf);
        return 0;
    }

    put = send(as_socket(sock), buf, (int)got, 0);
    free(buf);

    if (put < 0) {
        sock_fail();
        return would_block() ? RECV_AGAIN : -1;
    }

    return put;
}

/* a send that must not wait needs FIONBIO on the socket: see the top */
int http_dontwait_sends(void)
{
    return 0;
}

/* a second UCRT fd for the same open file, as io::file::fd() is one */
int http_dup(int fd)
{
    _invalid_parameter_handler old = _set_thread_local_invalid_parameter_handler(ignore_invalid);
    int copy = _dup(fd);
    int err = errno;

    _set_thread_local_invalid_parameter_handler(old);

    // _dup says why in errno, not GetLastError
    if (copy < 0) {
        g_code = code_of_errno(err);
    }

    return copy;
}

int http_set_blocking(int fd, int on)
{
    return blocking(as_socket(fd), on);
}

ssize_t http_recv_now(int fd, void *buf, size_t n)
{
    SOCKET s = as_socket(fd);
    int rc = readable_now(s);
    int got;

    if (rc < 0) {
        return -1;
    }

    if (rc == 0) {
        return RECV_AGAIN;
    }

    got = recv(s, (char *)buf, clamp_len(n), 0);
    if (got < 0) {
        sock_fail();
        return would_block() ? RECV_AGAIN : -1;
    }

    return got;
}

ssize_t http_send_now(int fd, const void *buf, size_t n)
{
    int put = send(as_socket(fd), (const char *)buf, send_len(n), 0);

    if (put < 0) {
        sock_fail();
        return would_block() ? RECV_AGAIN : -1;
    }

    return put;
}

int http_ev_open(void)
{
    HANDLE ev;
    int fd;

    if (ready() != 0) {
        return -1;
    }

    ev = http__epoll_create1(0);
    if (ev == NULL) {
        g_code = (int)GetLastError();
        return -1;
    }

    if ((uintptr_t)ev > (uintptr_t)INT_MAX) {
        http__epoll_close(ev);
        g_code = ERROR_TOO_MANY_OPEN_FILES;
        return -1;
    }

    fd = (int)(uintptr_t)ev;

    AcquireSRWLockExclusive(&g_evs_lock);

    if (g_nevs == g_capevs) {
        int cap = g_capevs == 0 ? 8 : g_capevs * 2;
        HANDLE *grown = (HANDLE *)realloc(g_evs, (size_t)cap * sizeof *grown);

        if (grown == NULL) {
            ReleaseSRWLockExclusive(&g_evs_lock);
            http__epoll_close(ev);
            g_code = ERROR_NOT_ENOUGH_MEMORY;
            return -1;
        }

        g_evs = grown;
        g_capevs = cap;
    }

    g_evs[g_nevs++] = ev;
    ReleaseSRWLockExclusive(&g_evs_lock);

    return fd;
}

int http_ev_close(int ev)
{
    HANDLE h = (HANDLE)(uintptr_t)(unsigned int)ev;
    int i;

    if (ev < 0) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_evs_lock);

    for (i = 0; i < g_nevs; i++) {
        if (g_evs[i] == h) {
            g_evs[i] = g_evs[--g_nevs];
            break;
        }
    }

    ReleaseSRWLockExclusive(&g_evs_lock);

    if (http__epoll_close(h) != 0) {
        g_code = (int)GetLastError();
        return -1;
    }

    return 0;
}

static HANDLE ev_handle(int ev)
{
    return (HANDLE)(uintptr_t)(unsigned int)ev;
}

/* -1 with wepoll's failure kept, which it leaves in GetLastError and errno */
static int ev_fail(void)
{
    g_code = (int)GetLastError();
    return -1;
}

/* MOD, then ADD when wepoll has no entry yet: posix.c's epoll arm */
static int ev_set(int ev, int fd, uint32_t events)
{
    struct epoll_event event;
    SOCKET s = as_socket(fd);

    memset(&event, 0, sizeof event);
    event.events = events;
    event.data.sock = s;

    if (http__epoll_ctl(ev_handle(ev), EPOLL_CTL_MOD, s, &event) == 0) {
        return 0;
    }

    if (errno != ENOENT) {
        return ev_fail();
    }

    return http__epoll_ctl(ev_handle(ev), EPOLL_CTL_ADD, s, &event) == 0 ? 0 : ev_fail();
}

int http_ev_arm(int ev, int fd, int oneshot)
{
    return ev_set(ev, fd, EPOLLIN | (oneshot ? EPOLLONESHOT : 0));
}

/*
 * Arms `fd` for writing, once. As on epoll, this replaces the read interest:
 * a connection the reactor is writing to is armed for nothing else.
 */
int http_ev_arm_write(int ev, int fd)
{
    return ev_set(ev, fd, EPOLLOUT | EPOLLONESHOT);
}

/*
 * The listen socket, level-triggered. No EPOLLEXCLUSIVE in wepoll: every
 * reactor hears of a connection, and the ones that lose the race to accept
 * it see RECV_AGAIN. Arming one already armed is not an error.
 */
int http_ev_listen(int ev, int fd)
{
    struct epoll_event event;
    SOCKET s = as_socket(fd);

    memset(&event, 0, sizeof event);
    event.events = EPOLLIN;
    event.data.sock = s;

    if (http__epoll_ctl(ev_handle(ev), EPOLL_CTL_ADD, s, &event) == 0 || errno == EEXIST) {
        return 0;
    }

    return ev_fail();
}

int http_ev_drop(int ev, int fd)
{
    if (http__epoll_ctl(ev_handle(ev), EPOLL_CTL_DEL, as_socket(fd), NULL) != 0 && errno != ENOENT) {
        return ev_fail();
    }

    return 0;
}

int http_ev_wait(int ev, int *fds, int max, int ms)
{
    struct epoll_event events[256];
    int n;
    int i;

    if (max <= 0) {
        return 0;
    }

    if (max > 256) {
        max = 256;
    }

    n = http__epoll_wait(ev_handle(ev), events, max, ms < 0 ? -1 : ms);
    if (n < 0) {
        return ev_fail();
    }

    for (i = 0; i < n; i++) {
        fds[i] = (int)events[i].data.sock;
    }

    return n;
}

/* out of every event set it may be in, as close does for epoll */
static void forget(SOCKET s)
{
    int i;

    AcquireSRWLockShared(&g_evs_lock);

    for (i = 0; i < g_nevs; i++) {
        (void)http__epoll_ctl(g_evs[i], EPOLL_CTL_DEL, s, NULL);
    }

    ReleaseSRWLockShared(&g_evs_lock);
}

int http_close(int fd)
{
    SOCKET s;

    if (fd < 0) {
        return 0;
    }

    s = as_socket(fd);
    forget(s);

    return closesocket(s) == 0 ? 0 : sock_fail();
}

int http_close_file(int fd)
{
    _invalid_parameter_handler old;
    int rc;
    int err;

    if (fd < 0) {
        return 0;
    }

    old = _set_thread_local_invalid_parameter_handler(ignore_invalid);
    rc = _close(fd);
    err = errno;
    _set_thread_local_invalid_parameter_handler(old);

    if (rc != 0) {
        g_code = code_of_errno(err);
    }

    return rc;
}

int http_finish(int fd)
{
    char buf[4096];
    size_t drained = 0;
    ULONGLONG start;
    SOCKET s;

    if (fd < 0) {
        return 0;
    }

    s = as_socket(fd);

    if (shutdown(s, SD_SEND) != 0) {
        return http_close(fd);
    }

    start = GetTickCount64();

    while (drained < DRAIN_CAP) {
        WSAPOLLFD pfd;
        long long left = DRAIN_MS - (long long)(GetTickCount64() - start);
        int rc;
        int got;

        if (left <= 0) {
            break;
        }

        pfd.fd = s;
        pfd.events = POLLRDNORM;
        pfd.revents = 0;

        rc = WSAPoll(&pfd, 1, (INT)left);
        if (rc <= 0) {
            break;
        }

        got = recv(s, buf, sizeof buf, 0);
        if (got <= 0) {
            break;
        }

        drained += (size_t)got;
    }

    return http_close(fd);
}

int http_shut_write(int fd)
{
    return shutdown(as_socket(fd), SD_SEND) == 0 ? 0 : sock_fail();
}

int http_shut_both(int fd)
{
    return shutdown(as_socket(fd), SD_BOTH) == 0 ? 0 : sock_fail();
}

/*
 * Waits up to ms for fd to be readable (events 1) or writable (2): 1 when it
 * is, or has hung up or failed so the next call says how, 0 when the time ran
 * out, -1 on an error of WSAPoll itself.
 */
int http_wait(int fd, int events, int ms)
{
    WSAPOLLFD pfd;
    int rc;

    pfd.fd = as_socket(fd);
    pfd.events = (SHORT)((events & 1 ? POLLRDNORM : 0) | (events & 2 ? POLLWRNORM : 0));
    pfd.revents = 0;

    rc = WSAPoll(&pfd, 1, ms < 0 ? 0 : ms);
    if (rc < 0) {
        return sock_fail();
    }

    return rc > 0 ? 1 : 0;
}

/*
 * Reads and drops what has arrived, without waiting. The count dropped
 * while the peer is still there, or -1 once it has hung up or the socket
 * broke. Stops after DRAIN_STEP so one sender cannot hold the reactor.
 */
long long http_drain_now(int fd)
{
    char buf[16384];
    long long drained = 0;
    SOCKET s = as_socket(fd);

    while (drained < DRAIN_STEP) {
        int rc = readable_now(s);
        int got;

        if (rc < 0) {
            return -1;
        }

        if (rc == 0) {
            return drained;
        }

        got = recv(s, buf, sizeof buf, 0);
        if (got < 0) {
            sock_fail();
            return would_block() ? drained : -1;
        }

        if (got == 0) {
            return -1;
        }

        drained += got;
    }

    return drained;
}

int http_is_fd_limit(void)
{
    return g_code == WSAEMFILE || g_code == WSAENOBUFS;
}

int http_is_badfd(void)
{
    return g_code == WSAENOTSOCK || g_code == WSAEBADF;
}

/*
 * The futex is WaitOnAddress: the check of `*word` and the sleep are one
 * step, so a wake after a bump is never missed.
 */
void http_futex_wait(int *word, int seen)
{
    (void)WaitOnAddress((volatile VOID *)word, &seen, sizeof(int), INFINITE);
}

void http_futex_wake(int *word, int all)
{
    if (all) {
        WakeByAddressAll((PVOID)word);
    } else {
        WakeByAddressSingle((PVOID)word);
    }
}

void http_cpu_relax(void)
{
#if defined(_M_X64) || defined(__x86_64__)
    _mm_pause();
#endif
}

const char *http_errstr(void)
{
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)g_code, 0, g_err, (DWORD)sizeof g_err, NULL);

    // the message ends in a CRLF and often a period
    while (n > 0 && (g_err[n - 1] == '\r' || g_err[n - 1] == '\n' || g_err[n - 1] == ' ' || g_err[n - 1] == '.')) {
        g_err[--n] = '\0';
    }

    if (n == 0) {
        snprintf(g_err, sizeof g_err, "error %d", g_code);
    }

    return g_err;
}
