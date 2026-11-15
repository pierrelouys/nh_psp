/* Media Engine decode offload (main-CPU side + the ME worker).
 *
 * Build modes (me_host.c):
 *   NH_USE_ME=1        real PSP: custom ME core (third_party/psp-media-engine-custom-core)
 *   NH_ME_SIMULATE=1   host tests: the "ME" is a pthread, same protocol
 *   neither            stubs; everything reports "unavailable" and the CPU decodes
 *
 * One job runs on the ME at a time. While it runs the main CPU is free to
 * decode another image itself or to serve the network threads.
 */
#ifndef ME_HOST_H
#define ME_HOST_H
#include <stddef.h>
#include <stdint.h>
#include "mecodec.h"

typedef struct MeTicket MeTicket;

/* Lazy, one-shot init. 1 = ME worker is up and answering. */
int me_start(void);
int me_active(void);            /* started, healthy, not marked dead */
int me_busy(void);              /* a job is in flight */
void me_shutdown(void);

/* Start a decode on the ME. `data` must stay valid until me_job_poll() returns
 * non-zero. Returns NULL when the ME is unavailable, busy or memory is short
 * (the caller then decodes on the CPU). */
MeTicket *me_job_begin(const MeProbe *probe, const unsigned char *data, size_t len,
                       int tw, int th, int opt);
/* 0 = still running, 1 = done (*pixels is malloc'd, caller frees), -1 = failed
 * (*err describes it; the ticket is released either way). */
int me_job_poll(MeTicket *t, uint32_t **pixels, const char **err);
/* wall-clock ms the finished/failed job spent on the ME (valid after poll != 0) */
unsigned int me_last_job_ms(void);
#endif
