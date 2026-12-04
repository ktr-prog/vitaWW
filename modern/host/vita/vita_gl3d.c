// GPU rasterizer for the DS 3D engine, via vitaGL - the Vita implementation of the g3w_* renderer seam that the
// software rasterizer (gpu3d_raster.c) and the desktop/iOS WebGPU backend (gpu3d_wgpu.c) share. When active,
// g3_render() hands us the transformed/lit polygons (gG3Render) plus the decoded VRAM, we draw them as GPU
// triangles into an offscreen target, and read the result back into the DS-format colour buffer the 2D
// compositor already consumes. This moves the ~100ms/frame software 3D rasterization onto the GPU.
//
// Shaders: vitaGL compiles its pipeline shaders at runtime with the on-device Cg compiler (libshacccg.suprx),
// exactly as the PC build's OpenGL driver compiles shaders at startup. The compiler is loaded from inside the
// VPK (app0:) when bundled, else from ur0:/data - so a VPK that ships the compiler is fully self-contained.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vitaGL.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "../gpu3d/gpu3d_internal.h"
#include "../gpu3d/gpu3d.h"
#include "vita.h"

#define VW 256
#define VH 192
// The colour buffers are the Vita's screen size: with the GPU compose the 3D is drawn at 960x544, the whole screen
// (the DS's view widened to the screen's 30:17, the canvas's GC_W columns), one 3D pixel per screen pixel; the compose takes its
// DS-resolution sample from it and the present puts the full-resolution picture wherever the 3D shows unchanged
// (vita_gl.c). The readback path (no GPU compose) draws 256x192 in the corner. (Drawn at the DS's 339x192 and
// enlarged, its pixels came out 2 or 3 screen pixels wide by turns: crooked fruit, sea edges.)
#define FBO_W 960
#define FBO_H 544

static int sEnabled;     // g3w_init called (gpu3d_use_wgpu succeeded)
static int sReady;       // GL objects created (lazy, after the vitaGL context is up)
static GLuint sFbo[2], sColorTex[2], sDepthRb[2];
static int sPrevDraw = -1;   // FBO index drawn into last call, read back (non-stalling) this call; -1 = none yet

// Timing split of g3w_render, reported on the "render thread split" line.
extern uint64_t host_plat_time_ns(void);
unsigned long long gG3FrameTexNs, gG3FrameUploads, gG3FrameSyncNs;
#ifndef G3_TEX_REFRESH_BUDGET_NS
#define G3_TEX_REFRESH_BUDGET_NS 2500000
#endif
#ifndef G3_IC_BUDGET
#define G3_IC_BUDGET (8 << 20)
#endif
enum { TEX_REFRESH_BUDGET_NS = G3_TEX_REFRESH_BUDGET_NS };
static unsigned long long sStRefreshes, sStDeferred, sStSame, sStReused, sStEvicted;
static int sImgCount;
static uint32_t sImgBytes;
static unsigned long long sStReadNs, sStSubmitNs, sStTexNs, sStTexUploads, sStCalls, sStDraws, sStGlNs, sStResolveNs, sStSyncNs;
unsigned long long vita_gl3d_stats(char *buf, int n) {
    unsigned long long c = sStCalls ? sStCalls : 1;
    extern unsigned long long gVitaComposeNs, gVitaSwapNs, gVitaPresents, gVitaComposeSetupNs, gVitaPresentDrawNs;
    unsigned long long pc = gVitaPresents ? gVitaPresents : 1;
    snprintf(buf, (size_t)n, "; 3d: texture sync %llu us, draw submit %llu us (of which textures %llu us [decode+upload+hash %llu us; "
             "in 60 frames %llu decoded (%llu of them changed textures), %llu unchanged after a VRAM write, %llu reused "
             "from the %d cached pictures (%u KB), %llu refreshes deferred, %llu pictures freed], glDrawElements %llu us, "
             "%llu draws/frame); present: compose %llu us (setup %llu us), draws %llu us, swap %llu us",
             sStSyncNs / c / 1000, sStSubmitNs / c / 1000, sStResolveNs / c / 1000, sStTexNs / c / 1000, sStTexUploads,
             sStRefreshes, sStSame, sStReused, sImgCount, sImgBytes >> 10, sStDeferred, sStEvicted, sStGlNs / c / 1000,
             sStDraws / c, gVitaComposeNs / pc / 1000, gVitaComposeSetupNs / pc / 1000, gVitaPresentDrawNs / pc / 1000,
             gVitaSwapNs / pc / 1000);
    gVitaComposeSetupNs = gVitaPresentDrawNs = 0;
    sStDraws = sStGlNs = sStResolveNs = sStSyncNs = sStRefreshes = sStDeferred = sStSame = sStReused = sStEvicted = 0;
    gVitaComposeNs = gVitaSwapNs = gVitaPresents = 0;
    sStReadNs = sStSubmitNs = sStTexNs = sStTexUploads = sStCalls = 0;
    return c;
} 
// --- texture cache --------------------------------------------------------------------------------------------
// Two levels. The image cache holds decoded GL textures by content: a 64-bit hash of every VRAM byte the decoder
// reads plus the format bits (gpu3d_texture_hash), so equal hashes are the same picture. Its GL textures are never
// changed once uploaded. The texture table maps each DS texture (texparam/texpal) to the image it showed last.
// DS games rewrite texture VRAM in place (animated textures cycle through a few pictures, scenes load new data), so
// every frame the flat texture/palette VRAM drawn is compared with last frame's in 1 KB blocks (g3_tex_sync_for),
// and entries whose texel, 4x4-index or palette bytes touch a changed block are hashed again on their next use:
// - same hash: nothing to do (the change was a neighbour sharing the 1 KB block - most of the marks in town);
// - a hash the image cache holds: switch to that image (an animation frame or a scene seen before);
// - else decode and upload it as a new image.
// An image used this frame is never freed (queued draws may still read it); unused ones go when the cache is over
// its size budget, oldest first.
enum { TC_SLOTS = 2048, TC_MAX = 1024, TC_BLK = 1024, TC_IMG = 0x80000, TC_PAL = 0x20000 };
typedef struct { uint32_t tp, pal, lastUsed, palLo, palN; uint64_t h; uint8_t used, stale; } TexEnt;
// palLo/palN: the palette bytes it read when last hashed (gpu3d_texture_pal_range); h: its image's hash
static TexEnt sTex[TC_SLOTS];
static int sTexCount;
static uint32_t sTexFrame = 1;
static u8 sDirtyImg[TC_IMG / TC_BLK], sDirtyPal[TC_PAL / TC_BLK];
static uint32_t sDecodeBuf[1024 * 1024];   // max DS texture 1024x1024

enum { IC_SLOTS = 4096, IC_MAX = 2048, IC_BUDGET = G3_IC_BUDGET };   // budget: bytes of RGBA texels
typedef struct { uint64_t h; GLuint tex; uint32_t lastUsed, bytes; uint8_t used, minA; } ImgEnt;   // minA: lowest texel alpha
static ImgEnt sImg[IC_SLOTS];

