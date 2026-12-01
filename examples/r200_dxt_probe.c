/* GL_MGL_texture_compression_s3tc check: does the R200 show S3TC blocks
 * uploaded with glTexImage2D as the S3TC definition decodes them?
 *
 * usage: r200_dxt_probe <1|5> [size] [seconds]
 *
 *   1|5     - GL_COMPRESSED_RGBA_S3TC_DXT1_EXT or ..._DXT5_EXT.
 *   size    - image width and height, a power of two from 16 to 512
 *             (default 64).
 *   seconds - how long the frame is held for a screenshot (default 15).
 *
 * The blocks come from integer formulas, which tools/dxt_probe_expect.py
 * repeats and decodes: it writes the picture this program must show (the
 * image magnified into a square at 64,64 over a magenta screen, blended by
 * its alpha) and compares a screenshot with it. The PPC frontend stubs
 * glReadPixels, so the screenshot is the check. The blocks cover both DXT1
 * colour modes and, for DXT5, both endpoint orders of the colour block and
 * both alpha modes.
 */

#include <dos/dos.h>
#include <proto/dos.h>
#include <proto/minigl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void PutLE16(UBYTE *out, ULONG value)
{
    out[0] = (UBYTE)(value & 0xffUL);
    out[1] = (UBYTE)(value >> 8);
}

/* The colour block of image block (bx, by). DXT1 picks its mode by the
 * endpoint order: odd bx+by is four colours, even is three colours and a
 * transparent one. DXT5 has four colours either way. */
static void ColourBlock(UBYTE *out, ULONG bx, ULONG by, int dxt1)
{
    ULONG c0 = (((bx * 5UL + 3UL) & 31UL) << 11) |
               (((by * 7UL + 1UL) & 63UL) << 5) |
               ((bx + by * 3UL) & 31UL);
    ULONG c1 = c0 ^ 0x5a5aUL;
    ULONG indices = 0, px, py;

    if (dxt1) {
        int fourColours = ((bx + by) & 1UL) != 0;
        if (fourColours != (c0 > c1)) {
            ULONG swap = c0;
            c0 = c1;
            c1 = swap;
        }
    }
    for (py = 0; py < 4UL; ++py)
        for (px = 0; px < 4UL; ++px)
            indices |= ((px + py + bx) & 3UL) << (2UL * (py * 4UL + px));
    PutLE16(out, c0);
    PutLE16(out + 2, c1);
    PutLE16(out + 4, indices & 0xffffUL);
    PutLE16(out + 6, indices >> 16);
}

/* The alpha block of a DXT5 block: odd bx^by has eight interpolated alphas
 * (a0 > a1), even has six plus 0 and 255. */
static void AlphaBlock(UBYTE *out, ULONG bx, ULONG by)
{
    ULONG a0 = (bx * 16UL + 8UL) & 255UL;
    ULONG a1 = (by * 16UL + 4UL) & 255UL;
    int eight = ((bx ^ by) & 1UL) != 0;
    ULONG low = 0, high = 0, px, py;

    if (eight != (a0 > a1)) {
        ULONG swap = a0;
        a0 = a1;
        a1 = swap;
    }
    /* 48 index bits, three per texel, least significant first. */
    for (py = 0; py < 4UL; ++py)
        for (px = 0; px < 4UL; ++px) {
            ULONG index = (px + 2UL * py + by) & 7UL;
            ULONG bit = 3UL * (py * 4UL + px);
            if (bit < 24UL)
                low |= index << bit;
            else
                high |= index << (bit - 24UL);
        }
    out[0] = (UBYTE)a0;
    out[1] = (UBYTE)a1;
    out[2] = (UBYTE)(low & 0xffUL);
    out[3] = (UBYTE)((low >> 8) & 0xffUL);
    out[4] = (UBYTE)((low >> 16) & 0xffUL);
    out[5] = (UBYTE)(high & 0xffUL);
    out[6] = (UBYTE)((high >> 8) & 0xffUL);
    out[7] = (UBYTE)((high >> 16) & 0xffUL);
}

static int Usage(void)
{
    puts("usage: r200_dxt_probe <1|5> [size 16..512] [seconds]");
    return 10;
}

