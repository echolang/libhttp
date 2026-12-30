/*
 * Process CPU time and resident memory, for the load benchmarks in
 * tests/load.eco. Test target only.
 */

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include <limits.h>
#include <stdint.h>
#include <string.h>

/* 100ns ticks of a FILETIME */
static int64_t ticks(const FILETIME *t)
{
    return ((int64_t)t->dwHighDateTime << 32) | (int64_t)t->dwLowDateTime;
}

int64_t http_bench_cpu_us(void)
{
    FILETIME created, exited, kernel, user;

    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return -1;
    }

    return (ticks(&kernel) + ticks(&user)) / 10;
}

int64_t http_bench_rss_kb(void)
{
    PROCESS_MEMORY_COUNTERS pmc;

    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) {
        return -1;
    }

    return (int64_t)(pmc.WorkingSetSize / 1024);
}

/* the same dial as below, with Winsock up first: a test may dial before listening */
int http_bench_dial(int port, int bytes)
{
    struct sockaddr_in addr;
    WSADATA data;
    SOCKET s;

    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        return -1;
    }

    s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) {
        return -1;
    }

    if (bytes > 0 && setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&bytes, sizeof bytes) != 0) {
        closesocket(s);
        return -1;
    }

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(s, (struct sockaddr *)&addr, sizeof addr) != 0 || s > (SOCKET)INT_MAX) {
        closesocket(s);
        return -1;
    }

    return (int)s;
}

/* the load clients' own send and receive, so they cost the same whatever the server is built on */
int64_t http_bench_send(int fd, const void *buf, int64_t n)
{
    return send((SOCKET)(uintptr_t)(unsigned int)fd, (const char *)buf, (int)n, 0);
}

int64_t http_bench_recv(int fd, void *buf, int64_t n)
{
    return recv((SOCKET)(uintptr_t)(unsigned int)fd, (char *)buf, (int)n, 0);
}

void http_bench_close(int fd)
{
    closesocket((SOCKET)(uintptr_t)(unsigned int)fd);
}

#else

#define _DEFAULT_SOURCE

#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

/* user plus system time of the whole process, in microseconds */
int64_t http_bench_cpu_us(void)
{
    struct rusage ru;

    if (getrusage(RUSAGE_SELF, &ru) != 0) {
        return -1;
    }

    return (int64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000 + (int64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
}

/* resident set size right now, in KiB */
int64_t http_bench_rss_kb(void)
{
#if defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;

    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) {
        return -1;
    }

    return (int64_t)(info.resident_size / 1024);
#else
    long pages = 0;
    long resident = 0;
    FILE *f = fopen("/proc/self/statm", "r");

    if (f == NULL) {
        return -1;
    }

    if (fscanf(f, "%ld %ld", &pages, &resident) != 2) {
        resident = -1;
    }

    fclose(f);
    return resident < 0 ? -1 : (int64_t)resident * (sysconf(_SC_PAGESIZE) / 1024);
#endif
}

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>

/*
 * A blocking loopback connection with a receive buffer of `bytes`, set
 * before the connect so the window it offers is small from the start: a
 * slow reader the kernel cannot take a whole big response off the server
 * for. 0 leaves the buffer as it is. The fd, or -1.
 */
int http_bench_dial(int port, int bytes)
{
    struct sockaddr_in addr;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) {
        return -1;
    }

#ifdef SO_NOSIGPIPE
    {
        int one = 1;

        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif

    if (bytes > 0 && setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof bytes) != 0) {
        close(fd);
        return -1;
    }

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

/* the load clients' own send and receive, so they cost the same whatever the server is built on */
int64_t http_bench_send(int fd, const void *buf, int64_t n)
{
#ifdef MSG_NOSIGNAL
    return send(fd, buf, (size_t)n, MSG_NOSIGNAL);
#else
    return send(fd, buf, (size_t)n, 0);
#endif
}

int64_t http_bench_recv(int fd, void *buf, int64_t n)
{
    return recv(fd, buf, (size_t)n, 0);
}

void http_bench_close(int fd)
{
    close(fd);
}

#endif
