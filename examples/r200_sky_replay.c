/*
 * r200_sky_replay: replays the sky batches OpenCMR2 recorded (RAM:sky.dump,
 * see its renderer's SkyRec*) under many camera rotations and checks the
 * card's clipping against the near plane.
 *
 * Every pose draws each batch flat white in a cell of its own, twice:
 *   cells 0-7   (top half)     the stack/card clips
 *   cells 8-15  (bottom half)  clipped on the CPU at the near plane first
 * The frame is copied from the screen and the two cells of a batch compared;
 * a pose where their coverage differs is logged, and the first few are saved
 * as RAM:replay<n>.raw (OpenCMR2 capture format, capture_decode.py reads it).
 *
 * usage: r200_sky_replay [dump] [quick] [notex] [nofog]
 *   dump   default RAM:sky.dump
 *   quick  120 poses (yaw step 15, pitch -20..20, no roll) instead of 1944
 *   notex  white instead of the coordinate texture
 *   nofog  fog off for every batch
 *   frustum the top cells clip at the near plane on the CPU (the card clips
 *           the screen edges), the bottom cells clip at all six planes of
 *           the view volume on the CPU (the card clips nothing)
 *   repeat  no sweep: the whole sky as OpenCMR2 draws it (recorded colours,
 *           blending and fog, one fullscreen view, near plane clipped on the
 *           CPU) at one pose for 300 frames; a frame that differs from the
 *           first is logged and the first two are saved
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <proto/minigl.h>
/* AmigaOS structures are 2-byte packed; PPC code must read them that way */
#pragma pack(push, 2)
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/cybergraphics.h>
#include <cybergraphx/cybergraphics.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#pragma pack(pop)
#include <powerpc/powerpc.h>
#include <powerpc/powerpc_protos.h>
extern struct Library *PowerPCBase;

struct Library *CyberGfxBase;

#define HEADER_WORDS 34
#define MAX_BATCHES 8
#define CELL_W 160
#define CELL_H 120
#define MISMATCH_LIMIT 60

typedef struct {
    unsigned long count;
    float proj[16];
    unsigned long fog, fogColour;
    float fogStart, fogEnd;
    float *xyz;          /* count * 3 */
    float *uv;           /* count * 2, texture unit 0 */
    unsigned long *rgba; /* count, recorded colour */
    unsigned long blend, src, dst;
} Batch;

static Batch s_batches[MAX_BATCHES];
static int s_batchCount;
static int s_quick, s_noTexture, s_noFog, s_frustum, s_repeat, s_repeatFrames = 300, s_pad, s_toggle, s_cells;

static float WordFloat(unsigned long w)
{
    float f;
    memcpy(&f, &w, 4);
    return f;
}

static int LoadDump(const char *path)
{
    FILE *file = fopen(path, "rb");
    unsigned long head[3], h[HEADER_WORDS], v[8];
    int b, i, total;
    if (file == NULL || fread(head, sizeof(head), 1, file) != 1 ||
        head[0] != 0x4f434d52UL || head[1] != 0x534b5931UL) {
        printf("replay: %s is not a sky dump\n", path);
        if (file) fclose(file);
        return 0;
    }
    total = (int)head[2];
    for (b = 0; b < total; ++b) {
        Batch *dst = b < MAX_BATCHES ? &s_batches[b] : NULL;
        if (fread(h, sizeof(h), 1, file) != 1)
            break;
        if (dst != NULL) {
            dst->count = h[0];
            for (i = 0; i < 16; ++i)
                dst->proj[i] = WordFloat(h[1 + i]);
            dst->fog = h[25];
            dst->fogColour = h[26];
            dst->fogStart = WordFloat(h[27]);
            dst->fogEnd = WordFloat(h[28]);
            dst->blend = h[19];
            dst->src = h[20];
            dst->dst = h[21];
            dst->xyz = (float *)malloc(sizeof(float) * 3 * (dst->count ? dst->count : 1));
            dst->uv = (float *)malloc(sizeof(float) * 2 * (dst->count ? dst->count : 1));
            dst->rgba = (unsigned long *)malloc(sizeof(unsigned long) * (dst->count ? dst->count : 1));
        }
        for (i = 0; i < (int)h[0]; ++i) {
            if (fread(v, sizeof(v), 1, file) != 1)
                break;
            if (dst != NULL) {
                dst->xyz[i * 3] = WordFloat(v[0]);
                dst->xyz[i * 3 + 1] = WordFloat(v[1]);
                dst->xyz[i * 3 + 2] = WordFloat(v[2]);
                dst->uv[i * 2] = WordFloat(v[3]);
                dst->uv[i * 2 + 1] = WordFloat(v[4]);
                dst->rgba[i] = v[7];
            }
        }
    }
    fclose(file);
    s_batchCount = total < MAX_BATCHES ? total : MAX_BATCHES;
    printf("replay: %d batches (%d used)\n", total, s_batchCount);
    for (b = 0; b < s_batchCount; ++b)
        printf("replay: batch %d: %lu vertices, fog %lu\n", b, s_batches[b].count, s_batches[b].fog);
    return s_batchCount > 0;
}