int main(int argc, char **argv)
{
    ULONG size = 64, seconds = 15, blocks, blockBytes, bytes, bx, by, i;
    int dxt1;
    UBYTE *data;
    GLuint texture = 0;
    GLenum error, format;
    const char *extensions;
    float x0, y0, x1, y1;

    if (argc < 2 || (strcmp(argv[1], "1") != 0 && strcmp(argv[1], "5") != 0))
        return Usage();
    dxt1 = argv[1][0] == '1';
    if (argc > 2)
        size = (ULONG)atoi(argv[2]);
    if (argc > 3)
        seconds = (ULONG)atoi(argv[3]);
    if (size < 16UL || size > 512UL || (size & (size - 1UL)) ||
        !seconds || seconds > 600UL)
        return Usage();

    setvbuf(stdout, NULL, _IONBF, 0);
    format = dxt1 ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                  : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    blocks = size / 4UL;
    blockBytes = dxt1 ? 8UL : 16UL;
    bytes = blocks * blocks * blockBytes;
    data = (UBYTE *)malloc(bytes);
    if (!data) {
        puts("dxtprobe: allocation failed");
        return 20;
    }
    for (by = 0; by < blocks; ++by)
        for (bx = 0; bx < blocks; ++bx) {
            UBYTE *block = data + (by * blocks + bx) * blockBytes;
            if (dxt1) {
                ColourBlock(block, bx, by, 1);
            } else {
                AlphaBlock(block, bx, by);
                ColourBlock(block + 8, bx, by, 0);
            }
        }

    printf("dxtprobe: DXT%d %lux%lu, %lu bytes\n", dxt1 ? 1 : 5, size, size,
           bytes);
    if (!MiniGLOpen()) {
        puts("dxtprobe: open failed");
        free(data);
        return 20;
    }
    mglChooseWindowMode(GL_FALSE);
    mglChoosePixelDepth(16);
    mglChooseNumberOfBuffers(2);
    mglChooseTextureBufferSize(256);
    if (!mglCreateContext(0, 0, 640, 480)) {
        puts("dxtprobe: create failed");
        MiniGLClose();
        free(data);
        return 20;
    }
    mglEnableSync(GL_FALSE);
    mglLockMode(MGL_LOCK_SMART);
    extensions = (const char *)glGetString(GL_EXTENSIONS);
    printf("dxtprobe: extension %s\n",
           extensions && strstr(extensions, "GL_MGL_texture_compression_s3tc")
               ? "present" : "MISSING");

    glViewport(0, 0, 640, 480);
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)format, (GLsizei)size, (GLsizei)size,
                 0, format, GL_UNSIGNED_BYTE, data);
    error = glGetError();
    printf("dxtprobe: upload error=0x%04lx\n", (unsigned long)error);
    /* A partial update is refused on a compressed texture. */
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE,
                    data);
    printf("dxtprobe: subimage error=0x%04lx (0x0502 expected)\n",
           (unsigned long)glGetError());

    glEnable(GL_TEXTURE_2D);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
    /* A 384x384 square with its top-left corner at pixel 64,64; texture row
     * 0 is the top row. */
    x0 = 64.0f / 320.0f - 1.0f;
    x1 = (64.0f + 384.0f) / 320.0f - 1.0f;
    y0 = 1.0f - 64.0f / 240.0f;
    y1 = 1.0f - (64.0f + 384.0f) / 240.0f;
    for (i = 0; i < seconds * 2UL; ++i) {
        mglLockDisplay();
        glClear(GL_COLOR_BUFFER_BIT);
        glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(x0, y0, 0.0f);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(x1, y0, 0.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(x1, y1, 0.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(x0, y1, 0.0f);
        glEnd();
        mglSwitchDisplay();
        mglUnlockDisplay();
        if (i == 0) {
            error = glGetError();
            printf("dxtprobe: first frame error=0x%04lx\n",
                   (unsigned long)error);
        }
        Delay(25);
    }
    error = glGetError();
    printf("dxtprobe: last error=0x%04lx\n", (unsigned long)error);
    glDeleteTextures(1, &texture);
    mglDeleteContext();
    MiniGLClose();
    free(data);
    puts("dxtprobe: done");
    return 0;
}
