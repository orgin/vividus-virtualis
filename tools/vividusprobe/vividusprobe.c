/* Copyright 2026 the vividus.library authors. SPDX-License-Identifier: MIT (see library/LICENSE) */
/*
 * vividusprobe: what Vividus uses on this system, one line per feature, for test reports.
 *
 *   vividusprobe
 *
 * Works with any mix of installed parts: vividus.library, vividus.chip and mesa.library are
 * each looked for first, and a method is only called when the library's version has it
 * (GetFeatures: 1.16). mesa.library is never opened: its version comes from the library list
 * or from its file. With vividus.library it opens one session (which starts the virtio-gpu if
 * nothing has yet) to read the host's GPU name, and closes it again.
 *
 * Built with newlib: ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -Wextra -I../../library/include
 */
#include <exec/types.h>
#include <exec/execbase.h>
#include <exec/resident.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <expansion/pci.h>
#include <graphics/displayinfo.h>
#include <graphics/board.h>
#include <intuition/screens.h>
#include <libraries/vividus.h>
#include <interfaces/vividus.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define PROBE_VERSION "1.6"
static const char verstag[] __attribute__((used)) = "\0$VER: vividusprobe " PROBE_VERSION " (13.12.2026)\0";

struct GraphicsIFace *IGraphics;
struct IntuitionIFace *IIntuition;

#define VIRTIO_VENDOR 0x1af4
#define VIRTIO_GPU_ID 0x1050
#define CAPS_V2_SIZE 1408     /* struct virgl_caps_v2 */
#define CAPS_V2_RENDERER 696  /* its char renderer[64]: the host's GL_RENDERER */

static void line(const char *label, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void line(const char *label, const char *fmt, ...) {
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    printf("%-21s%s\n", label, text);
}

/* ---- the parts and their versions ---------------------------------------------------------- */

struct Part {
    int loaded;                 /* in the library list */
    int resident;               /* in the Kickstart */
    int onDisk;                 /* the file is there */
    int version, revision;      /* -1: unknown */
};

static void findInMemory(const char *name, struct Part *p) {
    struct ExecBase *eb = (struct ExecBase *)IExec->Data.LibBase;
    p->version = p->revision = -1;
    IExec->Forbid();
    struct Library *l = (struct Library *)IExec->FindName(&eb->LibList, name);
    if (l) {
        p->loaded = 1;
        p->version = l->lib_Version;
        p->revision = l->lib_Revision;
    }
    struct Resident *r = IExec->FindResident(name);
    if (r) {
        p->resident = 1;
        if (p->version < 0) {
            p->version = r->rt_Version;
        }
    }
    IExec->Permit();
}

/* "name 1.101 (" anywhere in the file: the library's ID string, without opening it */
static void versionFromFile(const char *path, const char *name, struct Part *p) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    p->onDisk = 1;
    static char buf[65536 + 64];
    size_t nameLen = strlen(name), keep = 0, n;
    while ((n = fread(buf + keep, 1, sizeof(buf) - keep, f)) > 0) {
        size_t len = keep + n;
        for (size_t i = 0; i + nameLen + 6 <= len; i++) {
            if (buf[i] != name[0] || memcmp(buf + i, name, nameLen) != 0 || buf[i + nameLen] != ' ') {
                continue;
            }
            int v = 0, r = 0, dv = 0, dr = 0;
            size_t j = i + nameLen + 1;
            while (j < len && buf[j] >= '0' && buf[j] <= '9' && dv < 5) {
                v = v * 10 + (buf[j++] - '0');
                dv++;
            }
            if (dv == 0 || j >= len || buf[j++] != '.') {
                continue;
            }
            while (j < len && buf[j] >= '0' && buf[j] <= '9' && dr < 5) {
                r = r * 10 + (buf[j++] - '0');
                dr++;
            }
            if (dr && j + 1 < len && buf[j] == ' ' && buf[j + 1] == '(') {
                p->version = v;
                p->revision = r;
                fclose(f);
                return;
            }
        }
        keep = len < 64 ? len : 64; /* a string across the chunk boundary */
        memmove(buf, buf + len - keep, keep);
    }
    fclose(f);
}

