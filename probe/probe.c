/*
 * vividus probe, stages 1 to 5 (2026-11-20).
 *
 * Finds QEMU's virtio-gpu (PCI 1af4:1050) on AmigaOS 4, shows its config space, BARs and
 * virtio capabilities, fixes the 64-bit memory BAR whose upper half AmigaOS leaves at
 * 0xffffffff, and reads the virtio registers through the fixed window.
 *
 *   probe        show only: config space, BARs, capabilities, AmigaOS's resource ranges
 *   probe fix    also write 0 into the BAR's upper half, turn on memory access + bus mastering
 *   probe read   fix, then read the virtio common and device registers
 *   probe cmd    stage 2: fix, set the device up with one control queue (polled, no
 *                interrupts), send GET_DISPLAY_INFO, GET_CAPSET_INFO and GET_CAPSET, reset it
 *   probe draw   stage 3: as cmd's set-up, then a 3D context, a 64x64 render target with
 *                backing in the DMA block, a hand-written virgl stream that clears it, a readback
 *   probe show [seconds]
 *                stage 4: as draw, but the backing is an off-screen bitmap in the sm501's video
 *                memory (Workbench's pixel format); the readback lands there, then the bitmap is
 *                blitted into a window, which stays open for the seconds given (default 20)
 *   probe up     sets the device up (status 0x0f) and leaves it so, without a reset, for checking
 *                that a guest reboot resets it (the DMA block is kept until the reboot)
 *   probe tri [seconds]
 *                stage 5: as show, but a triangle drawn with shaders (TGSI text), state objects
 *                and a vertex buffer, on a cleared background
 *
 * Pass (stage 1): "read" shows the feature bits with VIRGL (bit 0) and VERSION_1 (bit 32).
 * Pass (stage 2): "cmd" gets display info and a virgl capability set back from the host.
 * Pass (stage 3): "draw" reads back every pixel in the clear colour.
 * Pass (stage 4): "show" finds the clear colour in video memory and the window shows it.
 * Pass (stage 5): "tri" finds the background, the three corner colours and the blended centre
 * where they belong, and the triangle's area about right.
 * virtio registers and the rings are little-endian: all accesses use byte-reversed loads/stores.
 */
#include <exec/types.h>
#include <exec/exectags.h>
#include <exec/memory.h>
#include <utility/tagitem.h>
#include <expansion/pci.h>
#include <graphics/gfx.h>
#include <graphics/board.h>
#include <intuition/intuition.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct PCIIFace *IPCI = NULL;
struct GraphicsIFace *IGraphics = NULL;
struct IntuitionIFace *IIntuition = NULL;

/* The sm501's video memory (BAR0), for the stage 4 check that a bitmap lies in it. */
static unsigned long vramBase, vramSize;

#define VIRTIO_VENDOR 0x1AF4
#define VIRTIO_GPU_ID 0x1050
#define SM501_VENDOR 0x126F
#define SM501_ID 0x0501

/* virtio_pci_cap.cfg_type */
enum { CAP_COMMON = 1, CAP_NOTIFY = 2, CAP_ISR = 3, CAP_DEVICE = 4, CAP_PCI = 5, CAP_SHM = 8, CAP_MAX = 9 };
static const char *capName[CAP_MAX] = {"?", "common", "notify", "isr", "device", "pci-cfg", "?", "?", "shared-mem"};

struct VCap {
    int present;
    uint8 bar;
    unsigned long offset, length, notifyMult;
};
static struct VCap caps[CAP_MAX];

static inline uint32 rd32le(volatile void *p) {
    uint32 v;
    __asm__ volatile("lwbrx %0,0,%1\n\teieio" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static inline uint16 rd16le(volatile void *p) {
    uint32 v;
    __asm__ volatile("lhbrx %0,0,%1\n\teieio" : "=r"(v) : "r"(p) : "memory");
    return (uint16)v;
}
static inline uint8 rd8(volatile void *p) {
    uint8 v = *(volatile uint8 *)p;
    __asm__ volatile("eieio" ::: "memory");
    return v;
}
static inline void wr32le(volatile void *p, uint32 v) {
    __asm__ volatile("stwbrx %0,0,%1\n\teieio" : : "r"(v), "r"(p) : "memory");
}
static inline void wr16le(volatile void *p, uint16 v) {
    __asm__ volatile("sthbrx %0,0,%1\n\teieio" : : "r"((uint32)v), "r"(p) : "memory");
}
static inline void wr8(volatile void *p, uint8 v) {
    *(volatile uint8 *)p = v;
    __asm__ volatile("eieio" ::: "memory");
}

/* Little-endian values in RAM shared with the device. */
static inline void put16(volatile void *p, uint16 v) { *(volatile uint16 *)p = __builtin_bswap16(v); }
static inline void put32(volatile void *p, uint32 v) { *(volatile uint32 *)p = __builtin_bswap32(v); }
static inline void put64(volatile void *p, uint64 v) {
    put32(p, (uint32)v);
    put32((volatile uint8 *)p + 4, (uint32)(v >> 32));
}
static inline uint16 get16(const volatile void *p) { return __builtin_bswap16(*(const volatile uint16 *)p); }
static inline uint32 get32(const volatile void *p) { return __builtin_bswap32(*(const volatile uint32 *)p); }
static inline void barrier(void) { __asm__ volatile("sync" ::: "memory"); }

/* AmigaOS's own record of a BAR (GetResourceRange); 0 when it has none. */
static unsigned long showRange(struct PCIDevice *dev, int bar, unsigned long *phys) {
    struct PCIResourceRange *r = dev->GetResourceRange(bar);
    unsigned long base = 0;
    if (r != NULL) {
        printf("    BAR%d range: base 0x%08lx physical 0x%08lx size 0x%lx flags 0x%lx%s%s%s\n", bar,
               (unsigned long)r->BaseAddress, (unsigned long)r->Physical, (unsigned long)r->Size,
               (unsigned long)r->Flags, (r->Flags & PCI_RANGE_IO) ? " io" : "",
               (r->Flags & PCI_RANGE_MEMORY) ? " memory" : "", (r->Flags & PCI_RANGE_PREFETCH) ? " prefetch" : "");
        base = r->BaseAddress;
        if (phys) {
            *phys = r->Physical;
        }
        dev->FreeResourceRange(r);
    }
    return base;
}

/* The sm501's ranges: whether AmigaOS maps PCI memory at the same virtual address. */
static int sm501Identity(void) {
    struct PCIDevice *sm = IPCI->FindDeviceTags(FDT_VendorID, SM501_VENDOR, FDT_DeviceID, SM501_ID, TAG_DONE);
    int identity = 0;
    if (sm == NULL) {
        printf("sm501: not found\n");
        return 0;
    }
    printf("sm501 (for comparison):\n");
    unsigned long phys = 0, base = showRange(sm, 0, &phys);
    identity = base != 0 && base == phys;
    struct PCIResourceRange *r = sm->GetResourceRange(0);
    if (r != NULL) {
        vramBase = r->BaseAddress;
        vramSize = r->Size;
        sm->FreeResourceRange(r);
    }
    showRange(sm, 1, NULL);
    IPCI->FreeDevice(sm);
    printf("    PCI memory mapped 1:1 (virtual = physical): %s\n", identity ? "yes" : "no");
    return identity;
}

static void readCaps(struct PCIDevice *dev) {
    uint16 status = dev->ReadConfigWord(PCI_STATUS);
    if (!(status & 0x10)) {
        printf("no capability list (status 0x%04x)\n", status);
        return;
    }
    uint8 ptr = dev->ReadConfigByte(PCI_CAPABILITY_LIST) & 0xFC;
    printf("capabilities:\n");
    for (int n = 0; ptr != 0 && n < 48; n++) {
        uint8 id = dev->ReadConfigByte(ptr), next = dev->ReadConfigByte(ptr + 1) & 0xFC;
        if (id == PCI_CAPABILITYID_VENDOR) {
            uint8 type = dev->ReadConfigByte(ptr + 3), bar = dev->ReadConfigByte(ptr + 4);
            unsigned long off = dev->ReadConfigLong(ptr + 8), len = dev->ReadConfigLong(ptr + 12);
            unsigned long mult = type == CAP_NOTIFY ? dev->ReadConfigLong(ptr + 16) : 0;
            printf("    0x%02x virtio %-10s BAR%u offset 0x%05lx length 0x%05lx", ptr,
                   type < CAP_MAX ? capName[type] : "?", bar, off, len);
            if (type == CAP_NOTIFY) {
                printf(" notify multiplier %lu", mult);
            }
            printf("\n");
            if (type < CAP_MAX && !caps[type].present) {
                caps[type] = (struct VCap){1, bar, off, len, mult};
            }
        } else {
            printf("    0x%02x id 0x%02x%s\n", ptr, id, id == 0x11 ? " (MSI-X)" : id == 0x05 ? " (MSI)" : "");
        }
        ptr = next;
    }
}

/* Writes 0 into a 64-bit BAR's upper half (AmigaOS leaves it at 0xffffffff), turns on memory
   access and bus mastering. Returns the BAR's physical address, 0 on failure. */
static unsigned long fixBar(struct PCIDevice *dev, int bar) {
    ULONG lo = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * bar);
    if (lo & PCI_BASE_ADDRESS_SPACE_IO) {
        printf("BAR%d is an I/O BAR\n", bar);
        return 0;
    }
    int is64 = (lo & PCI_BASE_ADDRESS_MEM_TYPE_MASK) == PCI_BASE_ADDRESS_MEM_TYPE_64;
    if (!dev->Lock(PCI_LOCK_EXCLUSIVE)) {
        printf("could not lock the device (another driver owns it?)\n");
        return 0;
    }
    UWORD cmd = dev->ReadConfigWord(PCI_COMMAND);
    if (is64) {
        ULONG hi = dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1));
        if (hi != 0) {
            dev->WriteConfigWord(PCI_COMMAND, cmd & ~PCI_COMMAND_MEMORY);
            dev->WriteConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1), 0);
            printf("fix: BAR%d upper half 0x%08lx -> 0x%08lx\n", bar + 1, (unsigned long)hi,
                   (unsigned long)dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * (bar + 1)));
        } else {
            printf("fix: BAR%d upper half already 0\n", bar + 1);
        }
    }
    dev->WriteConfigWord(PCI_COMMAND, cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    printf("fix: command 0x%04x -> 0x%04x\n", cmd, dev->ReadConfigWord(PCI_COMMAND));
    dev->Unlock();
    return dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * bar) & PCI_BASE_ADDRESS_MEM_MASK;
}