static void Rotation(float yaw, float pitch, float roll, float m[9])
{
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch), cr = cosf(roll), sr = sinf(roll);
    /* R = Rz(roll) * Rx(pitch) * Ry(yaw), row-major, applied as R * v */
    m[0] = cr * cy - sr * sp * sy;  m[1] = -sr * cp;  m[2] = cr * sy + sr * sp * cy;
    m[3] = sr * cy + cr * sp * sy;  m[4] = cr * cp;   m[5] = sr * sy - cr * sp * cy;
    m[6] = -cp * sy;                m[7] = sp;        m[8] = cp * cy;
}

typedef struct { float e[3]; float t[2]; float c[4]; float d; } ClipVert;   /* eye, uv, colour, near distance */

static int s_useColour;

static void Emit(const ClipVert *v)
{
    if (s_useColour)
        glColor4ub((GLubyte)(v->c[0] + 0.5f), (GLubyte)(v->c[1] + 0.5f), (GLubyte)(v->c[2] + 0.5f),
                   (GLubyte)(v->c[3] + 0.5f));
    glTexCoord2f(v->t[0], v->t[1]);
    glVertex3f(v->e[0], v->e[1], v->e[2]);
}

/* Clips the polygon in[n] to plane . (x, y, z, 1) >= margin (plane given on
 * eye coordinates); returns the new count. */
static int ClipPolygon(const ClipVert *in, int n, const float plane[4], float margin, ClipVert *out)
{
    int k, m = 0;
    float d[12];
    for (k = 0; k < n; ++k)
        d[k] = plane[0] * in[k].e[0] + plane[1] * in[k].e[1] + plane[2] * in[k].e[2] + plane[3];
    for (k = 0; k < n; ++k) {
        int next = k + 1 == n ? 0 : k + 1, j;
        int kIn = d[k] >= margin, nIn = d[next] >= margin;
        if (kIn)
            out[m++] = in[k];
        if (kIn != nIn) {
            float t = (margin - d[k]) / (d[next] - d[k]);
            for (j = 0; j < 3; ++j)
                out[m].e[j] = in[k].e[j] + (in[next].e[j] - in[k].e[j]) * t;
            for (j = 0; j < 2; ++j)
                out[m].t[j] = in[k].t[j] + (in[next].t[j] - in[k].t[j]) * t;
            for (j = 0; j < 4; ++j)
                out[m].c[j] = in[k].c[j] + (in[next].c[j] - in[k].c[j]) * t;
            ++m;
        }
    }
    return m;
}

