/*
 * odji-mods menu bridge — see menu_bridge.h. MIT, original code for OpenDJI.
 */
#define _GNU_SOURCE
#include "menu_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>

#define MB_MAX_ENTRIES 32
#define MB_CMD_MAX     48

#define DEFAULT_STATE_DIR "/data/local/tmp/odji"

struct mb_entry {
    char        cmd[MB_CMD_MAX];
    odji_menu_cb cb;
    void        *ud;
};

static struct mb_entry   g_menu[MB_MAX_ENTRIES];
static int               g_nmenu;
static pthread_mutex_t   g_menu_lock = PTHREAD_MUTEX_INITIALIZER;
static void            (*g_logger)(const char *);

static void mb_log(const char *msg)
{
    if (g_logger) g_logger(msg);
}

static void mb_logf(const char *fmt, const char *a1, const char *a2)
{
    char buf[160];
    snprintf(buf, sizeof buf, fmt, a1, a2);
    mb_log(buf);
}

void odji_menu_bridge_set_logger(void (*logger)(const char *msg))
{
    g_logger = logger;
}

static const char *mb_state_dir(void)
{
    const char *d = getenv("ODJI_STATE_DIR");
    return d && *d ? d : DEFAULT_STATE_DIR;
}

static void mb_path(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s/%s", mb_state_dir(), name);
}

/* ── flag-file helpers (match the files menu_actions.py touches) ───────── */
static int flag_exists(const char *name)
{
    char p[512];
    mb_path(p, sizeof p, name);
    return access(p, F_OK) == 0;
}

static void flag_touch(const char *name)
{
    char p[512];
    mb_path(p, sizeof p, name);
    int fd = open(p, O_WRONLY | O_CREAT, 0666);
    if (fd >= 0) close(fd);
}

static void flag_rm(const char *name)
{
    char p[512];
    mb_path(p, sizeof p, name);
    unlink(p);
}

/* ── command classification (canonical names mirror menu_actions.py) ───── */
static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static const char *menu_classify(const char *c)
{
    if (ieq(c, "open") || ieq(c, "on") || ieq(c, "overlay-on") || ieq(c, "show"))
        return "open";
    if (ieq(c, "close") || ieq(c, "off") || ieq(c, "overlay-off") || ieq(c, "hide"))
        return "close";
    if (ieq(c, "capture") || ieq(c, "screenshot") || ieq(c, "shot"))
        return "capture";
    if (ieq(c, "status") || ieq(c, "health"))
        return "status";
    if (ieq(c, "overlay-toggle") || ieq(c, "toggle"))
        return "overlay-toggle";
    if (ieq(c, "analog") || ieq(c, "analog-on") || ieq(c, "analog-open"))
        return "analog";
    if (ieq(c, "analog-off") || ieq(c, "analog-close"))
        return "analog-off";
    if (ieq(c, "video-on") || ieq(c, "video-off") || ieq(c, "video-toggle"))
        return ieq(c, "video-on") ? "video-on" : ieq(c, "video-off") ? "video-off" : "video-toggle";
    if (ieq(c, "analog-toggle"))
        return "analog-toggle";
    return NULL;
}

/* Snapshot overlay/analog state + frame counter into <state>/menu.status,
 * the on-device equivalent of menu_actions.py's "status" print. */
static void menu_write_status(void)
{
    char frames[160] = "frames=? health=?";
    char p[512];
    mb_path(p, sizeof p, "frames");
    FILE *f = fopen(p, "r");
    if (f) {
        if (fgets(frames, sizeof frames, f)) {
            size_t l = strlen(frames);
            while (l && (frames[l - 1] == '\n' || frames[l - 1] == '\r'))
                frames[--l] = 0;
        }
        fclose(f);
    }
    mb_path(p, sizeof p, "menu.status");
    f = fopen(p, "w");
    if (f) {
        fprintf(f, "overlay=%s analog=%s %s\n",
                flag_exists("overlay-on") ? "on" : "off",
                flag_exists("analog-on") ? "on" : "off",
                frames);
        fclose(f);
    }
}