static const char *partText(const struct Part *p, char *out, size_t size, int kickstart) {
    if (p->loaded && p->revision >= 0) {
        snprintf(out, size, "%d.%d", p->version, p->revision);
    } else if (p->resident) {
        snprintf(out, size, "in the Kickstart, not started");
    } else if (p->onDisk && p->version >= 0) {
        snprintf(out, size, "%d.%d, not loaded", p->version, p->revision);
    } else if (p->onDisk) {
        snprintf(out, size, "installed, version unknown");
    } else {
        snprintf(out, size, kickstart ? "not in the Kickstart" : "not installed");
    }
    return out;
}

/* ---- reasons ------------------------------------------------------------------------------- */

static const char *why(uint32 w) {
    switch (w) {
    case VGPU_WHY_SETTING: return "turned off in ENV:Vividus/";
    case VGPU_WHY_NOINTSERVER: return "polling: no interrupt server";
    case VGPU_WHY_NOFEATURE: return "the virtio-gpu does not offer it";
    case VGPU_WHY_NOHOSTMEM: return "QEMU without blob=true,hostmem=";
    case VGPU_WHY_HOSTMEMSMALL: return "hostmem= is under 16 MB";
    case VGPU_WHY_NOMAP: return "the host memory could not be mapped";
    case VGPU_WHY_OLDLIBRARY: return "vividus.library is too old";
    case VGPU_WHY_NOBLOBBOARD: return "board memory is not in host memory";
    case VGPU_WHY_SMALLBOARD: return "board memory under 64 MB";
    case VGPU_WHY_NOCOMPUTE: return "the host has no compute shaders";
    case VGPU_WHY_NOMEM: return "out of memory";
    case VGPU_WHY_TESTWRONG: return "its self-test gave wrong results";
    case VGPU_WHY_TESTFAILED: return "its self-test did not finish";
    case VGPU_WHY_NOTASK: return "a task could not be started";
    case VGPU_WHY_SETUPFAILED: return "the host refused the set-up";
    case VGPU_WHY_GPU2DOFF: return "needs the GPU's 2D, which is off";
    case VGPU_WHY_SLOWHOSTMEM: return "the host memory reads far slower than RAM";
    default: return "reason unknown";
    }
}

static void onOff(const char *label, uint32 on, uint32 w, const char *whyText) {
    if (on) {
        line(label, "Active");
    } else {
        line(label, "Inactive (%s)", whyText ? whyText : why(w));
    }
}

/* ---- the Workbench screen ------------------------------------------------------------------ */

/* 1.2: the Workbench's depth and compositing, for the window-effects line */
static uint32 wbDepth, wbComposited;
/* 1.2: vividus.chip 1.26 sets this bit of VGPUChipInfo.gpuComposite when its 16-bit kernel
   passed its self-test (bit 0: on the host GPU at all) */
#define CHIP_COMPOSITE16 2

static void workbenchLine(void) {
    if (IIntuition == NULL || IGraphics == NULL) {
        line("Workbench card:", "unknown");
        return;
    }
    struct Screen *scr = IIntuition->LockPubScreen((CONST_STRPTR) "Workbench");
    if (scr == NULL) {
        scr = IIntuition->LockPubScreen(NULL);
    }
    if (scr == NULL) {
        line("Workbench card:", "unknown (no Workbench screen)");
        return;
    }
    uint32 id = IGraphics->GetVPModeID(&scr->ViewPort);
    struct DisplayInfo di;
    struct NameInfo ni;
    memset(&di, 0, sizeof(di));
    memset(&ni, 0, sizeof(ni));
    int haveDi = id != INVALID_ID && IGraphics->GetDisplayInfoData(NULL, (UBYTE *)&di, sizeof(di), DTAG_DISP, id) > 0;
    if (id == INVALID_ID || IGraphics->GetDisplayInfoData(NULL, (UBYTE *)&ni, sizeof(ni), DTAG_NAME, id) == 0) {
        ni.Name[0] = 0;
    }
    char card[80] = "";
    if (haveDi) {
        STRPTR boardName = NULL, chipDriver = NULL;
        IGraphics->GetBoardDataTags(di.RTGBoardNum, GBD_BoardName, &boardName, GBD_ChipDriver, &chipDriver, TAG_DONE);
        if (boardName) {
            if (chipDriver && chipDriver[0]) {
                snprintf(card, sizeof(card), "%s (%s)", boardName, chipDriver);
            } else {
                snprintf(card, sizeof(card), "%s", boardName);
            }
        }
    }
    if (card[0] == 0) {
        snprintf(card, sizeof(card), "%s", ni.Name[0] ? (char *)ni.Name : "unknown card");
    }
    uint32 depth = IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH);
    uint32 bytes = IGraphics->GetBitMapAttr(scr->RastPort.BitMap, BMA_BYTESPERPIXEL);
    if (bytes > 1) {
        depth = bytes * 8; /* ARGB32: 32, not its 24 colour bits */
    }
    uint32 comp = 0;
    if (IIntuition->GetScreenAttr(scr, SA_Compositing, &comp, sizeof(comp)) == 0) {
        comp = 0;
    }
    line("Workbench card:", "%s, %dx%d, %lu-bit%s", card, scr->Width, scr->Height, (unsigned long)depth,
         comp ? ", composited" : "");
    wbDepth = depth;
    wbComposited = comp != 0;
    IIntuition->UnlockPubScreen(NULL, scr);
}