static void showFeatures(unsigned long lo, unsigned long hi) {
    static const struct { int bit; const char *name; } names[] = {
        {0, "VIRGL"}, {1, "EDID"}, {2, "RESOURCE_UUID"}, {3, "RESOURCE_BLOB"}, {4, "CONTEXT_INIT"},
        {28, "RING_INDIRECT_DESC"}, {29, "RING_EVENT_IDX"}, {32, "VERSION_1"}, {33, "ACCESS_PLATFORM"},
        {34, "RING_PACKED"}, {35, "IN_ORDER"}, {36, "ORDER_PLATFORM"}, {37, "SR_IOV"},
        {38, "NOTIFICATION_DATA"}, {39, "NOTIF_CONFIG_DATA"}, {40, "RING_RESET"}};
    printf("device features: 0x%08lx%08lx\n   ", hi, lo);
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int b = names[i].bit;
        if ((b < 32 ? lo >> b : hi >> (b - 32)) & 1) {
            printf(" %s", names[i].name);
        }
    }
    printf("\n");
}

static int readRegisters(volatile uint8 *win) {
    volatile uint8 *cc = win + caps[CAP_COMMON].offset;
    wr32le(cc + 0x00, 0);
    unsigned long lo = rd32le(cc + 0x04);
    wr32le(cc + 0x00, 1);
    unsigned long hi = rd32le(cc + 0x04);
    showFeatures(lo, hi);
    unsigned nq = rd16le(cc + 0x12);
    printf("device status 0x%02x, config generation %u, %u queues:", rd8(cc + 0x14), rd8(cc + 0x15), nq);
    for (unsigned q = 0; q < nq && q < 8; q++) {
        wr16le(cc + 0x16, (uint16)q);
        printf(" q%u size %u", q, rd16le(cc + 0x18));
    }
    printf("\n");
    if (caps[CAP_DEVICE].present) {
        volatile uint8 *dc = win + caps[CAP_DEVICE].offset;
        printf("gpu config: events_read 0x%lx, num_scanouts %lu, num_capsets %lu\n", (unsigned long)rd32le(dc + 0),
               (unsigned long)rd32le(dc + 8), (unsigned long)rd32le(dc + 12));
    }
    int pass = (lo & 1) && (hi & 1);
    printf("%s: %s\n", pass ? "PASS" : "FAIL",
           pass ? "VIRGL and VERSION_1 offered" : "VIRGL or VERSION_1 missing (no 3D on the host side?)");
    return pass;
}

/* ---- Stage 2: one control queue, polled ---------------------------------------------- */

/* virtio_pci_common_cfg */
#define CC_DFSELECT 0x00
#define CC_DF 0x04
#define CC_GFSELECT 0x08
#define CC_GF 0x0C
#define CC_STATUS 0x14
#define CC_QSELECT 0x16
#define CC_QSIZE 0x18
#define CC_QMSIX 0x1A
#define CC_QENABLE 0x1C
#define CC_QNOTIFYOFF 0x1E
#define CC_QDESC 0x20
#define CC_QDRIVER 0x28
#define CC_QDEVICE 0x30
/* device status */
#define ST_ACKNOWLEDGE 1
#define ST_DRIVER 2
#define ST_DRIVER_OK 4
#define ST_FEATURES_OK 8
#define ST_NEEDS_RESET 64
#define ST_FAILED 128
/* split ring */
#define DESC_F_NEXT 1
#define DESC_F_WRITE 2
#define AVAIL_F_NO_INTERRUPT 1
/* virtio-gpu commands and responses */
#define CMD_GET_DISPLAY_INFO 0x0100
#define CMD_GET_CAPSET_INFO 0x0108
#define CMD_GET_CAPSET 0x0109
#define RESP_OK_DISPLAY_INFO 0x1101
#define RESP_OK_CAPSET_INFO 0x1102
#define RESP_OK_CAPSET 0x1103
#define HDR_SIZE 24

/* 3D commands (stage 3) */
#define CMD_RESOURCE_UNREF 0x0102
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define CMD_RESOURCE_DETACH_BACKING 0x0107
#define CMD_CTX_CREATE 0x0200
#define CMD_CTX_DESTROY 0x0201
#define CMD_CTX_ATTACH_RESOURCE 0x0202
#define CMD_CTX_DETACH_RESOURCE 0x0203
#define CMD_RESOURCE_CREATE_3D 0x0204
#define CMD_TRANSFER_FROM_HOST_3D 0x0206
#define CMD_SUBMIT_3D 0x0207
#define RESP_OK_NODATA 0x1100

/* virgl protocol (virglrenderer's virgl_protocol.h): a header word (len << 16 | object << 8 |
   command), then len words, all little-endian. */
#define VCMD(cmd, obj, len) (((uint32)(len) << 16) | ((uint32)(obj) << 8) | (uint32)(cmd))
#define VIRGL_CCMD_CREATE_OBJECT 1
#define VIRGL_CCMD_BIND_OBJECT 2
#define VIRGL_CCMD_SET_VIEWPORT_STATE 4
#define VIRGL_CCMD_SET_FRAMEBUFFER_STATE 5
#define VIRGL_CCMD_SET_VERTEX_BUFFERS 6
#define VIRGL_CCMD_CLEAR 7
#define VIRGL_CCMD_DRAW_VBO 8
#define VIRGL_CCMD_RESOURCE_INLINE_WRITE 9
#define VIRGL_CCMD_SET_SUB_CTX 28
#define VIRGL_CCMD_CREATE_SUB_CTX 29
#define VIRGL_CCMD_BIND_SHADER 31
#define VIRGL_OBJECT_BLEND 1
#define VIRGL_OBJECT_RASTERIZER 2
#define VIRGL_OBJECT_DSA 3
#define VIRGL_OBJECT_SHADER 4
#define VIRGL_OBJECT_VERTEX_ELEMENTS 5
#define VIRGL_OBJECT_SURFACE 8
#define VIRGL_FORMAT_R32G32B32A32_FLOAT 31
#define VIRGL_FORMAT_R8_UNORM 64
#define VIRGL_BIND_VERTEX_BUFFER (1 << 4)
#define PIPE_BUFFER 0
#define PIPE_SHADER_VERTEX 0
#define PIPE_SHADER_FRAGMENT 1
#define PIPE_PRIM_TRIANGLES 4
#define VIRGL_FORMAT_B8G8R8A8_UNORM 1
#define VIRGL_FORMAT_A8R8G8B8_UNORM 3
#define VIRGL_FORMAT_B5G6R5_UNORM 7
#define VIRGL_FORMAT_R8G8B8A8_UNORM 67
#define PIPE_TEXTURE_2D 2
#define VIRGL_BIND_RENDER_TARGET (1 << 1)
#define VIRGL_BIND_SAMPLER_VIEW (1 << 3)
#define PIPE_CLEAR_COLOR0 (1 << 2)

