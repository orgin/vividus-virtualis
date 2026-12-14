# libflush

Unloads libraries nobody has open. `Avail FLUSH` unloads nothing on the QEMU AmigaOne guest.

    libflush                 list the loaded libraries nobody has open
    libflush NAME [NAME...]  expunge them (RemLibrary)

Build (newlib on purpose: an expunge that closes clib4 would do clib4's clean-up for this
program):

    ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o libflush libflush.c

(`tools/libflush/build.sh` runs it in the Docker image.)