static GLint ds_wrap(int repeat, int flip) {   // (the DS mirrors only a repeating texture: flip without repeat clamps)
    return !repeat ? GL_CLAMP_TO_EDGE : flip ? GL_MIRRORED_REPEAT : GL_REPEAT;
}
static int img_slot(uint64_t h) {
    int i = (int)((uint32_t)(h ^ h >> 32) * 0x9e3779b1u >> 20) & (IC_SLOTS - 1);
    while (sImg[i].used && sImg[i].h != h) i = (i + 1) & (IC_SLOTS - 1);
    return i;
}
static ImgEnt *img_get(uint64_t h) {
    ImgEnt *m = &sImg[img_slot(h)];
    return m->used ? m : 0;
}
// Free images not used since frame keepFrom (never this frame's) and rebuild the probe table without them.
static void img_sweep(uint32_t keepFrom) {
    static ImgEnt keep[IC_SLOTS];
    int n = 0;
    if (keepFrom > sTexFrame) keepFrom = sTexFrame;
    sImgBytes = 0;
    for (int i = 0; i < IC_SLOTS; i++) {
        if (!sImg[i].used) continue;
        if (sImg[i].lastUsed >= keepFrom) { keep[n++] = sImg[i]; sImgBytes += sImg[i].bytes; }
        else { glDeleteTextures(1, &sImg[i].tex); sStEvicted++; }
    }
    memset(sImg, 0, sizeof sImg);
    for (int i = 0; i < n; i++) sImg[img_slot(keep[i].h)] = keep[i];
    sImgCount = n;
}
// Over budget: drop the images unused longest, in steps (10 s, 2 s, 0.5 s, then anything not drawn this frame).
static void img_trim(void) {
    static const uint32_t kAge[] = {600, 120, 30, 1};
    for (int k = 0; k < 4 && (sImgBytes > IC_BUDGET || sImgCount > IC_MAX * 3 / 4); k++)
        img_sweep(sTexFrame > kAge[k] ? sTexFrame - kAge[k] : 0);
}
static ImgEnt *img_upload(uint32_t tp, uint32_t pp, uint64_t h) {
    uint64_t t0 = host_plat_time_ns();
    int w, hh;
    gpu3d_texture_size(tp, &w, &hh);
    if (w <= 0 || hh <= 0 || (long)w * hh > (long)(sizeof sDecodeBuf / 4)) return 0;
    if (sImgCount >= IC_MAX) img_sweep(sTexFrame);
    if (sImgCount >= IC_MAX) return 0;
    sStTexUploads++;
    gG3FrameUploads++;
    gpu3d_decode_texture(tp, pp, sDecodeBuf);
    ImgEnt *m = &sImg[img_slot(h)];
    m->h = h; m->used = 1; m->lastUsed = sTexFrame; m->bytes = (uint32_t)((w + 7) & ~7) * (uint32_t)hh * 4;
    {   // the lowest alpha of its texels: whether the alpha test can drop any of them (g3w_render)
        uint32_t lo = 0xffffffffu;
        for (long i = 0, n = (long)w * hh; i < n; i++) if (sDecodeBuf[i] < lo) lo = sDecodeBuf[i] | 0x00ffffffu;
        m->minA = (uint8_t)(lo >> 24);
    }
    // A new GL texture every time: an image is never re-specified, so no draw still queued from an earlier frame
    // can see its texels change (glTexSubImage2D on reused storage showed alternating stale/new texels on hardware).
    glGenTextures(1, &m->tex);
    glBindTexture(GL_TEXTURE_2D, m->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, hh, 0, GL_RGBA, GL_UNSIGNED_BYTE, sDecodeBuf);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ds_wrap(tp >> 16 & 1, tp >> 18 & 1));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, ds_wrap(tp >> 17 & 1, tp >> 19 & 1));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    sImgCount++;
    sImgBytes += m->bytes;
    uint64_t dt = host_plat_time_ns() - t0;
    sStTexNs += dt;
    gG3FrameTexNs += dt;
    return m;
}

