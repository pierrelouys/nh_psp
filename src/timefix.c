/* time() replacement.
 *
 * On this toolchain/firmware libc's time() returned only the time of day on
 * 1970-01-01 (epoch 25034 at 07:57 CET), even though the PSP clock was right.
 * mbedTLS checks certificate validity dates against time(), so every cert
 * looked "not yet valid" and verification failed (curl 60).
 *
 * The Makefile links with -Wl,--wrap=time, so every call to time() -- ours,
 * libcurl's and mbedTLS's -- lands here and reads the RTC directly. */
#include <time.h>
#include <psprtc.h>

extern time_t __real_time(time_t *t);

/* sceRtcGetCurrentTick() is UTC microseconds since 0001-01-01. */
#define UNIX_EPOCH_TICKS 62135596800000000ULL

time_t __wrap_time(time_t *t) {
    u64 tick = 0;
    time_t r;
    if (sceRtcGetCurrentTick(&tick) == 0 && tick > UNIX_EPOCH_TICKS)
        r = (time_t)((tick - UNIX_EPOCH_TICKS) / 1000000ULL);
    else
        r = __real_time(NULL);
    if (t) *t = r;
    return r;
}
