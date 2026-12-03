# VIP frame regression test: make -C tests check
CORE_DIR := ..
CC       ?= cc
CFLAGS   ?= -O2
INCFLAGS := -I$(CORE_DIR) -I$(CORE_DIR)/mednafen -I$(CORE_DIR)/mednafen/include \
            -I$(CORE_DIR)/libretro-common/include
SRCS     := vip_frame_test.c $(CORE_DIR)/mednafen/vb/vip.c
EXE      ?=

all: vip_frame_test_32$(EXE) vip_frame_test_16$(EXE)

vip_frame_test_32$(EXE): $(SRCS) $(CORE_DIR)/mednafen/vb/vip_draw.inc
	$(CC) $(CFLAGS) -DWANT_32BPP $(INCFLAGS) $(SRCS) -o $@ -lm

vip_frame_test_16$(EXE): $(SRCS) $(CORE_DIR)/mednafen/vb/vip_draw.inc
	$(CC) $(CFLAGS) -DWANT_16BPP -DFRONTEND_SUPPORTS_RGB565 $(INCFLAGS) $(SRCS) -o $@ -lm

check: all
	./vip_frame_test_32$(EXE) vip_frame_test_32.txt
	./vip_frame_test_16$(EXE) vip_frame_test_16.txt

clean:
	rm -f vip_frame_test_32 vip_frame_test_16 vip_frame_test_32.exe vip_frame_test_16.exe

.PHONY: all check clean
