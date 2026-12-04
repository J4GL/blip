#include "cgroup.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#define CG_MAX      512
#define CG_REL_MAX  160
#define YOUNG_MS    2000      /* read every tick while this young: a short job ends before the next take */
#define USEC_PER_TICK 10000   /* USER_HZ = 100 */
#define WATCH_MAX   32

typedef struct {
    char rel[CG_REL_MAX];          /* path below the root, the key */
    char name[CG_NAME_MAX + 1];    /* last component */
    int fd;                        /* cpu.stat */
    int64_t base, last;            /* usage_usec counted so far / last read */
    int64_t born_ms;
    int seen, gone;
} cgent;

typedef struct { int wd; char rel[CG_REL_MAX]; } cgdir;   /* a watched directory */

struct cgwatch {
    char root[256];
    cgent *e;
    int n, started;
    int ino, dirty;        /* inotify fd (-1: list at every tick) / a cgroup appeared or went */
    int blind;             /* a directory could not be watched: list at every tick */
    long scans;
    cgdir dirs[WATCH_MAX];
    int ndirs;
};

static int64_t read_usage(int fd) {
    char buf[256];
    ssize_t r = pread(fd, buf, sizeof buf - 1, 0);
    if (r <= 0) return -1;
    buf[r] = 0;
    if (strncmp(buf, "usage_usec ", 11)) return -1;
    char *end;
    long long v = strtoll(buf + 11, &end, 10);
    return end == buf + 11 || v < 0 ? -1 : (int64_t)v;
}

static int is_dir_child(const struct dirent *de) {
    if (de->d_name[0] == '.') return 0;
    return de->d_type == DT_DIR || de->d_type == DT_UNKNOWN;
}

static int ends_with(const char *s, const char *suffix) {
    size_t n = strlen(s), k = strlen(suffix);
    return n >= k && !strcmp(s + n - k, suffix);
}

static void drop(cgent *c) {
    c->gone = 1;   /* its last read stays; counted at the next take */
    close(c->fd);
    c->fd = -1;
}

static int open_stat(const cgwatch *w, const char *rel) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%.159s/cpu.stat", w->root, rel);   /* rel < CG_REL_MAX */
    return open(path, O_RDONLY | O_CLOEXEC);
}

/* Reads the counter again. When the cgroup no longer answers (removed, perhaps recreated under the same name),
 * its path is opened again; a counter that went down is a new one: what was pending is kept and the count goes
 * on from its value. Still unreadable: dropped, counted one last time at the next take. */
static void update(const cgwatch *w, cgent *c) {
    int64_t u = read_usage(c->fd);
    if (u < 0) {
        int fd = open_stat(w, c->rel);
        if (fd >= 0) u = read_usage(fd);
        if (u < 0) { if (fd >= 0) close(fd); drop(c); return; }
        close(c->fd);
        c->fd = fd;
    }
    if (u < c->last) c->base -= c->last;
    c->last = u;
}

static void found(cgwatch *w, const char *rel, const char *name, int64_t now_ms) {
    for (int i = 0; i < w->n; i++) {
        if (!w->e[i].gone && !strcmp(w->e[i].rel, rel)) { w->e[i].seen = 1; return; }
    }
    if (w->n == CG_MAX || strlen(rel) >= CG_REL_MAX) return;
    int fd = open_stat(w, rel);   /* rel < CG_REL_MAX, checked above */
    if (fd < 0) return;
    int64_t u = read_usage(fd);
    if (u < 0) { close(fd); return; }
    cgent *c = &w->e[w->n++];
    memset(c, 0, sizeof *c);
    scopy(c->rel, sizeof c->rel, rel);
    scopy(c->name, sizeof c->name, name);
    c->fd = fd;
    c->base = w->started ? 0 : u;   /* at start, only what comes next counts; later, a new cgroup counts whole */
    c->last = u;
    c->born_ms = now_ms;
    c->seen = 1;
}

/* Lists the children of root/<dir>; keep(name) chooses which. */
/* Watched before it is listed, so that a cgroup created meanwhile is not missed. */
static void watch(cgwatch *w, const char *path, const char *rel) {
    if (w->ino < 0) return;
    int wd = inotify_add_watch(w->ino, path, IN_CREATE | IN_DELETE | IN_ONLYDIR);
    if (wd < 0) { if (errno != ENOENT) w->blind = 1; return; }   /* missing: its parent tells when it comes */
    for (int i = 0; i < w->ndirs; i++) if (w->dirs[i].wd == wd) return;
    if (w->ndirs == WATCH_MAX) { inotify_rm_watch(w->ino, wd); w->blind = 1; return; }
    w->dirs[w->ndirs].wd = wd;
    scopy(w->dirs[w->ndirs].rel, sizeof w->dirs[w->ndirs].rel, rel);
    w->ndirs++;
}

static void scan_dir(cgwatch *w, const char *dir, int only_scopes, int64_t now_ms) {
    char path[1024], rel[1024];
    snprintf(path, sizeof path, "%s%s%s", w->root, dir[0] ? "/" : "", dir);
    watch(w, path, dir);
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!is_dir_child(de)) continue;
        if (only_scopes && !ends_with(de->d_name, ".scope")) continue;
        snprintf(rel, sizeof rel, "%s%s%s", dir, dir[0] ? "/" : "", de->d_name);
        found(w, rel, de->d_name, now_ms);
    }
    closedir(d);
}

