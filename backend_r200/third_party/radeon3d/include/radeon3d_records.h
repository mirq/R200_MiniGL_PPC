#ifndef RADEON3D_RECORDS_H
#define RADEON3D_RECORDS_H

/* Consumer-owned semantic record format.
 *
 * Radeon9200.chip 0.41 (remove-semantic) withdrew the interface 2-16 record
 * surface: the RADEON3D_EXEC_* record ABI, the commit structures, the record
 * capability bits and Radeon3DExecute/CommitDraw/CommitBatch/
 * CommitStateBatch. MiniGL still builds these records internally and the
 * consumer-side CP emitter (third_party/radeon3d/emit) translates them into
 * trusted indirect buffers, so the format lives on here, copied verbatim
 * from the 0.40 radeon3d.h (p96-driver 9d17239). Nothing below is driver
 * ABI any more: the capability bits are the emitter's feature set, which
 * the 68k library reports when the driver offers INDIRECT_RENDER, and the
 * four removed entry points are inline stubs that fail. */

#include "radeon3d.h"

#define RADEON3D_CAP_PHASE2_EXECUTE (1UL << 7)
#define RADEON3D_CAP_DEPTH_FUNCS        (1UL << 8)
#define RADEON3D_CAP_TEXTURE_STATE      (1UL << 9)
#define RADEON3D_CAP_FOG_MULTITEX       (1UL << 10)
#define RADEON3D_CAP_COLOR_TARGET_FORMATS   (1UL << 12)
#define RADEON3D_CAP_NATIVE_TRI_PRIMITIVES  (1UL << 13)
#define RADEON3D_CAP_NATIVE_QUAD_LISTS      (1UL << 14)
#define RADEON3D_CAP_HW_TRANSFORM_CLIP      (1UL << 15)
#define RADEON3D_CAP_HW_TEXGEN              (1UL << 16)
#define RADEON3D_CAP_HW_NORMALS             (1UL << 17)
#define RADEON3D_CAP_HW_LIGHTING            (1UL << 18)
#define RADEON3D_CAP_HW_SPHERE_MAP          (1UL << 19)
#define RADEON3D_CAP_COMPACT_TCL_VERTEX     (1UL << 20)
#define RADEON3D_CAP_COMMIT_STATE_REUSE     (1UL << 22)
#define RADEON3D_CAP_COMMIT_STATE_BATCH     (1UL << 23)
/* Commit streams enter one CP FIFO in call order. Waiting on the most recent
 * fence retires all earlier commits; without CAP_MULTI_FENCE only that latest
 * fence is waitable. */
#define RADEON3D_CAP_ORDERED_COMMITS        (1UL << 24)

#define RADEON3D_IMMD_MAX_QUAD_VERTICES 252UL
#define RADEON3D_IMMD_MAX_EXTENDED_QUAD_VERTICES 252UL

/* Draw commit: the header is an ordinary HW-TCL draw-record header whose
 * record[10] vertex count is the real count, but only HeaderDwords dwords
 * are supplied — the vertices are fetched from the segment by the hardware.
 * OffsetBytes must be 4-byte aligned and leave room for the full vertex
 * array inside the segment. Flags accept RADEON3D_SUBMIT_FENCE. */
#define RADEON3D_COMMIT_VERSION 1UL

struct Radeon3DCommit {
    ULONG Size;
    ULONG Version;
    ULONG SegmentId;
    ULONG OffsetBytes;
    const ULONG *Header;
    ULONG HeaderDwords;
    ULONG Flags;
};

#define RADEON3D_COMMIT_V1_SIZE 28UL

typedef char Radeon3DCommitV1SizeCheck[
    sizeof(struct Radeon3DCommit) == RADEON3D_COMMIT_V1_SIZE ? 1 : -1];

/* Batched commit: Records is a chain of header-only draw records linked by
 * their dword[1] length fields, each carrying its real vertex count in
 * dword[10]. VertexOffsets holds one byte offset into the segment per
 * record, in record order. Every record must be a hardware-TCL draw;
 * clears and non-TCL records are rejected. One ring submit, one fence. */
