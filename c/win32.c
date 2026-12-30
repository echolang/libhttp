/*
 * What libhttp needs of Windows beside sockets, which are libtcp's: the
 * contract of c/posix.c. A file is a UCRT fd, what std::io::file::fd()
 * hands out.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

/* Windows 8: WaitOnAddress */
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602

#include <windows.h>

#include <io.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

/* UCRT's stdlib.h has it; declared again for headers that leave it out */
_invalid_parameter_handler __cdecl _set_thread_local_invalid_parameter_handler(_invalid_parameter_handler handler);

/*
 * The UCRT ends the process when _dup or _close is given an fd that is not
 * open. With this handler on the thread they return their failure instead,
 * as the POSIX calls do.
 */
static void ignore_invalid(const wchar_t *expr, const wchar_t *func, const wchar_t *file, unsigned int line, uintptr_t reserved)
{
    (void)expr;
    (void)func;
    (void)file;
    (void)line;
    (void)reserved;
}

/* a second UCRT fd for the same open file, or -1 */
int http_dup(int fd)
{
    _invalid_parameter_handler old = _set_thread_local_invalid_parameter_handler(ignore_invalid);
    int copy = _dup(fd);

    _set_thread_local_invalid_parameter_handler(old);
    return copy;
}

int http_close_file(int fd)
{
    _invalid_parameter_handler old = _set_thread_local_invalid_parameter_handler(ignore_invalid);
    int rc = _close(fd);

    _set_thread_local_invalid_parameter_handler(old);
    return rc;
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
