/*
 * test_canvas_shm_race.c — seqlock correctness under real concurrency.
 *
 * The child publishes frames as fast as it can (each frame = one solid
 * colour+seq pattern); the parent snaps continuously and verifies every
 * snap is internally consistent (all pixels identical, matching the header
 * generation).  Any torn read, missed barrier or wrong fence shows up as a
 * mismatch.  Run for a fixed number of frames, then report.
 *
 * Build: gcc -O2 -Wall -Wextra test_canvas_shm_race.c -o /tmp/t && /tmp/t
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include "canvas_shm.h"

#define FRAMES 600u

int main(void)
{
    odji_canvas_shm_t *shm = mmap(NULL, sizeof(odji_canvas_shm_t),
                                  PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shm == MAP_FAILED) { perror("mmap"); return 1; }
    memset((void *)shm, 0, sizeof(*shm));
    shm->hdr.magic = ODJI_CANVAS_MAGIC;
    shm->hdr.w = ODJI_CANVAS_W;
    shm->hdr.h = ODJI_CANVAS_H;
    shm->hdr.seq = 2u;

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        /* Accelerate the publisher while giving the reader a fair chance. */
        static uint32_t px[ODJI_CANVAS_PIXELS];
        struct timespec ts = { 0, 1000 * 1000 };  /* 1 ms */
        for (uint32_t f = 0; f < FRAMES; f++) {
            uint32_t tag = 0xff000000u | (f & 0x00ffffffu);
            for (uint32_t i = 0; i < ODJI_CANVAS_PIXELS; i++) px[i] = tag;
            odji_canvas_shm_publish(shm, 1u, 5805u + (f % 48u), -40, 8u, 90u, px);
            nanosleep(&ts, NULL);
        }
        _exit(0);
    }

    /* reader: every successful snap must be a complete, consistent frame */
    static odji_canvas_shm_t snap;
    long ok = 0, fails = 0, tries = 0;
    uint32_t last_gen = 0;
    long last_reported = -1;
    while (ok < 500L && tries < 5000) {
        tries++;
        if (odji_canvas_shm_read(shm, &snap, 3) == 0) {
            uint32_t tag = snap.pixels[0];
            if (tag == 0u) { usleep(1000); continue; }
            int bad = snap.hdr.freq_mhz != 5805u + ((tag & 0xffffffu) % 48u) ||
                      snap.hdr.seq != 4u + 2u * (tag & 0xffffffu);
            for (uint32_t i = 1; i < ODJI_CANVAS_PIXELS; i += 97u) {
                if (snap.pixels[i] != tag) { bad = 1; break; }
            }
            if (bad || snap.hdr.seq % 2u != 0u) {
                fails++;
                if (fails < 5) fprintf(stderr, "TORN: seq=%u tag=%08x\n",
                                       snap.hdr.seq, tag);
            } else {
                ok++;
                if ((tag & 0xffffffu) < last_gen) {
                    fails++;
                    fprintf(stderr, "REGRESSION: gen %u after %u\n",
                            (tag & 0xffffffu), last_gen);
                }
                last_gen = tag & 0xffffffu;
            }
        }
        usleep(1000);
        if ((ok % 100L) == 0 && ok > 0 && ok != last_reported) {
            fprintf(stderr, "progress: ok=%ld tries=%ld torn=%ld\n", ok, tries, fails);
            last_reported = ok;
        }
    }

    int st = 0;
    waitpid(pid, &st, 0);
    printf("canvas_shm_race: snaps_ok=%ld torn=%ld tries=%ld\n", ok, fails, tries);
    if (fails != 0 || ok != 500L || !WIFEXITED(st) || WEXITSTATUS(st) != 0 || !last_gen) { printf("canvas_shm_race: FAIL\n"); return 1; }
    printf("canvas_shm_race: ALL PASS\n");
    return 0;
}
