/*
 * r200_wclip_test: triangles that reach behind the eye (eye-space z > 0, so
 * clip-space w < 0), drawn the way OpenCMR2 draws its sky dome: vertices in
 * eye space, modelview identity, perspective near 1 / far 150, depth test
 * off, colour per vertex.
 *
 * The screen holds a grid of small viewports. Each column is one triangle;
 * the rows draw it
 *   1  fog off, clipped by the stack/card
 *   2  fog on (linear, a range so wide the factor is constant, as OpenCMR2
 *      fogs its sky), clipped by the stack/card
 *   3  fog on, clipped on the CPU at the near plane first (the reference)
 * Every cell of a column must show the same shape; row 1 and 2 colours may
 * differ only by the fog tint.
 *
 * usage: r200_wclip_test [seconds]   (default 30; the picture stays still)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/minigl.h>
#include <proto/dos.h>

#define NEAR_PLANE 1.0f
#define FAR_PLANE 150.0f
#define COLUMNS 6
#define CELL_W 104
#define CELL_H 104

typedef struct { float x, y, z; } Vec;

/* One triangle per column: corners in eye space (GL: -z is in front). */
static const Vec s_cases[COLUMNS][3] = {
    /* one corner in front, two far behind (a dome strip seen from inside) */
    {{0.0f, -20.0f, -60.0f}, {-80.0f, 10.0f, 40.0f}, {80.0f, 10.0f, 40.0f}},
    /* two in front, one behind */
    {{-40.0f, -10.0f, -60.0f}, {40.0f, -10.0f, -60.0f}, {0.0f, 30.0f, 50.0f}},
    /* one in front, two behind, lopsided */
    {{20.0f, 25.0f, -70.0f}, {-90.0f, -5.0f, 20.0f}, {30.0f, -40.0f, 80.0f}},
    /* sky-sized: 87 units around the eye */
    {{0.0f, 40.0f, -77.0f}, {-75.0f, 40.0f, 30.0f}, {75.0f, 40.0f, 30.0f}},
    /* nearly edge-on to the eye plane */
    {{-60.0f, 20.0f, -5.0f}, {60.0f, 20.0f, -5.0f}, {0.0f, -30.0f, 6.0f}},
    /* all in front (control) */
    {{-30.0f, -20.0f, -60.0f}, {30.0f, -20.0f, -60.0f}, {0.0f, 25.0f, -60.0f}},
};

static const GLubyte s_colours[3][4] = {
    {255, 60, 60, 255}, {60, 255, 60, 255}, {60, 120, 255, 255}
};

typedef struct { Vec p; float c[4]; } ClipVert;

/* Sutherland-Hodgman against z <= -near (eye space). Returns the count. */
static int ClipNear(const ClipVert *in, int n, ClipVert *out)
{
    const float plane = -NEAR_PLANE * 1.001f;
    int i, k = 0;
    for (i = 0; i < n; ++i) {
        const ClipVert *a = &in[i], *b = &in[(i + 1) % n];
        int aIn = a->p.z <= plane, bIn = b->p.z <= plane;
        if (aIn)
            out[k++] = *a;
        if (aIn != bIn) {
            float t = (plane - a->p.z) / (b->p.z - a->p.z);
            int c;
            out[k].p.x = a->p.x + (b->p.x - a->p.x) * t;
            out[k].p.y = a->p.y + (b->p.y - a->p.y) * t;
            out[k].p.z = plane;
            for (c = 0; c < 4; ++c)
                out[k].c[c] = a->c[c] + (b->c[c] - a->c[c]) * t;
            ++k;
        }
    }
    return k;
}

static void DrawCase(int column, int cpuClip)
{
    ClipVert in[3], out[6];
    int i, n;
    for (i = 0; i < 3; ++i) {
        in[i].p = s_cases[column][i];
        in[i].c[0] = s_colours[i][0];
        in[i].c[1] = s_colours[i][1];
        in[i].c[2] = s_colours[i][2];
        in[i].c[3] = s_colours[i][3];
    }
    glBegin(GL_TRIANGLES);
    if (!cpuClip) {
        for (i = 0; i < 3; ++i) {
            glColor4ub(s_colours[i][0], s_colours[i][1], s_colours[i][2], s_colours[i][3]);
            glVertex3f(in[i].p.x, in[i].p.y, in[i].p.z);
        }
    } else {
        n = ClipNear(in, 3, out);
        for (i = 1; i + 1 < n; ++i) {
            int corner[3] = {0, i, i + 1}, k;
            for (k = 0; k < 3; ++k) {
                const ClipVert *v = &out[corner[k]];
                glColor4ub((GLubyte)(v->c[0] + 0.5f), (GLubyte)(v->c[1] + 0.5f), (GLubyte)(v->c[2] + 0.5f),
                           (GLubyte)(v->c[3] + 0.5f));
                glVertex3f(v->p.x, v->p.y, v->p.z);
            }
        }
    }
    glEnd();
}

static void SetFog(int on)
{
    if (!on) {
        glDisable(GL_FOG);
        return;
    }
    {
        /* OpenCMR2's backdrop fog: alpha 0x67 of 255 kept, fog colour 8c9691 */
        static const GLfloat colour[4] = {0x8c / 255.0f, 0x96 / 255.0f, 0x91 / 255.0f, 1.0f};
        const float end = 103.0f * (1000000.0f / 255.0f);
        glEnable(GL_FOG);
        glFogfv(GL_FOG_COLOR, (GLfloat *)colour);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogf(GL_FOG_START, end - 1000000.0f);
        glFogf(GL_FOG_END, end);
    }
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 30;
    int row, column, frame;
    GLenum error;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!MiniGLOpen()) {
        puts("wclip: MiniGLOpen failed");
        return 20;
    }
    mglChooseWindowMode(GL_FALSE);
    mglChoosePixelDepth(16);
    mglChooseNumberOfBuffers(2);
    mglChooseVertexBufferSize(1000);
    if (!mglCreateContext(0, 0, 640, 480)) {
        puts("wclip: mglCreateContext failed");
        MiniGLClose();
        return 20;
    }
    mglEnableSync(GL_FALSE);
    mglLockMode(MGL_LOCK_SMART);

    for (frame = 0; frame < seconds * 10; ++frame) {
        if (!mglLockDisplay())
            break;
        glViewport(0, 0, 640, 480);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_BLEND);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_CULL_FACE);
        glDisable(GL_LIGHTING);
        glShadeModel(GL_SMOOTH);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glFrustum(-NEAR_PLANE, NEAR_PLANE, -NEAR_PLANE, NEAR_PLANE, NEAR_PLANE, FAR_PLANE);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        for (row = 0; row < 3; ++row) {
            SetFog(row >= 1);
            for (column = 0; column < COLUMNS; ++column) {
                /* GL viewports count from the bottom; row 0 is the top row */
                glViewport(4 + column * (CELL_W + 2), 480 - 40 - (row + 1) * (CELL_H + 30), CELL_W, CELL_H);
                DrawCase(column, row == 2);
            }
        }
        SetFog(0);
        glFinish();
        mglSwitchDisplay();
        mglUnlockDisplay();
        if (frame == 0) {
            error = glGetError();
            printf("wclip: first frame drawn, GL error 0x%04lx\n", (unsigned long)error);
        }
        Delay(5);
    }
    mglDeleteContext();
    MiniGLClose();
    puts("wclip: done");
    return 0;
}
