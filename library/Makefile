# vividus.library and vividustest, built in walkero's os4-gcc15 Docker image.
#   make            build both (docker)
DOCKER_IMAGE = walkero/amigagccondocker:os4-gcc15-3.7.0

all:
	@mkdir -p build
	sudo docker run --rm -u $$(id -u):$$(id -g) -v $(CURDIR)/..:/src -w /src/library $(DOCKER_IMAGE) \
		sh -c 'PATH=/opt/ppc-amigaos/bin:$$PATH make in-docker EXTRA="$(EXTRA)"' < /dev/null

CC = ppc-amigaos-gcc
STRIP = ppc-amigaos-strip --strip-all -R .comment
LIBFLAGS = $(EXTRA) -O2 -Wall -Wextra -Wno-unused-parameter -fno-builtin -nostdlib -nostartfiles -Iinclude
TESTFLAGS = -mcrt=newlib -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Iinclude

in-docker: build/vividus.library build/vividustest

build/vividus.library: src/vgpu.c src/vgpu_*.c src/vividus_rev.h include/private/virgl_stream.h include/libraries/vividus.h include/interfaces/vividus.h
	$(CC) $(LIBFLAGS) -o $@.debug src/vgpu.c -lgcc
	$(STRIP) -o $@ $@.debug

# a test build into OUT (tools/build_variants.sh, inside the image): make variant EXTRA=-D... OUT=...
variant:
	$(CC) $(LIBFLAGS) -o $(OUT) src/vgpu.c -lgcc

build/vividustest: tests/vividustest.c include/private/virgl_stream.h include/libraries/vividus.h include/interfaces/vividus.h
	$(CC) $(TESTFLAGS) -o $@ tests/vividustest.c