#define RADEON3D_COMMIT_BATCH_VERSION 1UL

struct Radeon3DCommitBatch {
    ULONG Size;
    ULONG Version;
    ULONG SegmentId;
    const ULONG *Records;
    ULONG RecordDwords;
    const ULONG *VertexOffsets;
    ULONG RecordCount;
    ULONG Flags;
};

#define RADEON3D_COMMIT_BATCH_V1_SIZE 32UL

typedef char Radeon3DCommitBatchV1SizeCheck[
    sizeof(struct Radeon3DCommitBatch) == RADEON3D_COMMIT_BATCH_V1_SIZE
        ? 1 : -1];

/* Bounded homogeneous state batch (interface 15). Header is one complete
 * existing hardware-TCL draw header; its vertex count is replaced by each
 * descriptor's count. Primitive is one RADEON3D_EXEC_DRAW_* opcode and
 * applies to every draw. The service copies both arrays before parsing. */
#define RADEON3D_STATE_BATCH_VERSION 1UL
#define RADEON3D_STATE_BATCH_MAX_DRAWS 192UL

struct Radeon3DStateBatchDraw {
    ULONG OffsetBytes;
    ULONG VertexCount;
};

#define RADEON3D_STATE_BATCH_DRAW_V1_SIZE 8UL

typedef char Radeon3DStateBatchDrawV1SizeCheck[
    sizeof(struct Radeon3DStateBatchDraw) ==
        RADEON3D_STATE_BATCH_DRAW_V1_SIZE ? 1 : -1];

struct Radeon3DStateBatch {
    ULONG Size;
    ULONG Version;
    ULONG Generation;
    ULONG SegmentId;
    ULONG Primitive;
    const ULONG *Header;
    ULONG HeaderDwords;
    const struct Radeon3DStateBatchDraw *Draws;
    ULONG DrawCount;
    ULONG Flags;
};

#define RADEON3D_STATE_BATCH_V1_SIZE 40UL

typedef char Radeon3DStateBatchV1SizeCheck[
    sizeof(struct Radeon3DStateBatch) == RADEON3D_STATE_BATCH_V1_SIZE
        ? 1 : -1];


#define RADEON3D_EXEC_CLEAR          1UL
#define RADEON3D_EXEC_DRAW_TRIANGLES 2UL
#define RADEON3D_EXEC_DRAW_TRI_STRIP 3UL
#define RADEON3D_EXEC_DRAW_TRI_FAN   4UL
#define RADEON3D_EXEC_DRAW_QUADS     5UL
#define RADEON3D_EXEC_DRAW_POINTS    6UL
#define RADEON3D_EXEC_DRAW_LINES     7UL
#define RADEON3D_EXEC_DRAW_LINE_STRIP 8UL
#define RADEON3D_EXEC_DRAW_LINE_LOOP 9UL
#define RADEON3D_EXEC_REUSE_TRIANGLES 10UL
#define RADEON3D_EXEC_REUSE_TRI_STRIP 11UL
#define RADEON3D_EXEC_REUSE_TRI_FAN   12UL
#define RADEON3D_EXEC_REUSE_QUADS     13UL
#define RADEON3D_EXEC_REUSE_POINTS    14UL
#define RADEON3D_EXEC_REUSE_LINES     15UL
#define RADEON3D_EXEC_REUSE_LINE_STRIP 16UL
#define RADEON3D_EXEC_REUSE_LINE_LOOP 17UL
#define RADEON3D_EXEC_REUSE_DWORDS     3UL

#define RADEON3D_CLEAR_COLOR (1UL << 0)
#define RADEON3D_CLEAR_DEPTH (1UL << 1)
#define RADEON3D_CLEAR_MASK  (RADEON3D_CLEAR_COLOR | RADEON3D_CLEAR_DEPTH)

