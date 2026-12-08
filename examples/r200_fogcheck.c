/*
 * r200_fogcheck: one fogged triangle with a known fog factor, its pixel read
 * back from the screen and compared with what OpenGL's linear fog gives.
 *
 * Colour (200, 50, 50), fog colour (0, 0, 255), eye distance 5, linear fog
 * with the factor (end - 5) / (end - start) = 0.25, so the expected pixel is
 * 0.25 * colour + 0.75 * fog colour = (50, 12, 191). Two ranges give that
 * factor: a short one (start 0, end 20/3) and the very wide one OpenCMR2
 * fogs its sky with (end - start = 1e6). Each case is drawn N times per
 * frame for F frames, so the streaming vertex segments fill and rotate.
 *
 * A fog-off reference cell (200, 50, 50) is drawn before the fogged cells,
 * or after them with "reflast"; the last frame is saved to RAM:fogcheck.raw.
 * Exit code 5 when any checked pixel is wrong.
 *
 * usage: r200_fogcheck [draws=N] [frames=F] [reflast]   (defaults 50 and 60)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/minigl.h>
#include <proto/dos.h>
#include <proto/exec.h>
#pragma pack(push, 2)
#include <intuition/intuition.h>
#include <cybergraphx/cybergraphics.h>
#include <proto/cybergraphics.h>
#pragma pack(pop)

struct Library *CyberGfxBase;

static int s_refLast;
static const float s_ranges[2][2] = {
    {0.0f, 20.0f / 3.0f},                       /* short range */
    {(0.25f * 1e6f + 5.0f) - 1e6f, 0.25f * 1e6f + 5.0f}, /* OpenCMR2's sky */
};

static void Pixel(const UBYTE *p, int rgb[3])
{
    unsigned v = p[0] | (unsigned)p[1] << 8;    /* RGB16PC */
    rgb[0] = (int)((v >> 11) & 31) << 3;
    rgb[1] = (int)((v >> 5) & 63) << 2;
    rgb[2] = (int)(v & 31) << 3;
}

