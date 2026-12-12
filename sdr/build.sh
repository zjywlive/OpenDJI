#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

CFLAGS="-mcpu=cortex-m7 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -Wall -Wextra"

arm-none-eabi-gcc $CFLAGS -T s2_sdr.ld s2_sdr_agent.c -o s2_sdr_agent.elf
arm-none-eabi-objcopy -O binary s2_sdr_agent.elf s2_sdr_agent.bin
echo "Built s2_sdr_agent.bin ($(stat -c%s s2_sdr_agent.bin) bytes)"

arm-none-eabi-gcc $CFLAGS -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook.elf
arm-none-eabi-objcopy -O binary s2_ap_hook.elf s2_ap_hook.bin
echo "Built s2_ap_hook.bin ($(stat -c%s s2_ap_hook.bin) bytes)"

# Check entry symbol is exact 0x00051000
arm-none-eabi-nm s2_ap_hook.elf | grep -E "odji_omc_hook|odji_sdr_task|__bss"

arm-none-eabi-gcc $CFLAGS -DTARGET_G3_1400 -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook_g3.elf

# Transmit-path variant: same hook with the TXDFE guard lifted.
# ODJI_TX_ENABLE=1 ./build.sh builds s2_ap_hook_tx.bin / s2_ap_hook_g3_tx.bin.
if [ -n "${ODJI_TX_ENABLE:-}" ]; then
    arm-none-eabi-gcc $CFLAGS -DODJI_TX_ENABLE -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook_tx.elf
    arm-none-eabi-objcopy -O binary s2_ap_hook_tx.elf s2_ap_hook_tx.bin
    echo "Built s2_ap_hook_tx.bin ($(stat -c%s s2_ap_hook_tx.bin) bytes, TXDFE writable)"
    arm-none-eabi-gcc $CFLAGS -DODJI_TX_ENABLE -DTARGET_G3_1400 -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook_g3_tx.elf
    arm-none-eabi-objcopy -O binary s2_ap_hook_g3_tx.elf s2_ap_hook_g3_tx.bin
    echo "Built s2_ap_hook_g3_tx.bin ($(stat -c%s s2_ap_hook_g3_tx.bin) bytes, TXDFE writable)"
fi
arm-none-eabi-objcopy -O binary s2_ap_hook_g3.elf s2_ap_hook_g3.bin
echo "Built s2_ap_hook_g3.bin ($(stat -c%s s2_ap_hook_g3.bin) bytes)"

arm-none-eabi-nm s2_ap_hook_g3.elf | grep -E "odji_omc_hook|odji_sdr_task|__bss"

# Cross-compile freestanding static aarch64 USB 3.0 client & SDR daemon for N3 E3T Linux
if command -v clang >/dev/null 2>&1; then
    AARCH64_FLAGS="--target=aarch64-linux-gnu -mcpu=cortex-a53 -O2 -Wall -Wextra -fno-stack-protector -nostdlib -nostdinc -fno-builtin -static -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096"
    if [ -f s2_usb3_ctl.c ]; then
        clang $AARCH64_FLAGS -o s2_usb3_ctl s2_usb3_ctl.c
        echo "Built s2_usb3_ctl ($(stat -c%s s2_usb3_ctl) bytes)"
    fi
    if [ -f dji_vop_display.c ] && [ -f dji_vop_probe.c ]; then
        clang --target=aarch64-linux-gnu -mcpu=cortex-a53 -O2 -Wall -Wextra -fno-stack-protector -ffreestanding -fno-builtin -nostdlib -static -Wl,--build-id=none -o dji_vop_probe dji_vop_probe.c dji_vop_display.c
    fi
    if [ -f s2_sdr_daemon.c ]; then
        # ODJI_PROFILE=1 adds per-stage timing (cpu_busy/cpu_canvas/loop_ms/in_mbps)
        # to analog.status; it costs two clock_gettime calls per analog iteration.
        PROFILE_FLAG=""
        [ -n "${ODJI_PROFILE:-}" ] && PROFILE_FLAG="-DODJI_PROFILE"
        extra=()
        if [[ "${ODJI_FAST_MATH:-0}" == 1 ]]; then extra+=(-ffast-math); fi
        if [[ "${ODJI_LTO:-0}" == 1 ]]; then extra+=(-flto -fuse-ld=lld -Wl,-u,c_main); fi
        if [[ -n "${ODJI_PGO:-}" ]]; then extra+=("-fprofile-instr-use=$ODJI_PGO"); fi
        clang --target=aarch64-linux-gnu -mcpu=cortex-a53 -mtune=cortex-a55 -O3 -Wall -Wextra $PROFILE_FLAG ${extra[@]+"${extra[@]}"} -fno-stack-protector -ffreestanding -fno-builtin -nostdlib -static -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 -o s2_sdr_daemon s2_sdr_daemon.c fm_cvbs_demod.c analog_routes.c
        echo "Built s2_sdr_daemon ($(stat -c%s s2_sdr_daemon) bytes)"
    fi
    if [ -f fm_cvbs_demod.c ]; then
        clang --target=aarch64-linux-gnu -mcpu=cortex-a53 -O3 -Wall -Wextra -ffreestanding -fno-builtin -c fm_cvbs_demod.c -o /tmp/fm_cvbs_demod_aarch64.o
        echo "Verified aarch64 cross-compile of fm_cvbs_demod.c ($(stat -c%s /tmp/fm_cvbs_demod_aarch64.o) bytes)"
        rm -f /tmp/fm_cvbs_demod_aarch64.o
    fi
