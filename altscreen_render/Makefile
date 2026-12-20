UNAME := $(shell uname)

BUILD_DIR = ../build
TARGET    = $(BUILD_DIR)/altscreen_render
TESTBIN   = $(BUILD_DIR)/altscreen_render_test

# OpenMAX IL API headers captured for the QNX 6.5 ABI.
OMX_INC = ../toolchain/qnx65-abi/include/OMX

# Shared managed-window primitive (same one maneuver_render uses).
COMMON_INC = ../common

COMMON = main.c frame_io.c altctl.c

ifeq ($(UNAME), Darwin)
  # macOS — host sink (proves the wire; no OMX/GL deps).  `make CAPTURE=1` adds
  # the .h264 dump; without it the sink writes nothing at all.
  CC   = cc
  SINK = sink_file.c
  CFLAGS = -O2 -std=c99 -Wall -Wextra
  ifeq ($(CAPTURE),1)
    CFLAGS += -DALTSCREEN_CAPTURE
  endif
  LDFLAGS =
  BUILD_TEST = 1
else
  # QNX ARM cross-compile — OMX AVC decode -> EGLImage/GLES tiled-to-RGBA.
  # OMX core + libscreen come from the MHI2Q BSP (unit/VM), NOT the generic SDP;
  # -lOmxCore is the expected OMX IL core name — CONFIRM on-unit if the link fails.
  CC   = /usr/qnx650/host/qnx6/x86/usr/bin/ntoarmv7-gcc
  # PRISM waiting artwork only; first decoded picture takes over directly.
  SINK = sink_omx_qnx.c screen_egl_present.c $(COMMON_INC)/cluster_surface.c loader/prism.c
  CFLAGS = -O2 -std=gnu99 -Wall -D__QNX__ -DPLATFORM_QNX -fdata-sections -ffunction-sections -I$(OMX_INC) -I$(COMMON_INC)
  LDFLAGS = -Wl,--gc-sections -lscreen -lOmxCore -lEGL -lGLESv2 -lsocket -lm
  BUILD_TEST = 0
endif

SRC = $(COMMON) $(SINK)

ifeq ($(BUILD_TEST), 1)
all: $(TARGET) $(TESTBIN)
else
all: $(TARGET)
endif

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TARGET): $(SRC) pipeline_timing.h sink.h h264_sps.h screen_egl_present.h vehicle_card.h vehicle_card_font.h loader/prism_baked.h loader/prism.h loader/prism_waiting.h loader/prism_transition.h loader/loader_layout.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SRC) -o $@ $(LDFLAGS)

$(TESTBIN): test_feed.c frame_io.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) test_feed.c frame_io.c -o $@

test: $(TESTBIN)
	$(TESTBIN)

# Offline C/type-check of the QNX OMX sink against stub screen.h + OMX shims
# (the real screen/OMX libs are BSP-only).  Host compiler, syntax only.
HOST_CC ?= cc
hostcheck:
	$(HOST_CC) -fsyntax-only -std=gnu99 -Wall -D__QNX__ -DPLATFORM_QNX \
	      -Ihostcheck -I$(OMX_INC) -I$(COMMON_INC) -I. sink_omx_qnx.c
	$(HOST_CC) -fsyntax-only -std=gnu99 -Wall -D__QNX__ -DPLATFORM_QNX \
	      -Ihostcheck -I$(COMMON_INC) -I. screen_egl_present.c
	$(HOST_CC) -fsyntax-only -std=gnu99 -Wall -D__QNX__ -DPLATFORM_QNX \
	      -Ihostcheck -I$(COMMON_INC) $(COMMON_INC)/cluster_surface.c
	# The Docker QNX build remains the authoritative Screen/OMX ABI link check.

clean:
	rm -f $(TARGET) $(TESTBIN)

.PHONY: all clean test hostcheck
