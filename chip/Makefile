# vividus.chip, built in walkero's os4-gcc15 Docker image (like vividus.library).
#   make            build (docker)
DOCKER_IMAGE = walkero/amigagccondocker:os4-gcc15-3.7.0

all:
	@mkdir -p build
	sudo docker run --rm -u $$(id -u):$$(id -g) -v $(CURDIR)/..:/src -w /src/chip $(DOCKER_IMAGE) \
		sh -c 'PATH=/opt/ppc-amigaos/bin:$$PATH make in-docker EXTRA="$(EXTRA)"' < /dev/null

CC = ppc-amigaos-gcc
STRIP = ppc-amigaos-strip --strip-all -R .comment
CFLAGS = $(EXTRA) -O2 -Wall -Wextra -Wno-unused-parameter -fno-builtin -nostdlib -nostartfiles \
	-Iinclude -I../library/include
SRC = src/lib.c src/board.c src/init.c src/display.c src/flush.c src/blit.c src/compose.c src/gpu.c src/composite.c src/host2d.c src/clut.c
HDR = src/vgc.h include/vgcboard.h include/celeritas_accel.h ../library/include/interfaces/vividus.h ../library/include/libraries/vividus.h ../library/include/private/virgl_stream.h

in-docker: build/vividus.chip

build/vividus.chip: $(SRC) $(HDR)
	$(CC) $(CFLAGS) -o $@.debug $(SRC) -lgcc
	$(STRIP) -o $@ $@.debug

# a test build into OUT (tools/build_variants.sh, inside the image): make variant EXTRA=-D... OUT=...
variant:
	$(CC) $(CFLAGS) -o $(OUT) $(SRC) -lgcc

clean:
	rm -rf build