#define RADEON3D_DRAW_TEXTURED       (1UL << 0)
#define RADEON3D_DRAW_BILINEAR       (1UL << 1)
#define RADEON3D_DRAW_ALPHA_BLEND    (1UL << 2)
#define RADEON3D_DRAW_DEPTH_LESS     (1UL << 3)
#define RADEON3D_DRAW_DEPTH_WRITE    (1UL << 4)
#define RADEON3D_DRAW_DEPTH_FUNC_SHIFT 5UL
#define RADEON3D_DRAW_DEPTH_FUNC_MASK  (7UL << RADEON3D_DRAW_DEPTH_FUNC_SHIFT)
#define RADEON3D_DEPTH_LESS      0UL
#define RADEON3D_DEPTH_LEQUAL    1UL
#define RADEON3D_DEPTH_EQUAL     2UL
#define RADEON3D_DEPTH_GEQUAL    3UL
#define RADEON3D_DEPTH_GREATER   4UL
#define RADEON3D_DEPTH_NOTEQUAL  5UL
#define RADEON3D_DEPTH_NEVER     6UL
#define RADEON3D_DEPTH_ALWAYS    7UL
#define RADEON3D_DRAW_DEPTH_FUNC(value) \
    ((value) << RADEON3D_DRAW_DEPTH_FUNC_SHIFT)
#define RADEON3D_DRAW_FRAGMENT_STATE (1UL << 8)
#define RADEON3D_DRAW_EXTENDED_VERTEX (1UL << 9)
#define RADEON3D_DRAW_HW_TCL         (1UL << 10)
#define RADEON3D_DRAW_TEXGEN         (1UL << 11)
#define RADEON3D_DRAW_NORMALS        (1UL << 12)
#define RADEON3D_DRAW_LIGHTING       (1UL << 13)
/* Hardware-TCL records only: vertices omit the unit-1 texture and fog
 * dwords entirely instead of carrying zeros (stride 10 with normals,
 * 7 without). Requires RADEON3D_CAP_COMPACT_TCL_VERTEX and is rejected
 * when RADEON3D_VERTEX_TEXTURE1 or RADEON3D_VERTEX_FOG is set. */
#define RADEON3D_DRAW_COMPACT_VERTEX (1UL << 14)
/* With RADEON3D_DRAW_COMPACT_VERTEX, unlit, one unit, no fog: the position
 * has no W (x,y,z,colour,s,t; the VAP supplies W = 1). Streaming commits of
 * the PPC CP emitter only. */
#define RADEON3D_DRAW_NO_W           (1UL << 15)
/* With RADEON3D_DRAW_NO_W and no depth test: no Z either (x,y,colour,s,t;
 * the VAP supplies Z = 0). */
#define RADEON3D_DRAW_NO_Z           (1UL << 16)
/* Palette lookup (hardware TCL only): unit 0 holds palette indices (red
 * channel), unit 1 the palettes, one a row; the R200's two-pass fragment
 * shader reads the index and the row (the vertex alpha) and looks the
 * colour up in unit 1 -- a dependent read, no unit-1 coordinates in the
 * vertex. Colour = palette x vertex colour, alpha = the palette's. Both
 * units sample nearest. */
#define RADEON3D_DRAW_PALETTE        (1UL << 17)
#define RADEON3D_DRAW_OPTIONS_BASIC  0x000000ffUL
#define RADEON3D_DRAW_OPTIONS_FRAGMENT 0x000001ffUL
#define RADEON3D_DRAW_OPTIONS_PRE_TCL 0x000003ffUL
#define RADEON3D_DRAW_OPTIONS        0x0003ffffUL

#define RADEON3D_TEX_MODULATE        (1UL << 0)
#define RADEON3D_TEX_REPEAT_S        (1UL << 1)
#define RADEON3D_TEX_REPEAT_T        (1UL << 2)
#define RADEON3D_TEX_MAG_LINEAR      (1UL << 3)
#define RADEON3D_TEX_MIN_SHIFT       4UL
#define RADEON3D_TEX_MIN_MASK        (7UL << RADEON3D_TEX_MIN_SHIFT)
#define RADEON3D_TEX_LEVELS_SHIFT    8UL
#define RADEON3D_TEX_LEVELS_MASK     (15UL << RADEON3D_TEX_LEVELS_SHIFT)
/* GL_MGL_texture_env_rgb_scale: the modulated colour x 2 (PP_TXCBLEND2
 * SCALE_2X). Set only by a frontend that emits its own command stream: an
 * older Radeon3D service rejects the bit. */