int main(int argc, char **argv)
{
    int draws = 50, frames = 60, arg, frame, c, k, bad = 0;
    struct Window *window;
    APTR handle;
    ULONG base = 0, bpr = 0, fmt = 0;
    static const GLfloat fogColour[4] = {0.0f, 0.0f, 1.0f, 1.0f};

    setvbuf(stdout, NULL, _IONBF, 0);
    for (arg = 1; arg < argc; ++arg) {
        if (strncmp(argv[arg], "draws=", 6) == 0) draws = atoi(argv[arg] + 6);
        else if (strncmp(argv[arg], "frames=", 7) == 0) frames = atoi(argv[arg] + 7);
        else if (strcmp(argv[arg], "reflast") == 0) s_refLast = 1;
    }
    CyberGfxBase = OpenLibrary((STRPTR)"cybergraphics.library", 40);
    if (!CyberGfxBase || !MiniGLOpen()) {
        puts("fogcheck: cybergraphics or MiniGL missing");
        return 20;
    }
    mglChooseWindowMode(GL_FALSE);
    mglChoosePixelDepth(16);
    mglChooseNumberOfBuffers(2);
    mglChooseVertexBufferSize(4000);
    if (!mglCreateContext(0, 0, 640, 480)) {
        puts("fogcheck: mglCreateContext failed");
        MiniGLClose();
        return 20;
    }
    mglEnableSync(GL_FALSE);
    mglLockMode(MGL_LOCK_SMART);

    for (frame = 0; frame < frames; ++frame) {
        if (!mglLockDisplay())
            break;
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, 640, 480);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_CULL_FACE);
        glDisable(GL_LIGHTING);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glFrustum(-1.0f, 1.0f, -1.0f, 1.0f, 1.0f, 150.0f);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glEnable(GL_FOG);
        glFogfv(GL_FOG_COLOR, (GLfloat *)fogColour);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        if (!s_refLast) {
        /* fog off, the reference colour: bottom-left cell */
        glDisable(GL_FOG);
        glViewport(0, 0, 320, 240);
        glBegin(GL_TRIANGLES);
        glColor4ub(200, 50, 50, 255);
        glVertex3f(-4.0f, -4.0f, -5.0f);
        glVertex3f(4.0f, -4.0f, -5.0f);
        glVertex3f(0.0f, 4.0f, -5.0f);
        glEnd();
        }
        glEnable(GL_FOG);
        for (c = 0; c < 2; ++c) {
            /* GL counts viewports from the bottom: case c in the top row */
            glViewport(c * 320, 240, 320, 240);
            glFogf(GL_FOG_START, s_ranges[c][0]);
            glFogf(GL_FOG_END, s_ranges[c][1]);
            glBegin(GL_TRIANGLES);
            for (k = 0; k < draws; ++k) {
                glColor4ub(200, 50, 50, 255);
                glVertex3f(-4.0f, -4.0f, -5.0f);
                glVertex3f(4.0f, -4.0f, -5.0f);
                glVertex3f(0.0f, 4.0f, -5.0f);
            }
            glEnd();
        }
        if (s_refLast) {
        /* fog off, the reference colour: bottom-left cell */
        glDisable(GL_FOG);
        glViewport(0, 0, 320, 240);
        glBegin(GL_TRIANGLES);
        glColor4ub(200, 50, 50, 255);
        glVertex3f(-4.0f, -4.0f, -5.0f);
        glVertex3f(4.0f, -4.0f, -5.0f);
        glVertex3f(0.0f, 4.0f, -5.0f);
        glEnd();
        }
        glDisable(GL_FOG);
        glFinish();
        mglSwitchDisplay();
        glFinish();
        mglUnlockDisplay();
        if (frame == 0) {
            window = (struct Window *)mglGetInputWindowHandle();
            handle = window && window->WScreen ?
                LockBitMapTags(window->WScreen->RastPort.BitMap, LBMI_BASEADDRESS, (ULONG)&base,
                               LBMI_BYTESPERROW, (ULONG)&bpr, LBMI_PIXFMT, (ULONG)&fmt, TAG_DONE) : NULL;
            if (handle)
                UnLockBitMap(handle);
            if (!handle || !base || fmt != PIXFMT_RGB16PC) {
                printf("fogcheck: screen not readable (format %lu)\n", fmt);
                break;
            }
            continue;
        }
        /* the triangle's middle in each top-row cell (screen rows from the top) */
        for (c = 0; c < 2; ++c) {
            int rgb[3];
            Pixel((const UBYTE *)base + 130 * bpr + (c * 320 + 160) * 2, rgb);
            if (abs(rgb[0] - 50) > 12 || abs(rgb[1] - 12) > 12 || abs(rgb[2] - 191) > 12) {
                ++bad;
                if (bad <= 12)
                    printf("fogcheck: frame %d %s range: pixel %d,%d,%d (want 50,12,191)\n", frame,
                           c ? "wide" : "short", rgb[0], rgb[1], rgb[2]);
            } else if (frame == 1) {
                printf("fogcheck: frame 1 %s range: pixel %d,%d,%d ok\n", c ? "wide" : "short",
                       rgb[0], rgb[1], rgb[2]);
            }
        }
    }
    if (base) {
        int rgb[3];
        Pixel((const UBYTE *)base + 370 * bpr + 160 * 2, rgb);
        printf("fogcheck: fog off: pixel %d,%d,%d (want 200,50,50)\n", rgb[0], rgb[1], rgb[2]);
        if (abs(rgb[0] - 200) > 12 || abs(rgb[1] - 50) > 12 || abs(rgb[2] - 50) > 12)
            ++bad;
    }
    printf("fogcheck: %d wrong pixels in %d frames (%d draws per case)\n", bad, frames - 1, draws);
    if (base) {   /* the last frame, as an OCMRCAP1 capture */
        unsigned long head[8];
        BPTR file = Open((STRPTR)"RAM:fogcheck.raw", MODE_NEWFILE);
        head[0] = 0x4f434d52UL; head[1] = 0x43415031UL;
        head[2] = 640; head[3] = 480; head[4] = bpr; head[5] = fmt; head[6] = 1; head[7] = 0;
        if (file) {
            Write(file, head, sizeof(head));
            Write(file, (APTR)base, (LONG)(bpr * 480));
            Close(file);
        }
    }
    mglDeleteContext();
    MiniGLClose();
    CloseLibrary(CyberGfxBase);
    return bad ? 5 : 0;
}