static void DrawBatch(const Batch *b, const float *r, int cpuClip)
{
    unsigned long i;
    int k;
    glMatrixMode(GL_PROJECTION);
    glLoadMatrixf(b->proj);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    if (b->fog && !s_noFog) {
        GLfloat colour[4];
        colour[0] = ((b->fogColour >> 16) & 255) / 255.0f;
        colour[1] = ((b->fogColour >> 8) & 255) / 255.0f;
        colour[2] = (b->fogColour & 255) / 255.0f;
        colour[3] = 1.0f;
        glEnable(GL_FOG);
        glFogfv(GL_FOG_COLOR, colour);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogf(GL_FOG_START, b->fogStart);
        glFogf(GL_FOG_END, b->fogEnd);
    } else {
        glDisable(GL_FOG);
    }
    if (!s_useColour)
        glColor4ub(255, 255, 255, 255);
    glBegin(GL_TRIANGLES);
    for (i = 0; i + 3 <= b->count; i += 3) {
        ClipVert in[3], out[4];
        int n = 0;
        for (k = 0; k < 3; ++k) {
            const float *v = &b->xyz[(i + k) * 3];
            const float *p = b->proj;
            in[k].e[0] = r[0] * v[0] + r[1] * v[1] + r[2] * v[2];
            in[k].e[1] = r[3] * v[0] + r[4] * v[1] + r[5] * v[2];
            in[k].e[2] = r[6] * v[0] + r[7] * v[1] + r[8] * v[2];
            in[k].t[0] = b->uv[(i + k) * 2];
            in[k].t[1] = b->uv[(i + k) * 2 + 1];
            in[k].c[0] = (float)((b->rgba[i + k] >> 24) & 255);
            in[k].c[1] = (float)((b->rgba[i + k] >> 16) & 255);
            in[k].c[2] = (float)((b->rgba[i + k] >> 8) & 255);
            in[k].c[3] = (float)(b->rgba[i + k] & 255);
            /* clip z + clip w: >= 0 in front of the near plane */
            in[k].d = (p[2] + p[3]) * in[k].e[0] + (p[6] + p[7]) * in[k].e[1] +
                      (p[10] + p[11]) * in[k].e[2] + (p[14] + p[15]);
        }
        if (!cpuClip) {
            for (k = 0; k < 3; ++k)
                Emit(&in[k]);
            continue;
        }
        if (cpuClip == 2) {
            /* all six planes: clip x/y/z against +-w, from the GL projection rows */
            const float *p = b->proj;
            const float planes[6][4] = {
                {p[2] + p[3], p[6] + p[7], p[10] + p[11], p[14] + p[15]},     /* near  z + w */
                {p[3] - p[2], p[7] - p[6], p[11] - p[10], p[15] - p[14]},     /* far   w - z */
                {p[0] + p[3], p[4] + p[7], p[8] + p[11], p[12] + p[15]},      /* left  x + w */
                {p[3] - p[0], p[7] - p[4], p[11] - p[8], p[15] - p[12]},      /* right w - x */
                {p[1] + p[3], p[5] + p[7], p[9] + p[11], p[13] + p[15]},      /* bottom y + w */
                {p[3] - p[1], p[7] - p[5], p[11] - p[9], p[15] - p[13]},      /* top   w - y */
            };
            ClipVert a[12], c[12];
            int m = 3, pl;
            for (k = 0; k < 3; ++k)
                a[k] = in[k];
            for (pl = 0; pl < 6 && m > 0; ++pl) {
                m = ClipPolygon(a, m, planes[pl], 1e-3f, c);
                memcpy(a, c, sizeof(ClipVert) * (size_t)m);
            }
            for (k = 1; k + 1 < m; ++k) {
                Emit(&a[0]);
                Emit(&a[k]);
                Emit(&a[k + 1]);
            }
            continue;
        }
        for (k = 0; k < 3; ++k) {
            const ClipVert *a = &in[k], *c = &in[(k + 1) % 3];
            const float margin = 1e-3f;
            int aIn = a->d >= margin, cIn = c->d >= margin;
            if (aIn)
                out[n++] = *a;
            if (aIn != cIn) {
                float t = (margin - a->d) / (c->d - a->d);
                int j;
                for (j = 0; j < 3; ++j)
                    out[n].e[j] = a->e[j] + (c->e[j] - a->e[j]) * t;
                for (j = 0; j < 2; ++j)
                    out[n].t[j] = a->t[j] + (c->t[j] - a->t[j]) * t;
                for (j = 0; j < 4; ++j)
                    out[n].c[j] = a->c[j] + (c->c[j] - a->c[j]) * t;
                out[n].d = margin;
                ++n;
            }
        }
        for (k = 1; k + 1 < n; ++k) {
            Emit(&out[0]);
            Emit(&out[k]);
            Emit(&out[k + 1]);
        }
    }
    glEnd();
}

/* The card does not keep primitives inside the viewport (guard band), so a
 * scissor keeps each cell to itself. */
