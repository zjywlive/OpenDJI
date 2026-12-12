/*
 * odji-mods menu bridge — on-device dispatch of the injected "ODJI" sidebar
 * row's command file (<state>/menu.cmd), written for OpenDJI (MIT).
 *
 * The menu-inject mod appends a one-line command to <state>/menu.cmd when the
 * row is activated. Historically a tethered host PC running
 * mods/host/menu_actions.py had to poll that file over ADB and apply the
 * action. This bridge performs the same action locally, inside the loader, so
 * the row works with no host attached. menu_actions.py still works and remains
 * useful for a host-driven workflow, but is no longer required.
 *
 * The command vocabulary is identical to menu_actions.py (open/close/capture/
 * status/overlay-toggle/analog/analog-off/analog-toggle). A mod may register
 * an extra command (or override a built-in) with its own callback via
 * odji_menu_register() in api.h, which resolves odji_menu_register_impl() here.
 *
 * Everything is file-based (flag files under <state>) and uses only libc/
 * syscalls, so it is safe under the bionic LD_PRELOAD constraint and fully
 * host-testable via the ODJI_STATE_DIR env override.
 */
#ifndef ODJI_MENU_BRIDGE_H
#define ODJI_MENU_BRIDGE_H

#include "../api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Exported from the loader .so so api.h's odji_menu_register() inline helper
 * can resolve it via dlsym(RTLD_DEFAULT, "odji_menu_register_impl").
 * Registers (or replaces) a callback for a command. Returns 0 on success,
 * -1 if cmd is empty or the table is full. */
__attribute__((visibility("default")))
int odji_menu_register_impl(const char *cmd, odji_menu_cb cb, void *user_data);

/* Dispatch a single command string: a registered command runs its callback;
 * otherwise the canonical built-in action runs. Returns 0 (handled) or
 * 2 (unknown command). */
int odji_menu_dispatch_cmd(const char *cmd);

/* Read every line of <state>/menu.cmd, dispatch each non-empty line, then
 * consume (unlink) the file. Returns the number of commands dispatched.
 * Exported so the host test can drive one pass deterministically. */
int odji_menu_dispatch_once(void);

/* Optional: route the bridge's log lines through the loader's logger. The
 * callback receives one already-formatted message (no trailing newline).
 * When unset (host test), the bridge is silent. */
void odji_menu_bridge_set_logger(void (*logger)(const char *msg));

#ifdef __cplusplus
}
#endif

#endif /* ODJI_MENU_BRIDGE_H */