#define RADEON3D_TEX_SCALE_2X        (1UL << 7)
/* GL_MGL_texture_env_alpha_scale: the modulated alpha x 2 (PP_TXABLEND2
 * SCALE_2X), clamped to 1. Same rule as RADEON3D_TEX_SCALE_2X. */
#define RADEON3D_TEX_ALPHA_SCALE_2X  (1UL << 12)
/* GL_CLAMP_TO_BORDER on s: a coordinate outside the texture samples the
 * border colour, white (PP_BORDER_COLOR). Frontend-emitted streams only. */
#define RADEON3D_TEX_BORDER_S        (1UL << 13)
/* Bits 14-15: how the unit samples the surface. Zero samples the surface in
 * its own format. A compressed value makes the surface a byte container: a
 * B8G8R8A8 surface whose memory, from the texture offset, holds the S3TC
 * blocks of a TextureWidth x TextureHeight image, block rows packed (the
 * R200's power-of-two layout; Mesa 7.11.2 radeon_mipmap_tree.c gives
 * compressed rows a 32-byte minimum). One level, power-of-two sizes, width
 * at least 16 (DXT1 rows are then 32 bytes; the direct path pads a
 * container's rows to 32 bytes, so a DXT5 container needs the same 16),
 * height at least 4. Frontend-emitted streams only. Verified on the A4000's
 * Radeon 9200 with examples/r200_dxt_probe.c: DXT1 16 to 512, DXT5 64 and
 * 256 decode as tools/dxt_probe_expect.py does. */
#define RADEON3D_TEX_SAMPLE_SHIFT    14UL
#define RADEON3D_TEX_SAMPLE_MASK     (3UL << RADEON3D_TEX_SAMPLE_SHIFT)
#define RADEON3D_TEX_SAMPLE_SURFACE  (0UL << RADEON3D_TEX_SAMPLE_SHIFT)
#define RADEON3D_TEX_SAMPLE_DXT1     (1UL << RADEON3D_TEX_SAMPLE_SHIFT)
#define RADEON3D_TEX_SAMPLE_DXT5     (2UL << RADEON3D_TEX_SAMPLE_SHIFT)
/* ARGB1555: the container's bytes as little-endian 16-bit texels of a
 * TextureWidth x TextureHeight image, rows packed (TextureWidth * 2 bytes:
 * the container's pitch). One level, power-of-two sizes. */
#define RADEON3D_TEX_SAMPLE_ARGB1555 (3UL << RADEON3D_TEX_SAMPLE_SHIFT)
#define RADEON3D_TEX_SAMPLE_DXT1_MIN_WIDTH 16UL
#define RADEON3D_TEX_SAMPLE_DXT5_MIN_WIDTH 16UL
#define RADEON3D_TEX_STATE_MASK      0x0000ffffUL
/* Bits 16-31 carry the client's texture content serial. It changes whenever
 * an in-place texel update reaches the surface, forcing the service to
 * re-emit the texture unit state (including PP_TXOFFSET) so the GPU's
 * texture cache re-fetches the rewritten lines. */
#define RADEON3D_TEX_CONTENT_SHIFT   16UL
#define RADEON3D_TEX_CONTENT_MASK    (0xffffUL << RADEON3D_TEX_CONTENT_SHIFT)

#define RADEON3D_TEX_MIN_NEAREST                 0UL
#define RADEON3D_TEX_MIN_LINEAR                  1UL
#define RADEON3D_TEX_MIN_NEAREST_MIPMAP_NEAREST 2UL
#define RADEON3D_TEX_MIN_LINEAR_MIPMAP_NEAREST  3UL
/* Semantic values: the service maps these last two to raw R200 filter
 * encodings 6 and 7, as in Mesa's r200SetTexFilter(). */
#define RADEON3D_TEX_MIN_NEAREST_MIPMAP_LINEAR  4UL
#define RADEON3D_TEX_MIN_LINEAR_MIPMAP_LINEAR   5UL

