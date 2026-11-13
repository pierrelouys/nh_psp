/* Lightweight allocation profiler. Linker --wrap hooks account for malloc,
 * calloc and realloc allocations made by the app and statically linked libs.
 * A header keeps sizes without a secondary allocation table. */
#include "app.h"
#include "memprof.h"
#include <stddef.h>
#include <stdarg.h>

void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void *,size_t);
void __real_free(void *);

typedef union { struct { size_t size; unsigned int magic; unsigned int tracked; } v; double d; void *p; long long ll; } MemHdr;
#define MEM_MAGIC 0x4D505246U
static volatile unsigned long long g_live, g_peak, g_total_alloc, g_total_freed;
static volatile unsigned long g_allocs, g_frees, g_reallocs;
static int g_active, g_writing;
static FILE *g_log;
static unsigned int g_started;

static void account_add(size_t n) {
    unsigned long long v;
    if (!g_active || g_writing) return;
    g_live += (unsigned long long)n;
    g_total_alloc += (unsigned long long)n;
    g_allocs++;
    v=g_live; if(v>g_peak)g_peak=v;
}
static void account_remove(size_t n) {
    if (!g_active) return;
    if(g_live >= (unsigned long long)n)g_live -= (unsigned long long)n; else g_live=0;
    g_total_freed += (unsigned long long)n;
    g_frees++;
}
void *__wrap_malloc(size_t n) {
    MemHdr *h;
    if(n > (size_t)-1-sizeof(MemHdr)) return NULL;
    h=(MemHdr*)__real_malloc(sizeof(MemHdr)+(n?n:1));
    if(!h)return NULL;
    h->v.size=n;h->v.magic=MEM_MAGIC;h->v.tracked=(g_active&&!g_writing);if(h->v.tracked)account_add(sizeof(MemHdr)+n);
    return (void*)(h+1);
}
void *__wrap_calloc(size_t count,size_t size) {
    size_t n; MemHdr *h;
    if(size && count>(size_t)-1/size)return NULL;
    n=count*size;
    if(n > (size_t)-1-sizeof(MemHdr))return NULL;
    h=(MemHdr*)__real_calloc(1,sizeof(MemHdr)+(n?n:1));
    if(!h)return NULL;
    h->v.size=n;h->v.magic=MEM_MAGIC;h->v.tracked=(g_active&&!g_writing);if(h->v.tracked)account_add(sizeof(MemHdr)+n);
    return (void*)(h+1);
}
void __wrap_free(void *p) {
    MemHdr *h;
    if(!p)return;
    h=((MemHdr*)p)-1;
    if(h->v.magic==MEM_MAGIC){size_t n=h->v.size;unsigned int tracked=h->v.tracked;h->v.magic=0;if(tracked)account_remove(sizeof(MemHdr)+n);__real_free(h);}
    else __real_free(p);
}
void *__wrap_realloc(void *p,size_t n) {
    MemHdr *old,*h; size_t oldn;
    if(!p)return __wrap_malloc(n);
    if(!n){__wrap_free(p);return NULL;}
    old=((MemHdr*)p)-1;
    if(old->v.magic!=MEM_MAGIC)return __real_realloc(p,n);
    oldn=old->v.size;
    { unsigned int was_tracked=old->v.tracked;
    if(n>(size_t)-1-sizeof(MemHdr))return NULL;
    h=(MemHdr*)__real_realloc(old,sizeof(MemHdr)+n);
    if(!h)return NULL;
    h->v.size=n;h->v.magic=MEM_MAGIC;
    h->v.tracked=was_tracked || (g_active&&!g_writing);
    if(was_tracked){
        if(n>=oldn){unsigned long long d=(unsigned long long)(n-oldn);g_live+=d;g_total_alloc+=d;if(g_live>g_peak)g_peak=g_live;}
        else {unsigned long long d=(unsigned long long)(oldn-n);g_live-=d;g_total_freed+=d;}
        g_reallocs++;
    } else if(h->v.tracked){account_add(sizeof(MemHdr)+n);g_reallocs++;}
    }
    return (void*)(h+1);
}
static unsigned int memprof_ms(void){return (unsigned int)(sceKernelGetSystemTimeWide()/1000ULL)-g_started;}
static int memprof_open_log(const char *mode, const char *header) {
    g_log = fopen(nh_path("memprofile.log"), mode);
    if (!g_log) return 0;
    if (header) {
        fprintf(g_log, "%s\n", header);
        fflush(g_log);
    }
    g_started=(unsigned int)(sceKernelGetSystemTimeWide()/1000ULL);
    g_active=1;
    return 1;
}
static void memprof_sync_logging(void) {
    if (!settings_logging()) {
        g_active=0;
        if (g_log) { fclose(g_log); g_log=NULL; }
        return;
    }
    if (!g_log) {
        /* Logging may have been re-enabled from Settings. Start a fresh
         * profile segment; don't pretend to have tracked allocations while
         * logging was disabled. */
        g_live=g_peak=g_total_alloc=g_total_freed=0;
        g_allocs=g_frees=g_reallocs=0;
        g_writing=1;
        memprof_open_log("ab", "NHPSP allocation profile resumed; earlier allocations while Logging was OFF are not included.");
        g_writing=0;
    }
}
void memprof_begin(void) {
    g_active=0;g_writing=1;
    if(g_log)fclose(g_log);
    g_log=NULL;
    g_live=g_peak=g_total_alloc=g_total_freed=0;g_allocs=g_frees=g_reallocs=0;
    g_started=(unsigned int)(sceKernelGetSystemTimeWide()/1000ULL);
    if (settings_logging()) {
        memprof_open_log("wb", "NHPSP allocation profile v1; tracks wrapped malloc/calloc/realloc allocations.");
    }
    g_writing=0;
    if(g_log)memprof_mark("main-entry");
}
void memprof_mark(const char *stage) {
    unsigned long long live,peak,total,freed;unsigned long allocs,frees,reallocs;
    memprof_sync_logging();
    if(!g_log)return;
    g_writing=1;
    live=g_live;peak=g_peak;total=g_total_alloc;freed=g_total_freed;
    allocs=g_allocs;frees=g_frees;reallocs=g_reallocs;
    fprintf(g_log,"[%8u ms] STAGE %-30s live=%llu peak=%llu allocated=%llu freed=%llu allocs=%lu frees=%lu reallocs=%lu\n",
      memprof_ms(),stage?stage:"(unnamed)",live,peak,total,freed,allocs,frees,reallocs);
    fflush(g_log);g_writing=0;
}
void memprof_end(void){if(settings_logging()&&g_log)memprof_mark("shutdown");g_active=0;if(g_log){fclose(g_log);g_log=NULL;}}