static int range_dirty(const u8 *dirty, u32 nblk, u32 base, u32 size) {
    if (!size) return 0;
    u32 first = base / TC_BLK, n = (base % TC_BLK + size + TC_BLK - 1) / TC_BLK;
    if (n > nblk) n = nblk;
    for (u32 i = 0; i < n; i++)
        if (dirty[(first + i) % nblk]) return 1;
    return 0;
}
// VRAM bytes a texture reads: texels, the 4x4-compressed palette indices, and its palette (the bytes it read).
static int tex_touches_dirty(const TexEnt *e) {
    uint32_t tp = e->tp;
    static const u8 bpp[8] = {0, 8, 2, 4, 8, 2, 8, 16};
    int fmt = tp >> 26 & 7;
    u32 w = 8u << (tp >> 20 & 7), h = 8u << (tp >> 23 & 7);
    u32 a = ((tp & 0xffff) << 3) & (TC_IMG - 1);
    if (range_dirty(sDirtyImg, TC_IMG / TC_BLK, a, w * h * bpp[fmt] / 8)) return 1;
    if (fmt == 5) {
        u32 x = (0x20000 + (a & 0x1ffff) / 2 + (a >= 0x40000 ? 0x10000 : 0)) & (TC_IMG - 1);
        if (range_dirty(sDirtyImg, TC_IMG / TC_BLK, x, w * h / 8)) return 1;
    }
    return range_dirty(sDirtyPal, TC_PAL / TC_BLK, e->palLo & (TC_PAL - 1), e->palN);
}
static int tex_slot(uint32_t tp, uint32_t pp) {
    int h = (int)((tp * 2654435761u ^ pp * 40503u) & (TC_SLOTS - 1));
    while (sTex[h].used && !(sTex[h].tp == tp && sTex[h].pal == pp)) h = (h + 1) & (TC_SLOTS - 1);
    return h;
}
// Forget entries not used since frame `keepFrom` and rebuild the probe table without them (their images stay in
// the image cache).
static void tex_sweep(uint32_t keepFrom) {
    static TexEnt keep[TC_SLOTS];
    int n = 0;
    for (int i = 0; i < TC_SLOTS; i++)
        if (sTex[i].used && sTex[i].lastUsed >= keepFrom) keep[n++] = sTex[i];
    memset(sTex, 0, sizeof sTex);
    for (int i = 0; i < n; i++) sTex[tex_slot(keep[i].tp, keep[i].pal)] = keep[i];
    sTexCount = n;
}
// Once per frame, before any draw: mark entries whose VRAM changed (g3_tex_sync_for flags the changed 1 KB blocks
// while it brings the flat texture/palette image up to date) and sweep old entries.
extern u8 gG3TexDirtyImg[TC_IMG / TC_BLK], gG3TexDirtyPal[TC_PAL / TC_BLK];
static void tex_frame_begin(const u8 *img, const u8 *pal) {
    (void)img; (void)pal;
    sTexFrame++;
    int any = 0;
    for (u32 b = 0; b < TC_IMG / TC_BLK && !any; b++) any = gG3TexDirtyImg[b];
    for (u32 b = 0; b < TC_PAL / TC_BLK && !any; b++) any = gG3TexDirtyPal[b];
    if (any) {
        memcpy(sDirtyImg, gG3TexDirtyImg, sizeof sDirtyImg);
        memcpy(sDirtyPal, gG3TexDirtyPal, sizeof sDirtyPal);
        for (int i = 0; i < TC_SLOTS; i++)
            if (sTex[i].used && !sTex[i].stale && tex_touches_dirty(&sTex[i])) sTex[i].stale = 1;
    }
    if (sTexCount > TC_MAX * 3 / 4) tex_sweep(sTexFrame > 120 ? sTexFrame - 120 : 0);
    img_trim();
}
#ifdef G3_TEXCC_VERIFY   // host test build (vita_gl3d_mock.c): every texture drawn must match a fresh decode
extern int mock_tex_check(GLuint tex, const uint32_t *px, int w, int h);
static unsigned long long sVerOk, sVerBad, sVerSkip;
static void tex_verify(uint32_t tp, uint32_t pp, GLuint tex) {
    const TexEnt *e = &sTex[tex_slot(tp, pp)];
    if (!tex || !e->used || e->stale) { sVerSkip++; return; }   // (a deferred refresh draws the old picture)
    static uint32_t ref[1024 * 1024];
    int w, h;
    gpu3d_texture_size(tp, &w, &h);
    gpu3d_decode_texture(tp, pp, ref);
    if (mock_tex_check(tex, ref, w, h)) sVerOk++;
    else { sVerBad++; fprintf(stderr, "texcc: MISMATCH tp %08x pp %08x tex %u\n", tp, pp, tex); }
    if ((sVerOk + sVerBad) % 20000 == 0)
        fprintf(stderr, "texcc: verified %llu ok, %llu bad, %llu skipped; images %d (%u KB); decoded %llu (refreshes %llu), "
                "unchanged %llu, reused %llu, deferred %llu, freed %llu\n", sVerOk, sVerBad, sVerSkip, sImgCount,
                sImgBytes >> 10, sStTexUploads, sStRefreshes, sStSame, sStReused, sStDeferred, sStEvicted);
}
#endif
static GLuint tex_for(uint32_t texparam, uint32_t texpal, uint8_t *minA) {
    *minA = 255;
    if ((texparam >> 26 & 7) == 0) return 0;   // format 0 == no texture
    int s = tex_slot(texparam, texpal);
    TexEnt *e = &sTex[s];
    ImgEnt *m = 0;
    if (e->used) {
        m = img_get(e->h);
        if (e->stale || !m) {
            uint64_t t0 = host_plat_time_ns();
            uint64_t h = gpu3d_texture_hash(texparam, texpal);
            ImgEnt *n = img_get(h);
            uint64_t dt = host_plat_time_ns() - t0;
            sStTexNs += dt; gG3FrameTexNs += dt;
            if (n) {   // unchanged, or a picture it (or another texture) showed before
                if (n == m) sStSame++; else sStReused++;
                m = n;
            } else if (gG3FrameTexNs < TEX_REFRESH_BUDGET_NS || !m) {
                // A changed texture is decoded again - unless this frame already spent its upload budget: then it
                // is drawn as it was and refreshed on a following frame (a burst of changed textures no longer
                // stalls one frame; textures never seen before are always uploaded).
                n = img_upload(texparam, texpal, h);
                if (!n) return 0;
                if (m) sStRefreshes++;
                m = n;
            } else {
                sStDeferred++;
                m->lastUsed = sTexFrame;
                e->lastUsed = sTexFrame;
                *minA = m->minA;
                return m->tex;   // (still stale: looked at again next frame)
            }
            e->h = h;
            e->stale = 0;
            gpu3d_texture_pal_range(texparam, texpal, &e->palLo, &e->palN);
        }
    } else {
        if (sTexCount >= TC_MAX) {                 // full: drop everything not used this frame, then re-probe
            tex_sweep(sTexFrame);
            if (sTexCount >= TC_MAX) return 0;
            s = tex_slot(texparam, texpal);
            e = &sTex[s];
        }
        uint64_t t0 = host_plat_time_ns();
        uint64_t h = gpu3d_texture_hash(texparam, texpal);
        uint64_t dt = host_plat_time_ns() - t0;
        sStTexNs += dt; gG3FrameTexNs += dt;
        m = img_get(h);
        if (m) sStReused++;
        else if (!(m = img_upload(texparam, texpal, h))) return 0;
        e->tp = texparam; e->pal = texpal; e->used = 1; e->stale = 0; e->h = h;
        gpu3d_texture_pal_range(texparam, texpal, &e->palLo, &e->palN);
        sTexCount++;
    }
    e->lastUsed = sTexFrame;
    m->lastUsed = sTexFrame;
    *minA = m->minA;
    return m->tex;
}

static void lazy_init(void) {
    if (sReady) return;
    extern int vita_shader_compiler_ensure(void);   // (loaded at start-up: vita_gl.c)
    vita_shader_compiler_ensure();
    // Two FBOs: draws are submitted to one while the previous one is read back. Deferring the readback by a frame
    // lets the GPU finish this frame's draws during the CPU phase, so glReadPixels no longer stalls.
    glGenFramebuffers(2, sFbo);
    glGenTextures(2, sColorTex);
    glGenRenderbuffers(2, sDepthRb);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, sColorTex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FBO_W, FBO_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindRenderbuffer(GL_RENDERBUFFER, sDepthRb[i]);
        // depth + stencil: the stencil holds the translucent polygon ID of each pixel (g3w_render)
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, FBO_W, FBO_H);
        glBindFramebuffer(GL_FRAMEBUFFER, sFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sColorTex[i], 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, sDepthRb[i]);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    sReady = 1;
}

// g3w_* interface (replaces the WebGPU backend on Vita) -------------------------------------------------------
int g3w_init(void *device, void *queue, int scale) {
    (void)device; (void)queue; (void)scale;
    sEnabled = 1;      // GL objects are created lazily on first render, once the vitaGL context exists
    extern int gG3ClipSpaceOut, gG3GpuXform;
    gG3ClipSpaceOut = 1;   // consume clip-space pos[] directly; skip the software screen/z divides in poly_screen
    gG3GpuXform = 0;        // CPU transforms to clip space (cheap render: one identity projection, all draws
                           // batch together with no per-object matrix loads). The GPU still clips: the CPU
                           // Sutherland-Hodgman clip is skipped (gG3ClipSpaceOut) and GL clips the raw polys.
                           // GPU vertex transform was a net loss - the per-object glLoadMatrixf flushes cost more
                           // GXM render time than the ~13ms CPU transform they removed.
    return 1;
}
void *g3w_picture(void) { return 0; }
// The colour texture of the last frame drawn (GPU compose samples it), 0 before the first.
unsigned vita_gl3d_frame_tex(void) { return sReady && sPrevDraw >= 0 ? sColorTex[sPrevDraw] : 0; }   // readback path only (out buffer), no shared picture

