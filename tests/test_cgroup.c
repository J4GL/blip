#include "t.h"
#include "cgroup.h"
#include <stdlib.h>

static void usage(const char *root, const char *rel, long long usec) {
    char path[512], buf[128];
    snprintf(path, sizeof path, "%s/cpu.stat", rel);
    snprintf(buf, sizeof buf, "usage_usec %lld\nuser_usec 0\nsystem_usec 0\n", usec);
    t_write(root, path, buf);
}

static void t_cgroup(void) {
    T_CASE("no system.slice");
    char *empty = t_tmpdir();
    t_write(empty, "cgroup.procs", "");
    CHECK(cg_open(empty) == NULL);
    t_rmrf(empty); free(empty);

    char *root = t_tmpdir();
    usage(root, "system.slice/old.service", 5000000);
    usage(root, "user.slice/user-1000.slice/session-3.scope", 100);
    usage(root, "init.scope", 7);
    T_CASE("open");
    cgwatch *w = cg_open(root);
    CHECK(w != NULL);
    if (!w) { t_rmrf(root); free(root); return; }

    T_CASE("first take counts from the first tick");
    cg_use u[8];
    cg_tick(w, 0);
    usage(root, "system.slice/old.service", 5500000);
    usage(root, "user.slice/user-1000.slice/session-3.scope", 300100);
    int n = cg_take(w, 1000, u, 5);
    CHECK_EQ(n, 2);
    if (n == 2) {
        CHECK_STR(u[0].name, "old.service"); CHECK_EQ(u[0].ticks, 50);
        CHECK_STR(u[1].name, "session-3.scope"); CHECK_EQ(u[1].ticks, 30);
    }

    T_CASE("short job between two takes");
    usage(root, "system.slice/short.service", 0);
    cg_tick(w, 1100);
    usage(root, "system.slice/short.service", 400000);
    cg_tick(w, 1200);
    char gone[600];
    snprintf(gone, sizeof gone, "%s/system.slice/short.service", root);
    t_rmrf(gone);
    cg_tick(w, 1300);
    n = cg_take(w, 2000, u, 5);
    CHECK_EQ(n, 1);
    if (n == 1) { CHECK_STR(u[0].name, "short.service"); CHECK_EQ(u[0].ticks, 40); }

    T_CASE("removed service forgotten");
    CHECK_EQ(cg_take(w, 3000, u, 5), 0);

    T_CASE("remainder below one tick is kept");
    usage(root, "system.slice/old.service", 5515000);
    n = cg_take(w, 4000, u, 5);
    CHECK_EQ(n, 1);
    if (n == 1) CHECK_EQ(u[0].ticks, 1);
    usage(root, "system.slice/old.service", 5520000);
    n = cg_take(w, 5000, u, 5);
    CHECK_EQ(n, 1);
    if (n == 1) CHECK_EQ(u[0].ticks, 1);

    T_CASE("restart between two takes");
    usage(root, "system.slice/old.service", 5540000);
    cg_tick(w, 5100);
    usage(root, "system.slice/old.service", 200000);
    n = cg_take(w, 6000, u, 5);
    CHECK_EQ(n, 1);
    if (n == 1) { CHECK_STR(u[0].name, "old.service"); CHECK_EQ(u[0].ticks, 20); }

    T_CASE("unreadable cgroup found again");
    t_write(root, "system.slice/old.service/cpu.stat", "gone\n");
    cg_tick(w, 6100);
    usage(root, "system.slice/old.service", 30000);
    cg_tick(w, 6200);
    n = cg_take(w, 7000, u, 5);
    CHECK_EQ(n, 1);
    if (n == 1) { CHECK_STR(u[0].name, "old.service"); CHECK_EQ(u[0].ticks, 3); }

    cg_close(w);
    t_rmrf(root); free(root);
}

const t_test tests_cgroup[] = {
    { "VPSMON-COLLECT-010 service CPU from cgroups", t_cgroup },
    { NULL, NULL },
};