/* Texgen is available only with RADEON3D_DRAW_TEXGEN and
 * RADEON3D_DRAW_HW_TCL. Sphere map additionally requires
 * RADEON3D_DRAW_NORMALS and generates exactly S/T. A set component bit
 * requests generated output; clear components retain supplied coordinates. */
#define RADEON3D_TEXGEN_MODE_MASK          0x0000000fUL
#define RADEON3D_TEXGEN_MODE_OFF           0UL
#define RADEON3D_TEXGEN_MODE_OBJECT_LINEAR 1UL
#define RADEON3D_TEXGEN_MODE_SPHERE_MAP    2UL
#define RADEON3D_TEXGEN_GEN_S               (1UL << 4)
#define RADEON3D_TEXGEN_GEN_T               (1UL << 5)
#define RADEON3D_TEXGEN_GEN_R               (1UL << 6)
#define RADEON3D_TEXGEN_GEN_Q               (1UL << 7)
#define RADEON3D_TEXGEN_COMPONENTS          0x000000f0UL
#define RADEON3D_TEXGEN_STATE_MASK          0x000000ffUL

#define RADEON3D_FRAGMENT_ALPHA_TEST       (1UL << 0)
#define RADEON3D_FRAGMENT_ALPHA_FUNC_SHIFT 1UL
#define RADEON3D_FRAGMENT_ALPHA_FUNC_MASK  (7UL << 1)
#define RADEON3D_FRAGMENT_ALPHA_REF_SHIFT  8UL
#define RADEON3D_FRAGMENT_ALPHA_REF_MASK   (255UL << 8)
#define RADEON3D_FRAGMENT_BLEND            (1UL << 16)
#define RADEON3D_FRAGMENT_SRC_SHIFT        17UL
#define RADEON3D_FRAGMENT_SRC_MASK         (15UL << 17)
#define RADEON3D_FRAGMENT_DST_SHIFT        21UL
#define RADEON3D_FRAGMENT_DST_MASK         (15UL << 21)
/* GL_EXT_blend_subtract: RB3D_BLENDCNTL's combine function, D - S (RSUB)
 * or S - D (SUB). Same rule as RADEON3D_TEX_SCALE_2X. */
#define RADEON3D_FRAGMENT_BLEND_RSUB       (1UL << 25)
#define RADEON3D_FRAGMENT_BLEND_SUB        (1UL << 26)
#define RADEON3D_FRAGMENT_STATE_MASK       0x07ffffffUL

#define RADEON3D_VERTEX_FOG                  (1UL << 0)
#define RADEON3D_VERTEX_TEXTURE1             (1UL << 1)
/* Extended vertex dword 8 is positive finite clip W. Perspective is
 * independent of texture unit 1 and mutually exclusive with fog. S/T are
 * homogeneous clip x/y/z/w and raw S/T, following Mesa hardware projection. */
#define RADEON3D_VERTEX_CLIP_COORDINATES     (1UL << 2)
#define RADEON3D_VERTEX_STATE_MASK            0x00000007UL

/* Hardware transform/clip state. The front-face convention is OpenGL's
 * pre-viewport convention; Radeon9200.chip owns the hardware Y inversion. */
#define RADEON3D_TRANSFORM_CULL_FRONT        (1UL << 0)
#define RADEON3D_TRANSFORM_CULL_BACK         (1UL << 1)
#define RADEON3D_TRANSFORM_FRONT_CCW         (1UL << 2)
#define RADEON3D_TRANSFORM_FLAT_SHADE        (1UL << 3)
#define RADEON3D_TRANSFORM_POLYGON_LINE      (1UL << 4)
#define RADEON3D_TRANSFORM_POLYGON_POINT     (1UL << 5)
#define RADEON3D_TRANSFORM_POINT_SIZE_SHIFT  8UL
#define RADEON3D_TRANSFORM_POINT_SIZE_MASK   (0x0fffUL << 8)
#define RADEON3D_TRANSFORM_STATE_MASK        0x000fff3fUL