/* One DMA block: rings, one request and one response buffer, a resource's backing. */
#define QSIZE 64
#define DMA_SIZE 0x10000
#define OFF_DESC 0x0000
#define OFF_AVAIL 0x0400
#define OFF_USED 0x1000
#define OFF_REQ 0x2000
#define OFF_RESP 0x3000
#define RESP_MAX 0x1000
#define OFF_BACK 0x8000
#define BACK_MAX 0x8000

struct Queue {
    volatile uint8 *mem;   /* DMA block (virtual) */
    uint32 phys;           /* its physical address */
    volatile uint8 *notify;
    uint16 availIdx, lastUsed;
};

static const char *respName(uint32 t) {
    switch (t) {
    case 0x1100: return "OK_NODATA";
    case 0x1101: return "OK_DISPLAY_INFO";
    case 0x1102: return "OK_CAPSET_INFO";
    case 0x1103: return "OK_CAPSET";
    case 0x1200: return "ERR_UNSPEC";
    case 0x1201: return "ERR_OUT_OF_MEMORY";
    case 0x1202: return "ERR_INVALID_SCANOUT_ID";
    case 0x1203: return "ERR_INVALID_RESOURCE_ID";
    case 0x1204: return "ERR_INVALID_CONTEXT_ID";
    case 0x1205: return "ERR_INVALID_PARAMETER";
    default: return "?";
    }
}

static const char *capsetName(uint32 id) {
    static const char *n[] = {"?", "VIRGL", "VIRGL2", "GFXSTREAM", "VENUS", "CROSS_DOMAIN", "DRM"};
    return id < sizeof(n) / sizeof(n[0]) ? n[id] : "?";
}

/* Reset: write 0, wait until the device reads back 0. Skipped when the status already reads 0
   (after a cold boot): in QEMU 10.2 a reset from the guest makes the vCPU wait for the main thread,
   which deadlocks when the main thread is refreshing the display at that moment (fixed upstream by
   "virtio-gpu: Do not wait for the main thread during reset"). So: as few resets as possible, and
   none while the screen is changing. */
static int resetDevice(volatile uint8 *cc) {
    if (rd8(cc + CC_STATUS) == 0) {
        return 1;
    }
    wr8(cc + CC_STATUS, 0);
    for (int i = 0; i < 100; i++) {
        if (rd8(cc + CC_STATUS) == 0) {
            return 1;
        }
        IDOS->Delay(1);
    }
    printf("reset: status stays 0x%02x\n", rd8(cc + CC_STATUS));
    return 0;
}

/* virtio 1.x initialisation up to FEATURES_OK, then queue 0, then DRIVER_OK. */
static int setUp(volatile uint8 *win, struct Queue *q) {
    volatile uint8 *cc = win + caps[CAP_COMMON].offset;
    if (!resetDevice(cc)) {
        return 0;
    }
    wr8(cc + CC_STATUS, ST_ACKNOWLEDGE);
    wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER);
    wr32le(cc + CC_DFSELECT, 0);
    uint32 lo = rd32le(cc + CC_DF);
    wr32le(cc + CC_DFSELECT, 1);
    uint32 hi = rd32le(cc + CC_DF);
    uint32 wantLo = lo & 1, wantHi = hi & 1; /* VIRGL, VERSION_1 */
    wr32le(cc + CC_GFSELECT, 0);
    wr32le(cc + CC_GF, wantLo);
    wr32le(cc + CC_GFSELECT, 1);
    wr32le(cc + CC_GF, wantHi);
    wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK);
    uint8 st = rd8(cc + CC_STATUS);
    printf("features: driver 0x%08lx%08lx, status 0x%02x\n", (unsigned long)wantHi, (unsigned long)wantLo, st);
    if (!(st & ST_FEATURES_OK)) {
        printf("FAIL: the device did not accept the features\n");
        return 0;
    }

    wr16le(cc + CC_QSELECT, 0);
    uint16 max = rd16le(cc + CC_QSIZE);
    if (max < QSIZE) {
        printf("FAIL: control queue has only %u entries\n", max);
        return 0;
    }
    wr16le(cc + CC_QSIZE, QSIZE);
    wr16le(cc + CC_QMSIX, 0xFFFF);
    uint16 noff = rd16le(cc + CC_QNOTIFYOFF);
    put16(q->mem + OFF_AVAIL, AVAIL_F_NO_INTERRUPT); /* polled: no interrupt per used buffer */
    wr32le(cc + CC_QDESC, q->phys + OFF_DESC);
    wr32le(cc + CC_QDESC + 4, 0);
    wr32le(cc + CC_QDRIVER, q->phys + OFF_AVAIL);
    wr32le(cc + CC_QDRIVER + 4, 0);
    wr32le(cc + CC_QDEVICE, q->phys + OFF_USED);
    wr32le(cc + CC_QDEVICE + 4, 0);
    wr16le(cc + CC_QENABLE, 1);
    q->notify = win + caps[CAP_NOTIFY].offset + noff * caps[CAP_NOTIFY].notifyMult;
    wr8(cc + CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK | ST_DRIVER_OK);
    st = rd8(cc + CC_STATUS);
    printf("queue 0: %u of %u entries, notify offset %u, rings at 0x%08lx; status 0x%02x\n", QSIZE, max, noff,
           (unsigned long)q->phys, st);
    if (st & (ST_NEEDS_RESET | ST_FAILED)) {
        printf("FAIL: device status 0x%02x\n", st);
        return 0;
    }
    return 1;
}

/* Sends the request in OFF_REQ (reqLen bytes) with a response buffer of respLen bytes at OFF_RESP
   and polls the used ring. Returns the response type, 0 on timeout. */
static uint32 command(struct Queue *q, uint32 reqLen, uint32 respLen) {
    volatile uint8 *desc = q->mem + OFF_DESC, *avail = q->mem + OFF_AVAIL, *used = q->mem + OFF_USED;
    memset((void *)(q->mem + OFF_RESP), 0, respLen);
    put64(desc + 0, q->phys + OFF_REQ);
    put32(desc + 8, reqLen);
    put16(desc + 12, DESC_F_NEXT);
    put16(desc + 14, 1);
    put64(desc + 16, q->phys + OFF_RESP);
    put32(desc + 24, respLen);
    put16(desc + 28, DESC_F_WRITE);
    put16(desc + 30, 0);
    put16(avail + 4 + 2 * (q->availIdx % QSIZE), 0);
    barrier();
    q->availIdx++;
    put16(avail + 2, q->availIdx);
    barrier();
    wr16le(q->notify, 0);
    for (int i = 0; i < 500; i++) { /* up to 10 s */
        barrier();
        if (get16(used + 2) != q->lastUsed) {
            uint32 id = get32(used + 4 + 8 * (q->lastUsed % QSIZE));
            uint32 len = get32(used + 8 + 8 * (q->lastUsed % QSIZE));
            q->lastUsed++;
            uint32 type = get32(q->mem + OFF_RESP);
            printf("    -> used id %lu len %lu, response 0x%04lx %s (after %d ticks)\n", (unsigned long)id,
                   (unsigned long)len, (unsigned long)type, respName(type), i);
            return type;
        }
        IDOS->Delay(1);
    }
    printf("    -> no answer within 10 s\n");
    return 0;
}

static void header(volatile uint8 *req, uint32 type) {
    memset((void *)req, 0, HDR_SIZE);
    put32(req, type);
}

/* ---- Stage 3: a 3D context, a render target, a virgl clear, a readback ------------------- */

static uint32 floatBits(float f) {
    uint32 u;
    memcpy(&u, &f, 4);
    return u;
}

/* Header with the context id (3D commands). */
static void ctxHeader(volatile uint8 *req, uint32 type, uint32 ctx) {
    header(req, type);
    put32(req + 16, ctx);
}

/* A command whose only answer is OK_NODATA. */
static int simple(struct Queue *q, uint32 reqLen) { return command(q, reqLen, HDR_SIZE) == RESP_OK_NODATA; }

