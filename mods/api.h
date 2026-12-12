/*
 * odji-mods — tiny mod API (our own, written from scratch for OpenDJI).
 *
 * A mod is an aarch64 shared object that exports exactly one symbol:
 *
 *     const odji_mod_t *odji_mod_entry(void);
 *
 * The loader (mods/loader/loader.c, LD_PRELOADed into the goggles' main UI
 * process) dlopen()s every *.so in the mods directory, reads the descriptor
 * via odji_mod_entry(), checks api_version, and calls init().
 *
 * License: MIT (see mods/LICENSE). No DJI vendor code here.
 * Design pattern inspired by the public AGPL-3.0 natartos project
 * (https://github.com/grom-labs/natartos) — see mods/NOTICE. This header is
 * original work, not copied from natartos.
 */
#ifndef ODJI_MOD_API_H
#define ODJI_MOD_API_H

#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ODJI_MOD_API_EXPORT
#define ODJI_MOD_API_EXPORT __attribute__((visibility("default")))
#endif

/* Bump when the struct below changes incompatibly. The loader refuses mods
 * built against a different API version. */
#define ODJI_MOD_API_VERSION 1

/* Menu callback: invoked by the loader's menu bridge when the user activates
 * a command bound to this mod (see odji_menu_register below). */
typedef void (*odji_menu_cb)(void *user_data);

typedef struct odji_mod {
    const char *name;        /* short id, e.g. "sdr-status" */
    const char *version;     /* semver-ish string, e.g. "0.1.0" */
    uint32_t    api_version; /* must be ODJI_MOD_API_VERSION */

    /* Called once after dlopen. Return 0 = active, nonzero = loader disables
     * this mod for the session (and logs why). Must not crash; the crash
     * guard is a safety net, not a design goal. */
    int  (*init)(void);

    /* Optional, called from the loader destructor on clean shutdown. */
    void (*exit)(void);

    /* Optional. Called once by the loader after init() succeeds, as a "the
     * menu bridge is live, bind your commands now" poke (label = mod name).
     * A mod that handles a menu command calls odji_menu_register() (below)
     * from here or from init(). Return 0 on success. May be NULL. */
    int  (*register_menu)(const char *label, odji_menu_cb cb, void *user_data);
} odji_mod_t;

/* Every mod .so exports this. */
ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void);

/* --- Runtime flag-file toggle (pattern borrowed from natartos, code
 * original) ---
 *
 * A mod that has a toggleable behavior checks odji_flag_enabled() once
 * per tick/hook call, so the host (or a future menu bridge) can flip the
 * behavior by touching/removing a file — no mod reload, no UI restart.
 *
 * Path convention (see mods/README.md "Runtime vs persistent flags"):
 *   /data/local/tmp/odji/rt-<mod-id>          runtime flag — the loader may
 *                                             clear rt-* at fresh boot; use
 *                                             for state that must not survive
 *                                             a reboot (stale runtime flags
 *                                             caused an eternal cleanup→
 *                                             restart loop in natartos)
 *   /data/local/tmp/odji/<mod-id>             persistent flag — survives
 *                                             reboot; use for user intent
 *   /data/local/tmp/odji/DISABLED             the loader's own kill switch
 *                                             (persistent, checked by the
 *                                             loader, not by mods) */
static inline int odji_flag_enabled(const char *path) {
    return access(path, F_OK) == 0;
}

/* --- Render health signal (natartos lesson 2, our own code) --------------
 *
 * "Process alive" is not "UI alive": a black screen with backlight still has
 * a live pid. A mod that actually presents a frame (display-hook's push
 * interposer, the overlay repush) calls odji_health_frame() once per frame.
 * The loader exports the real implementation and writes <state>/frames, so
 * field_daemon.py can require frames before it marks a boot healthy.
 *
 * The loader may be absent (standalone preload); resolve lazily and no-op. */
typedef void (*odji_health_frame_fn)(void);
static inline void odji_health_frame(void) {
    static odji_health_frame_fn fn;
    if (!fn) *(void **)(&fn) = dlsym(RTLD_DEFAULT, "odji_health_signal");
    if (fn) fn();
}

/* --- Menu bridge registration (our own code) -----------------------------
 *
 * The loader runs an on-device dispatcher that consumes the injected ODJI
 * sidebar row's command file (<state>/menu.cmd) and applies the action
 * locally — the host-side mods/host/menu_actions.py poller is no longer
 * required. A mod binds a command to its own callback with this helper; the
 * dispatcher then invokes the callback when that command arrives (a bound
 * command overrides the built-in of the same name).
 *
 * The real implementation (odji_menu_register_impl) is exported by the loader;
 * resolve it lazily and no-op (return -1) if the loader is absent, e.g. a
 * standalone preload or a host test that does not link the bridge. Returns 0
 * on success. Safe to call from init() or register_menu(). */
typedef int (*odji_menu_register_fn)(const char *cmd, odji_menu_cb cb,
                                     void *user_data);
static inline int odji_menu_register(const char *cmd, odji_menu_cb cb,
                                     void *user_data) {
    static odji_menu_register_fn fn;
    static int resolved;
    if (!resolved) {
        *(void **)(&fn) = dlsym(RTLD_DEFAULT, "odji_menu_register_impl");
        resolved = 1;
    }
    return fn ? fn(cmd, cb, user_data) : -1;
}

#ifdef __cplusplus
}
#endif

#endif /* ODJI_MOD_API_H */