#define RADEON3D_BLEND_ZERO                0UL
#define RADEON3D_BLEND_ONE                 1UL
#define RADEON3D_BLEND_SRC_COLOR           2UL
#define RADEON3D_BLEND_ONE_MINUS_SRC_COLOR 3UL
#define RADEON3D_BLEND_DST_COLOR           4UL
#define RADEON3D_BLEND_ONE_MINUS_DST_COLOR 5UL
#define RADEON3D_BLEND_SRC_ALPHA           6UL
#define RADEON3D_BLEND_ONE_MINUS_SRC_ALPHA 7UL
#define RADEON3D_BLEND_DST_ALPHA           8UL
#define RADEON3D_BLEND_ONE_MINUS_DST_ALPHA 9UL
#define RADEON3D_BLEND_SRC_ALPHA_SATURATE  10UL

#define RADEON3D_EXEC_CLEAR_DWORDS       11UL
#define RADEON3D_EXEC_DRAW_HEADER_DWORDS 11UL
#define RADEON3D_EXEC_DRAW_FRAGMENT_HEADER_DWORDS 15UL
#define RADEON3D_EXEC_DRAW_EXTENDED_HEADER_DWORDS 21UL
#define RADEON3D_EXEC_DRAW_HW_TCL_HEADER_DWORDS 44UL
#define RADEON3D_EXEC_DRAW_TEXGEN_HEADER_DWORDS 78UL
#define RADEON3D_EXEC_NORMAL_MATRICES_DWORDS 32UL
#define RADEON3D_EXEC_LIGHT_STATE_DWORDS 26UL
#define RADEON3D_EXEC_LIGHT_BLOCK_DWORDS 31UL
#define RADEON3D_EXEC_MAX_LIGHT_BLOCKS 8UL
#define RADEON3D_EXEC_VERTEX_DWORDS       6UL
#define RADEON3D_EXEC_EXTENDED_VERTEX_DWORDS 9UL
#define RADEON3D_EXEC_HW_TCL_VERTEX_DWORDS 10UL
#define RADEON3D_EXEC_HW_TCL_NORMAL_VERTEX_DWORDS 13UL

/* Lighting and normal state (interface 11). RADEON3D_DRAW_LIGHTING implies
 * RADEON3D_DRAW_NORMALS and hardware TCL. Light positions and directions are
 * supplied in eye space, as OpenGL derives them at specification time.
 *
 * lightControl bits:
 *   0..7   enabled-light mask, one bit per GL_LIGHT0..GL_LIGHT7; the header
 *          carries one dense 31-dword block per set bit in ascending order
 *   8      local viewer specular model
 *   16..23 light N is a spotlight (cutoff below 180 degrees)
 *   24..31 light N enables range attenuation */
#define RADEON3D_LIGHT_CONTROL_ENABLED_MASK 0x000000ffUL
#define RADEON3D_LIGHT_LOCAL_VIEWER         (1UL << 8)
#define RADEON3D_LIGHT_SPOT_SHIFT           16UL
#define RADEON3D_LIGHT_ATTEN_SHIFT          24UL
#define RADEON3D_LIGHT_CONTROL_RESERVED     0x0000fe00UL

/* Light block: 24 vector dwords then 7 scalar dwords, all IEEE floats.
 * Vector: ambient RGBA, diffuse RGBA, specular RGBA, eye-space position XYZW,
 * negated normalized spot direction XYZW, attenuation quadratic/linear/
 * constant/reserved. Scalar: spot DCD, DCM, exponent, cos(cutoff), specular
 * threshold, squared range cutoff, 1/constant-attenuation (or +inf). */
#define RADEON3D_LIGHT_BLOCK_VECTOR_DWORDS 24UL
#define RADEON3D_LIGHT_BLOCK_SCALAR_DWORDS 7UL

/* Material block: emissive, ambient, diffuse, specular RGBA then shininess. */
#define RADEON3D_MATERIAL_DWORDS 17UL

