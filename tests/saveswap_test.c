/* Saves changing hands between two people (saveswap.c): killed at every step,
 * and with every step failing, either everything is as it was or the change is
 * whole, and no save is ever lost or in the wrong hands.
 *   make build/host/saveswap_test */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "platform.h"
#include "saveswap.h"
#include "util.h"

static int failures;
static char g_where[64] = "start";
#define CHECK(x)                                                                     \
    do {                                                                             \
        if (!(x)) {                                                                  \
            fprintf(stderr, "%s:%d (%s): %s\n", __FILE__, __LINE__, g_where, #x);    \
            failures++;                                                              \
        }                                                                            \
    } while (0)

static char g_dir[64], g_data[128], g_emu[128];
static int g_two; /* the emulator on a drive of its own */
const char *plat_data_dir(void) { return g_data; }

static int g_at, g_kill, g_fail;
static int step(void) {
    ++g_at;
    if (g_at == g_kill) _exit(9);
    return g_at == g_fail;
}

static const char *P(const char *rel) {
    static char s[4][256];
    static int i;
    i = (i + 1) % 4;
    snprintf(s[i], sizeof s[i], "%s/%s", g_emu, rel);
    return s[i];
}
static void put(const char *rel, const char *txt) {
    mkdir_parent(P(rel));
    CHECK(!write_file_atomic(P(rel), txt, strlen(txt)));
}
static int has(const char *rel, const char *txt) {
    char *t = read_file(P(rel), NULL);
    const int ok = t && !strcmp(t, txt);
    free(t);
    return ok;
}

/* The config's part: whose name is in it. */
static void set_active(const char *who) {
    char p[256];
    snprintf(p, sizeof p, "%s/active", g_data);
    CHECK(!write_file_atomic(p, who, strlen(who)));
}
static int is_active(const char *who) {
    char p[256];
    snprintf(p, sizeof p, "%s/active", g_data);
    char *t = read_file(p, NULL);
    const int ok = t && !strcmp(t, who);
    free(t);
    return ok;
}
static int commit(void *who) { set_active(who); return 0; }
static int refuse(void *who) { (void)who; return -1; }

/* Both have a Zelda; only Ana a Mario and a PSP folder, only Ben a Kirby. */
static int swap(const char *from, const char *to, int (*fn)(void *)) {
    char a[4][256], *paths[4];
    const char *rel[] = {"saves/Zelda.srm", "saves/Mario.srm", "SAVEDATA/ULUS1", "saves/Kirby.srm"};
    for (int i = 0; i < 4; i++) {
        snprintf(a[i], sizeof a[i], "%s/%s", g_emu, rel[i]);
        paths[i] = a[i];
    }
    return saveswap_run(from, to, paths, 4, fn, (void *)to);
}
static void anas(void) {
    CHECK(has("saves/Zelda.srm", "ana") && has("saves/Mario.srm", "ana") && has("SAVEDATA/ULUS1/DATA.BIN", "ana") && has("SAVEDATA/ULUS1/SUB/MORE.BIN", "ana"));
    CHECK(!file_exists(P("saves/Kirby.srm")) && has("saves/readme.txt", "all"));
}
static void bens(void) {
    CHECK(has("saves/Zelda.srm", "ben") && has("saves/Kirby.srm", "ben"));
    CHECK(!file_exists(P("saves/Mario.srm")) && !dir_exists(P("SAVEDATA/ULUS1")) && has("saves/readme.txt", "all"));
}
static void whose(void) {
    char here[64];
    saveswap_here(here, sizeof here);
    CHECK(is_active(here)); /* written down as whose they are */
    char cmd[400];
    snprintf(cmd, sizeof cmd, "find %s %s -name '*.swap-*' | grep -q .", g_data, g_emu);
    CHECK(system(cmd) != 0); /* nothing of ours left beside the saves */
    CHECK(is_active("ana") || is_active("ben"));
    if (is_active("ana")) anas();
    else bens();
}
/* Ana plays, Ben's are put away. */
static void setup(void) {
    remove_tree(g_dir);
    if (g_two) remove_tree(g_emu);
    mkdir_p(g_data);
    set_active("ben");
    put("saves/readme.txt", "all");
    put("saves/Zelda.srm", "ben");
    put("saves/Kirby.srm", "ben");
    CHECK(swap("ben", "ana", commit) == 0);
    CHECK(!file_exists(P("saves/Zelda.srm")) && !file_exists(P("saves/Kirby.srm"))); /* hers start empty */
    put("saves/Zelda.srm", "ana");
    put("saves/Mario.srm", "ana");
    put("SAVEDATA/ULUS1/DATA.BIN", "ana");
    put("SAVEDATA/ULUS1/SUB/MORE.BIN", "ana");
    /* As PPSSPP makes them: nobody but itself may write there. */
    CHECK(!chmod(P("SAVEDATA/ULUS1/SUB"), 0555) && !chmod(P("SAVEDATA/ULUS1"), 0555) && !chmod(P("SAVEDATA"), 0555));
    anas();
}

static int run(void) {
    snprintf(g_dir, sizeof g_dir, "/tmp/romm-saveswap-test-%d", (int)getpid());
    snprintf(g_data, sizeof g_data, "%s/data", g_dir);
    if (g_two) {
        struct stat a, b;
        if (stat("/tmp", &a) || stat("/dev/shm", &b) || a.st_dev == b.st_dev) {
            printf("saveswap_test: only one drive here, moves between two not tested\n");
            return 0;
        }
        snprintf(g_emu, sizeof g_emu, "/dev/shm/romm-saveswap-test-%d", (int)getpid());
    } else {
        snprintf(g_emu, sizeof g_emu, "%s/emu", g_dir);
    }
    saveswap_test_step = step;

    setup();
    g_at = 0;
    CHECK(swap("ana", "ben", commit) == 0);
    const int steps = g_at;
    bens();
    for (int i = 0; i < 6; i++) {
        CHECK(swap(i % 2 ? "ana" : "ben", i % 2 ? "ben" : "ana", commit) == 0);
        whose();
    }
    CHECK(steps > 6);

    /* The config wouldn't save: hers again. */
    setup();
    CHECK(swap("ana", "ben", refuse) == -1);
    anas();
    CHECK(!saveswap_pending() && swap("ana", "ben", commit) == 0);
    bens();

    /* Each step failing: undone on the spot, and it works the next time. */
    for (int k = 1; k <= steps; k++) {
        snprintf(g_where, sizeof g_where, "step %d of %d fails", k, steps);
        setup();
        g_at = 0, g_fail = k;
        CHECK(swap("ana", "ben", commit) == -1);
        g_fail = 0;
        CHECK(is_active("ana") && !saveswap_pending());
        anas();
        CHECK(swap("ana", "ben", commit) == 0);
        bens();
    }

    /* The power goes before each step; then again before each step of
     * settling it, until it settles. */
    int cuts = 0;
    for (int k = 1; k <= steps + 1; k++) {
        for (int r = 0; r <= (g_two ? 24 : 12); r++) {
            snprintf(g_where, sizeof g_where, "cut before %d, then before %d", k, r);
            setup();
            fflush(NULL);
            pid_t pid = fork();
            if (!pid) {
                g_at = 0, g_kill = k;
                _exit(swap("ana", "ben", commit) == 0 ? 0 : 1);
            }
            int st = 0;
            waitpid(pid, &st, 0);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == (k > steps ? 0 : 9));
            if (r) {
                pid = fork();
                if (!pid) {
                    g_at = 0, g_kill = r;
                    _exit(saveswap_recover(is_active("ben") ? "ben" : "ana") ? 1 : 0);
                }
                waitpid(pid, &st, 0);
                CHECK(WIFEXITED(st) && (WEXITSTATUS(st) == 9 || WEXITSTATUS(st) == 0));
            }
            CHECK(saveswap_recover(is_active("ben") ? "ben" : "ana") == 0 && !saveswap_pending());
            whose();
            const int back = is_active("ben");
            CHECK(swap(back ? "ben" : "ana", back ? "ana" : "ben", commit) == 0);
            whose();
            cuts++;
        }
    }

    /* The power goes right after the config names him, before tidying. */
    snprintf(g_where, sizeof g_where, "cut after the commit");
    setup();
    char jp[256], sp[256];
    snprintf(jp, sizeof jp, "%s/users/swap.json", g_data);
    CHECK(swap("ana", "ben", commit) == 0);
    snprintf(sp, sizeof sp, "{\"from\":\"ana\",\"to\":\"ben\",\"phase\":\"in\",\"out\":[\"%s\"],\"in\":[]}", P("saves/Zelda.srm"));
    CHECK(!write_file_atomic(jp, sp, strlen(sp)));
    CHECK(swap("ben", "ana", commit) == -1); /* not before that's settled */
    CHECK(!saveswap_set_here("ana") && saveswap_recover("ben") == 0); /* the cut came before that was written, too */
    bens();
    whose();
    CHECK(swap("ana", "ben", commit) == -1); /* they aren't hers to put away */
    bens();

    /* A file no list knows, where his save goes: kept, not lost. */
    snprintf(g_where, sizeof g_where, "in the way");
    setup();
    put("saves/Kirby.srm", "stranger");
    char *none[1] = {NULL};
    CHECK(saveswap_run("ana", "ben", none, 0, commit, "ben") == 0);
    CHECK(has("saves/Kirby.srm", "ben"));
    char cmd[400];
    snprintf(cmd, sizeof cmd, "grep -rq stranger %s/users/kept && grep -rq ana %s/users/kept", g_data, g_data);
    CHECK(system(cmd) == 0);

    /* Something puts the leaver's save back right after the swap (the PS5's
     * Driver, Ana's in Ben's turn): the first sync's audit sets it aside.
     * What Ben got back at the same path is his and stays. */
    snprintf(g_where, sizeof g_where, "audit");
    setup();
    CHECK(swap("ana", "ben", commit) == 0);
    bens();
    put("saves/Mario.srm", "ana-again");
    CHECK(saveswap_audit() == 1);
    CHECK(!file_exists(P("saves/Mario.srm")) && has("saves/Zelda.srm", "ben"));
    snprintf(cmd, sizeof cmd, "grep -rq ana-again %s/users/kept", g_data);
    CHECK(system(cmd) == 0);
    /* Once: Ben saving there later is Ben's. */
    put("saves/Mario.srm", "ben-new");
    CHECK(saveswap_audit() == 0 && has("saves/Mario.srm", "ben-new"));
    remove_file(P("saves/Mario.srm"));

    /* A journal or a list that can't be read: nothing moves. */
    snprintf(g_where, sizeof g_where, "unreadable");
    setup();
    CHECK(!write_file_atomic(jp, "{", 1) && saveswap_recover("ana") == -1 && saveswap_pending());
    CHECK(swap("ana", "ben", commit) == -1);
    unlink(jp);
    snprintf(sp, sizeof sp, "%s/users/ben/items.json", g_data);
    CHECK(!write_file_atomic(sp, "{", 1) && swap("ana", "ben", commit) == -1);
    anas();

    remove_tree(g_dir);
    if (g_two) remove_tree(g_emu);
    if (failures) fprintf(stderr, "%d failed\n", failures);
    else printf("saveswap_test: ok, %s (%d steps, %d power cuts)\n", g_two ? "two drives" : "one drive", steps, cuts);
    return failures != 0;
}

int main(void) {
    if (run()) return 1;
    g_two = 1;
    return run();
}