/* ---- ENV:Vividus/ -------------------------------------------------------------------------- */

/* a variable's first digit (-1: not set) */
static int envFlag(const char *name) {
    char buf[8];
    return IDOS->GetVar(name, buf, sizeof(buf), GVF_GLOBAL_ONLY) > 0 ? buf[0] - '0' : -1;
}

static void settingsLine(void) {
    char text[200] = "";
    size_t used = 0;
    APTR ctx = IDOS->ObtainDirContextTags(EX_StringNameInput, "ENV:Vividus", EX_DataFields, EXF_NAME | EXF_TYPE,
                                          TAG_END);
    if (ctx) {
        struct ExamineData *d;
        while ((d = IDOS->ExamineDir(ctx)) != NULL) {
            if (!EXD_IS_FILE(d)) {
                continue;
            }
            char var[64], val[24];
            snprintf(var, sizeof(var), "Vividus/%s", d->Name);
            if (IDOS->GetVar(var, val, sizeof(val), GVF_GLOBAL_ONLY) < 0) {
                val[0] = 0;
            }
            for (char *c = val; *c; c++) {
                if (*c == '\n' || *c == '\r') {
                    *c = 0;
                    break;
                }
            }
            int n = snprintf(text + used, sizeof(text) - used, "%s%s=%s", used ? ", " : "", d->Name, val);
            if (n < 0 || (size_t)n >= sizeof(text) - used) {
                snprintf(text + sizeof(text) - 5, 5, "...");
                break;
            }
            used += n;
        }
        IDOS->ReleaseDirContext(ctx);
    }
    line("Changed settings:", "%s", used ? text : "none");
}

/* ---- main ---------------------------------------------------------------------------------- */

