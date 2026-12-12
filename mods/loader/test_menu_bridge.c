/* Host test for the menu bridge (menu_bridge.c): command classification,
 * built-in flag-file actions, registered-callback override, menu.cmd
 * consume, and status snapshot. Uses ODJI_STATE_DIR so nothing touches a
 * real device path. MIT, original code. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "menu_bridge.h"

static char g_dir[] = "/tmp/odji_menu_XXXXXX";

void flag_remove(const char *name);

static int path_exists(const char *name)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    return access(p, F_OK) == 0;
}

static void write_cmd(const char *contents)
{
    char p[512];
    snprintf(p, sizeof p, "%s/menu.cmd", g_dir);
    FILE *f = fopen(p, "w");
    if (!f) { perror("fopen menu.cmd"); exit(1); }
    fputs(contents, f);
    fclose(f);
}

static void queue_next(void *unused)
{
    (void)unused;
    write_cmd("video-on\n");
}

static int g_cb_hits;
static void test_cb(void *ud) { g_cb_hits += *(int *)ud; }

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { printf("test_menu_bridge: FAIL %s\n", msg); fails++; } } while (0)

int main(void)
{
    if (!mkdtemp(g_dir)) { perror("mkdtemp"); return 1; }
    setenv("ODJI_STATE_DIR", g_dir, 1);

    /* Built-in: analog touches analog-on. */
    CHECK(odji_menu_dispatch_cmd("analog") == 0, "analog dispatch rc");
    CHECK(path_exists("analog-on"), "analog -> analog-on created");

    /* Case-insensitive + alias: OFF -> close removes overlay-on (create first). */
    CHECK(odji_menu_dispatch_cmd("open") == 0, "open rc");
    CHECK(path_exists("overlay-on"), "open -> overlay-on");
    CHECK(odji_menu_dispatch_cmd("OFF") == 0, "OFF rc");
    CHECK(!path_exists("overlay-on"), "OFF -> overlay-on removed");

    /* Toggle flips state each call. */
    CHECK(odji_menu_dispatch_cmd("analog-toggle") == 0, "analog-toggle rc1");
    CHECK(!path_exists("analog-on"), "analog-toggle off (was on)");
    CHECK(odji_menu_dispatch_cmd("analog-toggle") == 0, "analog-toggle rc2");
    CHECK(path_exists("analog-on"), "analog-toggle on again");

    /* capture + status. */
    CHECK(odji_menu_dispatch_cmd("screenshot") == 0, "screenshot rc");
    CHECK(path_exists("capture-on"), "screenshot -> capture-on");
    CHECK(odji_menu_dispatch_cmd("status") == 0, "status rc");
    CHECK(path_exists("menu.status"), "status -> menu.status written");

    CHECK(odji_menu_dispatch_cmd("video-on") == 0 && path_exists("video-on"), "fullscreen");
    CHECK(odji_menu_dispatch_cmd("video-toggle") == 0 && !path_exists("video-on"), "centered");
    CHECK(odji_menu_register_impl("capture", NULL, NULL) == -1, "null callback");
    CHECK(odji_menu_register_impl("123456789012345678901234567890123456789012345678", test_cb, NULL) == -1,
          "reject truncated registration");

    /* Unknown command returns 2 and touches nothing new. */
    CHECK(odji_menu_dispatch_cmd("frobnicate") == 2, "unknown -> rc 2");

    /* Registered callback overrides the built-in of the same name. */
    int one = 1;
    CHECK(odji_menu_register("capture", test_cb, &one) == 0, "register capture");
    g_cb_hits = 0;
    flag_remove("capture-on-should-not-matter"); /* no-op */
    CHECK(odji_menu_dispatch_cmd("capture") == 0, "capture via callback rc");
    CHECK(g_cb_hits == 1, "registered callback fired");

    /* A brand-new command only works once registered. */
    CHECK(odji_menu_dispatch_cmd("myaction") == 2, "custom unknown before register");
    CHECK(odji_menu_register("myaction", test_cb, &one) == 0, "register myaction");
    g_cb_hits = 0;
    CHECK(odji_menu_dispatch_cmd("myaction") == 0, "custom after register rc");
    CHECK(g_cb_hits == 1, "custom callback fired");

    /* dispatch_once: multi-line file, each line dispatched, file consumed. */
    flag_remove("overlay-on");
    flag_remove("analog-on");
    write_cmd("open\nanalog\n");
    int n = odji_menu_dispatch_once();
    CHECK(n == 2, "dispatch_once counted 2 lines");
    CHECK(path_exists("overlay-on") && path_exists("analog-on"),
          "dispatch_once applied both");
    CHECK(!path_exists("menu.cmd"), "dispatch_once consumed menu.cmd");
    CHECK(odji_menu_dispatch_once() == 0, "dispatch_once empty when no file");

    CHECK(odji_menu_register("next", queue_next, NULL) == 0, "register follow-up");
    write_cmd("next\n");
    CHECK(odji_menu_dispatch_once() == 1 && path_exists("menu.cmd"), "preserve next batch");
    CHECK(odji_menu_dispatch_once() == 1 && path_exists("video-on"), "run next batch once");

    if (!fails) printf("test_menu_bridge: OK\n");

    flag_remove("video-on");
    flag_remove("overlay-on");
    flag_remove("analog-on");
    flag_remove("capture-on");
    flag_remove("menu.status");
    if (rmdir(g_dir)) perror("test directory cleanup");
    return fails ? 1 : 0;
}

/* Tiny local helper used above to keep the test self-contained. */
void flag_remove(const char *name)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    unlink(p);
}
