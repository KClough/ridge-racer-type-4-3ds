# R4 native, Mac bring-up build:  make -j10 && ./build/r4native data/disc/SLUS_007.97 "<disc>.cue"
XL      := third_party/wipeout-xl-rewrite/platform
CC      := clang
CFLAGS  := -O1 -g -std=gnu11 -fno-strict-aliasing -Wall -Wno-unused-label -Wno-unused-variable \
           -Wno-unused-but-set-variable -Wno-unused-function \
           -Iruntime -Iruntime/mac -Igen -I$(XL) -I$(XL)/psx
CFLAGS  += $(EXTRA)
GEN_SRC := $(wildcard gen/*.c)
RT_SRC  := runtime/runtime.c runtime/bios.c runtime/hle_etc.c runtime/hle_cd.c runtime/hle_pad.c runtime/io.c \
           runtime/gpu.c runtime/mac/gpu_soft.c runtime/mdec.c runtime/gte.c runtime/audio.c runtime/spu_r4.c runtime/mac/main_mac.c runtime/mac/preview.c
XL_SRC  := $(XL)/psx/disc.c
OBJ     := $(patsubst %.c,build/%.o,$(GEN_SRC) $(RT_SRC)) $(patsubst $(XL)/%.c,build/xl/%.o,$(XL_SRC))

build/r4native: $(OBJ)
	$(CC) -o $@ $^ -lm

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/xl/%.o: $(XL)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

clean:
	rm -rf build