static void CellViewport(int cell)
{
    int col = cell % 4, row = cell / 4;
    glViewport(col * CELL_W, 480 - (row + 1) * CELL_H, CELL_W, CELL_H);
    glScissor(col * CELL_W, 480 - (row + 1) * CELL_H, CELL_W, CELL_H);
    glEnable(GL_SCISSOR_TEST);
}

/* RGB16PC pixel to 8-bit RGB */
static void Pixel(const UBYTE *p, int rgb[3])
{
    unsigned v = p[0] | (unsigned)p[1] << 8;
    rgb[0] = (int)((v >> 11) & 31) << 3;
    rgb[1] = (int)((v >> 5) & 63) << 2;
    rgb[2] = (int)(v & 31) << 3;
}

static void SaveFrame(int n, const UBYTE *pixels, ULONG bpr, ULONG fmt)
{
    char name[32];
    unsigned long head[8];
    BPTR file;
    sprintf(name, "RAM:replay%d.raw", n);
    head[0] = 0x4f434d52UL; head[1] = 0x43415031UL;   /* "OCMRCAP1" */
    head[2] = 640; head[3] = 480; head[4] = bpr; head[5] = fmt; head[6] = 1; head[7] = 0;
    file = Open((STRPTR)name, MODE_NEWFILE);
    if (file) {
        Write(file, head, sizeof(head));
        Write(file, (APTR)pixels, (LONG)(bpr * 480));
        Close(file);
    }
}

