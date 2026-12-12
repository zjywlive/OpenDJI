# Standalone GPL-3.0-or-later programs, built separately from OpenDJI.
CC ?= cc
CFLAGS ?= -O3 -Wall -Wextra
OUT ?= build
CVBS = sdr/cvbs/cvbs.c sdr/cvbs/cvbs_line.c sdr/cvbs/cvbs_field.c sdr/cvbs/cvbs_sync.c
HEADERS = $(wildcard sdr/cvbs/*.h sdr/cvbs/*.inc)
.PHONY: all test test-mirror test-latency
all: $(OUT)/video $(OUT)/cvbs_replay
$(OUT):
	mkdir -p "$@"
$(OUT)/video: video.c $(CVBS) $(HEADERS) sdr/dvr_mjpeg.h ../../sdr/canvas_shm.h | $(OUT)
	$(CC) $(CFLAGS) -o "$@" video.c $(CVBS) -lm
$(OUT)/cvbs_replay: sdr/cvbs/cvbs_replay.c $(CVBS) $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) -o "$@" $< $(CVBS) -pthread -lm
$(OUT)/test_cvbs: sdr/cvbs/test_cvbs.c $(CVBS) $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) -o "$@" $< $(CVBS) -lm
$(OUT)/test_dvr: sdr/test_dvr_mjpeg.c sdr/dvr_mjpeg.h | $(OUT)
	$(CC) $(CFLAGS) -o "$@" $<
$(OUT)/bench_field: sdr/cvbs/bench_field.c sdr/cvbs/cvbs_field.c $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) -o "$@" $< sdr/cvbs/cvbs_field.c -lm
test: all $(OUT)/test_cvbs $(OUT)/test_dvr $(OUT)/bench_field
	"$(OUT)/test_dvr"
	"$(OUT)/bench_field"
	python3 -B test_video.py "$(OUT)"
	python3 -B test_dvr.py "$(OUT)"
test-mirror:
	python3 -B tools/test_mirror.py
	python3 -B tools/g3_mirror.py --selftest
test-latency:
	python3 -B tools/test_latency.py