static int menu_apply_builtin(const char *action)
{
    if (!strcmp(action, "open"))               flag_touch("overlay-on");
    else if (!strcmp(action, "close"))         flag_rm("overlay-on");
    else if (!strcmp(action, "capture"))       flag_touch("capture-on");
    else if (!strcmp(action, "analog"))        flag_touch("analog-on");
    else if (!strcmp(action, "analog-off"))    flag_rm("analog-on");
    else if (!strcmp(action, "video-on"))      flag_touch("video-on");
    else if (!strcmp(action, "video-off"))     flag_rm("video-on");
    else if (!strcmp(action, "video-toggle")) {
        if (flag_exists("video-on")) flag_rm("video-on");
        else                         flag_touch("video-on");
    } else if (!strcmp(action, "overlay-toggle")) {
        if (flag_exists("overlay-on")) flag_rm("overlay-on");
        else                           flag_touch("overlay-on");
    } else if (!strcmp(action, "analog-toggle")) {
        if (flag_exists("analog-on")) flag_rm("analog-on");
        else                          flag_touch("analog-on");
    } else if (!strcmp(action, "status")) {
        menu_write_status();
    } else {
        return 2;
    }
    return 0;
}

/* ── registration ──────────────────────────────────────────────────────── */
int odji_menu_register_impl(const char *cmd, odji_menu_cb cb, void *ud)
{
    if (!cmd || !*cmd || !cb || strlen(cmd) >= MB_CMD_MAX) return -1;
    int rc = -1;
    pthread_mutex_lock(&g_menu_lock);
    for (int i = 0; i < g_nmenu; i++) {
        if (!strcmp(g_menu[i].cmd, cmd)) {
            g_menu[i].cb = cb; g_menu[i].ud = ud; rc = 0; break;
        }
    }
    if (rc != 0 && g_nmenu < MB_MAX_ENTRIES) {
        snprintf(g_menu[g_nmenu].cmd, sizeof g_menu[g_nmenu].cmd, "%s", cmd);
        g_menu[g_nmenu].cb = cb;
        g_menu[g_nmenu].ud = ud;
        g_nmenu++;
        rc = 0;
    }
    pthread_mutex_unlock(&g_menu_lock);
    if (rc == 0) mb_logf("menu: registered command '%s'%s", cmd, "");
    return rc;
}

/* ── dispatch ──────────────────────────────────────────────────────────── */
int odji_menu_dispatch_cmd(const char *cmd)
{
    if (!cmd || !*cmd) return 2;

    /* A registered command wins over a built-in (exact match). Copy the
     * callback out under the lock so the mod cannot be unloaded mid-call. */
    odji_menu_cb cb = NULL;
    void *ud = NULL;
    pthread_mutex_lock(&g_menu_lock);
    for (int i = 0; i < g_nmenu; i++) {
        if (!strcmp(g_menu[i].cmd, cmd)) { cb = g_menu[i].cb; ud = g_menu[i].ud; break; }
    }
    pthread_mutex_unlock(&g_menu_lock);
    if (cb) {
        cb(ud);
        mb_logf("menu: '%s' -> registered callback%s", cmd, "");
        return 0;
    }

    const char *action = menu_classify(cmd);
    if (!action) {
        mb_logf("menu: unknown command '%s'%s", cmd, "");
        return 2;
    }
    int rc = menu_apply_builtin(action);
    mb_logf("menu: '%s' -> %s", cmd, action);
    return rc;
}

int odji_menu_dispatch_once(void)
{
    char p[512];
    mb_path(p, sizeof p, "menu.cmd");
    /* Claim the batch first. A callback can queue a new command. */
    char batch[512];
    mb_path(batch, sizeof batch, "menu.processing");
    if (rename(p, batch) != 0) return 0;
    FILE *f = fopen(batch, "r");
    if (!f) return 0;

    char line[128];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' ||
                     line[l - 1] == ' ' || line[l - 1] == '\t'))
            line[--l] = 0;
        if (!l) continue;
        odji_menu_dispatch_cmd(line);
        n++;
    }
    fclose(f);
    unlink(batch);
    return n;
}