int main(void) {
    char a[64], b[64], c[64];
    struct Part lib, oldLib, chip, mesa;
    memset(&lib, 0, sizeof(lib));
    memset(&oldLib, 0, sizeof(oldLib));
    memset(&chip, 0, sizeof(chip));
    memset(&mesa, 0, sizeof(mesa));

    printf("Vividus status (vividusprobe " PROBE_VERSION ")\n");
    struct Library *gfxBase = IExec->OpenLibrary("graphics.library", 54);
    struct Library *intuiBase = IExec->OpenLibrary("intuition.library", 51);
    IGraphics = gfxBase ? (struct GraphicsIFace *)IExec->GetInterface(gfxBase, "main", 1, NULL) : NULL;
    IIntuition = intuiBase ? (struct IntuitionIFace *)IExec->GetInterface(intuiBase, "main", 1, NULL) : NULL;

    /* vividus.library: opened (from the Kickstart or LIBS:) */
    struct Library *vbase = IExec->OpenLibrary(VIVIDUS_NAME, 0);
    struct VividusIFace *IV = NULL;
    if (vbase) {
        lib.loaded = 1;
        lib.version = vbase->lib_Version;
        lib.revision = vbase->lib_Revision;
        IV = (struct VividusIFace *)IExec->GetInterface(vbase, "main", 1, NULL);
    } else {
        findInMemory(VIVIDUS_NAME, &lib);
        versionFromFile("LIBS:vividus.library", "vividus.library", &lib);
    }
    findInMemory("vividus.chip", &chip);
    findInMemory("mesa.library", &mesa);
    if (!mesa.loaded) {
        versionFromFile("LIBS:mesa.library", "mesa.library", &mesa);
    }
    line("vividus.library:", "%s", partText(&lib, a, sizeof(a), 0));
    if (!vbase) {
        findInMemory("virtiogpu.library", &oldLib);
        versionFromFile("LIBS:virtiogpu.library", "virtiogpu.library", &oldLib);
        if (oldLib.loaded || oldLib.resident || oldLib.onDisk) {
            if (oldLib.revision >= 0) {
                snprintf(c, sizeof(c), " %d.%d", oldLib.version, oldLib.revision);
            } else {
                c[0] = 0;
            }
            line("", "(found the old virtiogpu.library%s: install Vividus)", c);
        }
    }
    line("vividus.chip:", "%s", partText(&chip, b, sizeof(b), 1));
    line("mesa.library:", "%s", partText(&mesa, c, sizeof(c), 0));
    int have16 = IV && (lib.version > 1 || lib.revision >= 16);
    int have10 = IV && (lib.version > 1 || lib.revision >= 10);

    /* the device, without the library's help */
    int pciFound = -1;
    struct Library *ebase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI = ebase ? (struct PCIIFace *)IExec->GetInterface(ebase, "pci", 1, NULL) : NULL;
    if (IPCI) {
        struct PCIDevice *dev = IPCI->FindDeviceTags(FDT_VendorID, VIRTIO_VENDOR, FDT_DeviceID, VIRTIO_GPU_ID, TAG_DONE);
        pciFound = dev != NULL;
        if (dev) {
            IPCI->FreeDevice(dev);
        }
    }

    /* a session: the device started, and the host's GPU name */
    struct VGPUSession *s = NULL;
    int32 src = -1;
    if (IV && pciFound != 0) {
        src = IV->OpenSession(&s);
    }
    if (pciFound == 0) {
        line("virtio-gpu:", "Not found (QEMU needs -device virtio-gpu-gl-pci)");
    } else if (src == VGPU_OK) {
        line("virtio-gpu:", "Found, 3D (virgl) active");
    } else if (IV == NULL) {
        line("virtio-gpu:", "%s", pciFound == 1 ? "Found, not in use (needs vividus.library)" : "unknown (needs vividus.library)");
    } else if (pciFound == 1) {
        line("virtio-gpu:", "Found, but not usable (no 3D? QEMU needs virtio-gpu-gl-pci; DumpDebugBuffer says more)");
    } else {
        line("virtio-gpu:", "Not found (QEMU needs -device virtio-gpu-gl-pci)");
    }
    if (s) {
        static uint8 caps[CAPS_V2_SIZE];
        uint32 got = 0;
        memset(caps, 0, sizeof(caps));
        if (IV->GetCaps(s, VGPU_CAPSET_VIRGL2, 2, caps, sizeof(caps), &got) == VGPU_OK &&
            got >= CAPS_V2_RENDERER + 64 && caps[CAPS_V2_RENDERER]) {
            char name[65];
            int n = 0;
            for (; n < 64 && caps[CAPS_V2_RENDERER + n]; n++) {
                uint8 ch = caps[CAPS_V2_RENDERER + n];
                name[n] = ch >= 32 && ch < 127 ? (char)ch : '?';
            }
            name[n] = 0;
            line("Host GPU:", "%s", name);
        } else {
            line("Host GPU:", "unknown (the host does not say)");
        }
    }

    /* what the library and the display driver use */
    struct VGPUFeatures f;
    memset(&f, 0, sizeof(f));
    f.structSize = sizeof(f);
    int haveF = s && have16 && IV->GetFeatures(&f) == VGPU_OK && f.device;
    struct VGPUStatus st;
    memset(&st, 0, sizeof(st));
    st.structSize = sizeof(st);
    int haveSt = s && IV->GetStatus(&st) == VGPU_OK;
    const char *need16 = "unknown (needs vividus.library 1.16)";

    if (haveF) {
        if (f.interrupts) {
            line("Interrupts:", "Active");
        } else {
            line("Interrupts:", "Inactive (%s)", f.interruptsWhy == VGPU_WHY_SETTING ? "polling: ENV:Vividus/Poll is 1"
                                                                                   : why(f.interruptsWhy));
        }
        if (f.blob) {
            line("Host memory (blob):", "Active, %lu MB", (unsigned long)(f.hostVisible >> 20));
        } else {
            line("Host memory (blob):", "Inactive (%s)",
                 f.blobWhy == VGPU_WHY_NOFEATURE && f.hostVisible == 0 ? "QEMU without blob=true,hostmem="
                 : f.blobWhy == VGPU_WHY_NOFEATURE                     ? "QEMU without blob=true"
                                                         : f.blobWhy == VGPU_WHY_NOHOSTMEM ? "QEMU without hostmem="
                                                                                           : why(f.blobWhy));
        }
        onOff("EDID modes:", f.edid, f.edidWhy, "QEMU's virtio-gpu has edid=off");
        onOff("Warm-reboot restart:", f.ringReset, f.ringResetWhy,
              "QEMU without RING_RESET: a warm reboot resets the device, QEMU may hang");
    } else if (haveSt) {
        line("Interrupts:", st.pollMode ? "Inactive (polling)" : "Active");
        uint64 blob = 0, hv = 0;
        if (have10 && IV->GetParam(s, VGPU_PARAM_RESOURCE_BLOB, &blob) == VGPU_OK &&
            IV->GetParam(s, VGPU_PARAM_HOST_VISIBLE, &hv) == VGPU_OK) {
            if (blob) {
                line("Host memory (blob):", "Active, %lu MB", (unsigned long)(hv >> 20));
            } else {
                line("Host memory (blob):", "Inactive (QEMU without blob=true,hostmem=)");
            }
        } else {
            line("Host memory (blob):", "unknown (needs vividus.library 1.10)");
        }
        line("EDID modes:", "%s", need16);
        line("Warm-reboot restart:", "%s", need16);
    }

    workbenchLine();

    /* the display driver's lines */
    if (!chip.loaded) {
        const char *t = chip.resident ? "Not in use (vividus.chip is not running)" : "Not in use (no vividus.chip)";
        line("Board memory:", "%s", t);
        line("2D copies, fills:", "%s", t);
        line("Window effects:", "%s", t);
        line("Screen updates:", "%s", t);
        line("8-bit screens:", "%s", t);
    } else if (haveF && f.chip.version != 0) {
        if (f.chip.boardMemory == VGPU_BOARDMEM_HOST) {
            line("Board memory:", "In host memory, %lu MB", (unsigned long)(f.chip.boardMemorySize >> 20));
        } else {
            line("Board memory:", "In RAM, %lu MB (%s)", (unsigned long)(f.chip.boardMemorySize >> 20),
                 why(f.chip.boardMemoryWhy));
        }
        if (f.host2D) {
            /* 1.1: vividus.chip 1.19 on Celeritas (vividus.library 1.21 reports it) */
            line("2D copies, fills:", "Via host CPU (Celeritas host 2D), %lu done, %lu refused",
                 (unsigned long)f.host2DOps, (unsigned long)f.host2DRefused);
        } else if (f.chip.gpu2D) {
            line("2D copies, fills:", "Via host GPU");
        } else {
            line("2D copies, fills:", "Via CPU (%s)", why(f.chip.gpu2DWhy));
        }
        /* 1.2: by the Workbench's depth. Before vividus.chip 1.26 the host GPU (and Celeritas host
           2D) blended only 32-bit screens' effects; 16-bit ones were the CPU's (1.1 said "Via host
           GPU" there too). 1.26 does 16-bit ones on the host GPU when its self-test passed. */
        int gpu16 = (f.chip.version > 1 || f.chip.revision >= 26) && (f.chip.gpuComposite & CHIP_COMPOSITE16);
        const char *why16 = f.chip.version > 1 || f.chip.revision >= 26 ? "the host GPU's 16-bit self-test failed"
                                                                       : "vividus.chip 1.26 does them on the host GPU";
        if (wbDepth == 8 || (wbDepth != 0 && !wbComposited)) {
            line("Window effects:", "None (this screen is not composited)");
        } else if (wbDepth == 16 && f.chip.gpuComposite) {
            if (gpu16) {
                line("Window effects:", "Via host GPU%s", f.host2D ? " (Celeritas host 2D does 32-bit screens')" : "");
            } else {
                line("Window effects:", "Via CPU on 16-bit screens (%s)", why16);
            }
        } else if (f.host2D) {
            line("Window effects:", "Via host CPU (Celeritas host 2D)%s",
                 f.chip.gpuComposite ? ", large ones during GL frames via host GPU" : "");
        } else if (f.chip.gpuComposite) {
            line("Window effects:", "Via host GPU");
        } else {
            line("Window effects:", "Via CPU (%s)", why(f.chip.gpuCompositeWhy));
        }
        line("Screen updates:", "%s", f.chip.asyncUpdates ? "Without waiting" : "Waiting for the host");
        /* 1.4: vividus.chip 1.31 draws 8-bit screens on the host GPU from their bytes and palette
           (vividus.library 1.25 reports whether its self-test passed). 1.5: ENV:Vividus/GpuClut 0
           has the CPU convert them (vividus.chip 1.34 with vividus.library 1.26) */
        int gpuClut = envFlag("Vividus/GpuClut");
        if (f.chip.version == 1 && f.chip.revision < 31) {
            line("8-bit screens:", "Via CPU (vividus.chip 1.31 draws them on the host GPU)");
        } else if (lib.version == 1 && lib.revision < 25) {
            line("8-bit screens:", "unknown (needs vividus.library 1.25)");
        } else if (f.clutGpu && gpuClut == 0 && f.chip.version == 1 && f.chip.revision < 34) {
            line("8-bit screens:", "Via host GPU (ENV:Vividus/GpuClut needs vividus.chip 1.34)");
        } else if (f.clutGpu && gpuClut == 0 && lib.version == 1 && lib.revision < 26) {
            line("8-bit screens:", "Via host GPU (ENV:Vividus/GpuClut needs vividus.library 1.26)");
        } else if (f.clutGpu) {
            line("8-bit screens:", "Via host GPU");
        } else if (f.clutGpuWhy == VGPU_WHY_SETTING) {
            line("8-bit screens:", "Via CPU (ENV:Vividus/GpuClut is 0)");
        } else {
            line("8-bit screens:", "Via CPU (%s)", why(f.clutGpuWhy));
        }
        onOff("Compositor hooks:", f.chip.composeHooks, f.chip.composeHooksWhy, NULL);
    } else {
        const char *t = have16 ? "unknown (needs vividus.chip 1.12)" : need16;
        line("Board memory:", "%s", t);
        line("2D copies, fills:", "%s", t);
        line("Window effects:", "%s", t);
        line("Screen updates:", "%s", t);
        line("8-bit screens:", "%s", t);
    }

    if (haveF) {
        char text[256];
        size_t u = 0;
        const struct {
            const char *what;
            uint32 n;
        } paths[] = {
            /* 1.3: of the frames into the screen, those the host GPU wrote (vividus.library 1.24, blob) */
            {"into the screen", f.presentsDirect - f.presentsDirectGpu},
            {"into the screen via host GPU", f.presentsDirectGpu},
            {"via host GPU", f.presentsGpu},
            {"copied by the host", f.presentsTransfer}, {"via a board bitmap", f.presentsBoard},
            {"via RAM", f.presentsRam},                 {"converted by the CPU", f.presentsRefused},
            {"dropped", f.presentsDropped},
        };
        for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
            if (paths[i].n) {
                int n = snprintf(text + u, sizeof(text) - u, "%s%s %lu", u ? ", " : "", paths[i].what,
                                 (unsigned long)paths[i].n);
                if (n > 0 && (size_t)n < sizeof(text) - u) {
                    u += n;
                }
            }
        }
        line("GL frames so far:", "%s", u ? text : "none yet");
        if (f.gpuPresentWhy == VGPU_WHY_SETUPFAILED) {
            line("GPU presents:", "Inactive (%s)", why(f.gpuPresentWhy));
        }
        line("Host errors:", "%lu", (unsigned long)f.hostErrors);
    } else if (haveSt) {
        line("GL frames so far:", "%s", need16);
        line("Host errors:", "%lu", (unsigned long)st.hostErrors);
    }

    settingsLine();

    if (s) {
        IV->CloseSession(s);
    }
    if (IPCI) {
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ebase) {
        IExec->CloseLibrary(ebase);
    }
    if (IV) {
        IExec->DropInterface((struct Interface *)IV);
    }
    if (vbase) {
        IExec->CloseLibrary(vbase);
    }
    if (IIntuition) {
        IExec->DropInterface((struct Interface *)IIntuition);
    }
    if (IGraphics) {
        IExec->DropInterface((struct Interface *)IGraphics);
    }
    if (intuiBase) {
        IExec->CloseLibrary(intuiBase);
    }
    if (gfxBase) {
        IExec->CloseLibrary(gfxBase);
    }
    return RETURN_OK;
}
