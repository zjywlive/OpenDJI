# Standalone GPL-3.0-or-later programs, built separately from OpenDJI.
CC ?= cc
CFLAGS ?= -O3 -Wall -Wextra
OUT ?= build
# Escape spaces for make's target list only. Recipes quote the original path.
empty :=
space := $(empty) $(empty)
out_dir := $(subst $(space),\$(space),$(OUT))
CVBS = sdr/cvbs/cvbs.c sdr/cvbs/cvbs_line.c sdr/cvbs/cvbs_field.c sdr/cvbs/cvbs_sync.c
HEADERS = $(wildcard sdr/cvbs/*.h sdr/cvbs/*.inc)
.PHONY: all test test-mirror test-latency
all: $(out_dir)/video $(out_dir)/cvbs_replay
$(out_dir):
	mkdir -p "$@"
$(out_dir)/video: video.c $(CVBS) $(HEADERS) sdr/dvr_mjpeg.h ../../sdr/canvas_shm.h | $(out_dir)
	$(CC) $(CFLAGS) -o "$@" video.c $(CVBS) -lm
$(out_dir)/cvbs_replay: sdr/cvbs/cvbs_replay.c $(CVBS) $(HEADERS) | $(out_dir)
	$(CC) $(CFLAGS) -o "$@" $< $(CVBS) -pthread -lm
$(out_dir)/test_cvbs: sdr/cvbs/test_cvbs.c $(CVBS) $(HEADERS) | $(out_dir)
	$(CC) $(CFLAGS) -o "$@" $< $(CVBS) -lm
$(out_dir)/test_dvr: sdr/test_dvr_mjpeg.c sdr/dvr_mjpeg.h | $(out_dir)
	$(CC) $(CFLAGS) -o "$@" $<
$(out_dir)/bench_field: sdr/cvbs/bench_field.c sdr/cvbs/cvbs_field.c $(HEADERS) | $(out_dir)
	$(CC) $(CFLAGS) -o "$@" $< sdr/cvbs/cvbs_field.c -lm
test: all $(out_dir)/test_cvbs $(out_dir)/test_dvr $(out_dir)/bench_field
	"$(OUT)/test_dvr"
	"$(OUT)/bench_field"
	python3 -B test_video.py "$(OUT)"
	python3 -B test_dvr.py "$(OUT)"
	python3 -B tools/test_avi_audit.py "$(OUT)"
test-mirror:
	python3 -B tools/test_mirror.py
	python3 -B tools/g3_mirror.py --selftest
test-latency:
	python3 -B tools/test_latency.py