#define BATCH_V 0xC000  // vertices per draw: vitaGL's glDrawArrays index limit (MAX_IDX_NUMBER)
// --- depth ------------------------------------------------------------------------------------------------------
// The town draws in the DS's W-buffer mode: the depth test compares w, the distance, and the DS never looks at clip
// z. Clip z is not exact either: each vertex's z = 1.00195 w - 492 comes out of the DS's fixed-point matrices with its
// own rounding (+-6 here), and as z / w that error is 1.2 percent of the distance - more than the gap between a
// shadow or a laid design and the ground, a fruit and the leaves, a trunk and the ground (the flicker). So in the
// W-buffer mode the GL depth is made from w alone, reversed: clip z = L, the same for every vertex, so z / w = L / w -
// exact in GL's screen-space interpolation (1 / w is linear on the screen), 1 at the nearest w (L) and smaller further
// away: nearer is greater (the tests GREATER / GEQUAL, cleared to 0). The depth range is -1..1 (the viewport's z
// offset 0, scale 1): the depth buffer holds L / w itself, a float with the same relative precision at every distance
// (~1e-7 of w). (The first version, z / w = A - B / w over -1..1, kept the viewport's + 0.5: near 1 a float has only
// absolute precision, and close layers - a face's eyes and mouth, a building's parts - a few w apart at the player's
// distance were a few float steps apart: they wiggled as the camera moved.)
// The Z-buffer mode keeps the DS's z, its range spread each frame (z' = k (z - w) + w, k = 2 / (1 - q), q the
// nearest vertex's z / w), with LESS and the usual range.
static float sDk = 1.0f, sWL;
static int sWdepth;   // this frame: depth from w (reversed)
static inline float gl_depth(float z, float w) { (void)w; return sWdepth ? sWL : sDk * (z - w) + w; }
#define DEPTH_LESS (sWdepth ? GL_GREATER : GL_LESS)
#define DEPTH_LEQUAL (sWdepth ? GL_GEQUAL : GL_LEQUAL)
static void depth_spread(const G3RenderState *r) {
    float q = 1.0f, wlo = 3.0e38f;
    int behind = 0;
    for (int k = 0; k < r->npoly && !behind; k++) {
        const G3Polygon *p = r->poly[k];
        for (int i = 0; i < p->nv; i++) {
            const s32 *pos = p->hv[0] ? p->hv[i]->pos : p->v[i]->pos;
            if (pos[3] <= 0 || pos[2] < -pos[3]) { behind = 1; break; }
            const float f = (float)pos[2] / (float)pos[3], w = (float)pos[3];
            if (f < q) q = f;
            if (w < wlo) wlo = w;
        }
    }
    sWdepth = 0;
    sDk = 1.0f;
    if (behind) return;
    if (r->wbuffer && r->npoly) {
        // L: half the nearest w (the decals are pulled up to half their w nearer: still at most 1)
        sWL = wlo * 0.5f;
        if (sWL < 1.0f) sWL = 1.0f;
        sWdepth = 1;
        return;
    }
    if (q >= 0.999f) return;
    q -= (1.0f - q) * 0.25f;   // (room for the decals' forward step)
    if (q < -1.0f) q = -1.0f;
    sDk = 2.0f / (1.0f - q);
}