fi

if [ -f fm_cvbs_demod.c ] && [ -f test_fm_cvbs.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O3 -Wall -Wextra -DODJI_FM_CVBS_TEST fm_cvbs_demod.c test_fm_cvbs.c -lm -o /tmp/test_fm_cvbs_build
    /tmp/test_fm_cvbs_build
    rm -f /tmp/test_fm_cvbs_build
fi

if [ -f analog_routes.c ] && [ -f test_analog_routes.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra analog_routes.c test_analog_routes.c -o /tmp/test_analog_routes_build
    /tmp/test_analog_routes_build
    rm -f /tmp/test_analog_routes_build
fi

if [ -f video_state.h ] && [ -f test_video_state.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_video_state.c -o /tmp/test_video_state_build
    /tmp/test_video_state_build
    rm -f /tmp/test_video_state_build
fi

if [ -f fm_s8_ap.h ] && [ -f test_fm_s8_ap.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_fm_s8_ap.c -lm -o /tmp/test_fm_s8_ap_build
    /tmp/test_fm_s8_ap_build
    rm -f /tmp/test_fm_s8_ap_build
fi

# Circular DMA snapshot: two-segment read must be bit-identical to rotating.
if [ -f iq_wrap.h ] && [ -f test_iq_wrap.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O3 -Wall -Wextra -I. test_iq_wrap.c -o /tmp/test_iq_wrap_build
    /tmp/test_iq_wrap_build
    rm -f /tmp/test_iq_wrap_build
fi

# fast_atan2f / fast_recip accuracy (the hardware divide was replaced).
if [ -f fm_cvbs_demod.c ] && [ -f test_fast_math.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra -I. test_fast_math.c -lm -o /tmp/test_fast_math_build
    /tmp/test_fast_math_build
    rm -f /tmp/test_fast_math_build
fi

if [ -f analog_offline.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra analog_offline.c fm_cvbs_demod.c analog_routes.c -lm -o /tmp/analog_offline_build
    gcc -O3 -Wall -Wextra -DODJI_FM_CVBS_TEST fm_cvbs_demod.c test_fm_cvbs.c -lm -o /tmp/test_fm_cvbs_dump
    ODJI_DUMP_PHASE=/tmp/odji_phase.bin /tmp/test_fm_cvbs_dump >/dev/null
    /tmp/analog_offline_build ap8 /tmp/odji_phase.bin /tmp/odji_phase.ppm >/dev/null
    ODJI_DUMP_IQ16=/tmp/odji_iq16.bin /tmp/test_fm_cvbs_dump >/dev/null
    /tmp/analog_offline_build host16 /tmp/odji_iq16.bin /tmp/odji_iq16.ppm 15360000 0 >/dev/null
    if [ -s /tmp/odji_phase.ppm ] && [ -s /tmp/odji_iq16.ppm ]; then
        echo "analog_offline ap8/host16 smoke: OK ($(stat -c%s /tmp/odji_phase.ppm) / $(stat -c%s /tmp/odji_iq16.ppm) B PPM)"
    else
        echo "analog_offline smoke: FAIL" >&2
        exit 1
    fi
    rm -f /tmp/test_fm_cvbs_dump /tmp/odji_phase.bin /tmp/odji_phase.ppm /tmp/odji_iq16.bin /tmp/odji_iq16.ppm
fi

if [ -f die-usb/build.sh ] && command -v clang >/dev/null 2>&1; then
    sh die-usb/build.sh
fi