/* An AmigaOS pixel format and the virgl format with the same bytes in memory (gallium names
   8-bit formats in byte order, packed 16-bit ones from the lowest bit), with the clear colour's
   bytes in it. */
struct Format {
    uint32 pixf, virgl, bpp;
    uint8 want[4];
    const char *name;
    uint8 r, g, b; /* byte offsets of the 8-bit channels (4-byte formats) */
};
static const struct Format formats[] = {
    {PIXF_B8G8R8A8, VIRGL_FORMAT_B8G8R8A8_UNORM, 4, {0x33, 0x66, 0xFF, 0xFF}, "B8G8R8A8", 2, 1, 0},
    {PIXF_A8R8G8B8, VIRGL_FORMAT_A8R8G8B8_UNORM, 4, {0xFF, 0xFF, 0x66, 0x33}, "A8R8G8B8", 1, 2, 3},
    {PIXF_R8G8B8A8, VIRGL_FORMAT_R8G8B8A8_UNORM, 4, {0xFF, 0x66, 0x33, 0xFF}, "R8G8B8A8", 0, 1, 2},
    /* R 31, G 25, B 6: 0xFB26, little-endian */
    {PIXF_R5G6B5PC, VIRGL_FORMAT_B5G6R5_UNORM, 2, {0x26, 0xFB, 0, 0}, "R5G6B5PC", 0, 0, 0},
};

/* A pixel as 8-bit R, G, B. */
static void pixelRGB(volatile uint8 *px, const struct Format *f, int rgb[3]) {
    if (f->bpp == 2) {
        uint32 v = px[0] | (uint32)px[1] << 8;
        rgb[0] = (int)((v >> 11) & 31) * 255 / 31;
        rgb[1] = (int)((v >> 5) & 63) * 255 / 63;
        rgb[2] = (int)(v & 31) * 255 / 31;
    } else {
        rgb[0] = px[f->r];
        rgb[1] = px[f->g];
        rgb[2] = px[f->b];
    }
}
/* The clear colour: exact in 8 bits (0.4 * 255 = 102, 0.2 * 255 = 51). */
static const float clearColour[4] = {1.0f, 0.4f, 0.2f, 1.0f};

static const struct Format *findFormat(uint32 pixf) {
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        if (formats[i].pixf == pixf) {
            return &formats[i];
        }
    }
    return NULL;
}

/* What the virgl clear renders into: a w x h resource whose backing is one physically contiguous
   block (phys, length) with rows stride bytes apart. */
struct Target {
    uint32 w, h, phys, length, stride;
    const struct Format *format;
};

/* ---- Stage 5: the triangle ------------------------------------------------------------- */

/* TGSI text, as Mesa's virgl driver sends it (tgsi_dump format). The vertex shader passes the
   position and the colour through; the fragment shader writes the interpolated colour. */
static const char *vertexShader = "VERT\n"
                                  "DCL IN[0]\n"
                                  "DCL IN[1]\n"
                                  "DCL OUT[0], POSITION\n"
                                  "DCL OUT[1], GENERIC[0]\n"
                                  "  0: MOV OUT[0], IN[0]\n"
                                  "  1: MOV OUT[1], IN[1]\n"
                                  "  2: END\n";
static const char *fragmentShader = "FRAG\n"
                                    "PROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n"
                                    "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
                                    "DCL OUT[0], COLOR\n"
                                    "  0: MOV OUT[0], IN[0]\n"
                                    "  1: END\n";
/* Three vertices: position x y z w, colour r g b a. Red bottom left, green bottom right, blue
   at the top (NDC y up). */
static const float vertices[3][8] = {
    {-0.8f, -0.8f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f},
    {0.8f, -0.8f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f},
    {0.0f, 0.8f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f},
};
static const float background[4] = {0.15f, 0.15f, 0.2f, 1.0f};
#define VB_RES 2

/* Appends a NUL-terminated string to the stream. The host reads it as bytes, so each word holds
   four characters in memory order: packed little-endian here, put32 stores it byte-swapped. */
static int putText(uint32 *cs, int n, const char *s) {
    uint32 len = strlen(s) + 1;
    for (uint32 i = 0; i < len; i += 4) {
        uint32 w = 0;
        for (uint32 b = 0; b < 4 && i + b < len; b++) {
            w |= (uint32)(uint8)s[i + b] << (8 * b);
        }
        cs[n++] = w;
    }
    return n;
}

/* A shader object from TGSI text (total length including the NUL, a generous token count, no
   stream output), then bound. */
static int putShader(uint32 *cs, int n, uint32 handle, uint32 type, const char *text) {
    uint32 len = strlen(text) + 1;
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SHADER, 5 + (len + 3) / 4);
    cs[n++] = handle;
    cs[n++] = type;
    cs[n++] = len;
    cs[n++] = 256;
    cs[n++] = 0;
    n = putText(cs, n, text);
    cs[n++] = VCMD(VIRGL_CCMD_BIND_SHADER, 0, 2);
    cs[n++] = handle;
    cs[n++] = type;
    return n;
}

/* After the framebuffer: blend, depth/stencil/alpha and rasterizer state, vertex elements, the two
   shaders, the viewport, the vertex data (inline into buffer resource VB_RES), the clear, the draw. */
static int putTriangle(uint32 *cs, int n, uint32 w, uint32 h) {
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_BLEND, 11);
    cs[n++] = 10;
    cs[n++] = 0; /* no independent blend, logic op, dither... */
    cs[n++] = 0;
    for (int i = 0; i < 8; i++) {
        cs[n++] = 0xFu << 27; /* blending off, write R G B A */
    }
    cs[n++] = VCMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_BLEND, 1);
    cs[n++] = 10;
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_DSA, 5);
    cs[n++] = 11;
    cs[n++] = 0; /* no depth, stencil or alpha test */
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = VCMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_DSA, 1);
    cs[n++] = 11;
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_RASTERIZER, 9);
    cs[n++] = 12;
    cs[n++] = (1u << 1) | (1u << 29); /* depth clip, half-pixel centres; no culling, filled */
    cs[n++] = floatBits(1.0f);         /* point size */
    cs[n++] = 0;                       /* sprite coord enable */
    cs[n++] = 0;                       /* line stipple, clip planes */
    cs[n++] = floatBits(1.0f);         /* line width */
    cs[n++] = 0;                       /* polygon offset units, scale, clamp */
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = VCMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_RASTERIZER, 1);
    cs[n++] = 12;
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_VERTEX_ELEMENTS, 9);
    cs[n++] = 13;
    cs[n++] = 0; /* position: offset 0, no divisor, buffer 0, 4 floats */
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = VIRGL_FORMAT_R32G32B32A32_FLOAT;
    cs[n++] = 16; /* colour: offset 16 */
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = VIRGL_FORMAT_R32G32B32A32_FLOAT;
    cs[n++] = VCMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_VERTEX_ELEMENTS, 1);
    cs[n++] = 13;
    n = putShader(cs, n, 14, PIPE_SHADER_VERTEX, vertexShader);
    n = putShader(cs, n, 15, PIPE_SHADER_FRAGMENT, fragmentShader);
    /* Gallium window coordinates have y = 0 at the top: a negative y scale puts NDC y = +1 there,
       as Mesa does for a window. */
    cs[n++] = VCMD(VIRGL_CCMD_SET_VIEWPORT_STATE, 0, 7);
    cs[n++] = 0;
    cs[n++] = floatBits(w / 2.0f);
    cs[n++] = floatBits(-(h / 2.0f));
    cs[n++] = floatBits(0.5f);
    cs[n++] = floatBits(w / 2.0f);
    cs[n++] = floatBits(h / 2.0f);
    cs[n++] = floatBits(0.5f);
    cs[n++] = VCMD(VIRGL_CCMD_RESOURCE_INLINE_WRITE, 0, 11 + 24);
    cs[n++] = VB_RES;
    cs[n++] = 0;  /* level */
    cs[n++] = 0;  /* usage */
    cs[n++] = 0;  /* stride */
    cs[n++] = 0;  /* layer stride */
    cs[n++] = 0;  /* x, y, z */
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = sizeof(vertices); /* w (bytes), h, d */
    cs[n++] = 1;
    cs[n++] = 1;
    for (int v = 0; v < 3; v++) {
        for (int i = 0; i < 8; i++) {
            cs[n++] = floatBits(vertices[v][i]); /* stored little-endian like every word */
        }
    }
    cs[n++] = VCMD(VIRGL_CCMD_SET_VERTEX_BUFFERS, 0, 3);
    cs[n++] = sizeof(vertices[0]); /* stride */
    cs[n++] = 0;                   /* offset */
    cs[n++] = VB_RES;
    cs[n++] = VCMD(VIRGL_CCMD_CLEAR, 0, 8);
    cs[n++] = PIPE_CLEAR_COLOR0;
    for (int i = 0; i < 4; i++) {
        cs[n++] = floatBits(background[i]);
    }
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = 0;
    cs[n++] = VCMD(VIRGL_CCMD_DRAW_VBO, 0, 12);
    cs[n++] = 0; /* start */
    cs[n++] = 3; /* count */
    cs[n++] = PIPE_PRIM_TRIANGLES;
    cs[n++] = 0; /* not indexed */
    cs[n++] = 1; /* instances */
    cs[n++] = 0; /* index bias */
    cs[n++] = 0; /* start instance */
    cs[n++] = 0; /* no primitive restart */
    cs[n++] = 0;
    cs[n++] = 0; /* min index */
    cs[n++] = 2; /* max index */
    cs[n++] = 0; /* not from stream output */
    return n;
}

