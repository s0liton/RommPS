/* See appswap.h. */
#include "appswap.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform.h"
#include "util.h"
#include "zip.h"

#define APP_FOLDER  "PPSA76677"
#define SERVICE_ELF "assets/rommps/romm-sync.elf"
#define NEW         ".rommps-new"
#define OLD         ".rommps-old"

static void stage_path(char *out, size_t n, const char *name) {
    char dir[PATH_MAX_LEN];
    path_join(dir, sizeof dir, plat_data_dir(), "app-update");
    if (name) path_join(out, n, dir, name);
    else str_copy(out, n, dir);
}

int appswap_unpack(const char *zip, const char *want, char *err, int en) {
    char stage[PATH_MAX_LEN], p[PATH_MAX_LEN];
    stage_path(stage, sizeof stage, NULL);
    remove_tree(stage);
    mkdir_p(stage);
    if (zip_extract_all(zip, stage) <= 0) {
        snprintf(err, (size_t)en, "can't unpack the new version. Is the drive full?");
        remove_tree(stage);
        return -1;
    }
    static const char *const MUST[] = {"eboot.bin", "sce_sys/param.json", SERVICE_ELF};
    for (size_t i = 0; i < sizeof MUST / sizeof *MUST; i++) {
        char rel[128];
        snprintf(rel, sizeof rel, APP_FOLDER "/%s", MUST[i]);
        stage_path(p, sizeof p, rel);
        if (file_size(p) > 0) continue;
        snprintf(err, (size_t)en, "the new version has no %s", MUST[i]);
        remove_tree(stage);
        return -1;
    }
    size_t len = 0;
    char v[32] = "";
    unsigned char *elf = appswap_service(&len);
    if (elf) payload_version(elf, len, v, sizeof v);
    free(elf);
    if (strcmp(v, want) != 0) {
        snprintf(err, (size_t)en, "the new version's background service is %s, not %s", v[0] ? v : "unknown", want);
        remove_tree(stage);
        return -1;
    }
    return 0;
}

unsigned char *appswap_service(size_t *len) {
    char p[PATH_MAX_LEN];
    stage_path(p, sizeof p, APP_FOLDER "/" SERVICE_ELF);
    return (unsigned char *)read_file(p, len);
}

/* Every file under dir/rel, a line each. 0, or -1. */
static int list_files(const char *dir, const char *rel, FILE *out) {
    char p[PATH_MAX_LEN];
    path_join(p, sizeof p, dir, rel);
    DIR *d = opendir(p);
    if (!d) return -1;
    int rc = 0;
    const struct dirent *e;
    while (rc == 0 && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char r[PATH_MAX_LEN];
        if (snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name) >= (int)sizeof r) {
            rc = -1;
            break;
        }
        path_join(p, sizeof p, dir, r);
        if (dir_exists(p)) rc = list_files(dir, r, out);
        else if (fprintf(out, "%s\n", r) < 0) rc = -1;
    }
    closedir(d);
    return rc;
}

/* A program that's running can't always be written over, but it can always be
 * renamed out of the way. Consoles, man. */
static int take_name(const char *from, const char *to) {
    char old[PATH_MAX_LEN + 16];
    if (rename(from, to) == 0) return 0;
    snprintf(old, sizeof old, "%s" OLD, to);
    unlink(old);
    if (rename(to, old) != 0) return -1;
    if (rename(from, to) != 0) {
        const int e = errno;
        rename(old, to);
        errno = e;
        return -1;
    }
    unlink(old); /* still running: it goes at the next update */
    return 0;
}

/* The swap itself, by the list: the app's folder on its first line, then a
 * file a line. Everything is put beside its old self first, which is the part
 * that can run out of space, and only then takes its name. Done twice, it
 * does nothing the second time. */
static int swap_by_list(const char *list, char *err, int en) {
    char *txt = read_file(list, NULL), stage[PATH_MAX_LEN];
    if (!txt) {
        snprintf(err, (size_t)en, "can't read the update's list of files");
        return -1;
    }
    stage_path(stage, sizeof stage, APP_FOLDER);
    char *files = strchr(txt, '\n');
    int rc = files && dir_exists(txt[0] == '/' ? (*files = 0, txt) : "") ? 0 : -1;
    if (rc) snprintf(err, (size_t)en, "%s's folder is gone", plat_product());
    for (int pass = 0; pass < 2 && rc == 0; pass++) {
        for (const char *l = files + 1; *l && rc == 0;) {
            const size_t n = strcspn(l, "\n");
            char rel[PATH_MAX_LEN], from[PATH_MAX_LEN], to[PATH_MAX_LEN], beside[PATH_MAX_LEN + 16];
            snprintf(rel, sizeof rel, "%.*s", (int)n, l);
            l += n + (l[n] == '\n');
            if (!rel[0]) continue;
            path_join(from, sizeof from, stage, rel);
            path_join(to, sizeof to, txt, rel);
            snprintf(beside, sizeof beside, "%s" NEW, to);
            if (pass == 0) {
                if (!file_exists(from)) continue; /* moved before the power went */
                mkdir_parent(to);
                unlink(beside);
                /* Across drives move_file copies, and a copy cut short is
                 * still in the stage for next time. */
                if (move_file(from, beside) != 0) rc = -1;
                else chmod(beside, 0777);
            } else if (file_exists(beside) && take_name(beside, to) != 0) rc = -1;
            if (rc) snprintf(err, (size_t)en, "can't replace %s: %s", rel, strerror(errno));
        }
    }
    free(txt);
    return rc;
}

int appswap_folder(const char *dest, char *err, int en) {
    char stage[PATH_MAX_LEN], app[PATH_MAX_LEN], list[PATH_MAX_LEN], part[PATH_MAX_LEN];
    stage_path(stage, sizeof stage, NULL);
    stage_path(app, sizeof app, APP_FOLDER);
    stage_path(list, sizeof list, "ready");
    stage_path(part, sizeof part, "ready.part");
    FILE *f = fopen(part, "wb");
    int ok = f && fprintf(f, "%s\n", dest) > 0 && list_files(app, "", f) == 0 && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(part, list) != 0) {
        snprintf(err, (size_t)en, "can't write the update's list of files: %s", strerror(errno));
        remove_tree(stage);
        return -1;
    }
    /* A swap that fails keeps its list: the next start tries again. */
    if (swap_by_list(list, err, en) != 0) return -1;
    remove_tree(stage);
    return 0;
}

int appswap_file(const char *from, const char *dest, char *err, int en) {
    char beside[PATH_MAX_LEN + 16];
    snprintf(beside, sizeof beside, "%s" NEW, dest);
    unlink(beside);
    if (move_file(from, beside) != 0 || chmod(beside, 0755) != 0 || rename(beside, dest) != 0) {
        snprintf(err, (size_t)en, "can't replace %s: %s", dest, strerror(errno));
        unlink(beside);
        return -1;
    }
    return 0;
}

void appswap_resume(void) {
    char stage[PATH_MAX_LEN], list[PATH_MAX_LEN], err[256] = "";
    stage_path(stage, sizeof stage, NULL);
    stage_path(list, sizeof list, "ready");
    if (!dir_exists(stage)) return;
    if (file_exists(list)) {
        LOGI("the last update of %s was cut short: finishing it", plat_product());
        if (swap_by_list(list, err, sizeof err) != 0) {
            LOGE("update: %s", err);
            return;
        }
    }
    remove_tree(stage);
}
