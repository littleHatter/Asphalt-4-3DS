DEVKITARM ?= $(DEVKITPRO)/devkitARM
export DEVKITPRO DEVKITARM
CC := $(DEVKITARM)/bin/arm-none-eabi-gcc
CXX := $(DEVKITARM)/bin/arm-none-eabi-g++
ZLIB ?= /tmp/asphalt-zlib
ZLIB_NAMES := adler32 crc32 inflate inffast inftrees uncompr zutil
ZLIB_OBJS := $(addprefix build/z-,$(addsuffix .o,$(ZLIB_NAMES)))
CTR := $(DEVKITPRO)/libctru
CFLAGS := -march=armv6k -mtune=mpcore -mfpu=vfp -mfloat-abi=hard -marm -O2 -Wall -Wextra -Werror -I$(CTR)/include -Ibuild -I$(ZLIB)
all: Asphalt4_TextureProbe_Azahar.3dsx
build/stage2.elf: source/main.c source/effects.c source/music.c source/intro.c source/render.c source/ui_baked.inc source/race_overlay.inc source/menu_indicator.inc source/bridge.S source/render.h source/music.h source/intro.h source/effects.h build/guest.h build/texture-shader.o build/pvrtc.o build/pvr-decoder.o $(ZLIB_OBJS)
	$(CC) $(CFLAGS) -specs=3dsx.specs source/main.c source/effects.c source/music.c source/intro.c source/render.c source/bridge.S build/texture-shader.o build/pvrtc.o build/pvr-decoder.o $(ZLIB_OBJS) -L$(CTR)/lib -lcitro3d -lctru -lstdc++ -lm -o $@
Asphalt4_TextureProbe_Azahar.3dsx: build/stage2.elf build/asphalt4.smdh
	$(DEVKITPRO)/tools/bin/3dsxtool $< $@ --smdh=build/asphalt4.smdh
build/render-hardware.elf: source/main.c source/effects.c source/music.c source/intro.c source/render.c source/ui_baked.inc source/race_overlay.inc source/menu_indicator.inc source/bridge.S source/render.h source/music.h source/intro.h source/effects.h build/guest.h build/texture-shader.o build/pvrtc.o build/pvr-decoder.o $(ZLIB_OBJS)
	$(CC) $(CFLAGS) -DASPHALT_HARDWARE -specs=3dsx.specs source/main.c source/effects.c source/music.c source/intro.c source/render.c source/bridge.S build/texture-shader.o build/pvrtc.o build/pvr-decoder.o $(ZLIB_OBJS) -L$(CTR)/lib -lcitro3d -lctru -lstdc++ -lm -o $@
Asphalt4.3dsx: build/render-hardware.elf build/asphalt4.smdh
	$(DEVKITPRO)/tools/bin/3dsxtool $< $@ --smdh=build/asphalt4.smdh
build/asphalt4.smdh: assets/icon-48.png assets/icon-24.png Makefile
	@mkdir -p $(@D)
	$(DEVKITPRO)/tools/bin/smdhtool --create "Asphalt 4: Elite Racing" "Asphalt 4: Elite Racing" "Original game by Gameloft" assets/icon-48.png $@ assets/icon-24.png
build/texture.shbin: source/texture.v.pica build/guest.h
	$(DEVKITPRO)/tools/bin/picasso -o $@ $<
build/texture-shader.o: build/texture.shbin
	printf '%s\n' '.section .rodata' '.balign 4' '.global shader_start, shader_end' 'shader_start:' '.incbin "$<"' 'shader_end:' '.section .note.GNU-stack,"",%progbits' | $(CC) $(ARCH) -x assembler -c -o $@ -
hardware: Asphalt4.3dsx
build/z-%.o: $(ZLIB)/%.c build/guest.h
	$(CC) $(filter-out -Werror,$(CFLAGS)) -c $< -o $@
build/pvrtc.o: source/pvrtc.cpp vendor/pvrtc/PVRTDecompress.h | build/guest.h
	$(CXX) $(CFLAGS) -c $< -o $@
build/pvr-decoder.o: vendor/pvrtc/PVRTDecompress.cpp vendor/pvrtc/PVRTDecompress.h | build/guest.h
	$(CXX) $(filter-out -Werror,$(CFLAGS)) -c $< -o $@
.PHONY: all hardware