// --- decals (attribute bit 14: depth equal - ground patterns, laid designs, shadows) -------------------------------
// The DS draws a decal's pixel where its depth is within +-0x200 of the depth there (gpu3d_raster.c depth_pass); in
// the town's W-buffer mode the depth is w, so that margin is the same distance near the camera and far away. Here a
// decal is drawn after the other opaque polygons with the less test, its depth moved 0x200 of w nearer: the depth
// it would have 0x200 closer along its own projection (clip z = a w + b for every point a projection maps: a, b from
// the polygon's two corners furthest apart in w). A fixed step in the GL depth (z / w) was a margin of w that grew
// with the square of the distance - too small near the camera: designs and shadows by the player went in and out.
static void decal_depth(const G3Polygon *p, const G3RenderState *r, float *zOut) {
    const int n = p->nv;
    float z[8], w[8];
    for (int i = 0; i < n && i < 8; i++) {
        const s32 *pos = p->hv[0] ? p->hv[i]->pos : p->v[i]->pos;
        z[i] = (float)pos[2]; w[i] = (float)pos[3];
    }
    int lo = 0, hi = 0;
    for (int i = 1; i < n && i < 8; i++) { if (w[i] < w[lo]) lo = i; if (w[i] > w[hi]) hi = i; }
    if (sWdepth) {   // (depth from w: the depth 0x200 of w nearer, z = w (A - B / (w - m)))
        for (int i = 0; i < n; i++) {
            float m = 512.0f;
            if (m > w[i] * 0.5f) m = w[i] * 0.5f;
            zOut[i] = sWL * w[i] / (w[i] - m);
        }
        return;
    }
    if (!r->wbuffer || w[hi] - w[lo] < 64.0f) {   // (Z-buffer, or no spread to tell b: a small fixed step, as before)
        for (int i = 0; i < n; i++) zOut[i] = gl_depth(z[i] - 1e-4f * w[i], w[i]);
        return;
    }
    const float a = (z[hi] - z[lo]) / (w[hi] - w[lo]), b = z[lo] - a * w[lo];
    for (int i = 0; i < n; i++) {
        float m = 512.0f;
        if (m > w[i] * 0.5f) m = w[i] * 0.5f;
        zOut[i] = gl_depth(w[i] > 0.0f ? z[i] + b * m / (w[i] - m) : z[i], w[i]);
    }
}
// --- fog -------------------------------------------------------------------------------------------------------
// The DS's fog (DISP3DCNT bit 7; per polygon: attribute bit 15): after drawing, each pixel's colour and/or alpha goes
// towards the fog colour / alpha by a density from its depth - the table's 32 entries from the fog offset on, each
// 0x400 >> shift depth units (gpu3d_wgpu.c resolveSample, the DS's own steps). The town's fog changes the alpha
// only, towards 0: the far ground fades into what is behind the 3D (the sky). Here the density is worked out for each
// vertex of a fogged polygon, and those polygons drawn again over what they left in the colour buffer (depth equal),
// blending its alpha (and colour) by it.
static int fog_density(const G3RenderState *r, s32 z) {   // z: the depth >> 9 (0..0x7fff); 0..128
    const int shift = r->dispcnt >> 8 & 15;
    // (the step is 0x400 >> shift, a power of two: shifts, not the A9's software divide, once per vertex)
    const int lg = 10 - shift;
    const s32 step = shift <= 10 ? 0x400 >> shift : 0, b0 = (s32)r->fogOffset + step;
    s32 d;
    if (z < b0 || !step) d = z < b0 ? r->fogTable[0] : r->fogTable[31];
    else {
        const s32 n = (z - b0) >> lg;
        if (n >= 31) d = r->fogTable[31];
        else {
            const s32 v = (r->fogTable[n + 1] - r->fogTable[n]) * ((z - b0) & (step - 1));
            d = r->fogTable[n] + (v >= 0 ? v >> lg : -((-v) >> lg));   // (rounded towards 0, as / step)
        }
    }
    return d >= 127 ? 128 : d < 0 ? 0 : d;
}
// The fog's alpha for a vertex (alpha-only fog, the town's): its alpha a (0..255) towards the fog's alpha fa (0..31) by
// the density at the vertex's depth - in the drawing itself: an opaque pixel's alpha is its vertex alpha (no second
// pass over the far polygons: that was ~3 ms of the render thread on the title's fly-over)
// The density by depth (z >> 9), as a table over the fog's range only (32 steps of 0x400 >> shift from the offset; in
// front of it table entry 0, beyond it entry 31), filled again only when the fog's settings change (the offset moves
// with the time of day): a lookup per vertex instead of fog_density's branches.
static u8 sFogLut[32 * 0x400];
static s32 sFogB0, sFogSpan;
static u8 sFogNear, sFogFar;
static void fog_lut_update(const G3RenderState *r) {
    static u32 key[10];
    u32 k[10] = {r->dispcnt >> 8 & 15, r->fogOffset, 0};
    memcpy(&k[2], r->fogTable, 32);
    if (!memcmp(k, key, sizeof k)) return;
    memcpy(key, k, sizeof key);
    const int shift = r->dispcnt >> 8 & 15;
    const s32 step = shift <= 10 ? 0x400 >> shift : 0;
    sFogB0 = (s32)r->fogOffset + step;
    sFogSpan = 31 * step;
    sFogNear = (u8)fog_density(r, sFogB0 - 1 < 0 ? 0 : sFogB0 - 1);
    sFogFar = (u8)fog_density(r, sFogB0 + sFogSpan);
    for (s32 i = 0; i < sFogSpan; i++) sFogLut[i] = (u8)fog_density(r, sFogB0 + i);
}
static inline u8 fog_alpha(const G3RenderState *r, const s32 *pos, u32 a, u32 fa8) {   // fa8: the fog's alpha, 0..255
    s32 z;
    if (r->wbuffer) z = (pos[3] > 0xffffff ? 0xffffff : pos[3] < 0 ? 0 : pos[3]) >> 9;
    else {
        const float w = (float)pos[3];
        float zz = w != 0.0f ? (float)pos[2] / w * 8388608.0f + 8388607.0f : 0.0f;
        z = (s32)(zz < 0.0f ? 0.0f : zz > 16777215.0f ? 16777215.0f : zz) >> 9;
    }
    const s32 zi = z - sFogB0;
    const u32 d = zi < 0 ? sFogNear : zi >= sFogSpan ? sFogFar : sFogLut[zi];
    return (u8)((fa8 * d + a * (128u - d)) >> 7);
}
static void fog_pass(const G3RenderState *r, const int *list, int n, const GLuint *polyTex, float (*bPos)[4],
                     u8 (*bCol8)[4], float (*bUv)[2], u16 *bIdx) {
    const u32 fc = r->fogColor, fa = fc >> 16 & 31;
    const int alphaOnly = (r->dispcnt & 0x40) != 0;
    u8 frgb[3];
    for (int i = 0; i < 3; i++) { u32 c = fc >> (5 * i) & 31; frgb[i] = (u8)((c * 255 + 15) / 31); }
    // colour (not alpha-only): towards the fog colour by the density; alpha: times (1 - density) - then + fa x density.
    // Opaque polygons: over their own pixels (depth equal), no texture. Translucent ones (they write no depth: the tree
    // tops, the fruit) over what is behind them (depth less or equal), their texture's alpha cutting their shape out.
    glDisable(GL_STENCIL_TEST);
    glEnable(GL_BLEND);
    glDepthMask(GL_FALSE);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glAlphaFunc(GL_GREATER, 0.0f);
    glVertexPointer(4, GL_FLOAT, 0, bPos);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, bCol8);
    glTexCoordPointer(2, GL_FLOAT, 0, bUv);
    for (int pass = 0; pass < (fa ? 2 : 1); pass++) {
        if (pass == 0) {
            glColorMask(alphaOnly ? GL_FALSE : GL_TRUE, alphaOnly ? GL_FALSE : GL_TRUE, alphaOnly ? GL_FALSE : GL_TRUE, GL_TRUE);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
        } else {   // (+ fa x density: the fog's own alpha)
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
            glBlendFuncSeparate(GL_ZERO, GL_ONE, GL_ONE, GL_ONE);
        }
        for (int kind = 0; kind < 2; kind++) {   // 0 opaque, 1 translucent
            if (kind == 0) { glDisable(GL_TEXTURE_2D); glDisable(GL_ALPHA_TEST); glDepthFunc(GL_EQUAL); }
            else { glEnable(GL_TEXTURE_2D); glEnable(GL_ALPHA_TEST); glDepthFunc(DEPTH_LEQUAL); }
            int bn = 0, bi = 0;
            GLuint cur = 0;
            for (int li = 0; li <= n; li++) {
                const G3Polygon *p = li < n ? r->poly[list[li]] : NULL;
                if (p && (p->translucent ? 1 : 0) != kind) continue;
                const GLuint tex = p && kind ? polyTex[li] : 0;
                if (bi && (!p || tex != cur || bn + p->nv > BATCH_V || bi + (p->nv - 2) * 3 > BATCH_V * 3)) {
                    glDrawElements(GL_TRIANGLES, bi, GL_UNSIGNED_SHORT, bIdx);
                    bn = bi = 0;
                }
                if (!p) break;
                int any = 0;
                float zd[8];
                if (p->attr & 0x4000) decal_depth(p, r, zd);
                const int tw = 8 << (p->texparam >> 20 & 7), th = 8 << (p->texparam >> 23 & 7);
                const float su = 1.0f / (16.0f * tw), sv = 1.0f / (16.0f * th);
                for (int i = 0; i < p->nv; i++) {
                    const G3VHot *v = p->hv[0] ? p->hv[i] : NULL;
                    const s32 *pos = v ? v->pos : p->v[i]->pos;
                    s32 z;
                    if (r->wbuffer) z = (pos[3] > 0xffffff ? 0xffffff : pos[3] < 0 ? 0 : pos[3]) >> 9;
                    else {
                        s64 zz = pos[3] ? ((s64)pos[2] << 23) / pos[3] + 0x7fffff : 0;
                        z = (s32)((zz < 0 ? 0 : zz > 0xffffff ? 0xffffff : zz) >> 9);
                    }
                    const int d = fog_density(r, z);
                    any |= d;
                    // the same position as the drawing above (the decals' pull included)
                    const int o = bn + i;
                    bPos[o][0] = (float)pos[0]; bPos[o][1] = (float)pos[1];
                    bPos[o][2] = (p->attr & 0x4000) ? zd[i] : gl_depth((float)pos[2], (float)pos[3]);
                    bPos[o][3] = (float)pos[3];
                    bCol8[o][0] = frgb[0]; bCol8[o][1] = frgb[1]; bCol8[o][2] = frgb[2];
                    bCol8[o][3] = (u8)(pass ? (fa * (u32)d * 255 + 31 * 64) / (31 * 128) : ((u32)d * 255 + 64) / 128);
                    const s16 *tc = v ? v->tex : p->v[i]->tex;
                    bUv[o][0] = (float)tc[0] * su; bUv[o][1] = (float)tc[1] * sv;
                }
                if (!any) continue;   // (not fogged at any corner: nothing to do)
                if (tex != cur) { glBindTexture(GL_TEXTURE_2D, tex); cur = tex; }
                for (int i = 1; i + 1 < p->nv; i++) { bIdx[bi++] = (u16)bn; bIdx[bi++] = (u16)(bn + i); bIdx[bi++] = (u16)(bn + i + 1); }
                bn += p->nv;
            }
        }
    }
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthFunc(DEPTH_LESS);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
}