int main(int argc, char **argv)
{
    const char *path = "RAM:sky.dump";
    int arg;
    struct Window *window;
    APTR handle;
    ULONG base = 0, bpr = 0, fmt = 0;
    UBYTE *frame = NULL;
    int yawStep, pitchStep, rollStep, b, saved = 0, poses = 0, bad = 0;
    GLuint texture = 0;
    static GLubyte texels[64 * 64 * 4];

    setvbuf(stdout, NULL, _IONBF, 0);
    for (arg = 1; arg < argc; ++arg) {
        if (strcmp(argv[arg], "quick") == 0) s_quick = 1;
        else if (strcmp(argv[arg], "notex") == 0) s_noTexture = 1;
        else if (strcmp(argv[arg], "nofog") == 0) s_noFog = 1;
        else if (strcmp(argv[arg], "frustum") == 0) s_frustum = 1;
        else if (strcmp(argv[arg], "repeat") == 0) s_repeat = 1;
        else if (strncmp(argv[arg], "frames=", 7) == 0) s_repeatFrames = atoi(argv[arg] + 7);
        else if (strncmp(argv[arg], "pad=", 4) == 0) s_pad = atoi(argv[arg] + 4);
        else if (strncmp(argv[arg], "toggle=", 7) == 0) s_toggle = atoi(argv[arg] + 7);
        else if (strcmp(argv[arg], "cells") == 0) s_cells = 1;
        else path = argv[arg];
    }
    printf("replay: %s%s%s%s%s\n", path, s_quick ? " quick" : "", s_noTexture ? " notex" : "",
           s_noFog ? " nofog" : "", s_frustum ? " frustum" : "");
    if (!LoadDump(path))
        return 20;
    CyberGfxBase = OpenLibrary((STRPTR)"cybergraphics.library", 40);
    if (!CyberGfxBase || !MiniGLOpen()) {
        puts("replay: cybergraphics or MiniGL missing");
        return 20;
    }
    mglChooseWindowMode(GL_FALSE);
    mglChoosePixelDepth(16);
    mglChooseNumberOfBuffers(2);
    mglChooseVertexBufferSize(4000);
    if (!mglCreateContext(0, 0, 640, 480)) {
        puts("replay: mglCreateContext failed");
        MiniGLClose();
        return 20;
    }
    mglEnableSync(GL_FALSE);
    mglLockMode(MGL_LOCK_SMART);
    /* A texture whose colour is its own coordinate: red u, green v. */
    {
        int x, y;
        for (y = 0; y < 64; ++y)
            for (x = 0; x < 64; ++x) {
                GLubyte *t = &texels[(y * 64 + x) * 4];
                t[0] = (GLubyte)(x * 4);
                t[1] = (GLubyte)(y * 4);
                t[2] = 128;
                t[3] = 255;
            }
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    }
    /* The display opens with the first locked frame. */
    if (!mglLockDisplay()) {
        puts("replay: mglLockDisplay failed");
        goto done;
    }
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    mglSwitchDisplay();
    mglUnlockDisplay();
    window = (struct Window *)mglGetInputWindowHandle();
    handle = window && window->WScreen ?
        LockBitMapTags(window->WScreen->RastPort.BitMap, LBMI_BASEADDRESS, (ULONG)&base,
                       LBMI_BYTESPERROW, (ULONG)&bpr, LBMI_PIXFMT, (ULONG)&fmt, TAG_DONE) : NULL;
    if (handle)
        UnLockBitMap(handle);
    frame = (UBYTE *)AllocVec(bpr * 480 + 32, MEMF_PUBLIC);
    if (!handle || !base || bpr < 1280 || fmt != PIXFMT_RGB16PC || !frame) {
        printf("replay: screen not readable (window %08lx, base %08lx, %lu bytes a row, format %lu)\n",
               (ULONG)window, base, bpr, fmt);
        goto done;
    }

    if (s_repeat) {
        unsigned long reference = 0, sum;
        int frameNo, differ = 0;
        float r[9];
        s_useColour = 1;
        Rotation(0.0f, 0.0f, 0.0f, r);
        for (frameNo = 0; frameNo < s_repeatFrames; ++frameNo) {
            int x, y;
            if (!mglLockDisplay())
                break;
            glDisable(GL_SCISSOR_TEST);
            glViewport(0, 0, 640, 480);
            glClearColor(0.55f, 0.59f, 0.57f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glDisable(GL_ALPHA_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_LIGHTING);
            if (s_noTexture)
                glDisable(GL_TEXTURE_2D);
            else
                glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            for (b = 0; b < s_batchCount; ++b) {
                const Batch *bt = &s_batches[b];
                if (bt->blend) {
                    glEnable(GL_BLEND);
                    glBlendFunc((GLenum)bt->src, (GLenum)bt->dst);   /* recorded as GL enums */
                } else {
                    glDisable(GL_BLEND);
                }
                if (s_cells) {
                    /* one cell per batch, top two rows (the checksummed half) */
                    glViewport((b % 4) * 160, 480 - (b / 4 + 1) * 120, 160, 120);
                    glScissor((b % 4) * 160, 480 - (b / 4 + 1) * 120, 160, 120);
                    glEnable(GL_SCISSOR_TEST);
                }
                DrawBatch(bt, r, 1);
            }
            glDisable(GL_SCISSOR_TEST);
            /* extra fogged work, drawn in the bottom half (not checksummed) */
            if (s_pad > 0 || s_toggle > 0) {
                int k;
                glViewport(0, 0, 64, 64);
                glScissor(0, 0, 64, 64);
                glEnable(GL_SCISSOR_TEST);
                glDisable(GL_BLEND);
                glMatrixMode(GL_PROJECTION);
                glLoadIdentity();
                glFrustum(-1.0f, 1.0f, -1.0f, 1.0f, 1.0f, 150.0f);
                glMatrixMode(GL_MODELVIEW);
                glLoadIdentity();
                for (k = 0; k < s_toggle; ++k) {
                    glDisable(GL_FOG);
                    glEnable(GL_FOG);
                    glFogf(GL_FOG_START, 10.0f + (float)(k & 1));
                }
                glEnable(GL_FOG);
                glFogi(GL_FOG_MODE, GL_LINEAR);
                glFogf(GL_FOG_START, 1.0f);
                glFogf(GL_FOG_END, 100.0f);
                if (s_pad > 0) {
                    glBegin(GL_TRIANGLES);
                    for (k = 0; k < s_pad; ++k) {
                        glColor4ub(200, 50, 50, 255);
                        glVertex3f(-1.0f, -1.0f, -5.0f);
                        glVertex3f(1.0f, -1.0f, -5.0f);
                        glVertex3f(0.0f, 1.0f, -5.0f);
                    }
                    glEnd();
                }
                glDisable(GL_FOG);
                glDisable(GL_SCISSOR_TEST);
            }
            glFinish();
            mglSwitchDisplay();
            glFinish();
            mglUnlockDisplay();
            CopyMem((APTR)base, frame, bpr * 480);
            SetCache(CACHE_DCACHEINV, frame, bpr * 480);
            sum = 0;
            for (y = 0; y < 240; ++y)
                for (x = 0; x < 1280; x += 4)
                    sum = sum * 31UL + *(ULONG *)(frame + y * bpr + x);
            /* frame 0 can be copied before its present blit lands */
            if (frameNo < 2) {
                continue;
            } else if (frameNo == 2) {
                reference = sum;
                SaveFrame(saved++, frame, bpr, fmt);
            } else if (sum != reference) {
                ++differ;
                if (differ <= 20)
                    printf("replay: frame %d differs from frame 2%s\n", frameNo, saved < 3 ? ", saved" : "");
                if (saved < 3)
                    SaveFrame(saved++, frame, bpr, fmt);
            }
        }
        printf("replay: repeat: %d of %d frames differ from frame 2\n", differ, frameNo - 3);
        goto done;
    }
    for (rollStep = s_quick ? 0 : -1; rollStep <= (s_quick ? 0 : 1); ++rollStep)
    for (pitchStep = s_quick ? -2 : -4; pitchStep <= (s_quick ? 2 : 4); ++pitchStep)
    for (yawStep = 0; yawStep < 72; yawStep += s_quick ? 3 : 1) {
        float r[9];
        int cell;
        Rotation(yawStep * 5.0f * 3.14159265f / 180.0f, pitchStep * 10.0f * 3.14159265f / 180.0f,
                 rollStep * 15.0f * 3.14159265f / 180.0f, r);
        if (!mglLockDisplay())
            break;
        glViewport(0, 0, 640, 480);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_BLEND);
        glDisable(GL_ALPHA_TEST);
        if (s_noTexture)
            glDisable(GL_TEXTURE_2D);
        else
            glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glDisable(GL_CULL_FACE);
        glDisable(GL_LIGHTING);
        for (b = 0; b < s_batchCount; ++b) {
            CellViewport(b);
            DrawBatch(&s_batches[b], r, s_frustum ? 1 : 0);
            CellViewport(8 + b);
            DrawBatch(&s_batches[b], r, s_frustum ? 2 : 1);
        }
        glFinish();
        mglSwitchDisplay();
        glFinish();
        mglUnlockDisplay();
        CopyMem((APTR)base, frame, bpr * 480);
        SetCache(CACHE_DCACHEINV, frame, bpr * 480);
        ++poses;
        for (b = 0; b < s_batchCount; ++b) {
            int x, y, mismatch = 0, hwLit = 0, cpuLit = 0;
            for (y = 0; y < CELL_H; ++y)
                for (x = 0; x < CELL_W; ++x) {
                    const UBYTE *hw = frame + ((b / 4) * CELL_H + y) * bpr + ((b % 4) * CELL_W + x) * 2;
                    const UBYTE *cpu = frame + ((2 + b / 4) * CELL_H + y) * bpr + ((b % 4) * CELL_W + x) * 2;
                    int h[3], c[3], diff;
                    Pixel(hw, h);
                    Pixel(cpu, c);
                    hwLit += h[0] + h[1] + h[2] > 24;
                    cpuLit += c[0] + c[1] + c[2] > 24;
                    diff = abs(h[0] - c[0]) + abs(h[1] - c[1]) + abs(h[2] - c[2]);
                    mismatch += diff > 48;
                }
            if (mismatch > MISMATCH_LIMIT) {
                ++bad;
                printf("replay: MISMATCH yaw %d pitch %d roll %d batch %d: %d pixels differ (card %d lit, cpu %d lit)%s\n",
                       yawStep * 5, pitchStep * 10, rollStep * 15, b, mismatch, hwLit, cpuLit,
                       saved < 4 ? ", frame saved" : "");
                if (saved < 4)
                    SaveFrame(saved++, frame, bpr, fmt);
            }
        }
        cell = 0;
        (void)cell;
    }
    printf("replay: %d poses, %d mismatching batch cells\n", poses, bad);
done:
    if (frame)
        FreeVec(frame);
    mglDeleteContext();
    MiniGLClose();
    CloseLibrary(CyberGfxBase);
    return 0;
}