/* A 3D context, a render target with the backing, a hand-written virgl stream that clears it (or,
   with tri, draws the triangle), a readback into the backing, then everything freed again. 1 when
   every step was answered OK. */
static int renderAndRead(struct Queue *q, const struct Target *t, int tri) {
    volatile uint8 *req = q->mem + OFF_REQ;
    const uint32 ctx = 1, res = 1, w = t->w, h = t->h, fmt = t->format->virgl;
    const float r = clearColour[0], g = clearColour[1], b = clearColour[2], a = clearColour[3];
    int created = 0, haveRes = 0, backed = 0, attached = 0, haveVb = 0, vbAttached = 0, ok = 0;

    printf("CTX_CREATE %lu\n", (unsigned long)ctx);
    const char *name = "vividus-probe";
    ctxHeader(req, CMD_CTX_CREATE, ctx);
    put32(req + 24, strlen(name));
    put32(req + 28, 0);
    memset((void *)(req + 32), 0, 64);
    memcpy((void *)(req + 32), name, strlen(name));
    if (!(created = simple(q, HDR_SIZE + 8 + 64))) {
        goto cleanup;
    }

    printf("RESOURCE_CREATE_3D %lu: 2D texture %lux%lu %s (virgl format %lu), render target + sampler view\n",
           (unsigned long)res, (unsigned long)w, (unsigned long)h, t->format->name, (unsigned long)fmt);
    header(req, CMD_RESOURCE_CREATE_3D);
    const uint32 create[12] = {res, PIPE_TEXTURE_2D, fmt, VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
                               w, h, 1, 1, 0, 0, 0, 0};
    for (int i = 0; i < 12; i++) {
        put32(req + 24 + 4 * i, create[i]);
    }
    if (!(haveRes = simple(q, HDR_SIZE + 48))) {
        goto cleanup;
    }

    printf("RESOURCE_ATTACH_BACKING %lu: 0x%08lx, %lu bytes\n", (unsigned long)res, (unsigned long)t->phys,
           (unsigned long)t->length);
    header(req, CMD_RESOURCE_ATTACH_BACKING);
    put32(req + 24, res);
    put32(req + 28, 1);
    put64(req + 32, t->phys);
    put32(req + 40, t->length);
    put32(req + 44, 0);
    if (!(backed = simple(q, HDR_SIZE + 8 + 16))) {
        goto cleanup;
    }

    printf("CTX_ATTACH_RESOURCE %lu -> context %lu\n", (unsigned long)res, (unsigned long)ctx);
    ctxHeader(req, CMD_CTX_ATTACH_RESOURCE, ctx);
    put32(req + 24, res);
    put32(req + 28, 0);
    if (!(attached = simple(q, HDR_SIZE + 8))) {
        goto cleanup;
    }
    if (tri) {
        printf("RESOURCE_CREATE_3D %d: buffer of %lu bytes, vertex buffer\n", VB_RES, (unsigned long)sizeof(vertices));
        header(req, CMD_RESOURCE_CREATE_3D);
        const uint32 vb[12] = {VB_RES, PIPE_BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_VERTEX_BUFFER, sizeof(vertices),
                               1, 1, 1, 0, 0, 0, 0};
        for (int i = 0; i < 12; i++) {
            put32(req + 24 + 4 * i, vb[i]);
        }
        if (!(haveVb = simple(q, HDR_SIZE + 48))) {
            goto cleanup;
        }
        printf("CTX_ATTACH_RESOURCE %d -> context %lu\n", VB_RES, (unsigned long)ctx);
        ctxHeader(req, CMD_CTX_ATTACH_RESOURCE, ctx);
        put32(req + 24, VB_RES);
        put32(req + 28, 0);
        if (!(vbAttached = simple(q, HDR_SIZE + 8))) {
            goto cleanup;
        }
    }

    /* The virgl stream: sub-context 1 (as Mesa does), a surface on the resource, the framebuffer,
       a clear of colour buffer 0. */
    static uint32 cs[512];
    int n = 0;
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_SUB_CTX, 0, 1);
    cs[n++] = 1;
    cs[n++] = VCMD(VIRGL_CCMD_SET_SUB_CTX, 0, 1);
    cs[n++] = 1;
    cs[n++] = VCMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, 5);
    cs[n++] = 1;   /* surface handle */
    cs[n++] = res; /* resource */
    cs[n++] = fmt; /* format */
    cs[n++] = 0;   /* level */
    cs[n++] = 0;   /* first layer | last layer << 16 */
    cs[n++] = VCMD(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, 3);
    cs[n++] = 1; /* colour buffers */
    cs[n++] = 0; /* no depth/stencil surface */
    cs[n++] = 1; /* colour buffer 0: surface 1 */
    if (tri) {
        n = putTriangle(cs, n, w, h);
        printf("SUBMIT_3D: %d words (sub-context, surface, framebuffer, blend, depth/stencil/alpha, rasterizer, "
               "vertex elements, shaders of %lu and %lu bytes, viewport, %lu bytes of vertices, clear, draw)\n",
               n, (unsigned long)strlen(vertexShader) + 1, (unsigned long)strlen(fragmentShader) + 1,
               (unsigned long)sizeof(vertices));
        goto submit;
    }
    cs[n++] = VCMD(VIRGL_CCMD_CLEAR, 0, 8);
    cs[n++] = PIPE_CLEAR_COLOR0;
    cs[n++] = floatBits(r);
    cs[n++] = floatBits(g);
    cs[n++] = floatBits(b);
    cs[n++] = floatBits(a);
    cs[n++] = 0; /* depth (a double): 0.0 */
    cs[n++] = 0;
    cs[n++] = 0; /* stencil */
    printf("SUBMIT_3D: %d words (sub-context, surface, framebuffer, clear to %.1f %.1f %.1f %.1f)\n", n, r, g, b, a);
submit:
    if (HDR_SIZE + 8 + 4 * n > OFF_RESP - OFF_REQ) {
        printf("FAIL: the stream does not fit the request buffer\n");
        goto cleanup;
    }
    ctxHeader(req, CMD_SUBMIT_3D, ctx);
    put32(req + 24, 4 * n);
    put32(req + 28, 0);
    for (int i = 0; i < n; i++) {
        put32(req + 32 + 4 * i, cs[i]);
    }
    if (!simple(q, HDR_SIZE + 8 + 4 * n)) {
        goto cleanup;
    }

    printf("TRANSFER_FROM_HOST_3D %lu: %lux%lu, stride %lu\n", (unsigned long)res, (unsigned long)w,
           (unsigned long)h, (unsigned long)t->stride);
    ctxHeader(req, CMD_TRANSFER_FROM_HOST_3D, ctx);
    const uint32 box[6] = {0, 0, 0, w, h, 1};
    for (int i = 0; i < 6; i++) {
        put32(req + 24 + 4 * i, box[i]);
    }
    put64(req + 48, 0); /* offset */
    put32(req + 56, res);
    put32(req + 60, 0); /* level */
    put32(req + 64, t->stride);
    put32(req + 68, 0);
    ok = simple(q, HDR_SIZE + 48);

