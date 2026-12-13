/* Copyright 2026 the vividus.library authors. SPDX-License-Identifier: MIT (see library/LICENSE) */
/*
 * virgl_stream.h -- the virgl command stream as Vividus's own code builds it: vividus.library's
 * GPU present, vividus.chip's GPU 2D and 8-bit drawing, vividustest. Command and object numbers
 * as in virglrenderer's virgl_protocol.h, and a bounded builder of little-endian words.
 * Internal to Vividus (1.31, review 12-13, D L15: four copies before): not part of
 * vividus.library's interface and not installed.
 */
#ifndef VIVIDUS_PRIVATE_VIRGL_STREAM_H
#define VIVIDUS_PRIVATE_VIRGL_STREAM_H

#include <exec/types.h>

/* commands (enum virgl_context_cmd) */
enum {
    CCMD_CREATE_OBJECT = 1,
    CCMD_BIND_OBJECT = 2,
    CCMD_DESTROY_OBJECT = 3,
    CCMD_SET_VIEWPORT_STATE = 4,
    CCMD_SET_FRAMEBUFFER_STATE = 5,
    CCMD_SET_VERTEX_BUFFERS = 6,
    CCMD_CLEAR = 7,
    CCMD_DRAW_VBO = 8,
    CCMD_RESOURCE_INLINE_WRITE = 9,
    CCMD_SET_SAMPLER_VIEWS = 10,
    CCMD_SET_INDEX_BUFFER = 11,
    CCMD_SET_CONSTANT_BUFFER = 12,
    CCMD_SET_SCISSOR_STATE = 15,
    CCMD_RESOURCE_COPY_REGION = 17,
    CCMD_BIND_SAMPLER_STATES = 18,
    CCMD_SET_SUB_CTX = 28,
    CCMD_CREATE_SUB_CTX = 29,
    CCMD_BIND_SHADER = 31,
    CCMD_SET_SHADER_BUFFERS = 34,
    CCMD_MEMORY_BARRIER = 36,
    CCMD_LAUNCH_GRID = 37,
    CCMD_PIPE_RESOURCE_CREATE = 48
};

/* objects (enum virgl_object_type) */
enum {
    OBJ_BLEND = 1,
    OBJ_RASTERIZER = 2,
    OBJ_DSA = 3,
    OBJ_SHADER = 4,
    OBJ_VE = 5, /* vertex elements */
    OBJ_SAMPLER_VIEW = 6,
    OBJ_SAMPLER_STATE = 7,
    OBJ_SURFACE = 8
};

/* shader stages (enum pipe_shader_type) */
enum { SHADER_VERTEX = 0, SHADER_FRAGMENT = 1, SHADER_COMPUTE = 5 };

/* a command's first word */
#define VCMD(cmd, obj, len) (((uint32)(len) << 16) | ((uint32)(obj) << 8) | (uint32)(cmd))

/* The words go to the host as they are: little-endian. n counts every word put, also past max
   (nothing is written there): n > max = the buffer was too small. */
struct VStream {
    uint32 *w;
    uint32 n, max;
};

static inline void vsPut(struct VStream *s, uint32 v) {
    if (s->n < s->max) {
        s->w[s->n] = __builtin_bswap32(v);
    }
    s->n++;
}

/* text (len bytes, the NUL counted when it is sent) packed 4 bytes a word, first byte lowest */
static inline void vsText(struct VStream *s, const char *text, uint32 len) {
    for (uint32 i = 0; i < len; i += 4) {
        uint32 v = 0;
        for (uint32 b = 0; b < 4 && i + b < len; b++) {
            v |= (uint32)(uint8)text[i + b] << (8 * b);
        }
        vsPut(s, v);
    }
}

/* a TGSI shader object: len bytes of text with its NUL, tokens = the host's token budget */
static inline void vsShader(struct VStream *s, uint32 handle, uint32 stage, const char *text, uint32 len,
                            uint32 tokens) {
    vsPut(s, VCMD(CCMD_CREATE_OBJECT, OBJ_SHADER, 5 + (len + 3) / 4));
    vsPut(s, handle);
    vsPut(s, stage);
    vsPut(s, len);
    vsPut(s, tokens);
    vsPut(s, 0); /* no stream output; compute: no shared memory */
    vsText(s, text, len);
}

#endif