static void rescan(cgwatch *w, int64_t now_ms) {
    for (int i = 0; i < w->n; i++) w->e[i].seen = 0;
    w->blind = 0;
    scan_dir(w, "", 1, now_ms);
    scan_dir(w, "system.slice", 0, now_ms);
    char path[512];
    snprintf(path, sizeof path, "%s/user.slice", w->root);
    watch(w, path, "user.slice");
    DIR *d = opendir(path);
    if (d) {
        struct dirent *de;
        char sub[CG_REL_MAX];
        while ((de = readdir(d))) {
            if (!is_dir_child(de) || !ends_with(de->d_name, ".slice")) continue;
            snprintf(sub, sizeof sub, "user.slice/%.100s", de->d_name);
            scan_dir(w, sub, 0, now_ms);
        }
        closedir(d);
    }
    for (int i = 0; i < w->n; i++) {
        cgent *c = &w->e[i];
        if (!c->gone && !c->seen) drop(c);
    }
    w->started = 1;
    w->dirty = 0;
    w->scans++;
}

/* Reads the pending inotify events: a cgroup removed is dropped at once (one created again under the same name
 * is then a new one), and any change asks for a new listing. */
static void drain(cgwatch *w) {
    if (w->ino < 0 || w->blind) w->dirty = 1;
    if (w->ino < 0) return;
    _Alignas(struct inotify_event) char buf[4096];
    ssize_t r;
    while ((r = read(w->ino, buf, sizeof buf)) > 0) {
        for (char *p = buf; p < buf + r;) {
            const struct inotify_event *ev = (const struct inotify_event *)(void *)p;
            p += sizeof *ev + ev->len;
            if (ev->mask & IN_Q_OVERFLOW) { w->dirty = 1; continue; }
            int d = -1;
            for (int i = 0; i < w->ndirs; i++) if (w->dirs[i].wd == ev->wd) d = i;
            if (d < 0) continue;
            if (ev->mask & IN_IGNORED) { w->dirs[d] = w->dirs[--w->ndirs]; continue; }
            if (!(ev->mask & (IN_CREATE | IN_DELETE)) || !ev->len) continue;
            w->dirty = 1;
            if (!(ev->mask & IN_DELETE)) continue;
            char rel[CG_REL_MAX * 2];
            snprintf(rel, sizeof rel, "%s%s%s", w->dirs[d].rel, w->dirs[d].rel[0] ? "/" : "", ev->name);
            for (int i = 0; i < w->n; i++) if (!w->e[i].gone && !strcmp(w->e[i].rel, rel)) drop(&w->e[i]);
        }
    }
}

/* Lists the cgroups again only when one appeared or went (always without inotify). */
static void refresh(cgwatch *w, int64_t now_ms) {
    drain(w);
    if (w->dirty) rescan(w, now_ms);
}

long cg_scans(const cgwatch *w) { return w ? w->scans : 0; }

cgwatch *cg_open(const char *root) {
    if (!root || !root[0]) return NULL;
    char path[512];
    struct stat st;
    snprintf(path, sizeof path, "%s/system.slice", root);
    if (stat(path, &st) || !S_ISDIR(st.st_mode)) return NULL;
    cgwatch *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->e = calloc(CG_MAX, sizeof *w->e);
    if (!w->e) { free(w); return NULL; }
    scopy(w->root, sizeof w->root, root);
    w->ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    w->dirty = 1;
    return w;
}

void cg_close(cgwatch *w) {
    if (!w) return;
    for (int i = 0; i < w->n; i++) if (w->e[i].fd >= 0) close(w->e[i].fd);
    if (w->ino >= 0) close(w->ino);
    free(w->e);
    free(w);
}

void cg_tick(cgwatch *w, int64_t now_ms) {
    if (!w) return;
    refresh(w, now_ms);
    for (int i = 0; i < w->n; i++) {
        cgent *c = &w->e[i];
        if (c->gone || now_ms - c->born_ms >= YOUNG_MS) continue;
        update(w, c);
    }
}

static int cmp_use(const void *a, const void *b) {
    const cg_use *x = a, *y = b;
    if (x->ticks != y->ticks) return (y->ticks > x->ticks) - (y->ticks < x->ticks);
    return strcmp(x->name, y->name);
}

int cg_take(cgwatch *w, int64_t now_ms, cg_use *out, int max) {
    if (!w || max <= 0) return 0;
    refresh(w, now_ms);
    static cg_use all[CG_MAX];
    int na = 0, keep = 0;
    for (int i = 0; i < w->n; i++) {
        cgent *c = &w->e[i];
        if (!c->gone) update(w, c);
        int64_t ticks = (c->last - c->base) / USEC_PER_TICK;
        if (ticks > 0) {
            scopy(all[na].name, sizeof all[na].name, c->name);
            all[na].ticks = ticks;
            na++;
            c->base += ticks * USEC_PER_TICK;   /* the remainder waits for the next take */
        }
        if (!c->gone) w->e[keep++] = *c;
    }
    w->n = keep;
    qsort(all, (size_t)na, sizeof *all, cmp_use);
    int n = na < max ? na : max;
    memcpy(out, all, (size_t)n * sizeof *out);
    return n;
}
