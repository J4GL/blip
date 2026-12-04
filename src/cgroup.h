/* CPU of each service from cgroup v2 cpu.stat, short jobs included. SPEC/collect.md VPSMON-COLLECT-010 */
#ifndef BLIP_CGROUP_H
#define BLIP_CGROUP_H
#include "blip.h"

typedef struct cgwatch cgwatch;
#define CG_NAME_MAX 127   /* raw cgroup name: docker-<64 hex>.scope is longer than a group */
typedef struct { char name[CG_NAME_MAX + 1]; int64_t ticks; } cg_use;

/* root: the cgroup v2 mount (e.g. /sys/fs/cgroup). NULL when root/system.slice is missing. */
cgwatch *cg_open(const char *root);
void cg_close(cgwatch *w);
/* Every fast tick: notices services that appear or go, and reads the young ones so that a job that ends
 * before the next take still counts. */
void cg_tick(cgwatch *w, int64_t now_ms);
/* CPU ticks (USER_HZ) per service since the previous take, the busiest first, at most max, zeros left out. */
int cg_take(cgwatch *w, int64_t now_ms, cg_use *out, int max);
/* How many times the cgroup directories were listed (VPSMON-COLLECT-010). */
long cg_scans(const cgwatch *w);
#endif