void g3w_render(const G3RenderState *r, const u8 *img, const u8 *pal, u32 *out) {
    if (!sEnabled || !out) return;
    lazy_init();
    {   // the GPU time probe (vita_gl.c): when the display repeated pictures in the last 300 3D frames, one frame
        // starts its 3D with the GPU idle and waits for the GPU after each pass, so the log says which pass the GPU
        // time goes to. (That frame is late itself; five at most.)
        extern int gVitaGpuProbe;
        extern unsigned gVitaRepeatsTotal;
        static unsigned n, seen, probes;
        if (++n % 300 == 0) {
            unsigned rep = gVitaRepeatsTotal;
            // (off in play: each probe frame is a visible hitch; kGpuProbes > 0 for a diagnostic build)
            enum { kGpuProbes = 0 };
            if (rep != seen && probes < kGpuProbes) { glFinish(); gVitaGpuProbe = 1; probes++; }
            seen = rep;
        }
    }
    uint64_t tSync = host_plat_time_ns();
    gG3FrameTexNs = gG3FrameUploads = 0;
    // Group the polygons by texture once (a hash of texparam/texpal, O(n)): each distinct texture is synced,
    // resolved and bound once per frame, and the opaque polygons are drawn group by group (in the order each
    // texture first appears) - no qsort with a pointer-chasing comparator, no per-polygon cache lookup.
    enum { GH = 16384 };   // > MAX_POLYGONS: the table never fills
    static uint64_t gKey[GH];
    static uint32_t gStamp[GH], sGStamp;
    static int gId[GH];
    static uint64_t grpKey[MAX_POLYGONS];
    static int grpCount[MAX_POLYGONS], grpPos[MAX_POLYGONS];
    static GLuint grpTex[MAX_POLYGONS];
    static uint8_t grpMinA[MAX_POLYGONS];
    static int sPolyGrp[MAX_POLYGONS];
    int ngrp = 0;
    sGStamp++;
    if (!sGStamp) { memset(gStamp, 0, sizeof gStamp); sGStamp = 1; }
    for (int k = 0; k < r->npoly; k++) {
        const G3Polygon *p = r->poly[k];
        if (p->nv < 3) { sPolyGrp[k] = -1; continue; }
        uint64_t key = (p->texparam >> 26 & 7) ? ((uint64_t)p->texparam << 32 | p->texpal) : 0;
        uint32_t h = (uint32_t)(key ^ key >> 29 ^ key >> 47) * 0x9e3779b1u >> 18;
        while (gStamp[h] == sGStamp && gKey[h] != key) h = (h + 1) & (GH - 1);
        if (gStamp[h] != sGStamp) {
            gStamp[h] = sGStamp; gKey[h] = key; gId[h] = ngrp;
            grpKey[ngrp] = key; grpCount[ngrp] = 0; ngrp++;
        }
        int g = gId[h];
        sPolyGrp[k] = g;
        if (!p->translucent && !(p->attr & 0x4000)) grpCount[g]++;   // (depth-equal decals go after: below)
    }
    // lazy texture setup: sync the VRAM ranges of every texture drawn this frame (sets the change flags)
    for (int g = 0; g < ngrp; g++)
        if (grpKey[g]) gpu3d_tex_sync_for((uint32_t)(grpKey[g] >> 32), (uint32_t)grpKey[g]);
    tex_frame_begin(img, pal);   // re-decode only textures whose VRAM changed since last frame
    uint64_t tStart = host_plat_time_ns();
    sStSyncNs += tStart - tSync;
    gG3FrameSyncNs = tStart - tSync;
    sStCalls++;

    // Deferred readback: read back the PREVIOUS frame's FBO into `out` (DS 3D line format) before submitting this
    // frame. By now the GPU has long finished those draws (a whole frame has passed), so glReadPixels does not
    // stall - the ~18ms the CPU used to spend waiting for the GPU is gone. Costs one frame of extra 3D latency.
    extern int gVitaGc;   // GPU compose: the 2D/3D blend samples the colour buffer on the GPU, nothing to read
    if (gVitaGc) {
    } else if (sPrevDraw >= 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, sFbo[sPrevDraw]);
        static u8 rb[VW * VH * 4];
        // (glReadPixels: a GPU transfer into main RAM measured slower here, ~9 ms vs ~4 ms)
        const u8 *rbs = rb;
        glReadPixels(0, 0, VW, VH, GL_RGBA, GL_UNSIGNED_BYTE, rb);
        for (int y = 0; y < VH; y++) {
            const u32 *src = (const u32 *)(rbs + (VH - 1 - y) * VW * 4);
            u32 *dst = out + y * VW;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            // Convert four RGBA pixels at a time. The readback buffer is tightly packed RGBA8;
            // the DS compositor wants 6-bit RGB plus the opaque 5-bit alpha marker.
            const uint32x4_t rgbMask = vdupq_n_u32(0x3f);
            const uint32x4_t alphaMask = vdupq_n_u32(0x1f);
            const uint32x4_t alphaOpaque = vdupq_n_u32(0x80);
            int x = 0;
            for (; x + 4 <= VW; x += 4) {
                uint32x4_t p = vld1q_u32(src + x);
                uint32x4_t red = vandq_u32(vshrq_n_u32(p, 2), rgbMask);
                uint32x4_t green = vandq_u32(vshrq_n_u32(p, 10), rgbMask);
                uint32x4_t blue = vandq_u32(vshrq_n_u32(p, 18), rgbMask);
                uint32x4_t alpha = vorrq_u32(vandq_u32(vshrq_n_u32(p, 27), alphaMask), alphaOpaque);
                uint32x4_t packed = vorrq_u32(red, vorrq_u32(vshlq_n_u32(green, 8),
                    vorrq_u32(vshlq_n_u32(blue, 16), vshlq_n_u32(alpha, 24))));
                vst1q_u32(dst + x, packed);
            }
            for (; x < VW; x++) {
                u32 p = src[x];
                dst[x] = ((p >> 2) & 0x3f) | (((p >> 10) & 0x3f) << 8) | (((p >> 18) & 0x3f) << 16) |
                         ((((p >> 27) & 0x1f) | 0x80u) << 24);
            }
#else
            for (int x = 0; x < VW; x++) {
                u32 p = src[x];
                dst[x] = ((p >> 2) & 0x3f) | (((p >> 10) & 0x3f) << 8) | (((p >> 18) & 0x3f) << 16) |
                         ((((p >> 27) & 0x1f) | 0x80u) << 24);
            }
#endif
        }
    } else {
        for (int i = 0; i < VW * VH; i++) out[i] = 0;   // first frame: no 3D rendered yet
    }

    uint64_t tRead = host_plat_time_ns();
    sStReadNs += tRead - tStart;
    int draw = (sPrevDraw + 1) & 1;   // submit this frame to the other FBO
    glBindFramebuffer(GL_FRAMEBUFFER, sFbo[draw]);
    { extern int gVitaGc; if (gVitaGc) glViewport(0, 0, FBO_W, FBO_H); else glViewport(0, 0, VW, VH); }
    glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glDisable(GL_CULL_FACE);   // polys arrive pre-culled and pre-clipped from the CPU geometry pipeline

    u32 cc = r->clearColor;
    {   // the clear pixels' fog (the clear colour's fog bit), at the clear depth
        u32 ca = r->clearAttrHi & 31, rgb[3] = {cc & 31, cc >> 5 & 31, cc >> 10 & 31};
        if ((r->dispcnt & 0x80) && (cc & 0x8000)) {
            const int d = fog_density(r, (s32)(r->clearDepth & 0x7fff));
            const u32 fc = r->fogColor;
            ca = ((fc >> 16 & 31) * (u32)d + ca * (u32)(128 - d)) >> 7;
            if (!(r->dispcnt & 0x40))
                for (int i = 0; i < 3; i++) rgb[i] = ((fc >> (5 * i) & 31) * (u32)d + rgb[i] * (u32)(128 - d)) >> 7;
        }
        glClearColor(rgb[0] / 31.0f, rgb[1] / 31.0f, rgb[2] / 31.0f, ca / 31.0f);
    }
    depth_spread(r);   // (before the clear: the W-buffer mode's reversed depth clears to 0)
    glClearDepthf(sWdepth ? 0.0f : 1.0f);
    glDepthRangef(sWdepth ? -1.0f : 0.0f, 1.0f);   // (W-buffer: the depth buffer holds z / w itself - above)
    glClearStencil(0xff);   // (no translucent pixel yet: no polygon ID - IDs are 0..63)
    glStencilMask(0xff);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glDisable(GL_STENCIL_TEST);

    glEnable(GL_DEPTH_TEST);
    // Less, as the DS's own test (GBATEK: "less", or "equal" for the decals below): of two polygons at the same depth
    // the first drawn stays - LEQUAL let the later one win, and where float rounding made coplanar depths differ by a
    // hair, which one won changed from frame to frame (fruit on the trees, seaweed, flicker).
    glDepthFunc(DEPTH_LESS);
    // Discard transparent texels so the background shows through, matching the software rasterizer (which does
    // "if (!al) return"): alpha 0 is dropped always, and with DS alpha-test (dispcnt bit 2) anything <= alphaRef.
    // Without this, transparent parts of textured quads (billboards, foliage) fill with the opaque clear colour.
    // (test build) the test only for the draws where it can drop something
    const int arefN = (r->dispcnt & 4) ? r->alphaRef : 0;
    float aref = (float)arefN / 31.0f;
    glAlphaFunc(GL_GREATER, aref);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);

    // Batched clip-space drawing. The CPU transforms verts to DS clip space (pos[]); the GPU does the perspective
    // divide/viewport/depth and the frustum clip (the CPU Sutherland-Hodgman clip is skipped). Because every
    // polygon uses the same identity projection, there is no per-object matrix load, so all polygons batch into
    // one glDrawArrays per run sharing texture+blend - ~2400 draw calls collapse to a handful. Polys arrive
    // pre-culled from the CPU facing test, so GL culling stays off.
    // Indexed batches: each polygon's 3-4 vertices once, colours as bytes, plus a 16-bit fan index list.
    static float bPos[BATCH_V][4], bUv[BATCH_V][2];
    static u8 bCol8[BATCH_V][4];
    static u16 bIdx[BATCH_V * 3];
    static u8 sCol8[64];
    static int col8Init;
    if (!col8Init) { col8Init = 1; for (int c = 0; c < 64; c++) sCol8[c] = (u8)((c * 255 + 31) / 63); }
    static int sFogPoly[MAX_POLYGONS];
    static GLuint sFogTex[MAX_POLYGONS];
    int nFog = 0;
    const int fogOn = (r->dispcnt & 0x80) != 0, fogAlphaOnly = fogOn && (r->dispcnt & 0x40);
    const u32 fogFa = ((r->fogColor >> 16 & 31) * 255u + 15u) / 31u;   // (0..255)
    if (fogAlphaOnly) fog_lut_update(r);
    int bn = 0, bi = 0, haveState = 0, curBlend = -1, curTest = -1, curId = -1, curTexOn = -1;
    GLuint curTex = 0;
    // The arrays are the same every draw: given once (vitaGL marks the vertex program's inputs to be set up again
    // on each glVertexPointer, then re-patched it for every draw)
    glVertexPointer(4, GL_FLOAT, 0, bPos);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, bCol8);
    glTexCoordPointer(2, GL_FLOAT, 0, bUv);