/* Basic/fragment: x,y,z,s0,t0,packedColor.
 * Extended: x,y,z,s0,t0,packedColor,s1,t1,fog-or-w.
 * HW TCL: object x,y,z,w,packedARGBColor,s0,t0,s1,t1,fog.
 * packedARGBColor is (alpha<<24)|(red<<16)|(green<<8)|blue, the same packing
 * and byte order the non-TCL paths use.
 * HW TCL header dwords 21..36 are an OpenGL column-major MVP matrix; dwords
 * 37..42 are viewport X/Y/Z scale and offset pairs; dword 43 is TCL state.
 * A HW-TCL texgen header adds unit 0/1 state at dwords 44/45 followed by
 * OpenGL column-major matrices at dwords 46..61/62..77. Object-linear mode
 * uses plane matrices; sphere-map mode uses the OpenGL texture matrix.
 * A normals header adds the model-view and inverse model-view matrices
 * immediately after the TCL (and optional texgen) block. A lighting header
 * then adds global ambient, eye vector, light control, and front material,
 * followed by one dense block per enabled light. Vertices gain a normal XYZ
 * triple after W. */

#define RADEON3D_SAMPLE_EXECUTE      1UL
#define RADEON3D_SAMPLE_COMMIT_DRAW  2UL
#define RADEON3D_SAMPLE_COMMIT_BATCH 3UL
#define RADEON3D_SAMPLE_STATE_BATCH  4UL

/* The record capability bits the 0.40 driver advertised (bits 7-10, 12-20,
 * 22-24). Since 0.41 they describe the consumer emitter: a driver that
 * dispatches trusted indirect render buffers runs everything that emitter
 * produces, and indirect buffers enter the one CP ring in dispatch order
 * (ORDERED_COMMITS). */
#define RADEON3D_RECORD_EMITTER_CAPS \
    (RADEON3D_CAP_PHASE2_EXECUTE | RADEON3D_CAP_DEPTH_FUNCS | \
     RADEON3D_CAP_TEXTURE_STATE | RADEON3D_CAP_FOG_MULTITEX | \
     RADEON3D_CAP_COLOR_TARGET_FORMATS | \
     RADEON3D_CAP_NATIVE_TRI_PRIMITIVES | RADEON3D_CAP_NATIVE_QUAD_LISTS | \
     RADEON3D_CAP_HW_TRANSFORM_CLIP | RADEON3D_CAP_HW_TEXGEN | \
     RADEON3D_CAP_HW_NORMALS | RADEON3D_CAP_HW_LIGHTING | \
     RADEON3D_CAP_HW_SPHERE_MAP | RADEON3D_CAP_COMPACT_TCL_VERTEX | \
     RADEON3D_CAP_COMMIT_STATE_REUSE | RADEON3D_CAP_COMMIT_STATE_BATCH | \
     RADEON3D_CAP_ORDERED_COMMITS)

static inline ULONG Radeon3DRecordCaps(ULONG driverCaps)
{
    return (driverCaps & RADEON3D_CAP_INDIRECT_RENDER)
               ? driverCaps | RADEON3D_RECORD_EMITTER_CAPS
               : driverCaps;
}

/* Removed entry points: the record path is no longer served by the driver.
 * A caller reaching these is a cpemit-only consumer bug; fail the call. */
static inline BOOL Radeon3DExecute(struct Radeon3DDevice *device,
                                   const ULONG *records, ULONG dwords,
                                   ULONG flags, ULONG *fenceOut)
{
    (void)device; (void)records; (void)dwords; (void)flags; (void)fenceOut;
    return FALSE;
}

static inline BOOL Radeon3DCommitDraw(struct Radeon3DDevice *device,
                                      const struct Radeon3DCommit *commit,
                                      ULONG *fenceOut)
{
    (void)device; (void)commit; (void)fenceOut;
    return FALSE;
}

static inline BOOL Radeon3DCommitBatch(struct Radeon3DDevice *device,
                                       const struct Radeon3DCommitBatch *commit,
                                       ULONG *fenceOut)
{
    (void)device; (void)commit; (void)fenceOut;
    return FALSE;
}

static inline BOOL Radeon3DCommitStateBatch(
    struct Radeon3DDevice *device, const struct Radeon3DStateBatch *batch,
    ULONG *fenceOut)
{
    (void)device; (void)batch; (void)fenceOut;
    return FALSE;
}

#endif