cleanup:
    if (vbAttached) {
        printf("CTX_DETACH_RESOURCE %d\n", VB_RES);
        ctxHeader(req, CMD_CTX_DETACH_RESOURCE, ctx);
        put32(req + 24, VB_RES);
        put32(req + 28, 0);
        simple(q, HDR_SIZE + 8);
    }
    if (haveVb) {
        printf("RESOURCE_UNREF %d\n", VB_RES);
        header(req, CMD_RESOURCE_UNREF);
        put32(req + 24, VB_RES);
        put32(req + 28, 0);
        simple(q, HDR_SIZE + 8);
    }
    /* The backing must be detached before the caller lets the memory go (the bitmap's lock). */
    if (attached) {
        printf("CTX_DETACH_RESOURCE\n");
        ctxHeader(req, CMD_CTX_DETACH_RESOURCE, ctx);
        put32(req + 24, res);
        put32(req + 28, 0);
        simple(q, HDR_SIZE + 8);
    }
    if (backed) {
        printf("RESOURCE_DETACH_BACKING\n");
        header(req, CMD_RESOURCE_DETACH_BACKING);
        put32(req + 24, res);
        put32(req + 28, 0);
        simple(q, HDR_SIZE + 8);
    }
    if (haveRes) {
        printf("RESOURCE_UNREF\n");
        header(req, CMD_RESOURCE_UNREF);
        put32(req + 24, res);
        put32(req + 28, 0);
        simple(q, HDR_SIZE + 8);
    }
    if (created) {
        printf("CTX_DESTROY\n");
        ctxHeader(req, CMD_CTX_DESTROY, ctx);
        simple(q, HDR_SIZE);
    }
    return ok;
}

/* Fills the target's rows with 0xAA, so an untouched pixel shows. */
static void fillRows(volatile uint8 *base, const struct Target *t) {
    for (uint32 y = 0; y < t->h; y++) {
        memset((void *)(base + y * t->stride), 0xAA, t->w * t->format->bpp);
    }
}

/* 1 when every pixel has the clear colour's bytes (8-bit channels within 1). */
static int checkPixels(volatile uint8 *base, const struct Target *t) {
    const uint32 bpp = t->format->bpp, tol = bpp == 4 ? 1 : 0;
    const uint8 *want = t->format->want;
    uint32 good = 0, untouched = 0;
    for (uint32 y = 0; y < t->h; y++) {
        for (uint32 x = 0; x < t->w; x++) {
            volatile uint8 *px = base + y * t->stride + x * bpp;
            int same = 1, aa = 1;
            for (uint32 c = 0; c < bpp; c++) {
                int d = (int)px[c] - (int)want[c];
                same &= d >= -(int)tol && d <= (int)tol;
                aa &= px[c] == 0xAA;
            }
            good += same;
            untouched += aa;
        }
    }
    volatile uint8 *last = base + (t->h - 1) * t->stride + (t->w - 1) * bpp;
    printf("    pixels: first");
    for (uint32 c = 0; c < bpp; c++) {
        printf(" %02x", base[c]);
    }
    printf(", last");
    for (uint32 c = 0; c < bpp; c++) {
        printf(" %02x", last[c]);
    }
    printf(" (want");
    for (uint32 c = 0; c < bpp; c++) {
        printf(" %02x", want[c]);
    }
    printf(")\n    %lu of %lu pixels match, %lu untouched\n", (unsigned long)good, (unsigned long)(t->w * t->h),
           (unsigned long)untouched);
    return good == t->w * t->h;
}

static int near(const int a[3], const int b[3], int tol) {
    for (int c = 0; c < 3; c++) {
        if (a[c] - b[c] > tol || b[c] - a[c] > tol) {
            return 0;
        }
    }
    return 1;
}

/* The pixel at NDC x, y, with NDC y = +1 at memory row 0 (top) or at the last row (flipped). */
static volatile uint8 *ndcPixel(volatile uint8 *base, const struct Target *t, float x, float y, int flipped) {
    int px = (int)((x + 1.0f) / 2.0f * t->w), row = (int)((flipped ? 1.0f + y : 1.0f - y) / 2.0f * t->h);
    px = px < 0 ? 0 : px >= (int)t->w ? (int)t->w - 1 : px;
    row = row < 0 ? 0 : row >= (int)t->h ? (int)t->h - 1 : row;
    return base + row * t->stride + px * t->format->bpp;
}

/* Background in the corners, the corner colours near their vertices, the blend in the middle
   (barycentric 0.25 red, 0.25 green, 0.5 blue at NDC 0,0), and the covered area (32 % of the
   target: base 1.6, height 1.6, of a 2 x 2 square). */
static int checkTriangle(volatile uint8 *base, const struct Target *t) {
    const struct Format *f = t->format;
    const int tol = f->bpp == 2 ? 12 : 4;
    int bg[3], rgb[3], pass = 1;
    for (int c = 0; c < 3; c++) {
        bg[c] = (int)(background[c] * 255.0f + 0.5f);
    }
    /* Which way up: the apex (blue) near NDC 0, 0.7. */
    const int blue[3] = {8, 8, 239};
    int flipped = -1;
    for (int fl = 0; fl < 2 && flipped < 0; fl++) {
        pixelRGB(ndcPixel(base, t, 0.0f, 0.7f, fl), f, rgb);
        if (near(rgb, blue, tol + 8)) {
            flipped = fl;
        }
    }
    if (flipped < 0) {
        printf("    no blue apex found at either end (NDC 0, 0.7)\n");
        flipped = 0;
        pass = 0;
    }
    printf("    orientation: NDC y = +1 is memory row %s (%s on screen)\n", flipped ? "199 (the last)" : "0",
           flipped ? "upside down" : "upright");
    static const struct {
        float x, y;
        int want[3];
        const char *what;
    } probes[] = {
        {-0.99f, 0.99f, {0, 0, 0}, "corner top left"},  {0.99f, 0.99f, {0, 0, 0}, "corner top right"},
        {-0.99f, -0.99f, {0, 0, 0}, "corner bottom left"}, {0.99f, -0.99f, {0, 0, 0}, "corner bottom right"},
        {-0.7f, -0.75f, {235, 12, 8}, "near red vertex"},  {0.7f, -0.75f, {12, 235, 8}, "near green vertex"},
        {0.0f, 0.7f, {8, 8, 239}, "near blue vertex"},     {0.0f, 0.0f, {64, 64, 128}, "centre"},
    };
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        const int *want = probes[i].want[2] == 0 && probes[i].want[0] == 0 ? bg : probes[i].want;
        pixelRGB(ndcPixel(base, t, probes[i].x, probes[i].y, flipped), f, rgb);
        int ok = near(rgb, want, tol + (want == bg ? 0 : 8));
        pass &= ok;
        printf("    %-20s %3d %3d %3d (want %3d %3d %3d) %s\n", probes[i].what, rgb[0], rgb[1], rgb[2], want[0],
               want[1], want[2], ok ? "ok" : "WRONG");
    }
    uint32 covered = 0, untouched = 0;
    for (uint32 y = 0; y < t->h; y++) {
        for (uint32 x = 0; x < t->w; x++) {
            volatile uint8 *px = base + y * t->stride + x * f->bpp;
            pixelRGB(px, f, rgb);
            covered += !near(rgb, bg, tol);
            untouched += px[0] == 0xAA && px[1] == 0xAA;
        }
    }
    uint32 expect = t->w * t->h * 32 / 100;
    int areaOk = covered > expect * 97 / 100 && covered < expect * 103 / 100;
    pass &= areaOk && untouched == 0;
    printf("    covered %lu pixels (want about %lu) %s, %lu untouched\n", (unsigned long)covered,
           (unsigned long)expect, areaOk ? "ok" : "WRONG", (unsigned long)untouched);
    return pass;
}

static int stage3(struct Queue *q) {
    struct Target t = {64, 64, q->phys + OFF_BACK, 64 * 64 * 4, 64 * 4, findFormat(PIXF_B8G8R8A8)};
    fillRows(q->mem + OFF_BACK, &t);
    int pass = renderAndRead(q, &t, 0) && checkPixels(q->mem + OFF_BACK, &t);
    printf("%s: %s\n", pass ? "PASS" : "FAIL",
           pass ? "the host cleared the render target and the pixels came back right"
                : "the render target did not come back with the clear colour");
    return pass;
}

/* ---- Stage 4: the readback lands in an off-screen bitmap in video memory, blitted to a window -- */

static const char *pixfName(uint32 pf) {
    static const char *n[] = {"NONE", "CLUT", "R8G8B8", "B8G8R8", "R5G6B5PC", "R5G5B5PC", "A8R8G8B8", "A8B8G8R8",
                              "R8G8B8A8", "B8G8R8A8", "R5G6B5", "R5G5B5", "B5G6R5PC", "B5G5R5PC"};
    return pf < sizeof(n) / sizeof(n[0]) ? n[pf] : "other";
}