#define GL3D_DRAW() do { \
        uint64_t tg_ = host_plat_time_ns(); glDrawElements(GL_TRIANGLES, bi, GL_UNSIGNED_SHORT, bIdx); \
        sStGlNs += host_plat_time_ns() - tg_; sStDraws++; } while (0)
#define GL3D_FLUSH() do { if (bi) GL3D_DRAW(); bn = bi = 0; } while (0)
    // Render opaque polygons sorted by texture (same texture batches into one draw, cutting GXM texture-bind
    // flushes - the dominant 3D render cost when the scene interleaves many textures). Depth test resolves the
    // opaque image regardless of draw order. Translucent polygons follow in submission order (order matters).
    static int sOrder[MAX_POLYGONS];
    int nOrd = 0;
    for (int g = 0; g < ngrp; g++) { grpPos[g] = nOrd; nOrd += grpCount[g]; }
    // Polygons with the DS "depth equal" test (attr bit 14: decals - ground patterns, shadows) are drawn on top of
    // the surface under them: after every other opaque polygon, in submission order, and pulled towards the camera
    // a little (the DS passes them within +-0x200 of the stored depth; below). Sorted in with the rest and with a plain
    // LEQUAL test, whether a decal won against the coplanar ground changed from frame to frame (flicker).
    int nPlain = 0;
    for (int k = 0; k < r->npoly; k++)
        if (sPolyGrp[k] >= 0 && !r->poly[k]->translucent && !(r->poly[k]->attr & 0x4000)) {
            sOrder[grpPos[sPolyGrp[k]]++] = k;
            nPlain++;
        }
    nOrd = nPlain;
    for (int k = 0; k < r->npoly; k++)
        if (sPolyGrp[k] >= 0 && !r->poly[k]->translucent && (r->poly[k]->attr & 0x4000)) sOrder[nOrd++] = k;
    for (int k = 0; k < r->npoly; k++)
        if (sPolyGrp[k] >= 0 && r->poly[k]->translucent) sOrder[nOrd++] = k;
    // Resolve every texture before drawing anything. A cache miss or refresh uploads a texture, which rebinds
    // GL_TEXTURE_2D; doing that inside the draw loop made the batch still pending for the previous texture draw
    // with the newly uploaded one (wrong textures for a frame whenever a texture was uploaded).
    uint64_t tRes = host_plat_time_ns();
    for (int g = 0; g < ngrp; g++) grpTex[g] = tex_for((uint32_t)(grpKey[g] >> 32), (uint32_t)grpKey[g], &grpMinA[g]);
