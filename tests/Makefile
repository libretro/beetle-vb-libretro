# Regression tests: make -C tests check (VIP frame test),
# make -C tests core-check (core test, after building the core).
CORE_DIR := ..
CC       ?= cc
CFLAGS   ?= -O2
INCFLAGS := -I$(CORE_DIR) -I$(CORE_DIR)/mednafen -I$(CORE_DIR)/mednafen/include \
            -I$(CORE_DIR)/libretro-common/include
SRCS     := vip_frame_test.c $(CORE_DIR)/mednafen/vb/vip.c
EXE      ?=

all: vip_frame_test_32$(EXE) vip_frame_test_16$(EXE) core_test$(EXE)

vip_frame_test_32$(EXE): $(SRCS) $(CORE_DIR)/mednafen/vb/vip_draw.inc
	$(CC) $(CFLAGS) -DWANT_32BPP $(INCFLAGS) $(SRCS) -o $@ -lm

vip_frame_test_16$(EXE): $(SRCS) $(CORE_DIR)/mednafen/vb/vip_draw.inc
	$(CC) $(CFLAGS) -DWANT_16BPP -DFRONTEND_SUPPORTS_RGB565 $(INCFLAGS) $(SRCS) -o $@ -lm

core_test$(EXE): core_test.c
	$(CC) $(CFLAGS) -I$(CORE_DIR)/libretro-common/include core_test.c -o $@ $(if $(EXE),,-ldl)

check: vip_frame_test_32$(EXE) vip_frame_test_16$(EXE)
	./vip_frame_test_32$(EXE) vip_frame_test_32.txt
	./vip_frame_test_16$(EXE) vip_frame_test_16.txt

# Needs the core built first (make in the repository root).
CORE ?= $(CORE_DIR)/mednafen_vb_libretro.so
core-check: core_test$(EXE)
	./core_test$(EXE) $(CORE) core_test.txt

clean:
	rm -f vip_frame_test_32 vip_frame_test_16 vip_frame_test_32.exe vip_frame_test_16.exe core_test core_test.exe

.PHONY: all check core-check clean