/* Kept from stage4() for showWindow() and freed by endStage4(). */
static struct Library *gfxBase, *intBase;
static struct Screen *scr;
static struct BitMap *bm;
static const uint32 W = 320, H = 200;

/* The GPU part: an off-screen bitmap locked into video memory as the backing, the clear, the
   readback, the check. The window comes after the device reset (showWindow). */
static int stage4(struct Queue *q, int tri) {
    int pass = 0;
    if ((gfxBase = IExec->OpenLibrary("graphics.library", 54)) == NULL ||
        (IGraphics = (struct GraphicsIFace *)IExec->GetInterface(gfxBase, "main", 1, NULL)) == NULL ||
        (intBase = IExec->OpenLibrary("intuition.library", 50)) == NULL ||
        (IIntuition = (struct IntuitionIFace *)IExec->GetInterface(intBase, "main", 1, NULL)) == NULL) {
        printf("FAIL: no graphics.library v54 or intuition.library v50\n");
        goto out;
    }
    CONST_STRPTR board = NULL;
    uint64 total = 0, freeMem = 0;
    IGraphics->GetBoardDataTags(0, GBD_BoardName, &board, GBD_TotalMemory, &total, GBD_FreeMemory, &freeMem,
                                TAG_DONE);
    printf("board 0: %s, %lu KB video memory, %lu KB free; sm501 BAR0 0x%08lx, %lu KB\n", board ? board : "?",
           (unsigned long)(total >> 10), (unsigned long)(freeMem >> 10), vramBase, vramSize >> 10);
    if ((scr = IIntuition->LockPubScreen(NULL)) == NULL) {
        printf("FAIL: no Workbench screen\n");
        goto out;
    }
    struct BitMap *sbm = scr->RastPort.BitMap;
    uint32 spf = IGraphics->GetBitMapAttr(sbm, BMA_PIXELFORMAT), depth = IGraphics->GetBitMapAttr(sbm, BMA_DEPTH);
    printf("Workbench: %dx%d, depth %lu, %lu bytes per pixel, pixel format %lu %s\n", scr->Width, scr->Height,
           (unsigned long)depth, (unsigned long)IGraphics->GetBitMapAttr(sbm, BMA_BYTESPERPIXEL), (unsigned long)spf,
           pixfName(spf));

    bm = IGraphics->AllocBitMapTags(W, H, depth, BMATags_Friend, sbm, BMATags_Displayable, TRUE, TAG_DONE);
    if (bm == NULL) {
        printf("FAIL: no %lux%lu bitmap\n", (unsigned long)W, (unsigned long)H);
        goto out;
    }
    APTR base = NULL;
    uint32 bpr = 0, pf = 0;
    APTR lock = IGraphics->LockBitMapToBoardTags(bm, 0, LBM_BaseAddress, &base, LBM_BytesPerRow, &bpr,
                                                 LBM_PixelFormat, &pf, TAG_DONE);
    if (lock == NULL) {
        printf("FAIL: the bitmap could not be locked to board 0\n");
        goto out;
    }
    unsigned long addr = (unsigned long)base;
    const struct Format *f = findFormat(pf);
    int inVram = addr >= vramBase && addr + bpr * H <= vramBase + vramSize;
    printf("bitmap %lux%lu locked to board 0: 0x%08lx (video memory offset 0x%lx), %lu bytes per row, pixel format "
           "%lu %s\n",
           (unsigned long)W, (unsigned long)H, addr, inVram ? addr - vramBase : 0, (unsigned long)bpr,
           (unsigned long)pf, pixfName(pf));
    if (!inVram) {
        printf("FAIL: the bitmap is not in the sm501's video memory\n");
    } else if (f == NULL) {
        printf("FAIL: no virgl format with the bytes of %s\n", pixfName(pf));
    } else {
        /* The sm501's BAR is mapped 1:1 (stage 1), so the CPU address is the physical one. */
        struct Target t = {W, H, addr, bpr * H, bpr, f};
        fillRows(base, &t);
        pass = renderAndRead(q, &t, tri) && (tri ? checkTriangle(base, &t) : checkPixels(base, &t));
    }
    IGraphics->UnlockBitMapFromBoard(lock, TRUE);
    if (!pass) {
        printf("FAIL: the %s did not arrive in video memory\n", tri ? "triangle" : "clear colour");
    }
out:
    return pass;
}

/* A window on Workbench with the bitmap blitted into it (the sm501's blitter: video memory to
   video memory), open for the seconds given or until closed. */
static int showWindow(int seconds, int tri) {
    struct Window *win = IIntuition->OpenWindowTags(
        NULL, WA_PubScreen, scr, WA_Left, 200, WA_Top, 150, WA_InnerWidth, W, WA_InnerHeight, H, WA_Title,
        tri ? "virtio-gpu probe: virgl triangle" : "virtio-gpu probe: virgl clear", WA_DragBar, TRUE, WA_DepthGadget, TRUE, WA_CloseGadget, TRUE, WA_Activate,
        TRUE, WA_IDCMP, IDCMP_CLOSEWINDOW, TAG_DONE);
    if (win == NULL) {
        printf("FAIL: no window\n");
        return 0;
    }
    IGraphics->BltBitMapRastPort(bm, 0, 0, win->RPort, win->BorderLeft, win->BorderTop, W, H, 0xC0);
    IGraphics->WaitBlit();
    printf("window at %d,%d, inner area at %d,%d on the screen: blitted from video memory; open for %d s\n",
           win->LeftEdge, win->TopEdge, win->LeftEdge + win->BorderLeft, win->TopEdge + win->BorderTop, seconds);
    for (int i = 0; i < seconds * 10; i++) {
        struct IntuiMessage *m;
        int close = 0;
        while ((m = (struct IntuiMessage *)IExec->GetMsg(win->UserPort)) != NULL) {
            close |= m->Class == IDCMP_CLOSEWINDOW;
            IExec->ReplyMsg((struct Message *)m);
        }
        if (close) {
            break;
        }
        IDOS->Delay(5);
    }
    IIntuition->CloseWindow(win);
    printf("PASS: the %s arrived in video memory and was blitted into the window\n",
           tri ? "triangle" : "clear colour");
    return 1;
}

static void endStage4(void) {
    if (bm != NULL) {
        IGraphics->FreeBitMap(bm);
    }
    if (scr != NULL) {
        IIntuition->UnlockPubScreen(NULL, scr);
    }
    if (IIntuition != NULL) {
        IExec->DropInterface((struct Interface *)IIntuition);
    }
    IExec->CloseLibrary(intBase);
    if (IGraphics != NULL) {
        IExec->DropInterface((struct Interface *)IGraphics);
    }
    IExec->CloseLibrary(gfxBase);
}

