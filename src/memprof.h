#ifndef NH_MEMPROF_H
#define NH_MEMPROF_H
void memprof_begin(void);
void memprof_mark(const char *stage);
void memprof_end(void);
#endif