#ifdef G3_TEXCC_VERIFY
    for (int g = 0; g < ngrp; g++)
        if (grpKey[g]) tex_verify((uint32_t)(grpKey[g] >> 32), (uint32_t)grpKey[g], grpTex[g]);
#endif
    sStResolveNs += host_plat_time_ns() - tRes;
    for (int oi = 0; oi < nOrd; oi++) {
        int k = sOrder[oi];
        const G3Polygon *p = r->poly[k];
        GLuint tex = grpTex[sPolyGrp[k]];
        int blend = p->translucent ? 1 : 0;
        int atest = blend || (int)grpMinA[sPolyGrp[k]] * 31 <= arefN * 255;
        int full = bn + p->nv > BATCH_V || bi + (p->nv - 2) * 3 > BATCH_V * 3;
        // Translucent: drawn over what is there with no depth written (as before the last two builds: with the depth
        // written - the DS's own way for its opaque texels and for attribute bit 11 - the fruit on the trees went in
        // and out behind the tree tops, and the DS's translucent order and depth are not what is drawn here).
        // The DS's translucent polygon ID rule (a translucent pixel is not drawn over one a translucent polygon of
        // the same ID drew - the stencil holds the pixel's ID, 0xff none; gpu3d_raster.c put_pixel) for see-through
        // polygons (polygon alpha below 31: the beach's layers of water, blended once where they overlap, not over
        // and over); not for those translucent only by their texture's format at full alpha (tree tops, fruit): their
        // opaque texels are opaque pixels to the DS, which that rule never stops. (The alpha test runs first: a texel
        // dropped there does not take the pixel.)
        const int id = blend && (p->attr >> 16 & 31) < 31 ? (int)(p->attr >> 24 & 63) : -1;
        // (colour fog: drawn again over the polygon - fog_pass; the alpha-only fog is in its vertex alpha)
        if (fogOn && !fogAlphaOnly && (p->attr & 0x8000) && nFog < MAX_POLYGONS) sFogTex[nFog] = tex, sFogPoly[nFog++] = k;
        if (!haveState || tex != curTex || blend != curBlend || atest != curTest || id != curId || full) {
            GL3D_FLUSH();
            if (atest != curTest) { if (atest) glEnable(GL_ALPHA_TEST); else glDisable(GL_ALPHA_TEST); curTest = atest; }
            // (state changed only when it changes: vitaGL marks its fixed-function shaders dirty on every
            // glEnable / glDisable of GL_TEXTURE_2D - each draw then looked its shaders up and patched them again)
            if (!!tex != curTexOn) { if (tex) glEnable(GL_TEXTURE_2D); else glDisable(GL_TEXTURE_2D); curTexOn = !!tex; }
            if (tex) glBindTexture(GL_TEXTURE_2D, tex);
            if (blend) {
                // colour: the usual mix; alpha: max(polygon, framebuffer), as the DS keeps it (GBATEK) - so an
                // opaque pixel under a translucent polygon stays opaque (the compose reads this alpha)
                if (curBlend != 1) {
                    glEnable(GL_BLEND);
                    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
                    glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
                    glDepthMask(GL_FALSE);
                    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
                }
                if (id != curId) {
                    if (id < 0) glDisable(GL_STENCIL_TEST);
                    else {
                        if (curId < 0) glEnable(GL_STENCIL_TEST);
                        glStencilFunc(GL_NOTEQUAL, id, 0xff);
                    }
                }
            }
            else if (curBlend != 0) { glDisable(GL_BLEND); glDisable(GL_STENCIL_TEST); glDepthMask(GL_TRUE); }
            curTex = tex; curBlend = blend; curId = id; haveState = 1;
        }
        int tw = 8 << (p->texparam >> 20 & 7), th = 8 << (p->texparam >> 23 & 7);
        // No divisions per vertex (the A9's VFP divide is slow and unpipelined), same floats as before:
        // colours come from a table built with the old expression; 1/(16*tw) and 1/(16*th) are exact powers of
        // two, so multiplying is bit-identical to dividing by 16 and then by tw/th; alpha is per polygon.
        const float su = 1.0f / (16.0f * tw), sv = 1.0f / (16.0f * th);
        const u8 a8 = p->translucent ? (u8)(((p->attr >> 16 & 31) * 255 + 15) / 31) : 255;
        const int fogA = fogAlphaOnly && (p->attr & 0x8000);   // (the fog in the vertex alpha: fog_alpha)
        float zd[8];
        if (p->attr & 0x4000) decal_depth(p, r, zd);   // (decals: 0x200 of w nearer - decal_depth)
        for (int i = 0; i < p->nv; i++) {
            const G3VHot *v = p->hv[0] ? p->hv[i] : (const G3VHot *)0;
            G3VHot tmp;
            if (!v) {   // (no lean-vertex pool memory): same fields from the full vertex
                const G3Vertex *f = p->v[i];
                memcpy(tmp.pos, f->pos, sizeof tmp.pos); memcpy(tmp.color, f->color, sizeof tmp.color);
                memcpy(tmp.tex, f->tex, sizeof tmp.tex);
                v = &tmp;
            }
            // DS clip-space position (pos[]=NDC*w); GL does the divide/viewport/depth and clips the frustum.
            // v->color is the 9-bit interpolation value, so >>3 to the displayed 6-bit channel.
            const int o = bn + i;
            bPos[o][0] = (float)v->pos[0]; bPos[o][1] = (float)v->pos[1]; bPos[o][2] = (p->attr & 0x4000) ? zd[i] : gl_depth((float)v->pos[2], (float)v->pos[3]);
            bPos[o][3] = (float)v->pos[3];
            bCol8[o][0] = sCol8[(v->color[0] >> 3) & 63]; bCol8[o][1] = sCol8[(v->color[1] >> 3) & 63];
            bCol8[o][2] = sCol8[(v->color[2] >> 3) & 63]; bCol8[o][3] = fogA ? fog_alpha(r, v->pos, a8, fogFa) : a8;
            bUv[o][0] = (float)v->tex[0] * su;
            bUv[o][1] = (float)v->tex[1] * sv;
        }
        for (int i = 1; i + 1 < p->nv; i++) { bIdx[bi++] = (u16)bn; bIdx[bi++] = (u16)(bn + i); bIdx[bi++] = (u16)(bn + i + 1); }
        bn += p->nv;
    }
    GL3D_FLUSH();
#undef GL3D_FLUSH
    if (nFog) fog_pass(r, sFogPoly, nFog, sFogTex, bPos, bCol8, bUv, bIdx);
#undef GL3D_DRAW

    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDepthMask(GL_TRUE);
    glDisable(GL_STENCIL_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // The draws are now in flight on the GPU; this FBO is read back next frame (no stall), not now.
    sPrevDraw = draw;
    sStSubmitNs += host_plat_time_ns() - tRead;
}

// Enable predicate used by render_init: GPU path on, and the shader compiler reachable (else fall back to the
// software rasterizer rather than crash in vitaGL's runtime shader compile).
int vita_gl3d_available(void) {
    return vita_gl_enabled() && vita_gl_have_shader_compiler();
}