static int runCommands(volatile uint8 *win, int stage, int seconds) {
    volatile uint8 *cc = win + caps[CAP_COMMON].offset;
    struct Queue q = {0};
    q.mem = IExec->AllocVecTags(DMA_SIZE, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE, AVT_Alignment,
                                4096, AVT_PhysicalAlignment, 4096, AVT_ClearWithValue, 0, TAG_DONE);
    if (q.mem == NULL) {
        printf("FAIL: no DMA memory\n");
        return 0;
    }
    uint32 n = IExec->StartDMA((APTR)q.mem, DMA_SIZE, 0);
    struct DMAEntry list[4];
    if (n != 1) {
        printf("FAIL: DMA block in %lu pieces\n", (unsigned long)n);
        if (n) {
            IExec->EndDMA((APTR)q.mem, DMA_SIZE, 0);
        }
        IExec->FreeVec((APTR)q.mem);
        return 0;
    }
    IExec->GetDMAList((APTR)q.mem, DMA_SIZE, 0, list);
    q.phys = (uint32)list[0].PhysicalAddress;
    printf("DMA block: virtual 0x%08lx physical 0x%08lx length 0x%lx\n", (unsigned long)q.mem, (unsigned long)q.phys,
           (unsigned long)list[0].BlockLength);

    int okDisplay = 0, okCapset = 0;
    int up = setUp(win, &q);
    if (stage == 5) {
        printf("%s: device left at status 0x%02x, DMA block kept until a reboot\n", up ? "PASS" : "FAIL",
               rd8(cc + CC_STATUS));
        return up;
    }
    if (up && stage == 3) {
        okDisplay = okCapset = stage3(&q);
    } else if (up && (stage == 4 || stage == 6)) {
        okDisplay = okCapset = stage4(&q, stage == 6);
    } else if (up) {
        volatile uint8 *req = q.mem + OFF_REQ, *resp = q.mem + OFF_RESP;
        printf("GET_DISPLAY_INFO\n");
        header(req, CMD_GET_DISPLAY_INFO);
        if (command(&q, HDR_SIZE, HDR_SIZE + 16 * 24) == RESP_OK_DISPLAY_INFO) {
            okDisplay = 1;
            for (int s = 0; s < 16; s++) {
                volatile uint8 *m = resp + HDR_SIZE + 24 * s;
                if (get32(m + 16) || get32(m + 8)) {
                    printf("    scanout %d: %lux%lu at %lu,%lu, enabled %lu, flags 0x%lx\n", s,
                           (unsigned long)get32(m + 8), (unsigned long)get32(m + 12), (unsigned long)get32(m + 0),
                           (unsigned long)get32(m + 4), (unsigned long)get32(m + 16), (unsigned long)get32(m + 20));
                }
            }
        }
        uint32 ncaps = caps[CAP_DEVICE].present ? rd32le(win + caps[CAP_DEVICE].offset + 12) : 0;
        for (uint32 i = 0; i < ncaps && i < 8; i++) {
            printf("GET_CAPSET_INFO %lu\n", (unsigned long)i);
            header(req, CMD_GET_CAPSET_INFO);
            put32(req + 24, i);
            put32(req + 28, 0);
            if (command(&q, HDR_SIZE + 8, HDR_SIZE + 16) != RESP_OK_CAPSET_INFO) {
                continue;
            }
            uint32 id = get32(resp + 24), maxVer = get32(resp + 28), maxSize = get32(resp + 32);
            printf("    capset %lu %s: max version %lu, max size %lu bytes\n", (unsigned long)id, capsetName(id),
                   (unsigned long)maxVer, (unsigned long)maxSize);
            if (maxSize + HDR_SIZE > RESP_MAX) {
                printf("    (too big for the probe's buffer)\n");
                continue;
            }
            printf("GET_CAPSET %lu version %lu\n", (unsigned long)id, (unsigned long)maxVer);
            header(req, CMD_GET_CAPSET);
            put32(req + 24, id);
            put32(req + 28, maxVer);
            if (command(&q, HDR_SIZE + 8, HDR_SIZE + maxSize) != RESP_OK_CAPSET) {
                continue;
            }
            volatile uint8 *c = resp + HDR_SIZE;
            if (id == 1 || id == 2) {
                /* struct virgl_caps_v1: max_version, 4 x 16-word format masks, bool set, glsl_level... */
                uint32 glsl = get32(c + 264);
                printf("    virgl caps: version %lu, glsl_level %lu, max texture array layers %lu, render targets "
                       "%lu, samples %lu, uniform blocks %lu, viewports %lu\n",
                       (unsigned long)get32(c + 0), (unsigned long)glsl, (unsigned long)get32(c + 268),
                       (unsigned long)get32(c + 280), (unsigned long)get32(c + 284), (unsigned long)get32(c + 296),
                       (unsigned long)get32(c + 300));
                if (glsl >= 130 && glsl < 1000) {
                    okCapset = 1;
                }
            }
            printf("    first bytes:");
            for (int b = 0; b < 32; b++) {
                printf(" %02x", c[b]);
            }
            printf("\n");
        }
    }
    resetDevice(cc);
    if (caps[CAP_ISR].present) {
        rd8(win + caps[CAP_ISR].offset); /* clears a pending interrupt, if any */
    }
    IExec->EndDMA((APTR)q.mem, DMA_SIZE, 0);
    IExec->FreeVec((APTR)q.mem);
    int pass = okDisplay && okCapset;
    if (stage == 4 || stage == 6) {
        printf("device reset; the window opens only now (no reset while the screen changes)\n");
        if (pass) {
            pass = showWindow(seconds, stage == 6);
        }
        endStage4();
    }
    if (stage == 2) {
        printf("%s: %s\n", pass ? "PASS" : "FAIL",
               pass ? "display info and a virgl capability set came back"
                    : "no display info or no virgl capability set");
    }
    return pass;
}

int main(int argc, char **argv) {
    int mode = 0;
    if (argc > 1) {
        if (strcmp(argv[1], "fix") == 0) {
            mode = 1;
        } else if (strcmp(argv[1], "read") == 0) {
            mode = 2;
        } else if (strcmp(argv[1], "cmd") == 0) {
            mode = 3;
        } else if (strcmp(argv[1], "draw") == 0) {
            mode = 4;
        } else if (strcmp(argv[1], "show") == 0) {
            mode = 5;
        } else if (strcmp(argv[1], "up") == 0) {
            mode = 6;
        } else if (strcmp(argv[1], "tri") == 0) {
            mode = 7;
        } else {
            printf("usage: probe [fix|read|cmd|draw|show [seconds]|up|tri [seconds]]\n");
            return 20;
        }
    }
    int seconds = argc > 2 ? atoi(argv[2]) : 20;
    int rc = 10;
    struct Library *expBase = IExec->OpenLibrary("expansion.library", 50);
    if (expBase == NULL) {
        printf("no expansion.library v50\n");
        return 20;
    }
    IPCI = (struct PCIIFace *)IExec->GetInterface(expBase, "pci", 1, NULL);
    if (IPCI == NULL) {
        printf("no PCI interface in expansion.library\n");
        IExec->CloseLibrary(expBase);
        return 20;
    }
    int identity = sm501Identity();
    struct PCIDevice *dev = IPCI->FindDeviceTags(FDT_VendorID, VIRTIO_VENDOR, FDT_DeviceID, VIRTIO_GPU_ID, TAG_DONE);
    if (dev == NULL) {
        printf("no virtio-gpu (1af4:1050) found: start QEMU with GPU=virgl\n");
        goto out;
    }
    UBYTE bus = 0, devNr = 0, fn = 0;
    dev->GetAddress(&bus, &devNr, &fn);
    printf("virtio-gpu at %u:%u.%u, revision %u, subsystem %04x:%04x\n", bus, devNr, fn,
           dev->ReadConfigByte(PCI_REVISION_ID), dev->ReadConfigWord(0x2C), dev->ReadConfigWord(0x2E));
    printf("command 0x%04x, status 0x%04x, interrupt line %u pin %u, MapInterrupt %lu\n",
           dev->ReadConfigWord(PCI_COMMAND), dev->ReadConfigWord(PCI_STATUS), dev->ReadConfigByte(PCI_INTERRUPT_LINE),
           dev->ReadConfigByte(PCI_INTERRUPT_PIN), (unsigned long)dev->MapInterrupt());
    for (int b = 0; b < 6; b++) {
        printf("    BAR%d config 0x%08lx\n", b, (unsigned long)dev->ReadConfigLong(PCI_BASE_ADDRESS_0 + 4 * b));
        showRange(dev, b, NULL);
    }
    readCaps(dev);
    if (!caps[CAP_COMMON].present) {
        printf("FAIL: no virtio common capability\n");
        goto out;
    }
    if (mode == 0) {
        rc = 0;
        goto out;
    }
    int bar = caps[CAP_COMMON].bar;
    unsigned long phys = fixBar(dev, bar);
    if (phys == 0) {
        goto out;
    }
    unsigned long osPhys = 0, osBase = showRange(dev, bar, &osPhys);
    printf("window: physical 0x%08lx (AmigaOS's range: base 0x%08lx physical 0x%08lx)\n", phys, osBase, osPhys);
    if (mode == 1) {
        rc = 0;
        goto out;
    }
    unsigned long virt = 0;
    if (osBase != 0 && osPhys == phys) {
        virt = osBase;
        printf("using AmigaOS's mapping 0x%08lx\n", virt);
    } else if (identity) {
        virt = phys;
        printf("using the 1:1 mapping 0x%08lx (as the sm501's)\n", virt);
    } else {
        printf("FAIL: no known CPU address for the window\n");
        goto out;
    }
    rc = readRegisters((volatile uint8 *)virt) ? 0 : 5;
    if (rc == 0 && mode >= 3) {
        rc = runCommands((volatile uint8 *)virt, mode == 7 ? 6 : mode == 6 ? 5 : mode == 5 ? 4 : mode == 4 ? 3 : 2, seconds) ? 0 : 5;
    }
out:
    if (dev != NULL) {
        IPCI->FreeDevice(dev);
    }
    IExec->DropInterface((struct Interface *)IPCI);
    IExec->CloseLibrary(expBase);
    return rc;
}
