/*
 * Dual-target R200 command emitter, extracted from radeon3d_service.c.
 * Generates the CP dword stream for Execute/CommitDraw/CommitBatch and
 * CommitStateBatch. Byte-for-byte identical output to the pre-extraction
 * in-service emitter; see MINIGLPPC_130FPS_PLAN.md for the verification
 * protocol. No ExecBase, no locking, no I/O.
 *
 * Vendored into the MiniGL tree from p96-driver 08bc2e5 when
 * Radeon9200.chip 0.41 dropped the semantic record path: the emitter is now a
 * consumer component that turns MiniGL's records into trusted indirect
 * buffers, and the driver only dispatches them. 08bc2e5 is the revision the
 * hardware-validated PPC DLLs were built with; the driver's later
 * atom-reservation rewrite (bbae1b2) was only validated inside the 68k
 * service and is not carried over.
 */

extern unsigned long MGLPPCPalVar;  /* MGLPPC_PALVAR: see minigl_r200_warpos_compile_probe.c */
#include <stddef.h>

#include "radeon_regs.h"

#include "radeon3d_emit.h"

/* vbcc +warpos build accommodation: the PPC emitter build defines
 * RADEON_EMIT_PPC_BUILD and maps _Static_assert to a typedef trick (the
 * asserted relationships are verified by the 68k driver build and the
 * abi-check fixture; the runtime layout is identical under
 * -amiga-align). */
#ifdef RADEON_EMIT_PPC_BUILD
#define _Static_assert(expr, msg) \
    typedef char radeon_emit_static_assert[(expr) ? 1 : 0]
#endif

/* DEBUG (render investigation): the last Vbuf draw's descriptor decision,
 * published as plain memory for the frontend's record logger
 * (DH2:recstate.log). Deliberately no I/O here. */
ULONG R200EmitDbgOptions, R200EmitDbgVertexState, R200EmitDbgVertexCount;
/* Rejected texture surface (unit, width, height, pitch, format, offset,
 * requested width/height/levels) for the client's failure log. */
ULONG R200EmitDbgTexReject[9];
ULONG R200EmitDbgTextured, R200EmitDbgNormal, R200EmitDbgCompact;
ULONG R200EmitDbgStride, R200EmitDbgColorOff, R200EmitDbgSTOff;
ULONG R200EmitDbgTexGen;

/* Dwords zeroed at the head of every capture. Rounded UP to a whole dword:
 * on the m68k ABI (2-byte BOOL, 2-byte member alignment) offsetof
 * (GlobalAmbient) is 230, and a truncating divide would leave the upper
 * half of LightControl -- the per-light spot/atten enables -- holding the
 * previous record's bits, defeating SameExecuteState on every record. The
 * two overshoot bytes land in GlobalAmbient[0], which is predicate-gated
 * on Lighting and rewritten in full whenever lighting is captured. See the
 * layout comment on the struct; zeroing the whole ~410 dword struct per
 * record cost more than the CP stream it produces. */
#define EMIT_STATE_BASE_DWORDS \
    ((offsetof(struct Radeon3DEmitState, GlobalAmbient) + \
      sizeof(ULONG) - 1UL) / sizeof(ULONG))

_Static_assert(EMIT_STATE_BASE_DWORDS * sizeof(ULONG) >=
                   offsetof(struct Radeon3DEmitState, LightControl) +
                       sizeof(ULONG),
               "base zone must fully cover LightControl");

/* Resolve a record's raw handle dword through the caller's table into one
 * of the emitter's rotating descriptor slots. Comparison is by value, so
 * slot identity is irrelevant. */
static struct Radeon3DEmitSurface *ExecuteSurface(
    struct Radeon3DEmitter *emitter, ULONG handle)
{
    struct Radeon3DEmitSurface *slot;

    if (!emitter->Resolve)
        return NULL;
    slot = &emitter->Surfaces[emitter->ResolveSlot++ & 3UL];
    return emitter->Resolve(emitter->ResolveUser, handle, slot);
}

static BOOL SurfaceSame(const struct Radeon3DEmitSurface *x, BOOL xv,
                        const struct Radeon3DEmitSurface *y, BOOL yv)
{
    return xv == yv && (!xv ||
        (x->CpuAddress == y->CpuAddress &&
         x->GpuAddress == y->GpuAddress && x->Pitch == y->Pitch &&
         x->Width == y->Width && x->Height == y->Height &&
         x->Format == y->Format));
}

/* TRUE when two captures differ only in texture-unit fields; reports which
 * units changed so the caller can re-emit just those atoms instead of the
 * full register block. Residency re-imports after in-place texel updates
 * change only the surface handle, and a full re-emit per update made
 * Quake's per-frame lightmap uploads dominate the command stream. */
static BOOL TextureOnlyDelta(const struct Radeon3DEmitState *a,
                             const struct Radeon3DEmitState *b,
                             BOOL *unit0, BOOL *unit1)
{
    ULONG index;
    ULONG light;

    *unit0 = !SurfaceSame(&a->Texture, a->TextureValid,
                          &b->Texture, b->TextureValid) ||
             a->TextureOffset != b->TextureOffset ||
             a->TextureWidth != b->TextureWidth ||
             a->TextureHeight != b->TextureHeight ||
             a->TextureState != b->TextureState ||
             a->TextureBytes != b->TextureBytes;
    *unit1 = !SurfaceSame(&a->Texture1, a->Texture1Valid,
                          &b->Texture1, b->Texture1Valid) ||
             a->Texture1Offset != b->Texture1Offset ||
             a->Texture1Width != b->Texture1Width ||
             a->Texture1Height != b->Texture1Height ||
             a->Texture1State != b->Texture1State ||
             a->Texture1Bytes != b->Texture1Bytes;
    if (!*unit0 && !*unit1)
        return FALSE;
    /* The combiner bits live in the full register block (PP_TXCBLEND*,
     * PP_TXABLEND*), not in the texture atoms: a texture switch that also
     * flips modulate or a scale is a full state change. */
    if (((a->TextureState ^ b->TextureState) &
         (RADEON3D_TEX_MODULATE | RADEON3D_TEX_SCALE_2X |
          RADEON3D_TEX_ALPHA_SCALE_2X)) ||
        ((a->Texture1State ^ b->Texture1State) & RADEON3D_TEX_MODULATE))
        return FALSE;
    if (!(SurfaceSame(&a->Color, a->ColorValid, &b->Color, b->ColorValid) &&
          SurfaceSame(&a->Depth, a->DepthValid, &b->Depth, b->DepthValid) &&
           a->Options == b->Options && a->Left == b->Left &&
           a->Top == b->Top && a->Right == b->Right &&
           a->Bottom == b->Bottom && a->ClearDepth == b->ClearDepth &&
           a->FragmentStatePresent == b->FragmentStatePresent &&
           a->ExtendedVertex == b->ExtendedVertex &&
           a->HardwareTcl == b->HardwareTcl &&
           a->FragmentState == b->FragmentState &&
            a->VertexState == b->VertexState &&
            a->FogColor == b->FogColor &&
            a->TransformFlags == b->TransformFlags &&
            a->TexGen == b->TexGen &&
            a->TexGenState[0] == b->TexGenState[0] &&
            a->TexGenState[1] == b->TexGenState[1] &&
            a->NormalVertex == b->NormalVertex &&
            a->Lighting == b->Lighting &&
            a->LightControl == b->LightControl))
        return FALSE;
    if (a->Lighting) {
        for (index = 0; index < 4UL; ++index)
            if (a->GlobalAmbient[index] != b->GlobalAmbient[index] ||
                a->EyeVector[index] != b->EyeVector[index])
                return FALSE;
        for (index = 0; index < RADEON3D_MATERIAL_DWORDS; ++index)
            if (a->Material[index] != b->Material[index])
                return FALSE;
        for (light = 0; light < 8UL; ++light) {
            /* Per-light enable bit, tested against the fresh capture: a
             * block is only read when this record's builder wrote it. The
             * old MASK << light window overlapped neighbouring enable bits
             * and LOCAL_VIEWER, letting disabled lights pass -- harmless
             * while captures were fully cleared, a ghost-light upload
             * once the Live/Build swap left stale blocks in place. */
            if (!(b->LightControl & (1UL << light)))
                continue;
            for (index = 0; index < RADEON3D_EXEC_LIGHT_BLOCK_DWORDS;
                 ++index)
                if (a->Lights[light][index] != b->Lights[light][index])
                    return FALSE;
        }
    }
    for (index = 0; index < 6UL; ++index)
        if (a->Viewport[index] != b->Viewport[index])
            return FALSE;
    return TRUE;
}

static BOOL SameExecuteState(const struct Radeon3DEmitState *a,
                             const struct Radeon3DEmitState *b)
{
    ULONG index;

    if (!(SurfaceSame(&a->Color, a->ColorValid, &b->Color, b->ColorValid) &&
          SurfaceSame(&a->Depth, a->DepthValid, &b->Depth, b->DepthValid) &&
          SurfaceSame(&a->Texture, a->TextureValid,
                      &b->Texture, b->TextureValid) &&
          SurfaceSame(&a->Texture1, a->Texture1Valid,
                      &b->Texture1, b->Texture1Valid) &&
           a->Options == b->Options && a->Left == b->Left &&
           a->Top == b->Top && a->Right == b->Right &&
           a->Bottom == b->Bottom && a->ClearDepth == b->ClearDepth &&
           a->FragmentStatePresent == b->FragmentStatePresent &&
           a->ExtendedVertex == b->ExtendedVertex &&
           a->HardwareTcl == b->HardwareTcl &&
           a->TextureOffset == b->TextureOffset &&
           a->TextureWidth == b->TextureWidth &&
           a->TextureHeight == b->TextureHeight &&
           a->TextureState == b->TextureState &&
           a->FragmentState == b->FragmentState &&
           a->TextureBytes == b->TextureBytes &&
           a->Texture1Offset == b->Texture1Offset &&
           a->Texture1Width == b->Texture1Width &&
           a->Texture1Height == b->Texture1Height &&
           a->Texture1State == b->Texture1State &&
           a->Texture1Bytes == b->Texture1Bytes &&
            a->VertexState == b->VertexState &&
            a->FogColor == b->FogColor &&
            a->TransformFlags == b->TransformFlags &&
            a->TexGen == b->TexGen &&
            a->TexGenState[0] == b->TexGenState[0] &&
            a->TexGenState[1] == b->TexGenState[1] &&
            a->NormalVertex == b->NormalVertex &&
            a->Lighting == b->Lighting &&
            a->LightControl == b->LightControl))
        return FALSE;
    if (a->Lighting) {
        ULONG light;

        for (index = 0; index < 4UL; ++index)
            if (a->GlobalAmbient[index] != b->GlobalAmbient[index] ||
                a->EyeVector[index] != b->EyeVector[index])
                return FALSE;
        for (index = 0; index < RADEON3D_MATERIAL_DWORDS; ++index)
            if (a->Material[index] != b->Material[index])
                return FALSE;
        for (light = 0; light < 8UL; ++light) {
            /* Per-light enable bit, tested against the fresh capture: a
             * block is only read when this record's builder wrote it. The
             * old MASK << light window overlapped neighbouring enable bits
             * and LOCAL_VIEWER, letting disabled lights pass -- harmless
             * while captures were fully cleared, a ghost-light upload
             * once the Live/Build swap left stale blocks in place. */
            if (!(b->LightControl & (1UL << light)))
                continue;
            for (index = 0; index < RADEON3D_EXEC_LIGHT_BLOCK_DWORDS;
                 ++index)
                if (a->Lights[light][index] != b->Lights[light][index])
                    return FALSE;
        }
    }
    /* ModelProjection is deliberately excluded: the matrix upload is cached
     * separately from this register block by EmitExecuteStateCached(). */
    for (index = 0; index < 6UL; ++index)
        if (a->Viewport[index] != b->Viewport[index])
            return FALSE;
    return TRUE;
}

/* Zero the first `count` dwords of a capture. Only the base zone is ever
 * cleared: the lighting block and the matrix tail are written in full by
 * whichever capture path enables them, and are not read otherwise. */
static void ClearExecuteState(struct Radeon3DEmitState *state, ULONG count)
{
    ULONG *words = (ULONG *)state;

    while (count >= 8UL) {
        words[0] = 0;
        words[1] = 0;
        words[2] = 0;
        words[3] = 0;
        words[4] = 0;
        words[5] = 0;
        words[6] = 0;
        words[7] = 0;
        words += 8;
        count -= 8UL;
    }
    while (count--)
        *words++ = 0;
}

/* Promote the capture just emitted to be the live state. The buffer it
 * displaces becomes the next record's build area, so nothing is copied. */
static void PromoteExecuteState(struct Radeon3DEmitter *emitter)
{
    struct Radeon3DEmitState *previous = emitter->Live;

    emitter->Live = emitter->Build;
    emitter->Build = previous;
}

static BOOL ExecuteEmitWord(struct Radeon3DEmitter *emitter,
                            ULONG value)
{
    if (emitter->Count >= RADEON3D_MAX_BATCH_DWORDS)
        return FALSE;
    emitter->Words[emitter->Count++] = value;
    return TRUE;
}

ULONG R3DStatDraws, R3DStatRegCalls, R3DStatRegWrites, R3DStatWords;
ULONG R3DStatFast, R3DStatFastOther[48];
#ifndef R3D_FAST_ENABLE
#define R3D_FAST_ENABLE 0   /* broke HUD draws (texture switches); no measurable gain */
#endif
ULONG R3DFastEnable = R3D_FAST_ENABLE;

static BOOL ExecuteEmitRegister(struct Radeon3DEmitter *emitter,
                                ULONG reg, ULONG value)
{
    R3DStatRegCalls++;
    ULONG slot = (reg >> 2) & 127UL;
    /* Registers that act when written are always written: the host-path
     * read-cache invalidate pair, the TCL state flush, and the vector and
     * scalar index registers that address the data words following them. */
    BOOL cached = reg != RADEON_HOST_PATH_CNTL &&
                  reg != R200_SE_TCL_STATE_FLUSH &&
                  reg != R200_SE_TCL_VECTOR_INDX_REG &&
                  reg != R200_SE_TCL_SCALAR_INDX_REG;

    if (emitter->MemoRec) {
        struct Radeon3DStateMemo *memo = emitter->MemoRec;

        if (!cached) {
            if (reg != RADEON_HOST_PATH_CNTL)
                emitter->MemoRecBad = TRUE;
        } else if (memo->Pairs < RADEON3D_STATE_MEMO_PAIRS) {
            memo->List[2UL * memo->Pairs] = reg;
            memo->List[2UL * memo->Pairs + 1UL] = value;
            memo->Pairs++;
        } else
            emitter->MemoRecBad = TRUE;
    }
    if (cached && emitter->RegCacheGen &&
        emitter->RegCacheTag[slot] == emitter->RegCacheGen &&
        emitter->RegCacheKey[slot] == reg &&
        emitter->RegCacheValue[slot] == value)
        return TRUE;
    emitter->RegWrites++;
    R3DStatRegWrites++;
    if (!ExecuteEmitWord(emitter, RADEON_CP_PACKET0(reg, 0)) ||
        !ExecuteEmitWord(emitter, value))
        return FALSE;
    if (cached) {
        emitter->RegCacheTag[slot] = emitter->RegCacheGen;
        emitter->RegCacheKey[slot] = reg;
        emitter->RegCacheValue[slot] = value;
    }
    return TRUE;
}

static BOOL ExecuteEmitMatrix(struct Radeon3DEmitter *emitter,
                               const ULONG *matrix, ULONG vectorAddress,
                               BOOL transpose)
{
    ULONG row, column;

    if (!ExecuteEmitRegister(emitter, R200_SE_TCL_STATE_FLUSH, 0) ||
        !ExecuteEmitRegister(emitter, R200_SE_TCL_VECTOR_INDX_REG,
                              (1UL << R200_VEC_INDX_OCTWORD_STRIDE_SHIFT) |
                                  vectorAddress) ||
        !ExecuteEmitWord(emitter,
                         RADEON_CP_PACKET0_ONE(R200_SE_TCL_VECTOR_DATA_REG,
                                               15UL)))
        return FALSE;
    for (row = 0; row < 4UL; ++row)
        for (column = 0; column < 4UL; ++column)
            if (!ExecuteEmitWord(emitter,
                                 matrix[transpose ? column * 4UL + row :
                                                    row * 4UL + column]))
                return FALSE;
    return TRUE;
}

/* Vector-memory blocks are strided: each dword lands stride octword slots
 * after its predecessor, matching Mesa's cmdvec() encoding. */
static BOOL ExecuteEmitVectorBlock(struct Radeon3DEmitter *emitter,
                                   ULONG address, ULONG stride,
                                   const ULONG *data, ULONG count)
{
    ULONG index;

    if (!ExecuteEmitRegister(emitter, R200_SE_TCL_STATE_FLUSH, 0) ||
        !ExecuteEmitRegister(emitter, R200_SE_TCL_VECTOR_INDX_REG,
                              (stride <<
                               R200_VEC_INDX_OCTWORD_STRIDE_SHIFT) |
                                  address) ||
        !ExecuteEmitWord(emitter,
                         RADEON_CP_PACKET0_ONE(R200_SE_TCL_VECTOR_DATA_REG,
                                               count - 1UL)))
        return FALSE;
    for (index = 0; index < count; ++index)
        if (!ExecuteEmitWord(emitter, data[index]))
            return FALSE;
    return TRUE;
}

static BOOL ExecuteEmitScalarBlock(struct Radeon3DEmitter *emitter,
                                   ULONG address, ULONG stride,
                                   const ULONG *data, ULONG count)
{
    ULONG index;

    if (!ExecuteEmitRegister(emitter, R200_SE_TCL_SCALAR_INDX_REG,
                             address | (stride <<
                                        R200_SCAL_INDX_DWORD_STRIDE_SHIFT)) ||
        !ExecuteEmitWord(emitter,
                         RADEON_CP_PACKET0_ONE(R200_SE_TCL_SCALAR_DATA_REG,
                                               count - 1UL)))
        return FALSE;
    for (index = 0; index < count; ++index)
        if (!ExecuteEmitWord(emitter, data[index]))
            return FALSE;
    return TRUE;
}

static BOOL ExecuteEmitGuardClipState(struct Radeon3DEmitter *emitter)
{
    ULONG index;

    if (!ExecuteEmitRegister(emitter, R200_SE_TCL_SCALAR_INDX_REG,
                             R200_SS_VERT_GUARD_CLIP_ADJ_ADDR |
                                 (1UL <<
                                  R200_SCAL_INDX_DWORD_STRIDE_SHIFT)) ||
        !ExecuteEmitWord(emitter,
                         RADEON_CP_PACKET0_ONE(R200_SE_TCL_SCALAR_DATA_REG,
                                               3UL)))
        return FALSE;
    for (index = 0; index < 4UL; ++index)
        if (!ExecuteEmitWord(emitter, 0x3f800000UL))
            return FALSE;
    return TRUE;
}

static BOOL ValidUnitFloat(ULONG bits)
{
    return !(bits & 0x80000000UL) && bits <= 0x3f800000UL;
}

static BOOL ValidTextureCoordinate(ULONG bits)
{
    return (bits & 0x7f800000UL) != 0x7f800000UL &&
           (bits & 0x7fffffffUL) <= 0x47000000UL;
}
static ULONG SurfaceBytesPerPixel(const struct Radeon3DEmitSurface *surface)
{
    if (!surface)
        return 0;
    if (surface->Format == RADEON3D_FORMAT_CLUT8)
        return 1UL;
    if (surface->Format == RADEON3D_FORMAT_R5G6B5PC)
        return 2UL;
    if (surface->Format == RADEON3D_FORMAT_B8G8R8A8)
        return 4UL;
    return 0;
}

static ULONG ColorTargetControl(const struct Radeon3DEmitSurface *surface)
{
    if (surface->Format == RADEON3D_FORMAT_CLUT8)
        return R200_COLOR_FORMAT_RGB332 | R200_DITHER_ENABLE;
    if (surface->Format == RADEON3D_FORMAT_B8G8R8A8)
        return R200_COLOR_FORMAT_ARGB8888;
    return R200_COLOR_FORMAT_RGB565;
}

static BOOL ValidColorTarget(const struct Radeon3DEmitter *emitter,
                             const struct Radeon3DEmitSurface *surface)
{
    ULONG bytesPerPixel = SurfaceBytesPerPixel(surface);

    return surface && bytesPerPixel &&
           (surface->Format == RADEON3D_FORMAT_R5G6B5PC ||
            emitter->InterfaceVersion >= 6UL) &&
           !(surface->GpuAddress & ~R200_COLOROFFSET_MASK) &&
           surface->Width && surface->Width <= 65536UL &&
           surface->Height && surface->Height <= 65536UL &&
           !(surface->Pitch % bytesPerPixel) &&
           !((surface->Pitch / bytesPerPixel) & ~R200_COLORPITCH_MASK);
}

static BOOL ExecuteSurfacesOverlap(struct Radeon3DEmitSurface *first,
                                   struct Radeon3DEmitSurface *second)
{
    ULONG firstBytesPerPixel;
    ULONG secondBytesPerPixel;
    ULONG firstBytes;
    ULONG secondBytes;

    if (!first || !second)
        return FALSE;
    firstBytesPerPixel = SurfaceBytesPerPixel(first);
    secondBytesPerPixel = SurfaceBytesPerPixel(second);
    if (!firstBytesPerPixel || !secondBytesPerPixel)
        return TRUE;
    firstBytes = (first->Height - 1UL) * first->Pitch +
                 first->Width * firstBytesPerPixel;
    secondBytes = (second->Height - 1UL) * second->Pitch +
                  second->Width * secondBytesPerPixel;
    if (first->GpuAddress <= second->GpuAddress)
        return second->GpuAddress - first->GpuAddress < firstBytes;
    return first->GpuAddress - second->GpuAddress < secondBytes;
}

static BOOL ValidDepthTarget(struct Radeon3DEmitSurface *surface,
                             struct Radeon3DEmitSurface *color)
{
    /* Width may exceed the color surface: minigl.library pads the depth
     * storage so its pitch is a whole number of 64-pixel tile pairs (the
     * R200 drops whole 32-pixel tile columns at widths such as 800, whose
     * 1600-byte pitch is 12.5 tile pairs).  Rendering and clearing are
     * bounded by RE_WIDTH_HEIGHT, so the extra columns are never touched.
     * 64 pixels of 16-bit depth is 128 bytes; the same alignment the Linux
     * radeon DDX applies to every tiled surface. */
    return surface && !ExecuteSurfacesOverlap(surface, color) &&
           surface->Format == RADEON3D_FORMAT_R5G6B5PC &&
           surface->Width >= color->Width &&
           surface->Height == color->Height &&
           !(surface->GpuAddress & 0x0fUL) &&
           !(surface->Pitch & 127UL) &&
           !((surface->Pitch / 2UL) & ~R200_DEPTHPITCH_MASK);
}

static BOOL ValidTextureTarget(struct Radeon3DEmitSurface *surface,
                               struct Radeon3DEmitSurface *color,
                               struct Radeon3DEmitSurface *depth)
{
    return surface && !ExecuteSurfacesOverlap(surface, color) &&
           !ExecuteSurfacesOverlap(surface, depth) &&
           (surface->Format == RADEON3D_FORMAT_R5G6B5PC ||
            surface->Format == RADEON3D_FORMAT_B8G8R8A8) &&
           surface->Width && surface->Width <= 2048UL &&
           surface->Height && surface->Height <= 2048UL &&
           !(surface->GpuAddress & ~R200_TXO_OFFSET_MASK) &&
           surface->Pitch >= 32UL && !(surface->Pitch & 31UL) &&
           !((surface->Pitch - 32UL) & ~R200_TXPITCH_MASK);
}

static BOOL IsPowerOfTwo(ULONG value)
{
    return value && !(value & (value - 1UL));
}

/* The S3TC bytes of a width x height image for a compressed sampling
 * state (RADEON3D_TEX_SAMPLE_*), or 0 when the state or the size is not one
 * the unit can sample: see the layout rule at RADEON3D_TEX_SAMPLE_SHIFT. */
static ULONG CompressedTextureBytes(ULONG state, ULONG width, ULONG height,
                                    ULONG levels)
{
    ULONG sample = state & RADEON3D_TEX_SAMPLE_MASK;
    ULONG blockBytes, minWidth;

    if (sample == RADEON3D_TEX_SAMPLE_DXT1) {
        blockBytes = 8UL;
        minWidth = RADEON3D_TEX_SAMPLE_DXT1_MIN_WIDTH;
    } else if (sample == RADEON3D_TEX_SAMPLE_DXT5) {
        blockBytes = 16UL;
        minWidth = RADEON3D_TEX_SAMPLE_DXT5_MIN_WIDTH;
    } else if (sample == RADEON3D_TEX_SAMPLE_ARGB1555) {
        /* two bytes a texel: a container of half the width */
        if (levels != 1UL || !IsPowerOfTwo(width) || !IsPowerOfTwo(height) ||
            width < 2UL || width > 2048UL || height > 2048UL)
            return 0;
        return width * height * 2UL;
    } else {
        return 0;
    }
    if (levels != 1UL || !IsPowerOfTwo(width) || !IsPowerOfTwo(height) ||
        width < minWidth || width > 2048UL || height < 4UL || height > 2048UL)
        return 0;
    return (width / 4UL) * (height / 4UL) * blockBytes;
}

/* Diagnostic companion to ValidTextureTargetWithState(): reports which of
 * its checks rejects a texture, for the commit-failure stage report. */
static ULONG TextureRejectReason(struct Radeon3DEmitSurface *surface,
                                 struct Radeon3DEmitSurface *color,
                                 struct Radeon3DEmitSurface *depth,
                                 ULONG offset, ULONG width, ULONG height,
                                 ULONG levels, ULONG state)
{
    if (!surface || !color)
        return 80UL;
    if (ExecuteSurfacesOverlap(surface, color))
        return 81UL;
    if (depth && ExecuteSurfacesOverlap(surface, depth))
        return 82UL;
    if (surface->Format != RADEON3D_FORMAT_R5G6B5PC &&
        surface->Format != RADEON3D_FORMAT_B8G8R8A8)
        return 83UL;
    if (!width || width > 2048UL || !height || height > 2048UL)
        return 84UL;
    if (!levels || levels > 12UL)
        return 85UL;
    if (offset > 0xffffffffUL - surface->GpuAddress ||
        ((surface->GpuAddress + offset) & ~R200_TXO_OFFSET_MASK))
        return 86UL;
    if (levels > 1UL && (!IsPowerOfTwo(width) || !IsPowerOfTwo(height)))
        return 87UL;
    if ((state & RADEON3D_TEX_SAMPLE_MASK) &&
        (surface->Format != RADEON3D_FORMAT_B8G8R8A8 ||
         !CompressedTextureBytes(state, width, height, levels)))
        return 89UL;   /* compressed sampling: container, size or levels */
    return 88UL;   /* allocation/mip-layout bounds */
}

static BOOL ValidTextureTargetWithState(struct Radeon3DEmitSurface *surface,
                                 struct Radeon3DEmitSurface *color,
                                 struct Radeon3DEmitSurface *depth,
                                 ULONG offset, ULONG width, ULONG height,
                                 ULONG levels, ULONG state, ULONG *usedBytes)
{
    ULONG bytesPerPixel, allocationBytes, needed = 0;
    ULONG levelWidth = width, levelHeight = height, level;

    if (!surface || !color || ExecuteSurfacesOverlap(surface, color) ||
        (depth && ExecuteSurfacesOverlap(surface, depth)) ||
        (surface->Format != RADEON3D_FORMAT_R5G6B5PC &&
         surface->Format != RADEON3D_FORMAT_B8G8R8A8) ||
        !width || width > 2048UL || !height || height > 2048UL ||
         !levels || levels > 12UL ||
        offset > 0xffffffffUL - surface->GpuAddress ||
        (surface->GpuAddress + offset) & ~R200_TXO_OFFSET_MASK ||
        surface->Height > 0xffffffffUL / surface->Pitch)
        return FALSE;
    bytesPerPixel = surface->Format == RADEON3D_FORMAT_B8G8R8A8 ? 4UL : 2UL;
    allocationBytes = (surface->Height - 1UL) * surface->Pitch +
                      surface->Width * bytesPerPixel;
    if (offset >= allocationBytes)
        return FALSE;
    if (state & RADEON3D_TEX_SAMPLE_MASK) {
        /* The container's rows are contiguous in VRAM; only its size counts. */
        if (surface->Format != RADEON3D_FORMAT_B8G8R8A8)
            return FALSE;
        needed = CompressedTextureBytes(state, width, height, levels);
    } else if (levels == 1UL) {
        if (width > surface->Pitch / bytesPerPixel ||
            width * bytesPerPixel > allocationBytes - offset ||
            height - 1UL > (allocationBytes - offset - width * bytesPerPixel) /
                               surface->Pitch)
            return FALSE;
        needed = (height - 1UL) * surface->Pitch + width * bytesPerPixel;
    } else {
        if (!IsPowerOfTwo(width) || !IsPowerOfTwo(height))
            return FALSE;
        for (level = 0; level < levels; ++level) {
            ULONG rowBytes = levelWidth * bytesPerPixel;
            ULONG stride = (rowBytes + 31UL) & ~31UL;
            ULONG levelBytes;
            if (levelHeight > 0xffffffffUL / stride)
                return FALSE;
            levelBytes = stride * levelHeight;
            if (needed > allocationBytes - offset ||
                levelBytes > allocationBytes - offset - needed)
                return FALSE;
            needed += levelBytes;
            if (levelWidth > 1UL) levelWidth >>= 1;
            if (levelHeight > 1UL) levelHeight >>= 1;
        }
    }
    *usedBytes = needed;
    return needed && needed <= allocationBytes - offset;
}

static BOOL UsesPowerOfTwoTexturePath(ULONG width, ULONG height)
{
    return IsPowerOfTwo(width) && IsPowerOfTwo(height);
}
static BOOL EmitExecuteTexture(struct Radeon3DEmitter *emitter,
                               const struct Radeon3DEmitSurface *texture,
                               ULONG unit, ULONG options,
                               BOOL fragmentStatePresent,
                               ULONG textureOffset, ULONG textureWidth,
                               ULONG textureHeight, ULONG textureState,
                                ULONG textureBytes,
                                BOOL projected)
{
    ULONG filterReg = unit ? R200_PP_TXFILTER_1 : R200_PP_TXFILTER_0;
    ULONG formatReg = unit ? R200_PP_TXFORMAT_1 : R200_PP_TXFORMAT_0;
    ULONG formatXReg = unit ? R200_PP_TXFORMAT_X_1 : R200_PP_TXFORMAT_X_0;
    ULONG sizeReg = unit ? R200_PP_TXSIZE_1 : R200_PP_TXSIZE_0;
    ULONG pitchReg = unit ? R200_PP_TXPITCH_1 : R200_PP_TXPITCH_0;
    ULONG multiReg = unit ? R200_PP_TXMULTI_CTL_1 : R200_PP_TXMULTI_CTL_0;
    ULONG offsetReg = unit ? R200_PP_TXOFFSET_1 : R200_PP_TXOFFSET_0;
    ULONG textureFormat = R200_TXFORMAT_NON_POWER2;
    ULONG filter = 0;
    ULONG textureSize = (texture->Width - 1UL) |
                        ((texture->Height - 1UL) << 16);
    ULONG texturePitch = texture->Pitch - 32UL;
    ULONG textureAddress = texture->GpuAddress;
    volatile UBYTE *textureEnd;

    if (fragmentStatePresent) {
        static const ULONG minFilters[6] = {
            0, R200_MIN_FILTER_LINEAR,
            R200_MIN_FILTER_NEAREST_MIP_NEAREST,
            R200_MIN_FILTER_LINEAR_MIP_NEAREST,
            R200_MIN_FILTER_NEAREST_MIP_LINEAR,
            R200_MIN_FILTER_LINEAR_MIP_LINEAR
        };
        ULONG minFilter = (textureState & RADEON3D_TEX_MIN_MASK) >>
                          RADEON3D_TEX_MIN_SHIFT;
        ULONG levels = ((textureState & RADEON3D_TEX_LEVELS_MASK) >>
                        RADEON3D_TEX_LEVELS_SHIFT) + 1UL;
        ULONG logWidth = 0, logHeight = 0, scan;

        filter = minFilters[minFilter];
        if (textureState & RADEON3D_TEX_MAG_LINEAR)
            filter |= R200_MAG_FILTER_LINEAR;
        /* Mesa maps GL_REPEAT to the zero-valued CLAMP_*_WRAP field.
         * WRAPEN_* is the separate D3D/cylindrical interpolation facility. */
        if (textureState & RADEON3D_TEX_BORDER_S)
            filter |= R200_CLAMP_S_CLAMP_BORDER;
        else if (!(textureState & RADEON3D_TEX_REPEAT_S))
            filter |= R200_CLAMP_S_CLAMP_LAST;
        if (!(textureState & RADEON3D_TEX_REPEAT_T))
            filter |= R200_CLAMP_T_CLAMP_LAST;
        textureAddress += textureOffset;
        textureSize = (textureWidth - 1UL) |
                      ((textureHeight - 1UL) << 16);
        /* Power-of-two layout is independent of whether the current min
         * filter actually samples mip levels. The NPOT path always clamps on
         * R200, so treating a POT texture with GL_LINEAR as NPOT breaks
         * GL_REPEAT (notably Quake world textures). */
        if (UsesPowerOfTwoTexturePath(textureWidth, textureHeight)) {
            for (scan = textureWidth; scan > 1UL; scan >>= 1) ++logWidth;
            for (scan = textureHeight; scan > 1UL; scan >>= 1) ++logHeight;
            textureFormat = (logWidth << R200_TXFORMAT_WIDTH_SHIFT) |
                            (logHeight << R200_TXFORMAT_HEIGHT_SHIFT);
            if (levels > 1UL)
                filter |= (levels - 1UL) << R200_MAX_MIP_LEVEL_SHIFT;
            textureSize = 0;
            texturePitch = 0;
        }
    }
    /* RADEON3D_DRAW_PALETTE: unit 1 takes its coordinates from shader
     * register R2 (the index and the palette row), not from a vertex pair */
    if (unit && !(options & RADEON3D_DRAW_PALETTE))
        textureFormat |= R200_TXFORMAT_ST_ROUTE_STQ1;
    textureEnd = (volatile UBYTE *)texture->CpuAddress + textureOffset +
                 textureBytes - 1UL;
    /* Drain posted CPU texture writes before the CP reads this allocation. */
    (void)*textureEnd;
    if (emitter->MemoRec) {
        if (emitter->MemoRec->Touches < 2UL)
            emitter->MemoRec->Touch[emitter->MemoRec->Touches++] = textureEnd;
        else
            emitter->MemoRecBad = TRUE;
    }
    /* Compressed sampling is validated as power-of-two with one level, so
     * the size fields above describe the image, not the container. Alpha
     * comes from the map for both: DXT1's is its one-bit punch-through. */
    if ((textureState & RADEON3D_TEX_SAMPLE_MASK) == RADEON3D_TEX_SAMPLE_DXT1)
        textureFormat |= R200_TXFORMAT_DXT1 | R200_TXFORMAT_ALPHA_IN_MAP;
    else if ((textureState & RADEON3D_TEX_SAMPLE_MASK) == RADEON3D_TEX_SAMPLE_DXT5)
        textureFormat |= R200_TXFORMAT_DXT45 | R200_TXFORMAT_ALPHA_IN_MAP;
    else if ((textureState & RADEON3D_TEX_SAMPLE_MASK) == RADEON3D_TEX_SAMPLE_ARGB1555)
        textureFormat |= R200_TXFORMAT_ARGB1555 | R200_TXFORMAT_ALPHA_IN_MAP;
    else if (texture->Format == RADEON3D_FORMAT_R5G6B5PC)
        textureFormat |= R200_TXFORMAT_RGB565;
    else
        textureFormat |= R200_TXFORMAT_ARGB8888 | R200_TXFORMAT_ALPHA_IN_MAP;
    if ((options & RADEON3D_DRAW_BILINEAR) && !(options & RADEON3D_DRAW_PALETTE))
        filter |= R200_MAG_FILTER_LINEAR | R200_MIN_FILTER_LINEAR;
    if (options & RADEON3D_DRAW_PALETTE)    /* an index or a palette entry: never blended */
        filter &= ~(R200_MAG_FILTER_LINEAR | R200_MIN_FILTER_LINEAR);
    return ExecuteEmitRegister(emitter, filterReg, filter) &&
           ExecuteEmitRegister(emitter, formatReg, textureFormat) &&
            ExecuteEmitRegister(emitter, formatXReg,
                                projected ? R200_TEXCOORD_PROJ : 0) &&
           ExecuteEmitRegister(emitter, sizeReg, textureSize) &&
           ExecuteEmitRegister(emitter, pitchReg, texturePitch) &&
           ExecuteEmitRegister(emitter, multiReg,
                               (unit && (options & RADEON3D_DRAW_PALETTE))
                                   ? R200_PASS2_COORDS_REG_2 : 0UL) &&
           ExecuteEmitRegister(emitter, offsetReg, textureAddress) &&
           /* white: what RADEON3D_TEX_BORDER_S samples outside the texture
            * (the register cache drops it after the first time) */
           ExecuteEmitRegister(emitter, unit ? R200_PP_BORDER_COLOR_1 : R200_PP_BORDER_COLOR_0,
                               0xffffffffUL);
}
static BOOL ValidExecuteScissor(struct Radeon3DEmitSurface *target,
                                ULONG left, ULONG top,
                                ULONG right, ULONG bottom)
{
    return left < right && top < bottom &&
           right <= target->Width && bottom <= target->Height;
}
static BOOL EmitExecuteState(struct Radeon3DEmitter *emitter,
                             const struct Radeon3DEmitState *state)
{
    const struct Radeon3DEmitSurface *color =
        state->ColorValid ? &state->Color : NULL;
    const struct Radeon3DEmitSurface *depth =
        state->DepthValid ? &state->Depth : NULL;
    const struct Radeon3DEmitSurface *texture =
        state->TextureValid ? &state->Texture : NULL;
    const struct Radeon3DEmitSurface *texture1 =
        state->Texture1Valid ? &state->Texture1 : NULL;
    ULONG options = state->Options;
    ULONG left = state->Left;
    ULONG top = state->Top;
    ULONG right = state->Right;
    ULONG bottom = state->Bottom;
    BOOL clearDepth = state->ClearDepth;
    BOOL fragmentStatePresent = state->FragmentStatePresent;
    BOOL extendedVertex = state->ExtendedVertex;
    BOOL hardwareTcl = state->HardwareTcl;
    ULONG textureOffset = state->TextureOffset;
    ULONG textureWidth = state->TextureWidth;
    ULONG textureHeight = state->TextureHeight;
    ULONG textureState = state->TextureState;
    ULONG fragmentState = state->FragmentState;
    ULONG textureBytes = state->TextureBytes;
    ULONG texture1Offset = state->Texture1Offset;
    ULONG texture1Width = state->Texture1Width;
    ULONG texture1Height = state->Texture1Height;
    ULONG texture1State = state->Texture1State;
    ULONG texture1Bytes = state->Texture1Bytes;
    ULONG vertexState = state->VertexState;
    ULONG fogColor = state->FogColor;
    ULONG seControl = R200_BFACE_SOLID | R200_FFACE_SOLID |
                      R200_FLAT_SHADE_VTX_LAST |
                      R200_DIFFUSE_SHADE_GOURAUD |
                      R200_ALPHA_SHADE_GOURAUD |
                      R200_VTX_PIX_CENTER_OGL |
                      R200_ROUND_MODE_ROUND |
                      R200_ROUND_PREC_4TH_PIX;
    ULONG format0 = R200_VTX_PK_RGBA << R200_VTX_COLOR_0_SHIFT;
    ULONG format1 = 0;
    ULONG ppControl = R200_TEX_BLEND_0_ENABLE;
    ULONG rbControl = ColorTargetControl(color);
    ULONG blendControl = R200_SRC_BLEND_GL_ONE | R200_DST_BLEND_GL_ZERO;
    ULONG ppMisc = R200_ALPHA_TEST_ALWAYS;
    ULONG zControl = R200_DEPTH_FORMAT_16BIT_INT_Z |
                     R200_STENCIL_TEST_ALWAYS;
    BOOL textured = (options & RADEON3D_DRAW_TEXTURED) != 0;
    BOOL textured1 = extendedVertex &&
                      (vertexState & RADEON3D_VERTEX_TEXTURE1) != 0;
    /* unit 1 bound without vertex coordinates (RADEON3D_DRAW_PALETTE) */
    BOOL palette = (options & RADEON3D_DRAW_PALETTE) && textured && texture1 &&
                   !textured1 && fragmentStatePresent;
    BOOL texGen = state->TexGen;
    BOOL texGen0 = texGen && state->TexGenState[0] !=
                   RADEON3D_TEXGEN_MODE_OFF;
    BOOL texGen1 = texGen && state->TexGenState[1] !=
                    RADEON3D_TEXGEN_MODE_OFF;
    BOOL sphereMap0 = texGen0 &&
        (state->TexGenState[0] & RADEON3D_TEXGEN_MODE_MASK) ==
            RADEON3D_TEXGEN_MODE_SPHERE_MAP;
    BOOL sphereMap1 = texGen1 &&
        (state->TexGenState[1] & RADEON3D_TEXGEN_MODE_MASK) ==
            RADEON3D_TEXGEN_MODE_SPHERE_MAP;
    BOOL normalVertex = state->NormalVertex;
    BOOL lighting = state->Lighting;
    BOOL fog = extendedVertex &&
               (vertexState & RADEON3D_VERTEX_FOG) != 0;
    BOOL perspective = hardwareTcl || (extendedVertex &&
                       (vertexState & RADEON3D_VERTEX_CLIP_COORDINATES) != 0);
    /* The semantic ABI always carries normalized S/T. ST_DENORMALIZED is for
     * rectangle/texel-space coordinates and must not follow POT layout. */
    BOOL denormalized = FALSE;
    BOOL useDepth = depth != NULL;
    ULONG depthFunc = (options & RADEON3D_DRAW_DEPTH_FUNC_MASK) >>
                      RADEON3D_DRAW_DEPTH_FUNC_SHIFT;
    ULONG outputFormat0 = R200_VTX_Z0 | R200_VTX_W0 |
                          (R200_VTX_FP_RGBA << R200_VTX_COLOR_0_SHIFT);
    ULONG outputFormat1 = 0;
    ULONG outputSelect = R200_OUTPUT_XYZW;
    ULONG tclControl = R200_UCP_IN_CLIP_SPACE;
    ULONG texProcControl0 = 0;
    ULONG texProcControl1 = 0x00543210UL;
    ULONG texProcControl2 = 0x00ffffffUL;
    ULONG perLightCtl[4] = {0, 0, 0, 0};
    ULONG lightModelCtl0 = R200_SPECULAR_LIGHTS |
                           R200_DIFFUSE_SPECULAR_COMBINE |
                           R200_LOCAL_LIGHT_VEC_GL;

    /* Texels rewritten in place stay invisible until the host read path is
     * invalidated: the texture cache keeps serving the old lines for the
     * surface address, and no texture-register rewrite evicts them. The
     * client marks in-place updates by changing the content serial carried
     * in the texture state; flush the HDP read buffer before the atom so
     * the next sampling draw re-reads VRAM. */
    if (((textureState ^ emitter->Live->TextureState) |
         (texture1State ^ emitter->Live->Texture1State)) &
        RADEON3D_TEX_CONTENT_MASK &&
        (!ExecuteEmitRegister(emitter, RADEON_HOST_PATH_CNTL,
                              RADEON_HDP_READ_BUFFER_INVALIDATE) ||
         !ExecuteEmitRegister(emitter, RADEON_HOST_PATH_CNTL, 0UL)))
        return FALSE;
    /* RADEON3D_DRAW_PALETTE: the palette row comes as unit 1's one texture
     * coordinate (the vertex's last dword): the R200's first shader pass
     * saw the previous primitive's vertex colour in shared tiles, so the
     * row cannot ride in the alpha */
    if (palette && MGLPPCPalVar < 2UL) {
        format1 |= 2UL << R200_VTX_TEX1_COMP_CNT_SHIFT;    /* s1,t1: 1 hung the R200 */
        outputFormat1 |= 2UL << R200_VTX_TEX1_COMP_CNT_SHIFT;
    }
    if (normalVertex)
        format0 |= R200_VTX_N0;
    if (sphereMap0 || sphereMap1)
        lightModelCtl0 |= R200_LOCAL_VIEWER | R200_NORMALIZE_NORMALS;
    if (lighting) {
        ULONG light;

        outputSelect |= R200_OUTPUT_COLOR_0;
        lightModelCtl0 |= R200_LIGHTING_ENABLE | R200_NORMALIZE_NORMALS;
        if (state->LightControl & RADEON3D_LIGHT_LOCAL_VIEWER)
            lightModelCtl0 |= R200_LOCAL_VIEWER;
        for (light = 0; light < 8UL; ++light) {
            ULONG shift = (light & 1UL) ? R200_LIGHT_1_SHIFT : 0UL;
            const ULONG *block = state->Lights[light];

            if (!(state->LightControl & (1UL << light)))
                continue;
            perLightCtl[light >> 1] |= (R200_LIGHT_ENABLE |
                                        R200_LIGHT_ENABLE_AMBIENT |
                                        R200_LIGHT_ENABLE_SPECULAR) <<
                                       shift;
            /* position W is a raw float dword; zero means directional */
            if (block[15])
                perLightCtl[light >> 1] |= R200_LIGHT_IS_LOCAL << shift;
            if (state->LightControl &
                (1UL << (RADEON3D_LIGHT_SPOT_SHIFT + light)))
                perLightCtl[light >> 1] |= R200_LIGHT_IS_SPOT << shift;
            if (state->LightControl &
                (1UL << (RADEON3D_LIGHT_ATTEN_SHIFT + light))) {
                perLightCtl[light >> 1] |=
                    R200_LIGHT_ENABLE_RANGE_ATTEN << shift;
                if (!block[20] && !block[21])
                    perLightCtl[light >> 1] |=
                        R200_LIGHT_CONSTANT_RANGE_ATTEN << shift;
            }
        }
    }

    if ((useDepth || perspective) &&
        !(hardwareTcl && (options & RADEON3D_DRAW_NO_Z)))
        format0 |= R200_VTX_Z0;
    if (perspective && !(hardwareTcl && (options & RADEON3D_DRAW_NO_W)))
        format0 |= R200_VTX_W0;
    if (textured) {
        format0 &= ~(3UL << R200_VTX_COLOR_0_SHIFT);
        if (fragmentStatePresent)
            format0 |= R200_VTX_PK_RGBA << R200_VTX_COLOR_0_SHIFT;
        format1 = 2UL << R200_VTX_TEX0_COMP_CNT_SHIFT;
        outputFormat1 |= 2UL << R200_VTX_TEX0_COMP_CNT_SHIFT;
        if (hardwareTcl && texGen0)
            outputSelect |= R200_OUTPUT_TEX_0;
        if (texGen0) {
            outputFormat1 &= ~(7UL << R200_VTX_TEX0_COMP_CNT_SHIFT);
            outputFormat1 |= 4UL << R200_VTX_TEX0_COMP_CNT_SHIFT;
            texProcControl0 |= R200_TEXGEN_TEXMAT_0_ENABLE |
                               R200_TEXMAT_0_ENABLE;
            texProcControl1 &= ~(R200_TEXGEN_INPUT_MASK << 0);
            texProcControl1 |= (sphereMap0 ? R200_TEXGEN_INPUT_SPHERE :
                                             R200_TEXGEN_INPUT_OBJ) << 0;
            texProcControl2 &= ~((state->TexGenState[0] &
                                  RADEON3D_TEXGEN_COMPONENTS) >> 4);
        }
        ppControl |= R200_TEX_0_ENABLE;
    }
    if (textured1) {
        format1 |= 2UL << R200_VTX_TEX1_COMP_CNT_SHIFT;
        outputFormat1 |= 2UL << R200_VTX_TEX1_COMP_CNT_SHIFT;
        if (hardwareTcl && texGen1)
            outputSelect |= R200_OUTPUT_TEX_1;
        if (texGen1) {
            outputFormat1 &= ~(7UL << R200_VTX_TEX1_COMP_CNT_SHIFT);
            outputFormat1 |= 4UL << R200_VTX_TEX1_COMP_CNT_SHIFT;
            texProcControl0 |= R200_TEXGEN_TEXMAT_1_ENABLE |
                               R200_TEXMAT_1_ENABLE;
            texProcControl1 &= ~(R200_TEXGEN_INPUT_MASK << 4);
            texProcControl1 |= (sphereMap1 ? R200_TEXGEN_INPUT_SPHERE :
                                             R200_TEXGEN_INPUT_OBJ) << 4;
            texProcControl2 &= ~((state->TexGenState[1] &
                                  RADEON3D_TEXGEN_COMPONENTS) >> 0);
        }
        ppControl |= R200_TEX_1_ENABLE | R200_TEX_BLEND_1_ENABLE;
    }
    if (fog) {
        format0 |= R200_VTX_DISCRETE_FOG;
        ppControl |= R200_FOG_ENABLE;
        seControl |= R200_FOG_SHADE_GOURAUD |
                      R200_DISC_FOG_SHADE_GOURAUD;
        /* Mesa's fixed-function R200 path always exports secondary colour
         * while fog is active.  RV280's fog interpolator requires that
         * companion output even when VTX_FOG selects the discrete scalar. */
        outputFormat0 |= R200_VTX_DISCRETE_FOG |
                         (R200_VTX_FP_RGBA << R200_VTX_COLOR_1_SHIFT);
        /* OUTPUT_DISCRETE_FOG is a programmable-vertex-output selector.
         * Fixed TCL exports fog from VTX_FMT; selecting it here reads an
         * unwritten result and collapses the blend factor to zero. */
        outputSelect |= R200_OUTPUT_COLOR_1;
    }
    /* Hardware TCL keeps the base PK_RGBA colour format: the record carries
     * the same packed ARGB dword as the non-TCL paths, and the TCL unit
     * accepts packed colour input. */
    if (useDepth) {
        rbControl |= R200_Z_ENABLE;
        if (clearDepth)
            zControl |= R200_Z_TEST_ALWAYS;
        else {
            static const ULONG depthTests[8] = {
                R200_Z_TEST_LESS, R200_Z_TEST_LEQUAL, R200_Z_TEST_EQUAL,
                R200_Z_TEST_GEQUAL, R200_Z_TEST_GREATER,
                R200_Z_TEST_NOTEQUAL, R200_Z_TEST_NEVER,
                R200_Z_TEST_ALWAYS
            };
            zControl |= depthTests[depthFunc];
        }
        if (clearDepth || (options & RADEON3D_DRAW_DEPTH_WRITE))
            zControl |= R200_Z_WRITE_ENABLE;
    }
    if (fragmentStatePresent &&
        (fragmentState & RADEON3D_FRAGMENT_ALPHA_TEST)) {
        static const ULONG alphaTests[8] = {
            R200_ALPHA_TEST_LESS, R200_ALPHA_TEST_LEQUAL,
            R200_ALPHA_TEST_EQUAL, R200_ALPHA_TEST_GEQUAL,
            R200_ALPHA_TEST_GREATER, R200_ALPHA_TEST_NOTEQUAL,
            R200_ALPHA_TEST_NEVER, R200_ALPHA_TEST_ALWAYS
        };
        ULONG alphaFunction = (fragmentState &
                               RADEON3D_FRAGMENT_ALPHA_FUNC_MASK) >>
                              RADEON3D_FRAGMENT_ALPHA_FUNC_SHIFT;
        ppControl |= R200_ALPHA_TEST_ENABLE;
        ppMisc = alphaTests[alphaFunction] |
                 ((fragmentState & RADEON3D_FRAGMENT_ALPHA_REF_MASK) >>
                  RADEON3D_FRAGMENT_ALPHA_REF_SHIFT);
    }
    if (fragmentStatePresent &&
        (fragmentState & RADEON3D_FRAGMENT_BLEND)) {
        static const ULONG sourceBlend[11] = {
            R200_SRC_BLEND_GL_ZERO, R200_SRC_BLEND_GL_ONE,
            R200_SRC_BLEND_GL_SRC_COLOR,
            R200_SRC_BLEND_GL_ONE_MINUS_SRC_COLOR,
            R200_SRC_BLEND_GL_DST_COLOR,
            R200_SRC_BLEND_GL_ONE_MINUS_DST_COLOR,
            R200_SRC_BLEND_GL_SRC_ALPHA,
            (39UL << 16), R200_SRC_BLEND_GL_DST_ALPHA,
            R200_SRC_BLEND_GL_ONE_MINUS_DST_ALPHA,
            R200_SRC_BLEND_GL_SRC_ALPHA_SATURATE
        };
        static const ULONG destinationBlend[10] = {
            R200_DST_BLEND_GL_ZERO, R200_DST_BLEND_GL_ONE,
            R200_DST_BLEND_GL_SRC_COLOR,
            R200_DST_BLEND_GL_ONE_MINUS_SRC_COLOR,
            R200_DST_BLEND_GL_DST_COLOR,
            R200_DST_BLEND_GL_ONE_MINUS_DST_COLOR,
            R200_DST_BLEND_GL_SRC_ALPHA,
            R200_DST_BLEND_GL_ONE_MINUS_SRC_ALPHA,
            R200_DST_BLEND_GL_DST_ALPHA,
            R200_DST_BLEND_GL_ONE_MINUS_DST_ALPHA
        };
        ULONG source = (fragmentState & RADEON3D_FRAGMENT_SRC_MASK) >>
                       RADEON3D_FRAGMENT_SRC_SHIFT;
        ULONG destination = (fragmentState & RADEON3D_FRAGMENT_DST_MASK) >>
                            RADEON3D_FRAGMENT_DST_SHIFT;
        rbControl |= R200_ALPHA_BLEND_ENABLE;
        blendControl = sourceBlend[source] | destinationBlend[destination];
        /* GL_EXT_blend_subtract, as Mesa r200_state.c: one equation for
         * colour and alpha (no separate RB3D_ABLENDCNTL). */
        if (fragmentState & RADEON3D_FRAGMENT_BLEND_RSUB)
            blendControl |= R200_COMB_FCN_RSUB_CLAMP;
        else if (fragmentState & RADEON3D_FRAGMENT_BLEND_SUB)
            blendControl |= R200_COMB_FCN_SUB_CLAMP;
    } else if (options & RADEON3D_DRAW_ALPHA_BLEND) {
        rbControl |= R200_ALPHA_BLEND_ENABLE;
        blendControl = R200_SRC_BLEND_GL_SRC_ALPHA |
                       R200_DST_BLEND_GL_ONE_MINUS_SRC_ALPHA;
    }

    if (hardwareTcl) {
        ULONG pointSize = (state->TransformFlags &
                           RADEON3D_TRANSFORM_POINT_SIZE_MASK) >>
                          RADEON3D_TRANSFORM_POINT_SIZE_SHIFT;
        if (state->TransformFlags & RADEON3D_TRANSFORM_FLAT_SHADE) {
            /* GL flat shade is SE_CNTL field value 1; clearing GOURAUD alone
             * selects 0 = SOLID, which samples the unprogrammed solid-colour
             * path and draws nothing visible. */
            seControl &= ~R200_DIFFUSE_SHADE_MASK;
            seControl |= R200_DIFFUSE_SHADE_FLAT;
        }
        if (state->TransformFlags & RADEON3D_TRANSFORM_POLYGON_LINE) {
            seControl &= ~(R200_BFACE_SOLID | R200_FFACE_SOLID);
            seControl |= R200_BFACE_LINE | R200_FFACE_LINE;
        } else if (state->TransformFlags &
                   RADEON3D_TRANSFORM_POLYGON_POINT) {
            seControl &= ~(R200_BFACE_SOLID | R200_FFACE_SOLID);
            seControl |= R200_BFACE_POINT | R200_FFACE_POINT;
        }
        if (state->TransformFlags & RADEON3D_TRANSFORM_FRONT_CCW) {
            seControl |= R200_FFACE_CULL_CCW;
            tclControl |= R200_CULL_FRONT_IS_CCW;
        }
        if (state->TransformFlags & RADEON3D_TRANSFORM_CULL_FRONT)
            tclControl |= R200_CULL_FRONT;
        if (state->TransformFlags & RADEON3D_TRANSFORM_CULL_BACK)
            tclControl |= R200_CULL_BACK;
        if (!ExecuteEmitRegister(emitter, R200_RE_POINTSIZE,
                                 pointSize | (1024UL << 16)) ||
            !ExecuteEmitRegister(emitter, R200_SE_LINE_WIDTH, 16UL))
            return FALSE;
        /* RE_POINTSIZE is programmed above for completeness, but the hardware
         * ignores it for point primitives under TCL: measured on RV280, every
         * point rasterises one pixel whatever this register, the point-sprite
         * vport scale, or SE_TCL_POINT_SPRITE_CNTL contain. minigl.library
         * sizes points itself instead (EmitSizedPoints), so nothing further is
         * emitted here. See GLITCH_HUNT_FINDINGS.md. */
    }
    if (perspective &&
        (!ExecuteEmitRegister(emitter,R200_SE_VPORT_XSCALE,
                              hardwareTcl ? state->Viewport[0] :
                                  UnsignedHalfFloatBits(color->Width)) ||
         !ExecuteEmitRegister(emitter,R200_SE_VPORT_XOFFSET,
                              hardwareTcl ? state->Viewport[1] :
                                  UnsignedHalfFloatBits(color->Width)) ||
         !ExecuteEmitRegister(emitter,R200_SE_VPORT_YSCALE,
                              hardwareTcl ? state->Viewport[2] :
                                  (UnsignedHalfFloatBits(color->Height) |
                                   0x80000000UL)) ||
         !ExecuteEmitRegister(emitter,R200_SE_VPORT_YOFFSET,
                              hardwareTcl ? state->Viewport[3] :
                                  UnsignedHalfFloatBits(color->Height)) ||
         !ExecuteEmitRegister(emitter,R200_SE_VPORT_ZSCALE,
                              hardwareTcl ? state->Viewport[4] : 0x3f000000UL) ||
         !ExecuteEmitRegister(emitter,R200_SE_VPORT_ZOFFSET,
                              hardwareTcl ? state->Viewport[5] : 0x3f000000UL)))
        return FALSE;
    if (!ExecuteEmitRegister(emitter, R200_SE_VAP_CNTL_STATUS, 0) ||
        !ExecuteEmitRegister(emitter, R200_SE_VAP_CNTL,
                               (hardwareTcl ? R200_VAP_TCL_ENABLE :
                                perspective ? 0UL : R200_VAP_FORCE_W_TO_ONE) |
                                  (9UL << R200_VAP_VF_MAX_VTX_NUM_SHIFT)) ||
        !ExecuteEmitRegister(emitter, R200_SE_VTX_STATE_CNTL,
                              R200_VSC_UPDATE_USER_COLOR_0_ENABLE) ||
         !ExecuteEmitRegister(emitter, R200_SE_VTE_CNTL,
                               (denormalized ? R200_VTX_ST_DENORMALIZED : 0) |
                                   (perspective ? R200_VPORT_X_SCALE_ENA |
                                      R200_VPORT_X_OFFSET_ENA |
                                      R200_VPORT_Y_SCALE_ENA |
                                      R200_VPORT_Y_OFFSET_ENA |
                                      R200_VPORT_Z_SCALE_ENA |
                                      R200_VPORT_Z_OFFSET_ENA |
                                      R200_VTX_W0_FMT : 0)) ||
        !ExecuteEmitRegister(emitter, R200_SE_VTX_FMT_0, format0) ||
        !ExecuteEmitRegister(emitter, R200_SE_VTX_FMT_1, format1) ||
        (hardwareTcl &&
         (!ExecuteEmitRegister(emitter,R200_SE_TCL_OUTPUT_VTX_FMT_0,
                               outputFormat0) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_OUTPUT_VTX_FMT_1,
                               outputFormat1) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_OUTPUT_VTX_COMP_SEL,
                               outputSelect) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_0,
                               0x00000000UL) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_1,
                               0x00000302UL) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_2,
                               0x09080706UL) ||
           !ExecuteEmitRegister(emitter,R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_3,
                                0x00000b0aUL) ||
           !ExecuteEmitRegister(emitter,R200_SE_TCL_MATRIX_SEL_2,2UL) ||
           !ExecuteEmitRegister(emitter,R200_SE_TCL_MATRIX_SEL_3,
                                3UL << R200_TEXMAT_0_SHIFT |
                                4UL << R200_TEXMAT_1_SHIFT) ||
          (normalVertex &&
           (!ExecuteEmitRegister(emitter,R200_SE_TCL_MATRIX_SEL_0,
                                 0UL) ||
            !ExecuteEmitRegister(emitter,R200_SE_TCL_MATRIX_SEL_1,
                                 1UL))) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_LIGHT_MODEL_CTL_0,
                               lightModelCtl0) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_LIGHT_MODEL_CTL_1,
                               0xffff1111UL) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_PER_LIGHT_CTL_0,
                               perLightCtl[0]) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_PER_LIGHT_CTL_1,
                               perLightCtl[1]) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_PER_LIGHT_CTL_2,
                               perLightCtl[2]) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_PER_LIGHT_CTL_3,
                               perLightCtl[3]) ||
           !ExecuteEmitRegister(emitter,R200_SE_TCL_TEX_PROC_CTL_2,
                                texProcControl2) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_TEX_PROC_CTL_3,
                               0x00543210UL) ||
           !ExecuteEmitRegister(emitter,R200_SE_TCL_TEX_PROC_CTL_0,
                                texProcControl0) ||
           !ExecuteEmitRegister(emitter,R200_SE_TCL_TEX_PROC_CTL_1,
                                texProcControl1) ||
          !ExecuteEmitRegister(emitter,R200_SE_TC_TEX_CYL_WRAP_CTL,0) ||
          !ExecuteEmitRegister(emitter,R200_SE_TCL_UCP_VERT_BLEND_CTL,
                               tclControl))) ||
        !ExecuteEmitRegister(emitter, R200_SE_CNTL, seControl) ||
        !ExecuteEmitRegister(emitter, R200_PP_MISC, ppMisc) ||
        !ExecuteEmitRegister(emitter, R200_PP_CNTL, ppControl) ||
        !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_0,
                              textured && fragmentStatePresent &&
                                      (textureState & RADEON3D_TEX_MODULATE)
                                  ? R200_TXC_ARG_A_R0_COLOR |
                                        R200_TXC_ARG_B_DIFFUSE_COLOR
                              : textured ? R200_TXC_ARG_C_R0_COLOR
                                       : R200_TXC_ARG_C_DIFFUSE_COLOR) ||
        /* GL_MGL_texture_env_rgb_scale: GL_RGB_SCALE 2 on a modulated
         * unit 0 (Mesa r200_texstate.c's RGBshift in the same field). */
        !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_0,
                             R200_TXC_CLAMP_0_1 |
                                 R200_TXC_OUTPUT_REG_R0 |
                                 (textured && fragmentStatePresent &&
                                          (textureState & RADEON3D_TEX_MODULATE) &&
                                          (textureState & RADEON3D_TEX_SCALE_2X)
                                      ? R200_TXC_SCALE_2X : 0UL)) ||
        /* GL_MODULATE multiplies alpha as well as colour: without the
         * diffuse term Quake 3's alphaGen vertex/entity fades (smoke,
         * blood, explosions) drew at full texture alpha. */
        !ExecuteEmitRegister(emitter, R200_PP_TXABLEND_0,
                              textured && fragmentStatePresent &&
                                      (textureState & RADEON3D_TEX_MODULATE)
                                  ? R200_TXA_ARG_A_R0_ALPHA |
                                        R200_TXA_ARG_B_DIFFUSE_ALPHA
                              : textured ? R200_TXA_ARG_C_R0_ALPHA
                                       : R200_TXA_ARG_C_DIFFUSE_ALPHA) ||
        !ExecuteEmitRegister(emitter, R200_PP_TXABLEND2_0,
                              R200_TXA_CLAMP_0_1 |
                                  R200_TXA_OUTPUT_REG_R0 |
                                  (textured && fragmentStatePresent &&
                                           (textureState & RADEON3D_TEX_MODULATE) &&
                                           (textureState & RADEON3D_TEX_ALPHA_SCALE_2X)
                                       ? R200_TXA_SCALE_2X : 0UL)) ||
        (textured1 &&
         (!ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_1,
                                (texture1State & RADEON3D_TEX_MODULATE)
                                    ? R200_TXC_ARG_A_R1_COLOR |
                                          R200_TXC_ARG_B_R0_COLOR
                                    : R200_TXC_ARG_C_R1_COLOR) ||
          !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_1,
                               R200_TXC_CLAMP_0_1 |
                                   R200_TXC_OUTPUT_REG_R0) ||
          !ExecuteEmitRegister(emitter, R200_PP_TXABLEND_1,
                                (texture1State & RADEON3D_TEX_MODULATE)
                                    ? R200_TXA_ARG_A_R1_ALPHA |
                                          R200_TXA_ARG_B_R0_ALPHA
                                    : R200_TXA_ARG_C_R1_ALPHA) ||
          !ExecuteEmitRegister(emitter, R200_PP_TXABLEND2_1,
                               R200_TXA_CLAMP_0_1 |
                                   R200_TXA_OUTPUT_REG_R0))) ||
        !ExecuteEmitRegister(emitter, R200_PP_CNTL_X, 0))
        return FALSE;
    /* RADEON3D_DRAW_PALETTE: the two-pass fragment shader (Mesa
     * r200_fragshader.c). Pass 1 fetches unit 0 (the index, into R0) and
     * has unit 2 pass coordinate set 1 through (the row, into R2; unit 1
     * in both passes hung the R200), and builds R2 = (index, row); pass 2
     * fetches unit 1 at R2 (into R1): colour R1 x diffuse (x2 with the
     * unit's scale), alpha R1's. */
    if (palette &&
        (!ExecuteEmitRegister(emitter, R200_PP_CNTL,
                              (ppControl & ~R200_TEX_0_ENABLE) |
                                  R200_MULTI_PASS_ENABLE | R200_TEX_1_ENABLE) ||
         (MGLPPCPalVar == 0UL
          ? /* pass 1: unit 2 passes coordinate set 1 (the row) into R2;
             * R2.g = R2.r (the row), then R2.r = R0.r (the index) */
            (!ExecuteEmitRegister(emitter, R200_PP_TXMULTI_CTL_2,
                                  R200_PASS1_TXFORMAT_LOOKUP_DISABLE |
                                      R200_PASS1_ST_ROUTE_STQ1) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_8,
                                  R200_TXC_ARG_C_R2_COLOR |
                                      (R200_TXC_REPL_RED << R200_TXC_REPL_ARG_C_SHIFT)) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_8,
                                  R200_TXC_CLAMP_0_1 | R200_TXC_OUTPUT_REG_R2 |
                                      R200_TXC_OUTPUT_MASK_G) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_9, R200_TXC_ARG_C_R0_COLOR) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_9,
                                  R200_TXC_CLAMP_0_1 | R200_TXC_OUTPUT_REG_R2 |
                                      R200_TXC_OUTPUT_MASK_R))
          : /* R2.r = R0.r (the index), R2.g = the vertex alpha (the row) */
            (!ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_8, R200_TXC_ARG_C_R0_COLOR) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_8,
                                  R200_TXC_CLAMP_0_1 | R200_TXC_OUTPUT_REG_R2 |
                                      R200_TXC_OUTPUT_MASK_R) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_9, R200_TXC_ARG_C_DIFFUSE_ALPHA) ||
             !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_9,
                                  R200_TXC_CLAMP_0_1 | R200_TXC_OUTPUT_REG_R2 |
                                      R200_TXC_OUTPUT_MASK_G))) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXABLEND_8, 0UL) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXABLEND2_8, 0UL) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXABLEND_9, 0UL) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXABLEND2_9, 0UL) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND_0,
                              R200_TXC_ARG_A_R1_COLOR | R200_TXC_ARG_B_DIFFUSE_COLOR) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXCBLEND2_0,
                              R200_TXC_CLAMP_0_1 | R200_TXC_OUTPUT_REG_R0 |
                                  ((textureState & RADEON3D_TEX_SCALE_2X)
                                       ? R200_TXC_SCALE_2X : 0UL)) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXABLEND_0, R200_TXA_ARG_C_R1_ALPHA) ||
         !ExecuteEmitRegister(emitter, R200_PP_TXABLEND2_0,
                              R200_TXA_CLAMP_0_1 | R200_TXA_OUTPUT_REG_R0) ||
         !ExecuteEmitRegister(emitter, R200_PP_CNTL_X,
                              R200_PPX_TEX_0_ENABLE |
                                  (MGLPPCPalVar == 0UL ? R200_PPX_TEX_2_ENABLE : 0UL) |
                                  R200_PPX_OUTPUT_REG_2 |
                                  (3UL << R200_PPX_FPS_INST0_ENABLE_SHIFT))))
        return FALSE;

    if (textured &&
        !EmitExecuteTexture(emitter, texture, 0, options,
                             fragmentStatePresent,
                             textureOffset, textureWidth, textureHeight,
                              textureState, textureBytes,
                              texGen0 && (state->TexGenState[0] &
                                          RADEON3D_TEXGEN_GEN_Q)))
        return FALSE;
    if ((textured1 || palette) &&
        !EmitExecuteTexture(emitter, texture1, 1, options, TRUE,
                             texture1Offset, texture1Width, texture1Height,
                              texture1State, texture1Bytes,
                              texGen1 && (state->TexGenState[1] &
                                          RADEON3D_TEXGEN_GEN_Q)))
        return FALSE;
    if (fog &&
        !ExecuteEmitRegister(emitter, R200_PP_FOG_COLOR,
                             fogColor | R200_FOG_USE_VTX_FOG))
        return FALSE;
    if (useDepth &&
        (!ExecuteEmitRegister(emitter, R200_RB3D_DEPTHOFFSET,
                              depth->GpuAddress) ||
         !ExecuteEmitRegister(emitter, R200_RB3D_DEPTHPITCH,
                              depth->Pitch / 2UL) ||
         !ExecuteEmitRegister(emitter, R200_RB3D_ZSTENCILCNTL, zControl)))
        return FALSE;

    if (!ExecuteEmitRegister(emitter, R200_RE_AUX_SCISSOR_CNTL, 0) ||
        !ExecuteEmitRegister(emitter,R200_RE_CNTL,R200_SCISSOR_ENABLE |
                                (perspective ? R200_PERSPECTIVE_ENABLE : 0)) ||
        !ExecuteEmitRegister(emitter, R200_RE_TOP_LEFT,
                                left | (top << 16)) ||
        !ExecuteEmitRegister(emitter, R200_RE_WIDTH_HEIGHT,
                                (right - 1UL) | ((bottom - 1UL) << 16)) ||
        !ExecuteEmitRegister(emitter, R200_RB3D_PLANEMASK,
                                 (options & RADEON3D_EXEC_SUPPRESS_COLOR_WRITE)
                                     ? 0UL : 0xffffffffUL) ||
        !ExecuteEmitRegister(emitter, R200_RB3D_BLENDCNTL,
                                blendControl) ||
        /* RB3D_PLANEMASK only applies with PLANE_MASK_ENABLE set (Mesa
         * r200 sets it in RB3D_CNTL); without it a zero mask still wrote
         * colour, which is why depth-only clears used to blend instead. */
        !ExecuteEmitRegister(emitter, RADEON_RB3D_CNTL,
                             (options & RADEON3D_EXEC_SUPPRESS_COLOR_WRITE)
                                 ? rbControl | R200_PLANE_MASK_ENABLE
                                 : rbControl) ||
        !ExecuteEmitRegister(emitter, R200_RB3D_COLOROFFSET,
                                color->GpuAddress) ||
        !ExecuteEmitRegister(emitter, R200_RB3D_COLORPITCH,
                             color->Pitch / SurfaceBytesPerPixel(color) |
                                 (color->Tiled ? (1UL << 16) : 0UL)))
        return FALSE;
    /* The guard-clip scalars and the MVP upload are emitted separately by
     * EmitExecuteStateCached(), which caches them across records. */
    return TRUE;
}
extern unsigned long MGLPPCStateMemo;  /* MGLPPC_NOSTATEMEMO=1: 0 */

/* The bytes of a capture SameExecuteState reads for an unlit state. */
#define STATE_MEMO_BASE_DWORDS \
    (offsetof(struct Radeon3DEmitState, GlobalAmbient) / sizeof(ULONG))

/* memo's pairs that differ from from's list (a register from's list
 * lacks, or another value): from's values are on the card, so these are
 * all a switch from from's state writes. A slot both lists' registers
 * share only puts a pair in the delta needlessly. */
static void BuildStateMemoDelta(struct Radeon3DStateMemo *memo,
                                struct Radeon3DStateMemo *from)
{
    ULONG keys[128], values[128], index, n = 0;

    for (index = 0; index < 128UL; ++index)
        keys[index] = 0;
    for (index = 0; index < from->Pairs; ++index) {
        ULONG reg = from->List[2UL * index];
        ULONG slot = (reg >> 2) & 127UL;

        if (keys[slot] && keys[slot] != reg)
            keys[slot] = 1UL;           /* two registers: matches neither */
        else {
            keys[slot] = reg;
            values[slot] = from->List[2UL * index + 1UL];
        }
    }
    for (index = 0; index < memo->Pairs; ++index) {
        ULONG reg = memo->List[2UL * index];
        ULONG value = memo->List[2UL * index + 1UL];
        ULONG slot = (reg >> 2) & 127UL;

        if (keys[slot] == reg && values[slot] == value)
            continue;
        memo->Delta[2UL * n] = reg;
        memo->Delta[2UL * n + 1UL] = value;
        n++;
    }
    memo->DeltaPairs = n;
    memo->DeltaFrom = from;
}

static void StateMemoHeld(struct Radeon3DEmitter *emitter,
                          struct Radeon3DStateMemo *memo)
{
    emitter->MemoLast = memo;
    emitter->MemoLastWrites = emitter->RegWrites;
    emitter->MemoLastGen = emitter->RegCacheGen;
}

/* A state emitted before, again: the same register list through the
 * register cache. The host-path invalidate depends on the live capture,
 * not on the state, so it is decided here as EmitExecuteState does. */
static BOOL ReplayStateMemo(struct Radeon3DEmitter *emitter,
                            const struct Radeon3DStateMemo *memo,
                            const struct Radeon3DEmitState *state)
{
    const ULONG *list = memo->List;
    ULONG pairs = memo->Pairs, index;
    struct Radeon3DStateMemo *from = emitter->MemoLast;
    ULONG gen = emitter->RegCacheGen;
    ULONG *words = emitter->Words;
    ULONG count = emitter->Count;

    if (((state->TextureState ^ emitter->Live->TextureState) |
         (state->Texture1State ^ emitter->Live->Texture1State)) &
        RADEON3D_TEX_CONTENT_MASK &&
        (!ExecuteEmitRegister(emitter, RADEON_HOST_PATH_CNTL,
                              RADEON_HDP_READ_BUFFER_INVALIDATE) ||
         !ExecuteEmitRegister(emitter, RADEON_HOST_PATH_CNTL, 0UL)))
        return FALSE;
    if (!gen || emitter->MemoLastWrites != emitter->RegWrites ||
        emitter->MemoLastGen != gen)
        from = NULL;
    if (from == memo)
        pairs = 0;          /* the card holds this list already */
    else if (from) {
        if (memo->DeltaFrom != from)
            BuildStateMemoDelta(memo, from);
        list = memo->Delta;
        pairs = memo->DeltaPairs;
    }
    count = emitter->Count;
    for (index = 0; index < memo->Touches; ++index)
        (void)*memo->Touch[index];
    for (index = 0; index < pairs; ++index, list += 2) {
        ULONG reg = list[0], value = list[1];
        ULONG slot = (reg >> 2) & 127UL;

        if (gen && emitter->RegCacheTag[slot] == gen &&
            emitter->RegCacheKey[slot] == reg &&
            emitter->RegCacheValue[slot] == value)
            continue;
        if (count + 2UL > RADEON3D_MAX_BATCH_DWORDS) {
            emitter->Count = count;
            return FALSE;
        }
        words[count] = RADEON_CP_PACKET0(reg, 0);
        words[count + 1UL] = value;
        count += 2UL;
        emitter->RegCacheTag[slot] = gen;
        emitter->RegCacheKey[slot] = reg;
        emitter->RegCacheValue[slot] = value;
        emitter->RegWrites++;
    }
    emitter->Count = count;
    StateMemoHeld(emitter, (struct Radeon3DStateMemo *)memo);
    return TRUE;
}

/* EmitExecuteState through the memo: replay a matching entry, or emit
 * in full while recording into the next entry. */
static BOOL EmitExecuteStateMemo(struct Radeon3DEmitter *emitter,
                                 const struct Radeon3DEmitState *state)
{
    struct Radeon3DStateMemo *memo;
    ULONG index;

    for (index = 0; index < RADEON3D_STATE_MEMO_ENTRIES; ++index) {
        memo = &emitter->Memo[index];
        if (memo->Valid && SameExecuteState(&memo->State, state))
            return ReplayStateMemo(emitter, memo, state);
    }
    memo = &emitter->Memo[emitter->MemoNext++ & (RADEON3D_STATE_MEMO_ENTRIES - 1UL)];
    memo->Valid = FALSE;
    memo->Pairs = 0;
    memo->Touches = 0;
    memo->DeltaFrom = NULL;
    for (index = 0; index < RADEON3D_STATE_MEMO_ENTRIES; ++index)
        if (emitter->Memo[index].DeltaFrom == memo)
            emitter->Memo[index].DeltaFrom = NULL;
    if (emitter->MemoLast == memo)
        emitter->MemoLast = NULL;
    emitter->MemoRec = memo;
    emitter->MemoRecBad = FALSE;
    if (!EmitExecuteState(emitter, state)) {
        emitter->MemoRec = NULL;
        return FALSE;
    }
    emitter->MemoRec = NULL;
    if (!emitter->MemoRecBad) {
        const ULONG *from = (const ULONG *)state;
        ULONG *to = (ULONG *)&memo->State;

        for (index = 0; index < STATE_MEMO_BASE_DWORDS; ++index)
            to[index] = from[index];
        memo->Valid = TRUE;
        StateMemoHeld(emitter, memo);
    }
    return TRUE;
}

static BOOL EmitExecuteStateCached(struct Radeon3DEmitter *emitter,
                                   const struct Radeon3DEmitState *state)
{
    ULONG index;
    BOOL textureOnly = FALSE;

    if (!emitter->StateValid || !SameExecuteState(emitter->Live, state)) {
        BOOL unit0 = FALSE, unit1 = FALSE;

        if (emitter->StateValid &&
            TextureOnlyDelta(emitter->Live, state, &unit0, &unit1)) {
            BOOL texGen0 = state->TexGen &&
                state->TexGenState[0] != RADEON3D_TEXGEN_MODE_OFF;
            BOOL texGen1 = state->TexGen &&
                state->TexGenState[1] != RADEON3D_TEXGEN_MODE_OFF;

            textureOnly = TRUE;
            if (unit0 && state->TextureValid &&
                !EmitExecuteTexture(emitter, &state->Texture, 0,
                                    state->Options,
                                    state->FragmentStatePresent,
                                    state->TextureOffset,
                                    state->TextureWidth,
                                    state->TextureHeight,
                                    state->TextureState,
                                    state->TextureBytes,
                                    texGen0 &&
                                    (state->TexGenState[0] &
                                     RADEON3D_TEXGEN_GEN_Q)))
                return FALSE;
            if (unit1 && state->Texture1Valid &&
                !EmitExecuteTexture(emitter, &state->Texture1, 1,
                                    state->Options, TRUE,
                                    state->Texture1Offset,
                                    state->Texture1Width,
                                    state->Texture1Height,
                                    state->Texture1State,
                                    state->Texture1Bytes,
                                    texGen1 &&
                                    (state->TexGenState[1] &
                                     RADEON3D_TEXGEN_GEN_Q)))
                return FALSE;
        } else if (MGLPPCStateMemo && !state->Lighting) {
            if (!EmitExecuteStateMemo(emitter, state))
                return FALSE;
        } else if (!EmitExecuteState(emitter, state))
            return FALSE;
        PromoteExecuteState(emitter);
        emitter->StateValid = TRUE;
    }
    if (state->HardwareTcl) {
        if (!emitter->GuardClipEmitted) {
            if (!ExecuteEmitGuardClipState(emitter))
                return FALSE;
            emitter->GuardClipEmitted = TRUE;
        }
        if (!emitter->MatrixValid) {
            emitter->MatrixValid = TRUE;
            for (index = 0; index < 16UL; ++index)
                emitter->Matrix[index] = state->ModelProjection[index];
            if (!ExecuteEmitMatrix(emitter, state->ModelProjection,
                                   R200_VS_MATRIX_2_MVP, TRUE))
                return FALSE;
        } else {
            for (index = 0; index < 16UL; ++index)
                if (emitter->Matrix[index] != state->ModelProjection[index]) {
                    for (; index < 16UL; ++index)
                        emitter->Matrix[index] =
                            state->ModelProjection[index];
                    if (!ExecuteEmitMatrix(emitter, state->ModelProjection,
                                           R200_VS_MATRIX_2_MVP, TRUE))
                        return FALSE;
                    break;
                }
        }
        for (index = 0; index < 2UL; ++index) {
            ULONG component;
            ULONG vectorAddress = index ? R200_VS_MATRIX_4_TEX1 :
                                         R200_VS_MATRIX_3_TEX0;

            if (state->TexGenState[index] == RADEON3D_TEXGEN_MODE_OFF)
                continue;
            if (!emitter->TexGenMatrixValid[index]) {
                emitter->TexGenMatrixValid[index] = TRUE;
                for (component = 0; component < 16UL; ++component)
                    emitter->TexGenMatrix[index][component] =
                        state->TexGenMatrix[index][component];
                if (!ExecuteEmitMatrix(emitter, state->TexGenMatrix[index],
                                       vectorAddress, TRUE))
                    return FALSE;
                continue;
            }
            for (component = 0; component < 16UL; ++component)
                if (emitter->TexGenMatrix[index][component] !=
                    state->TexGenMatrix[index][component]) {
                    for (; component < 16UL; ++component)
                        emitter->TexGenMatrix[index][component] =
                            state->TexGenMatrix[index][component];
                    if (!ExecuteEmitMatrix(emitter,
                                           state->TexGenMatrix[index],
                                           vectorAddress, TRUE))
                        return FALSE;
                    break;
                }
        }
        if (state->NormalVertex) {
            const ULONG *sources[2];
            BOOL *valid[2];
            ULONG *shadow[2];
            static const ULONG addresses[2] = {R200_VS_MATRIX_0_MV,
                                               R200_VS_MATRIX_1_INV_MV};
            ULONG which;

            sources[0] = state->ModelView;
            sources[1] = state->InvModelView;
            valid[0] = &emitter->ModelViewValid;
            valid[1] = &emitter->InvModelViewValid;
            shadow[0] = emitter->ModelView;
            shadow[1] = emitter->InvModelView;
            for (which = 0; which < 2UL; ++which) {
                BOOL changed = !*valid[which];

                for (index = 0; index < 16UL; ++index)
                    if (shadow[which][index] != sources[which][index]) {
                        changed = TRUE;
                        break;
                    }
                if (!changed)
                    continue;
                *valid[which] = TRUE;
                for (index = 0; index < 16UL; ++index)
                    shadow[which][index] = sources[which][index];
                if (!ExecuteEmitMatrix(emitter, sources[which],
                                       addresses[which], which == 0UL))
                    return FALSE;
            }
        }
        /* TextureOnlyDelta excludes matrices, which still need the updates
         * above, but proves the lighting payload itself is unchanged. */
        if (state->Lighting && !textureOnly) {
            ULONG light;

            if (!ExecuteEmitVectorBlock(emitter, R200_VS_GLOBAL_AMBIENT_ADDR,
                                        1UL, state->GlobalAmbient, 4UL) ||
                !ExecuteEmitVectorBlock(emitter, R200_VS_EYE_VECTOR_ADDR,
                                        1UL, state->EyeVector, 4UL))
                return FALSE;
            /* Mesa encodes the material-shininess scalar page as
             * SS_MAT_0_SHININESS - 0x100 via its SCALARS2 command. */
            if (!ExecuteEmitVectorBlock(emitter, R200_VS_MAT_0_EMISS,
                                        1UL, state->Material, 16UL) ||
                !ExecuteEmitScalarBlock(emitter,
                                        R200_SS_MAT_0_SHININESS - 0x100UL,
                                        1UL, state->Material + 16UL, 1UL))
                return FALSE;
            for (light = 0; light < 8UL; ++light) {
                if (!(state->LightControl & (1UL << light)))
                    continue;
                if (!ExecuteEmitVectorBlock(
                        emitter, R200_VS_LIGHT_AMBIENT_ADDR + light,
                        R200_LIGHT_VECTOR_STRIDE, state->Lights[light],
                        RADEON3D_LIGHT_BLOCK_VECTOR_DWORDS) ||
                    !ExecuteEmitScalarBlock(
                        emitter, R200_SS_LIGHT_DCD_ADDR + light,
                        R200_LIGHT_VECTOR_STRIDE,
                        state->Lights[light] +
                            RADEON3D_LIGHT_BLOCK_VECTOR_DWORDS,
                        RADEON3D_LIGHT_BLOCK_SCALAR_DWORDS))
                    return FALSE;
            }
        }
    }
    return TRUE;
}
static BOOL EmitExecuteVertices(struct Radeon3DEmitter *emitter,
                                  const ULONG *vertices, ULONG vertexCount,
                                  BOOL useDepth, BOOL textured,
                                  BOOL fragmentStatePresent,
                                  BOOL extendedVertex, BOOL hardwareTcl,
                                  BOOL normalVertex, BOOL compactVertex,
                                  ULONG vertexState,
                                  ULONG primitiveType,
                                  const struct Radeon3DEmitSurface *color)
{
    BOOL perspective=hardwareTcl || (extendedVertex &&
                     (vertexState & RADEON3D_VERTEX_CLIP_COORDINATES));
    BOOL noW = hardwareTcl && compactVertex && !normalVertex &&
               !(vertexState & (RADEON3D_VERTEX_TEXTURE1 | RADEON3D_VERTEX_FOG)) &&
               emitter->Live && (emitter->Live->Options & RADEON3D_DRAW_NO_W);
    BOOL noZ = noW && (emitter->Live->Options & RADEON3D_DRAW_NO_Z);
    /* RADEON3D_DRAW_PALETTE: one more dword, the palette row (unit 1's s) */
    BOOL pal = noW && textured && (emitter->Live->Options & RADEON3D_DRAW_PALETTE) && MGLPPCPalVar < 2UL;
    ULONG tclStride = hardwareTcl ?
        (compactVertex ? (normalVertex ? 10UL :
                          (vertexState & RADEON3D_VERTEX_TEXTURE1) ? 9UL :
                          noW ? (noZ ? 3UL : 4UL) + (textured ? 2UL : 0UL) + (pal ? 2UL : 0UL) :
                          7UL) :
         normalVertex ? RADEON3D_EXEC_HW_TCL_NORMAL_VERTEX_DWORDS :
                        RADEON3D_EXEC_HW_TCL_VERTEX_DWORDS) : 0UL;
    ULONG dwordsPerVertex = hardwareTcl ?
        (noZ ? 3UL : noW ? 4UL : 5UL) + (normalVertex ? 3UL : 0UL) +
              (textured ? 2UL : 0UL) + (pal ? 2UL : 0UL) +
              ((vertexState & RADEON3D_VERTEX_TEXTURE1) ? 2UL : 0UL) +
              ((vertexState & RADEON3D_VERTEX_FOG) ? 1UL : 0UL) :
        3UL + ((useDepth || perspective) ? 1UL : 0UL) +
                               (perspective ? 1UL : 0UL) +
                               (textured ? (fragmentStatePresent ? 2UL : 1UL) : 0UL) +
                              ((extendedVertex &&
                                (vertexState & RADEON3D_VERTEX_FOG))
                                   ? 1UL : 0UL) +
                             ((extendedVertex &&
                               (vertexState & RADEON3D_VERTEX_TEXTURE1))
                                   ? 2UL : 0UL);
    ULONG vertexDwords = vertexCount * dwordsPerVertex;
    ULONG vertex;

    if (emitter->CommitVbuf) {
        UBYTE components[6];
        UBYTE offsets[6];
        UBYTE kinds[6];
        ULONG addr[6], strides[6];
        const ULONG *stream = emitter->CommitStream;
        ULONG arrays = 0;
        ULONG array;
        ULONG payload;
        ULONG colorOffset = normalVertex ? 7UL : noZ ? 2UL : noW ? 3UL : 4UL;

        /* DEBUG (render investigation): publish the VAP descriptor decision
         * for this draw so the frontend's record logger can print it beside
         * what it serialized. No I/O here: the values are plain globals. */
        R200EmitDbgOptions = emitter->Live ? emitter->Live->Options : 0UL;
        R200EmitDbgVertexState = vertexState;
        R200EmitDbgVertexCount = vertexCount;
        R200EmitDbgTextured = textured ? 1UL : 0UL;
        R200EmitDbgNormal = normalVertex ? 1UL : 0UL;
        R200EmitDbgCompact = compactVertex ? 1UL : 0UL;
        R200EmitDbgStride = tclStride;
        R200EmitDbgColorOff = colorOffset;
        R200EmitDbgSTOff = normalVertex ? 8UL : 5UL;
        R200EmitDbgTexGen = (R200EmitDbgOptions & RADEON3D_DRAW_TEXGEN) ? 1UL : 0UL;

        /* Vertex data is fetched from the segment by the hardware. The
         * VAP needs one array descriptor per active attribute. The arrays
         * are interleaved in one segment record, so they share a stride but
         * start at the position/normal/fog/color/texture dword offsets.
         * VBUF_2 then fires the primitive with WALK_LIST. Hardware TCL
         * is mandatory: SE_VTX_FMT describes the vertex layout. */
        if (!hardwareTcl)
            return FALSE;
        components[arrays] = noZ ? 2 : noW ? 3 : 4;
        kinds[arrays] = 0;
        offsets[arrays++] = 0;
        if (normalVertex) {
            components[arrays] = 3;
            kinds[arrays] = 1;
            offsets[arrays++] = 4;
        }
        if (vertexState & RADEON3D_VERTEX_FOG) {
            components[arrays] = 1;
            kinds[arrays] = 1;
            offsets[arrays++] = normalVertex ? 12 : 9;
        }
        if (!textured || fragmentStatePresent) {
            components[arrays] = 1;
            kinds[arrays] = 3;
            offsets[arrays++] = (UBYTE)colorOffset;
        }
        if (textured) {
            components[arrays] = 2;
            kinds[arrays] = 4;
            offsets[arrays++] = (UBYTE)(normalVertex ? 8UL : noZ ? 3UL : noW ? 4UL : 5UL);
        }
        if (vertexState & RADEON3D_VERTEX_TEXTURE1) {
            components[arrays] = 2;
            kinds[arrays] = 1;
            offsets[arrays++] = (UBYTE)(normalVertex ? 10UL : 7UL);
        }
        if (pal) {
            components[arrays] = 2;
            kinds[arrays] = 1;
            offsets[arrays++] = (UBYTE)((noZ ? 3UL : 4UL) + 2UL);
        }
        for (array = 0; array < arrays; ++array) {
            ULONG k = kinds[array];
            if (stream && (k == 0 || k == 3 || k == 4)) {
                ULONG e = k == 0 ? 0UL : k == 3 ? 2UL : 4UL;
                addr[array] = stream[e];
                strides[array] = stream[e + 1UL];
            } else {
                addr[array] = emitter->CommitVbufAddress +
                              (ULONG)offsets[array] * 4UL;
                strides[array] = tclStride;
            }
        }
        payload = 1UL + (arrays >> 1) * 3UL + (arrays & 1UL) * 2UL;
        if (!ExecuteEmitWord(
                emitter,
                RADEON_CP_PACKET3(R200_CP_CMD_3D_LOAD_VBPNTR,
                                  payload - 1UL)) ||
            !ExecuteEmitWord(emitter, arrays))
            return FALSE;
        for (array = 0; array + 1UL < arrays; array += 2UL) {
            if (!ExecuteEmitWord(
                    emitter,
                    components[array] | (strides[array] << 8) |
                        ((ULONG)components[array + 1UL] << 16) |
                        (strides[array + 1UL] << 24)) ||
                !ExecuteEmitWord(emitter, addr[array]) ||
                !ExecuteEmitWord(emitter, addr[array + 1UL]))
                return FALSE;
        }
        if (array < arrays &&
            (!ExecuteEmitWord(emitter,
                              components[array] | (strides[array] << 8)) ||
             !ExecuteEmitWord(emitter, addr[array])))
            return FALSE;
        if (emitter->CommitIndexOffset)
            /* Indexed draw (Mesa r200FireEB): vertexCount is the index
             * count; the 16-bit list lives in the segment after the
             * draw's unique vertices and the CP fetches it. */
            return ExecuteEmitWord(
                       emitter,
                       RADEON_CP_PACKET3(R200_CP_CMD_3D_DRAW_INDX_2, 0UL)) &&
                   ExecuteEmitWord(emitter,
                                   (vertexCount << 16) |
                                       R200_CP_VC_CNTL_PRIM_WALK_IND |
                                       R200_VF_TCL_OUTPUT_VTX_ENABLE |
                                       primitiveType) &&
                   ExecuteEmitWord(
                       emitter,
                       RADEON_CP_PACKET3(R200_CP_CMD_INDX_BUFFER, 2UL)) &&
                   ExecuteEmitWord(emitter,
                                   (0x80UL << 24) | (0UL << 16) | 0x810UL) &&
                   ExecuteEmitWord(emitter,
                                   emitter->CommitSegmentGpuBase +
                                       emitter->CommitIndexOffset) &&
                   ExecuteEmitWord(emitter, (vertexCount + 1UL) >> 1);
        return ExecuteEmitWord(
                   emitter,
                   RADEON_CP_PACKET3(R200_CP_CMD_3D_DRAW_VBUF_2, 0UL)) &&
               ExecuteEmitWord(emitter,
                               (vertexCount << 16) |
                                   R200_CP_VC_CNTL_PRIM_WALK_LIST |
                                   R200_VF_TCL_OUTPUT_VTX_ENABLE |
                                   primitiveType);
    }

    if (noW) {
        /* x,y,z,colour[,s,t]: the record's 6-dword vertices less the
         * unused texture pair when untextured */
        ULONG *output;

        if (emitter->Count + 2UL + vertexDwords > RADEON3D_MAX_BATCH_DWORDS ||
            !ExecuteEmitWord(emitter,
                             RADEON_CP_PACKET3(R200_CP_CMD_3D_DRAW_IMMD_2,
                                               vertexDwords)) ||
            !ExecuteEmitWord(emitter,
                              (vertexCount << 16) |
                                  R200_CP_VC_CNTL_PRIM_WALK_RING |
                                  R200_VF_TCL_OUTPUT_VTX_ENABLE |
                                  primitiveType))
            return FALSE;
        output = emitter->Words + emitter->Count;
        for (vertex = 0; vertex < vertexCount; ++vertex) {
            const ULONG *input = vertices + vertex * tclStride;
            ULONG c = noZ ? 2UL : 3UL;     /* the colour's dword */

            if (!ValidFloat(input[0]) || !ValidFloat(input[1]) ||
                (!noZ && !ValidFloat(input[2])) ||
                (textured && (!ValidTextureCoordinate(input[c + 1UL]) ||
                              !ValidTextureCoordinate(input[c + 2UL]))))
                return FALSE;
            *output++ = input[0];
            *output++ = input[1];
            if (!noZ)
                *output++ = input[2];
            *output++ = input[c];
            if (textured) {
                *output++ = input[c + 1UL];
                *output++ = input[c + 2UL];
            }
            if (pal) {
                *output++ = input[c + 3UL];
                *output++ = input[c + 4UL];
            }
        }
        emitter->Count = (ULONG)(output - emitter->Words);
        return TRUE;
    }
    if (hardwareTcl &&
        !(vertexState & (RADEON3D_VERTEX_TEXTURE1 |
                         RADEON3D_VERTEX_FOG))) {
        /* The common TCL vertex shapes emit a contiguous prefix of their
         * record: 0..9 textured with normals, 0..7 unlit with normals,
         * 0..6 textured without normals. Validate every dword once, then
         * block-copy the prefix instead of paying a bounds-checked call
         * per emitted dword. Compact records omit only the unit-1/fog
         * tail; inactive unit-0 coordinates remain in their ABI stride. */
        /* The prefix length doubles as the first-unset-dword index: unit 1
         * starts at dword 10 (normals) or 7 (plain), and an untextured
         * record's unit-0 pair is itself required to be zero. */
        ULONG emitted = normalVertex ? (textured ? 10UL : 8UL) :
                        textured ? 7UL : 5UL;
        ULONG stride = tclStride;

        if (emitter->Count + 2UL + vertexDwords >
                RADEON3D_MAX_BATCH_DWORDS)
            return FALSE;
        if (!ExecuteEmitWord(emitter,
                             RADEON_CP_PACKET3(R200_CP_CMD_3D_DRAW_IMMD_2,
                                               vertexDwords)) ||
            !ExecuteEmitWord(emitter,
                              (vertexCount << 16) |
                                  R200_CP_VC_CNTL_PRIM_WALK_RING |
                                  R200_VF_TCL_OUTPUT_VTX_ENABLE |
                                  primitiveType))
            return FALSE;
        for (vertex = 0; vertex < vertexCount; ++vertex) {
            const ULONG *input = vertices + vertex * stride;
            ULONG *output = emitter->Words + emitter->Count;
            ULONG index;

            if (!ValidFloat(input[0]) || !ValidFloat(input[1]) ||
                !ValidFloat(input[2]) || !ValidFloat(input[3]) ||
                (normalVertex && (!ValidFloat(input[4]) ||
                                  !ValidFloat(input[5]) ||
                                  !ValidFloat(input[6]))) ||
                (textured
                     ? (!ValidTextureCoordinate(
                            input[normalVertex ? 8UL : 5UL]) ||
                        !ValidTextureCoordinate(
                            input[normalVertex ? 9UL : 6UL]))
                     : (input[normalVertex ? 8UL : 5UL] ||
                        input[normalVertex ? 9UL : 6UL])))
                return FALSE;
            /* Full-stride records must carry zero dwords for every unset
             * feature; compact records simply end at the prefix. For an
             * untextured record the walk starts on the unit-0 pair the
             * check above already cleared -- two redundant loads, kept
             * because the pair must still be rejected in compact records,
             * where this walk does not run. */
            if (!compactVertex)
                for (index = emitted; index < stride; ++index)
                    if (input[index])
                        return FALSE;
            for (index = 0; index < emitted; ++index)
                output[index] = input[index];
            emitter->Count += emitted;
        }
        return TRUE;
    }
    if (!ExecuteEmitWord(emitter,
                         RADEON_CP_PACKET3(R200_CP_CMD_3D_DRAW_IMMD_2,
                                           vertexDwords)) ||
        !ExecuteEmitWord(emitter,
                          (vertexCount << 16) |
                              R200_CP_VC_CNTL_PRIM_WALK_RING |
                              (hardwareTcl ? R200_VF_TCL_OUTPUT_VTX_ENABLE : 0) |
                              primitiveType))
        return FALSE;
    if (!hardwareTcl && !extendedVertex && !perspective &&
        emitter->Count + vertexDwords <= RADEON3D_MAX_BATCH_DWORDS) {
        /* Screen-space vertices (MiniGL's flat and clipped 2D paths): the
         * checks and words of the loop below for this shape, with the batch
         * room tested once instead of per word. */
        ULONG *output = emitter->Words + emitter->Count;
        BOOL texCheck = fragmentStatePresent && textured;

        for (vertex = 0; vertex < vertexCount; ++vertex) {
            const ULONG *input = vertices + vertex * RADEON3D_EXEC_VERTEX_DWORDS;

            if (color &&
                (!ValidScreenCoordinate(input[0], color->Width) ||
                 !ValidScreenCoordinate(input[1], color->Height) ||
                 !ValidUnitFloat(input[2]) ||
                 (texCheck ? (!ValidTextureCoordinate(input[3]) ||
                              !ValidTextureCoordinate(input[4]))
                           : (!ValidUnitFloat(input[3]) ||
                              !ValidUnitFloat(input[4]))) ||
                 (!textured && (input[3] || input[4]))))
                return FALSE;
            *output++ = input[0];
            *output++ = input[1];
            if (useDepth)
                *output++ = input[2];
            if (textured) {
                if (fragmentStatePresent)
                    *output++ = input[5];
                *output++ = input[3];
                *output++ = input[4];
            } else {
                *output++ = input[5];
            }
        }
        emitter->Count = (ULONG)(output - emitter->Words);
        return TRUE;
    }
    for (vertex = 0; vertex < vertexCount; ++vertex) {
        const ULONG *input = vertices + vertex *
            (hardwareTcl ? tclStride :
             extendedVertex ? RADEON3D_EXEC_EXTENDED_VERTEX_DWORDS
                       : RADEON3D_EXEC_VERTEX_DWORDS);

        if (hardwareTcl) {
            /* The packed ARGB colour dword is shared with the non-TCL paths;
             * it needs no float validation. With normals the triple sits
             * between W and colour and every later dword shifts by three. */
            ULONG colorIndex = normalVertex ? 7UL : 4UL;
            ULONG st0Index = normalVertex ? 8UL : 5UL;
            ULONG st1Index = normalVertex ? 10UL : 7UL;
            ULONG fogIndex = normalVertex ? 12UL : 9UL;

            if (!ValidFloat(input[0]) || !ValidFloat(input[1]) ||
                !ValidFloat(input[2]) || !ValidFloat(input[3]) ||
                (normalVertex && (!ValidFloat(input[4]) ||
                                  !ValidFloat(input[5]) ||
                                  !ValidFloat(input[6]))) ||
                (textured && (!ValidTextureCoordinate(input[st0Index]) ||
                              !ValidTextureCoordinate(input[st0Index +
                                                            1UL]))) ||
                (!textured && (input[st0Index] ||
                               input[st0Index + 1UL])) ||
                (vertexState & RADEON3D_VERTEX_TEXTURE1
                     ? (!ValidTextureCoordinate(input[st1Index]) ||
                        !ValidTextureCoordinate(input[st1Index + 1UL]))
                      : (input[st1Index] || input[st1Index + 1UL])) ||
                /* compact strides end before the fog slot */
                (vertexState & RADEON3D_VERTEX_FOG
                     ? !ValidUnitFloat(input[fogIndex])
                      : !compactVertex && input[fogIndex]))
                return FALSE;
            if (!ExecuteEmitWord(emitter,input[0]) ||
                !ExecuteEmitWord(emitter,input[1]) ||
                !ExecuteEmitWord(emitter,input[2]) ||
                !ExecuteEmitWord(emitter,input[3]))
                return FALSE;
            if (normalVertex &&
                (!ExecuteEmitWord(emitter,input[4]) ||
                 !ExecuteEmitWord(emitter,input[5]) ||
                 !ExecuteEmitWord(emitter,input[6])))
                return FALSE;
            /* An immediate vertex follows SE_VTX_FMT_0's bit order: the
             * discrete fog (bit 8) comes after the normal (bit 6) and before
             * the colours (bit 11 up), as in the VBPNTR array list above --
             * not in the record's order, where fog is the last dword. Sent
             * last, the card read the colour as the fog factor and every
             * later dword one slot early: inline fogged draws came out in
             * wrong, often inverted-looking colours. */
            if ((vertexState & RADEON3D_VERTEX_FOG) &&
                !ExecuteEmitWord(emitter,input[fogIndex]))
                return FALSE;
            if (!ExecuteEmitWord(emitter,input[colorIndex]))
                return FALSE;
            if (textured &&
                (!ExecuteEmitWord(emitter,input[st0Index]) ||
                 !ExecuteEmitWord(emitter,input[st0Index + 1UL])))
                return FALSE;
            if ((vertexState & RADEON3D_VERTEX_TEXTURE1) &&
                (!ExecuteEmitWord(emitter,input[st1Index]) ||
                 !ExecuteEmitWord(emitter,input[st1Index + 1UL])))
                return FALSE;
            continue;
        }

        if (color &&
            ((perspective ? (!ValidFloat(input[0]) ||
                              !ValidFloat(input[1]) ||
                              !ValidFloat(input[2]))
                          : (!ValidScreenCoordinate(input[0],color->Width) ||
                             !ValidScreenCoordinate(input[1],color->Height) ||
                             !ValidUnitFloat(input[2]))) ||
             (fragmentStatePresent && textured
                  ? (!ValidTextureCoordinate(input[3]) ||
                     !ValidTextureCoordinate(input[4]))
                  : (!ValidUnitFloat(input[3]) ||
                     !ValidUnitFloat(input[4]))) ||
             (!textured && (input[3] || input[4])) ||
             (extendedVertex &&
              (vertexState & RADEON3D_VERTEX_TEXTURE1
                   ? (!ValidTextureCoordinate(input[6]) ||
                      !ValidTextureCoordinate(input[7]))
                   : (input[6] || input[7]))) ||
             (extendedVertex &&
               (vertexState & RADEON3D_VERTEX_FOG
                    ? !ValidUnitFloat(input[8])
                     : (vertexState & RADEON3D_VERTEX_CLIP_COORDINATES)
                           ? !ValidPositiveFloat(input[8])
                          : input[8] != 0))))
            return FALSE;
        if (!ExecuteEmitWord(emitter, input[0]) ||
            !ExecuteEmitWord(emitter, input[1]))
            return FALSE;
        if ((useDepth || perspective) && !ExecuteEmitWord(emitter,input[2]))
            return FALSE;
        if (perspective && !ExecuteEmitWord(emitter,input[8]))
            return FALSE;
        if (extendedVertex && (vertexState & RADEON3D_VERTEX_FOG) &&
            !ExecuteEmitWord(emitter, input[8]))
            return FALSE;
        if (extendedVertex && !ExecuteEmitWord(emitter, input[5]))
            return FALSE;
        if (textured) {
            if (fragmentStatePresent && !extendedVertex &&
                !ExecuteEmitWord(emitter, input[5]))
                return FALSE;
            if (!ExecuteEmitWord(emitter, input[3]) ||
                !ExecuteEmitWord(emitter, input[4]))
                return FALSE;
        } else if (!extendedVertex && !ExecuteEmitWord(emitter, input[5]))
            return FALSE;
        if (extendedVertex && (vertexState & RADEON3D_VERTEX_TEXTURE1) &&
            (!ExecuteEmitWord(emitter, input[6]) ||
              !ExecuteEmitWord(emitter, input[7])))
            return FALSE;
    }
    return TRUE;
}
BOOL Radeon3DEmitClear(                             struct Radeon3DEmitter *emitter,
                             const ULONG *record, ULONG length)
{
    struct Radeon3DEmitSurface *color;
    struct Radeon3DEmitSurface *depth;
    struct Radeon3DEmitState *state = emitter->Build;
    ULONG clearMask;
    ULONG vertices[6UL * RADEON3D_EXEC_VERTEX_DWORDS];
    ULONG vertex;
    /* Loaded once, as in Radeon3DEmitDraw: the record is the caller's live
     * buffer, so validating one load and emitting from a second would let a
     * concurrent writer put an unchecked rectangle into RE_WIDTH_HEIGHT. */
    ULONG depthHandle;
    ULONG clearColor, clearDepthValue;
    ULONG scissorLeft, scissorTop, scissorRight, scissorBottom;
    static const UBYTE corners[12] = {0, 0, 1, 0, 1, 1,
                                      0, 0, 1, 1, 0, 1};

    ClearExecuteState(state, EMIT_STATE_BASE_DWORDS);
    if (length != RADEON3D_EXEC_CLEAR_DWORDS)
        return FALSE;
    depthHandle = record[3];
    color = ExecuteSurface(emitter, record[2]);
    depth = ExecuteSurface(emitter, depthHandle);
    clearMask = record[4];
    clearColor = record[5];
    clearDepthValue = record[6];
    scissorLeft = record[7];
    scissorTop = record[8];
    scissorRight = record[9];
    scissorBottom = record[10];
    if (!clearMask || (clearMask & ~RADEON3D_CLEAR_MASK) ||
        !ValidColorTarget(emitter, color) ||
        ((clearMask & RADEON3D_CLEAR_DEPTH) &&
         (!ValidDepthTarget(depth, color) ||
          !ValidUnitFloat(clearDepthValue))) ||
        (!(clearMask & RADEON3D_CLEAR_DEPTH) && depthHandle) ||
        !ValidExecuteScissor(color, scissorLeft, scissorTop,
                             scissorRight, scissorBottom))
        return FALSE;
    for (vertex = 0; vertex < 6UL; ++vertex) {
        ULONG *output = vertices + vertex * RADEON3D_EXEC_VERTEX_DWORDS;

        output[0] = UnsignedFloatBits(corners[vertex * 2UL]
                                         ? scissorRight
                                         : scissorLeft);
        output[1] = UnsignedFloatBits(corners[vertex * 2UL + 1UL]
                                         ? scissorBottom
                                         : scissorTop);
        output[2] = clearDepthValue;
        output[3] = 0;
        output[4] = 0;
        output[5] = clearColor;
    }
    if (color) {
        state->Color = *color;
        state->ColorValid = TRUE;
    } else {
        state->ColorValid = FALSE;
    }
    if (depth) {
        state->Depth = *depth;
        state->DepthValid = TRUE;
    } else {
        state->DepthValid = FALSE;
    }
    state->Options = (clearMask & RADEON3D_CLEAR_COLOR)
                        ? 0UL : RADEON3D_EXEC_SUPPRESS_COLOR_WRITE;
    if (!(clearMask & RADEON3D_CLEAR_COLOR) && emitter->ClearBlend) {
        /* A depth-only clear must not touch colour. RB3D_PLANEMASK alone does
         * not suppress the write on this hardware (the 6-vertex clear quad
         * painted the clear colour over the rectangle, which is what put the
         * black boxes behind the HUD face and the 3D ammo icon), so make the
         * quad a no-op blend as well: src ZERO, dst ONE leaves the
         * destination colour unchanged while the Z write still happens. */
        state->FragmentStatePresent = TRUE;
        state->FragmentState = RADEON3D_FRAGMENT_BLEND |
                               (0UL << RADEON3D_FRAGMENT_SRC_SHIFT) |
                               (1UL << RADEON3D_FRAGMENT_DST_SHIFT);
    }
    state->Left = scissorLeft;
    state->Top = scissorTop;
    state->Right = scissorRight;
    state->Bottom = scissorBottom;
    state->ClearDepth = (clearMask & RADEON3D_CLEAR_DEPTH) != 0;
    /* A clear must always re-emit its full state. A depth-only clear relies
     * on RB3D_PLANEMASK == 0 being programmed for this draw; if the state
     * cache considers the clear's state unchanged it leaves the previous
     * draw's planemask (0xffffffff) armed and the 6-vertex clear quad paints
     * the clear colour over the cleared rectangle (the black boxes behind
     * the HUD face/3D icons). Force the emission. */
    emitter->StateValid = FALSE;
    return EmitExecuteStateCached(emitter, state) &&
           EmitExecuteVertices(emitter, vertices, 6UL, depth != NULL,
                                FALSE, FALSE, FALSE, FALSE, FALSE, FALSE,
                                0,
                                R200_CP_VC_CNTL_PRIM_TYPE_TRI_LIST, NULL);
}
#if MGLPPC_PROFILE
/* Profile builds: Radeon3DEmitDraw's time in validation+decode, state
 * emission and vertex emission (timebase ticks), for the LIVE report. */
ULONG R200EmitPhase[3];
static __inline__ ULONG EmitTb(void) { ULONG t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
#define EMIT_PHASE(i, start) (R200EmitPhase[i] += EmitTb() - (start))
#endif

static BOOL Radeon3DEmitDrawBody(struct Radeon3DEmitter *emitter,
                                 const ULONG *record, ULONG length,
                                 ULONG primitiveType);

BOOL Radeon3DEmitDraw(                             struct Radeon3DEmitter *emitter,
                             const ULONG *record, ULONG length,
                             ULONG primitiveType)
{
    return Radeon3DEmitDrawBody(emitter, record, length, primitiveType);
}

static BOOL Radeon3DEmitDrawBody(struct Radeon3DEmitter *emitter,
                                 const ULONG *record, ULONG length,
                                 ULONG primitiveType)
{
    R3DStatDraws++;
#if MGLPPC_PROFILE
    ULONG phaseStart = EmitTb();
#endif
    struct Radeon3DEmitSurface *color;
    struct Radeon3DEmitSurface *depth;
    struct Radeon3DEmitSurface *texture;
    struct Radeon3DEmitSurface *texture1 = NULL;
    struct Radeon3DEmitState *state = emitter->Build;
    ULONG options;
    ULONG vertexCount;
    const ULONG *vertices;
    ULONG headerDwords;
    ULONG textureOffset = 0, textureWidth = 0, textureHeight = 0;
    ULONG textureState = 0, fragmentState = 0, textureBytes = 0;
    ULONG texture1Offset = 0, texture1Width = 0, texture1Height = 0;
    ULONG texture1State = 0, texture1Bytes = 0, vertexState = 0;
    ULONG fogColor = 0;
    ULONG levels = 1, minFilter = 0, sourceBlend = 0, destinationBlend = 0;
    ULONG levels1 = 1, minFilter1 = 0;
    ULONG vertexStride;
    ULONG commitOffset = 0;
    BOOL compactVertex;
    BOOL textured;
    BOOL textured1, unit1Bound;
    BOOL fog;
    BOOL perspective;
    BOOL useDepth;
    BOOL fragmentStatePresent;
    BOOL extendedVertex;
    BOOL hardwareTcl;
    BOOL texGen;
    BOOL normalVertex;
    BOOL lighting;
    ULONG matrixBase;
    ULONG lightControlIndex;
    ULONG lightBlockBase;
    ULONG enabledLights;
    ULONG texGenMode0;
    ULONG texGenMode1;
    /* Every record dword that is both validated and consumed is loaded once
     * into a local here. The chain lives in the caller's memory and is not
     * snapshotted, so validating one load and emitting from a second load of
     * the same address would let a concurrent writer slip an unchecked value
     * past the check -- for the scissor that means an RE_WIDTH_HEIGHT past
     * the colour allocation, which is the only bound the raster has. */
    ULONG scissorLeft, scissorTop, scissorRight, scissorBottom;
    ULONG depthHandle, textureHandle, texture1Handle = 0;
    ULONG textureSize = 0, texture1Size = 0;
    ULONG transformFlags = 0;
    ULONG texGenState0 = 0, texGenState1 = 0;
    ULONG lightControl = 0;

#if defined(__m68k__) || defined(__mc68000__)
    if ((R3DFastEnable || emitter->FastAllowed) && emitter->FastValid &&
        emitter->CommitVbuf &&
        length == emitter->FastLength && primitiveType == emitter->FastPrim) {
        const ULONG *prev = emitter->FastRec;
        ULONG i;
        BOOL texDiff = FALSE, mtxDiff = FALSE, other = FALSE;

        for (i = 0; i < length; ++i)
            if (record[i] != prev[i]) {
                if (i == 10UL)
                    continue;
                if (i == 4UL || i == 11UL)
                    texDiff = TRUE;
                else if (i >= 21UL && i < 37UL)
                    mtxDiff = TRUE;
                else {
                    if (i < 48UL)
                        R3DStatFastOther[i]++;
                    other = TRUE;
                    break;
                }
            }
        if (!other) {
            struct Radeon3DEmitState *b = emitter->Build;
            const ULONG *from = (const ULONG *)emitter->Live;
            ULONG *to = (ULONG *)b;
            BOOL ok = emitter->StateValid;

            for (i = 0; ok && i < EMIT_STATE_BASE_DWORDS; ++i)
                to[i] = from[i];
            if (ok && texDiff) {
                struct Radeon3DEmitSurface *tex, *col, *dep = NULL;
                ULONG tSize = record[12], tState = record[13];
                ULONG tW = (tSize & 0xffffUL) + 1UL, tH = (tSize >> 16) + 1UL;
                ULONG tLevels = ((tState & RADEON3D_TEX_LEVELS_MASK) >>
                                 RADEON3D_TEX_LEVELS_SHIFT) + 1UL;
                ULONG tMin = (tState & RADEON3D_TEX_MIN_MASK) >>
                             RADEON3D_TEX_MIN_SHIFT;
                ULONG tBytes = 0;

                col = ExecuteSurface(emitter, record[2]);
                if (emitter->FastUseDepth)
                    dep = ExecuteSurface(emitter, record[3]);
                tex = ExecuteSurface(emitter, record[4]);
                if (!emitter->FastTextured || !tex || !col ||
                    (emitter->FastUseDepth && !dep) ||
                    (tState & ~(RADEON3D_TEX_STATE_MASK |
                                RADEON3D_TEX_CONTENT_MASK)) ||
                    tMin > RADEON3D_TEX_MIN_LINEAR_MIPMAP_LINEAR ||
                    !ValidTextureTargetWithState(tex, col, dep, record[11],
                                                 tW, tH, tLevels, tState,
                                                 &tBytes) ||
                    (tMin >= RADEON3D_TEX_MIN_NEAREST_MIPMAP_NEAREST &&
                     tLevels == 1UL))
                    ok = FALSE;
                else {
                    b->Texture = *tex;
                    b->TextureValid = TRUE;
                    b->TextureOffset = record[11];
                    b->TextureWidth = tW;
                    b->TextureHeight = tH;
                    b->TextureState = tState;
                    b->TextureBytes = tBytes;
                }
            }
            if (ok && mtxDiff)
                for (i = 0; i < 16UL; ++i) {
                    if (!ValidFloat(record[21UL + i])) {
                        ok = FALSE;
                        break;
                    }
                    b->ModelProjection[i] = record[21UL + i];
                }
            if (ok) {
                const struct Radeon3DEmitSurface *col =
                    ExecuteSurface(emitter, record[2]);
                if (!col)
                    return FALSE;
                emitter->CommitIndexOffset = emitter->CommitIndexOffsets
                    ? emitter->CommitIndexOffsets[emitter->CommitDrawIndex]
                    : 0UL;
                emitter->CommitStream =
                    (emitter->CommitStreams &&
                     emitter->CommitStreams[emitter->CommitDrawIndex * 6UL])
                        ? emitter->CommitStreams +
                              emitter->CommitDrawIndex * 6UL
                        : NULL;
                emitter->CommitVbufAddress = emitter->CommitSegmentGpuBase +
                    emitter->CommitVertexOffsets[emitter->CommitDrawIndex++];
                if (!EmitExecuteStateCached(emitter, b) ||
                    !EmitExecuteVertices(emitter, record + length,
                                         record[10], emitter->FastUseDepth,
                                         emitter->FastTextured,
                                         emitter->FastFragment,
                                         emitter->FastExtended, TRUE,
                                         FALSE, emitter->FastCompact,
                                         emitter->FastVertexState,
                                         primitiveType, col)) {
                    emitter->FastValid = FALSE;
                    return FALSE;
                }
                for (i = 0; i < length; ++i)
                    emitter->FastRec[i] = record[i];
                R3DStatFast++;
                return TRUE;
            }
        }
    }
    emitter->FastValid = FALSE;
#endif
    ClearExecuteState(state, EMIT_STATE_BASE_DWORDS);
    if (length < RADEON3D_EXEC_DRAW_HEADER_DWORDS)
        return FALSE;
    depthHandle = record[3];
    textureHandle = record[4];
    color = ExecuteSurface(emitter, record[2]);
    depth = ExecuteSurface(emitter, depthHandle);
    texture = ExecuteSurface(emitter, textureHandle);
    options = record[5];
    fragmentStatePresent =
        (options & RADEON3D_DRAW_FRAGMENT_STATE) != 0;
    extendedVertex = (options & RADEON3D_DRAW_EXTENDED_VERTEX) != 0;
    hardwareTcl = (options & RADEON3D_DRAW_HW_TCL) != 0;
    texGen = (options & RADEON3D_DRAW_TEXGEN) != 0;
    normalVertex = (options & RADEON3D_DRAW_NORMALS) != 0;
    lighting = (options & RADEON3D_DRAW_LIGHTING) != 0;
    compactVertex = (options & RADEON3D_DRAW_COMPACT_VERTEX) != 0;
    if (lighting)
        normalVertex = TRUE;
    headerDwords = texGen ? RADEON3D_EXEC_DRAW_TEXGEN_HEADER_DWORDS :
                   hardwareTcl ? RADEON3D_EXEC_DRAW_HW_TCL_HEADER_DWORDS :
                    extendedVertex ? RADEON3D_EXEC_DRAW_EXTENDED_HEADER_DWORDS
                           : fragmentStatePresent
                               ? RADEON3D_EXEC_DRAW_FRAGMENT_HEADER_DWORDS
                                     : RADEON3D_EXEC_DRAW_HEADER_DWORDS;
    matrixBase = headerDwords;
    if (hardwareTcl && normalVertex) {
        /* Model-view then inverse model-view, 16 dwords each. */
        headerDwords += RADEON3D_EXEC_NORMAL_MATRICES_DWORDS;
    }
    lightControlIndex = 0;
    lightBlockBase = 0;
    enabledLights = 0;
    if (lighting && hardwareTcl) {
        lightControlIndex = headerDwords + 8UL;
        lightBlockBase = headerDwords +
                         RADEON3D_EXEC_LIGHT_STATE_DWORDS;
        headerDwords += RADEON3D_EXEC_LIGHT_STATE_DWORDS;
    }
    vertexStride = hardwareTcl ?
        (compactVertex ? (normalVertex ? 10UL :
                          (options & RADEON3D_DRAW_NO_W)
                              ? ((options & RADEON3D_DRAW_NO_Z) ? 3UL : 4UL) +
                                ((options & RADEON3D_DRAW_TEXTURED) ? 2UL : 0UL) +
                                ((options & RADEON3D_DRAW_TEXTURED) &&
                                 (options & RADEON3D_DRAW_PALETTE) && MGLPPCPalVar < 2UL ? 2UL : 0UL)
                              : 7UL) :
         normalVertex ? RADEON3D_EXEC_HW_TCL_NORMAL_VERTEX_DWORDS :
                        RADEON3D_EXEC_HW_TCL_VERTEX_DWORDS) :
        extendedVertex ? RADEON3D_EXEC_EXTENDED_VERTEX_DWORDS
                       : RADEON3D_EXEC_VERTEX_DWORDS;
    if (emitter->CommitVbuf) {
        emitter->CommitIndexOffset = emitter->CommitIndexOffsets
            ? emitter->CommitIndexOffsets[emitter->CommitDrawIndex] : 0UL;
        emitter->CommitStream =
            (emitter->CommitStreams &&
             emitter->CommitStreams[emitter->CommitDrawIndex * 6UL])
                ? emitter->CommitStreams + emitter->CommitDrawIndex * 6UL
                : NULL;
        commitOffset =
            emitter->CommitVertexOffsets[emitter->CommitDrawIndex++];
        emitter->CommitVbufAddress = emitter->CommitSegmentGpuBase +
                                     commitOffset;
    }
    if (length < headerDwords) {
        if (emitter->CommitVbuf)
            emitter->FailStage = 20UL;
        return FALSE;
    }
    if (lighting && hardwareTcl) {
        ULONG scan;

        lightControl = record[lightControlIndex];
        enabledLights = lightControl &
                        RADEON3D_LIGHT_CONTROL_ENABLED_MASK;
        scan = enabledLights;
        while (scan) {
            headerDwords += (scan & 1UL) ?
                RADEON3D_EXEC_LIGHT_BLOCK_DWORDS : 0UL;
            scan >>= 1;
        }
    }
    if (length < headerDwords)
        return FALSE;
    scissorLeft = record[6];
    scissorTop = record[7];
    scissorRight = record[8];
    scissorBottom = record[9];
    vertexCount = record[10];
    vertices = record + headerDwords;
    textured = (options & RADEON3D_DRAW_TEXTURED) != 0;
    useDepth = (options & (RADEON3D_DRAW_DEPTH_LESS |
                           RADEON3D_DRAW_DEPTH_WRITE)) != 0;
    if (fragmentStatePresent) {
        textureOffset = record[11];
        textureSize = record[12];
        textureWidth = (textureSize & 0xffffUL) + 1UL;
        textureHeight = (textureSize >> 16) + 1UL;
        textureState = record[13];
        fragmentState = record[14];
        levels = ((textureState & RADEON3D_TEX_LEVELS_MASK) >>
                  RADEON3D_TEX_LEVELS_SHIFT) + 1UL;
        minFilter = (textureState & RADEON3D_TEX_MIN_MASK) >>
                    RADEON3D_TEX_MIN_SHIFT;
        sourceBlend = (fragmentState & RADEON3D_FRAGMENT_SRC_MASK) >>
                      RADEON3D_FRAGMENT_SRC_SHIFT;
        destinationBlend = (fragmentState & RADEON3D_FRAGMENT_DST_MASK) >>
                           RADEON3D_FRAGMENT_DST_SHIFT;
    }
    if (extendedVertex) {
        texture1Handle = record[15];
        texture1 = ExecuteSurface(emitter, texture1Handle);
        texture1Offset = record[16];
        texture1Size = record[17];
        texture1Width = (texture1Size & 0xffffUL) + 1UL;
        texture1Height = (texture1Size >> 16) + 1UL;
        texture1State = record[18];
        vertexState = record[19];
        fogColor = record[20];
        levels1 = ((texture1State & RADEON3D_TEX_LEVELS_MASK) >>
                   RADEON3D_TEX_LEVELS_SHIFT) + 1UL;
        minFilter1 = (texture1State & RADEON3D_TEX_MIN_MASK) >>
                     RADEON3D_TEX_MIN_SHIFT;
    }
    textured1 = extendedVertex &&
                (vertexState & RADEON3D_VERTEX_TEXTURE1) != 0;
    /* RADEON3D_DRAW_PALETTE: unit 1 bound (the palettes) with no vertex
     * coordinates; validated as a unit-1 texture, strided as none */
    unit1Bound = textured1 ||
                 (hardwareTcl && textured && fragmentStatePresent &&
                  (options & RADEON3D_DRAW_PALETTE) && texture1Handle);
    /* The vertex state is only known here: the unlit compact stride
     * keeps the unit-1 pair (9 dwords) when unit 1 is active. */
    if (hardwareTcl && compactVertex && !normalVertex && textured1)
        vertexStride = 9UL;
    fog = extendedVertex &&
          (vertexState & RADEON3D_VERTEX_FOG) != 0;
    perspective = extendedVertex &&
                  (vertexState & RADEON3D_VERTEX_CLIP_COORDINATES) != 0;
    if (hardwareTcl)
        transformFlags = record[43];
    if (texGen) {
        texGenState0 = record[44];
        texGenState1 = record[45];
    }
    texGenMode0 = texGenState0 & RADEON3D_TEXGEN_MODE_MASK;
    texGenMode1 = texGenState1 & RADEON3D_TEXGEN_MODE_MASK;
    if ((options & ~RADEON3D_DRAW_OPTIONS) ||
         (hardwareTcl && (emitter->InterfaceVersion < 9UL ||
                         !extendedVertex || !fragmentStatePresent ||
                         perspective ||
                         (transformFlags & ~RADEON3D_TRANSFORM_STATE_MASK) ||
                         !(transformFlags &
                            RADEON3D_TRANSFORM_POINT_SIZE_MASK))) ||
         (texGen &&
          (emitter->InterfaceVersion < 10UL || !hardwareTcl ||
           (texGenState0 & ~RADEON3D_TEXGEN_STATE_MASK) ||
           (texGenState1 & ~RADEON3D_TEXGEN_STATE_MASK) ||
            texGenMode0 > RADEON3D_TEXGEN_MODE_SPHERE_MAP ||
            texGenMode1 > RADEON3D_TEXGEN_MODE_SPHERE_MAP ||
            (!texGenMode0 &&
             (texGenState0 & RADEON3D_TEXGEN_COMPONENTS)) ||
            (!texGenMode1 &&
             (texGenState1 & RADEON3D_TEXGEN_COMPONENTS)) ||
            (texGenMode0 &&
             ((texGenState0 & (RADEON3D_TEXGEN_GEN_S |
                             RADEON3D_TEXGEN_GEN_T)) !=
                  (RADEON3D_TEXGEN_GEN_S | RADEON3D_TEXGEN_GEN_T) ||
              !textured)) ||
            (texGenMode1 &&
             ((texGenState1 & (RADEON3D_TEXGEN_GEN_S |
                             RADEON3D_TEXGEN_GEN_T)) !=
                  (RADEON3D_TEXGEN_GEN_S | RADEON3D_TEXGEN_GEN_T) ||
              !textured1)) ||
            (texGenMode0 == RADEON3D_TEXGEN_MODE_SPHERE_MAP &&
             (emitter->InterfaceVersion < 12UL || !normalVertex ||
              (texGenState0 & RADEON3D_TEXGEN_COMPONENTS) !=
                  (RADEON3D_TEXGEN_GEN_S | RADEON3D_TEXGEN_GEN_T))) ||
            (texGenMode1 == RADEON3D_TEXGEN_MODE_SPHERE_MAP &&
             (emitter->InterfaceVersion < 12UL || !normalVertex ||
              (texGenState1 & RADEON3D_TEXGEN_COMPONENTS) !=
                  (RADEON3D_TEXGEN_GEN_S | RADEON3D_TEXGEN_GEN_T))))) ||
          ((normalVertex || lighting) &&
           (emitter->InterfaceVersion < 11UL || !hardwareTcl ||
            !extendedVertex || !fragmentStatePresent)) ||
          (lighting &&
           (lightControl & RADEON3D_LIGHT_CONTROL_RESERVED)) ||
         (!hardwareTcl && (options & ~RADEON3D_DRAW_OPTIONS_PRE_TCL)) ||
        (extendedVertex &&
         (!fragmentStatePresent || emitter->InterfaceVersion < 5UL)) ||
        (!extendedVertex &&
         (options & ~RADEON3D_DRAW_OPTIONS_FRAGMENT)) ||
        (fragmentStatePresent && emitter->InterfaceVersion < 4UL) ||
        (!fragmentStatePresent &&
         options & ~RADEON3D_DRAW_OPTIONS_BASIC) ||
        (emitter->InterfaceVersion < 3UL &&
         (options & RADEON3D_DRAW_DEPTH_FUNC_MASK)) ||
        (fragmentStatePresent &&
         (options & (RADEON3D_DRAW_BILINEAR |
                                RADEON3D_DRAW_ALPHA_BLEND))) ||
         /* Content serials are semantic cache-generation tags, not filter
          * bits. Accept them on both units without admitting reserved low
          * bits; retain the serial for the texture-cache invalidation path. */
         (fragmentStatePresent &&
          ((textureState & ~(RADEON3D_TEX_STATE_MASK | RADEON3D_TEX_CONTENT_MASK)) ||
                     minFilter > RADEON3D_TEX_MIN_LINEAR_MIPMAP_LINEAR ||
                     (fragmentState & ~RADEON3D_FRAGMENT_STATE_MASK) ||
                     sourceBlend > RADEON3D_BLEND_SRC_ALPHA_SATURATE ||
                     destinationBlend > RADEON3D_BLEND_ONE_MINUS_DST_ALPHA)) ||
        (extendedVertex &&
         ((vertexState & ~RADEON3D_VERTEX_STATE_MASK) ||
          ((vertexState & RADEON3D_VERTEX_CLIP_COORDINATES) &&
                       emitter->InterfaceVersion < 8UL) ||
                      (fog && perspective) ||
                      (texture1State & ~(RADEON3D_TEX_STATE_MASK | RADEON3D_TEX_CONTENT_MASK)) ||
                     minFilter1 >
                         RADEON3D_TEX_MIN_LINEAR_MIPMAP_LINEAR ||
                     (fogColor & 0xff000000UL))) ||
         /* Compact strides drop the unused tail: never fog; unit 1 only
          * in the 9-dword unlit shape (x,y,z,w,colour,s0,t0,s1,t1). */
         (options & RADEON3D_DRAW_NO_Z &&
          (!(options & RADEON3D_DRAW_NO_W) ||
           (options & (RADEON3D_DRAW_DEPTH_LESS | RADEON3D_DRAW_DEPTH_WRITE)))) ||
         ((options & RADEON3D_DRAW_PALETTE) && !(options & RADEON3D_DRAW_NO_W)) ||
         (options & RADEON3D_DRAW_NO_W &&
          (!hardwareTcl || !(options & RADEON3D_DRAW_COMPACT_VERTEX) ||
           normalVertex ||
           (vertexState & (RADEON3D_VERTEX_FOG | RADEON3D_VERTEX_TEXTURE1)))) ||
         (options & RADEON3D_DRAW_COMPACT_VERTEX &&
          (!hardwareTcl ||
           (vertexState & RADEON3D_VERTEX_FOG) ||
           (normalVertex &&
            (vertexState & RADEON3D_VERTEX_TEXTURE1)))) ||
         (options & RADEON3D_DRAW_BILINEAR && !textured) ||
        (options & RADEON3D_DRAW_ALPHA_BLEND && !textured) ||
        (options & RADEON3D_DRAW_DEPTH_FUNC_MASK &&
         !(options & RADEON3D_DRAW_DEPTH_LESS)) ||
        (options & RADEON3D_DRAW_DEPTH_WRITE &&
         !(options & RADEON3D_DRAW_DEPTH_LESS)) ||
        (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_POINT_LIST
             ? !vertexCount
             : (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_LIST ||
                primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_STRIP ||
                primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_LOOP)
                   ? vertexCount < 2UL
                   : vertexCount < 3UL) ||
         (!emitter->CommitVbuf &&
          primitiveType != R200_CP_VC_CNTL_PRIM_TYPE_QUADS &&
          vertexCount > RADEON3D_IMMD_MAX_VERTICES) ||
        (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_TRI_LIST &&
           vertexCount % 3UL) ||
        (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_LIST &&
         vertexCount % 2UL) ||
         (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_QUADS &&
          (vertexCount < 4UL ||
           (!emitter->CommitVbuf &&
            vertexCount > (extendedVertex
                                ? RADEON3D_IMMD_MAX_EXTENDED_QUAD_VERTICES
                                   : RADEON3D_IMMD_MAX_QUAD_VERTICES)) ||
           vertexCount % 4UL)) ||
        (emitter->CommitVbuf &&
         (!hardwareTcl || commitOffset >= emitter->CommitSegmentBytes ||
          !vertexStride ||
          vertexCount > (emitter->CommitSegmentBytes - commitOffset) /
                            (vertexStride * 4UL))) ||
        (emitter->CommitVbuf
             ? length != headerDwords
             : length != headerDwords + vertexCount * vertexStride) ||
        !ValidColorTarget(emitter, color) ||
        (useDepth ? !ValidDepthTarget(depth, color) : depthHandle != 0) ||
        (textured ? (fragmentStatePresent
                          ? !ValidTextureTargetWithState(texture, color, depth,
                                                 textureOffset, textureWidth,
                                                 textureHeight, levels,
                                                 textureState,
                                                 &textureBytes) ||
                               (minFilter >=
                                    RADEON3D_TEX_MIN_NEAREST_MIPMAP_NEAREST &&
                                levels == 1UL)
                         : !ValidTextureTarget(texture, color, depth))
                    : textureHandle != 0 || (fragmentStatePresent &&
                          (textureOffset || textureSize || textureState))) ||
        (unit1Bound
             ? !ValidTextureTargetWithState(texture1, color, depth,
                                     texture1Offset, texture1Width,
                                     texture1Height, levels1,
                                     texture1State, &texture1Bytes) ||
                    (texture1 != texture &&
                     ExecuteSurfacesOverlap(texture1, texture)) ||
                   (minFilter1 >=
                        RADEON3D_TEX_MIN_NEAREST_MIPMAP_NEAREST &&
                    levels1 == 1UL)
             : extendedVertex && (texture1Handle || texture1Offset ||
                           texture1Size || texture1State)) ||
        (!fog && extendedVertex && fogColor) ||
        !ValidExecuteScissor(color, scissorLeft, scissorTop,
                              scissorRight, scissorBottom)) {
        if (emitter->CommitVbuf) {
            /* Re-evaluate the terms individually so the reported stage says
             * which one rejected the draw; the combined predicate above is
             * too coarse to attribute a streaming failure. */
            ULONG detail = 22UL;

            if (!ValidColorTarget(emitter, color))
                detail = 60UL;
            else if (useDepth && !ValidDepthTarget(depth, color))
                detail = 61UL;
            else if (!useDepth && depthHandle)
                detail = 62UL;
            else if (textured && fragmentStatePresent &&
                     !ValidTextureTargetWithState(texture, color, depth,
                                                  textureOffset, textureWidth,
                                                  textureHeight, levels,
                                                  textureState,
                                                  &textureBytes))
            {
                detail = TextureRejectReason(texture, color,
                                             useDepth ? depth : NULL,
                                             textureOffset, textureWidth,
                                             textureHeight, levels,
                                             textureState);
                R200EmitDbgTexReject[0] = 0;
                R200EmitDbgTexReject[1] = texture ? texture->Width : 0;
                R200EmitDbgTexReject[2] = texture ? texture->Height : 0;
                R200EmitDbgTexReject[3] = texture ? texture->Pitch : 0;
                R200EmitDbgTexReject[4] = texture ? texture->Format : 0;
                R200EmitDbgTexReject[5] = textureOffset;
                R200EmitDbgTexReject[6] = textureWidth;
                R200EmitDbgTexReject[7] = textureHeight;
                R200EmitDbgTexReject[8] = levels;
            }
            else if (textured && !fragmentStatePresent &&
                     !ValidTextureTarget(texture, color, depth))
                detail = 64UL;
            else if (textured1 &&
                     !ValidTextureTargetWithState(texture1, color, depth,
                                                  texture1Offset, texture1Width,
                                                  texture1Height, levels1,
                                                  texture1State,
                                                  &texture1Bytes))
                detail = 20UL + TextureRejectReason(texture1, color,
                                                    useDepth ? depth : NULL,
                                                    texture1Offset,
                                                    texture1Width,
                                                    texture1Height, levels1,
                                                    texture1State);
            else if (!ValidExecuteScissor(color, scissorLeft, scissorTop,
                                          scissorRight, scissorBottom))
                detail = 66UL;
            else if (!hardwareTcl)
                detail = 67UL;
            else if (commitOffset >= emitter->CommitSegmentBytes)
                detail = 68UL;
            else if (!vertexStride)
                detail = 69UL;
            else if (vertexCount > (emitter->CommitSegmentBytes - commitOffset) /
                                       (vertexStride * 4UL))
                detail = 70UL;
            else if (length != headerDwords)
                detail = 71UL;
            else if (options & ~RADEON3D_DRAW_OPTIONS)
                detail = 90UL;
            else if (hardwareTcl && (emitter->InterfaceVersion < 9UL ||
                         !extendedVertex || !fragmentStatePresent ||
                         perspective ||
                         (transformFlags & ~RADEON3D_TRANSFORM_STATE_MASK) ||
                         !(transformFlags &
                            RADEON3D_TRANSFORM_POINT_SIZE_MASK)))
                detail = 91UL;
            else if (texGen)
                detail = 92UL;
            else if (normalVertex || lighting)
                detail = 93UL;
            else if (fragmentStatePresent &&
                     ((textureState & ~(RADEON3D_TEX_STATE_MASK | RADEON3D_TEX_CONTENT_MASK)) ||
                      minFilter > RADEON3D_TEX_MIN_LINEAR_MIPMAP_LINEAR ||
                      (fragmentState & ~RADEON3D_FRAGMENT_STATE_MASK) ||
                      sourceBlend > RADEON3D_BLEND_SRC_ALPHA_SATURATE ||
                      destinationBlend > RADEON3D_BLEND_ONE_MINUS_DST_ALPHA))
                detail = 94UL;
            else if (extendedVertex &&
                     ((vertexState & ~RADEON3D_VERTEX_STATE_MASK) ||
                      (fog && perspective) ||
                      (texture1State & ~(RADEON3D_TEX_STATE_MASK | RADEON3D_TEX_CONTENT_MASK)) ||
                      minFilter1 > RADEON3D_TEX_MIN_LINEAR_MIPMAP_LINEAR ||
                      (fogColor & 0xff000000UL)))
                detail = 95UL;
            else if (fragmentStatePresent &&
                     (options & (RADEON3D_DRAW_BILINEAR | RADEON3D_DRAW_ALPHA_BLEND)))
                detail = 96UL;
            else if ((options & RADEON3D_DRAW_DEPTH_FUNC_MASK ||
                      options & RADEON3D_DRAW_DEPTH_WRITE) &&
                     !(options & RADEON3D_DRAW_DEPTH_LESS))
                detail = 97UL;
            else if (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_TRI_LIST &&
                     (vertexCount < 3UL || vertexCount % 3UL))
                detail = 98UL;
            else if (textured && fragmentStatePresent &&
                     minFilter >= RADEON3D_TEX_MIN_NEAREST_MIPMAP_NEAREST &&
                     levels == 1UL)
                detail = 99UL;
            else if (textured1 && texture1 != texture &&
                     ExecuteSurfacesOverlap(texture1, texture))
                detail = 100UL;
            else if (!unit1Bound && extendedVertex &&
                     (texture1Handle || texture1Offset || texture1Size ||
                      texture1State))
                detail = 101UL;
            else if (!fog && extendedVertex && fogColor)
                detail = 102UL;
            else if (!textured)
                detail = 103UL;
            emitter->FailStage = detail;
        }
        return FALSE;
    }
#if MGLPPC_PROFILE
    EMIT_PHASE(0, phaseStart);
    phaseStart = EmitTb();
#endif
    if (textured && !fragmentStatePresent)
        textureBytes = (texture->Height - 1UL) * texture->Pitch +
                       texture->Width *
                           (texture->Format == RADEON3D_FORMAT_B8G8R8A8
                                ? 4UL : 2UL);
    if (color) {
        state->Color = *color;
        state->ColorValid = TRUE;
    } else {
        state->ColorValid = FALSE;
    }
    if (depth) {
        state->Depth = *depth;
        state->DepthValid = TRUE;
    } else {
        state->DepthValid = FALSE;
    }
    if (texture) {
        state->Texture = *texture;
        state->TextureValid = TRUE;
    } else {
        state->TextureValid = FALSE;
    }
    if (texture1) {
        state->Texture1 = *texture1;
        state->Texture1Valid = TRUE;
    } else {
        state->Texture1Valid = FALSE;
    }
    state->Options = options;
    state->Left = scissorLeft;
    state->Top = scissorTop;
    state->Right = scissorRight;
    state->Bottom = scissorBottom;
    state->ClearDepth = FALSE;
    state->FragmentStatePresent = fragmentStatePresent;
    state->ExtendedVertex = extendedVertex;
    state->HardwareTcl = hardwareTcl;
    state->TextureOffset = textureOffset;
    state->TextureWidth = textureWidth;
    state->TextureHeight = textureHeight;
    state->TextureState = textureState;
    state->FragmentState = fragmentState;
    state->TextureBytes = textureBytes;
    state->Texture1Offset = texture1Offset;
    state->Texture1Width = texture1Width;
    state->Texture1Height = texture1Height;
    state->Texture1State = texture1State;
    state->Texture1Bytes = texture1Bytes;
    state->VertexState = vertexState;
    state->FogColor = fogColor;
    state->TexGen = texGen;
    if (hardwareTcl) {
        ULONG index;
        for (index = 0; index < 16UL; ++index) {
            ULONG value = record[21UL + index];

            if (!ValidFloat(value))
                return FALSE;
            state->ModelProjection[index] = value;
        }
        for (index = 0; index < 6UL; ++index) {
            ULONG value = record[37UL + index];

            if (!ValidFloat(value))
                return FALSE;
            state->Viewport[index] = value;
        }
        state->TransformFlags = transformFlags;
    }
    if (texGen) {
        ULONG matrix, index;

        state->TexGenState[0] = texGenState0;
        state->TexGenState[1] = texGenState1;
        for (matrix = 0; matrix < 2UL; ++matrix)
            for (index = 0; index < 16UL; ++index) {
                ULONG value = record[46UL + matrix * 16UL + index];

                if (!ValidFloat(value) ||
                    (!(state->TexGenState[matrix] &
                       RADEON3D_TEXGEN_MODE_MASK) && value))
                    return FALSE;
                state->TexGenMatrix[matrix][index] = value;
            }
    }
    state->NormalVertex = normalVertex;
    state->Lighting = lighting;
    if (normalVertex) {
        ULONG index;

        for (index = 0; index < 16UL; ++index) {
            ULONG modelView = record[matrixBase + index];
            ULONG invModelView = record[matrixBase + 16UL + index];

            if (!ValidFloat(modelView) || !ValidFloat(invModelView))
                return FALSE;
            state->ModelView[index] = modelView;
            state->InvModelView[index] = invModelView;
        }
    }
    if (lighting) {
        ULONG light, index, block = lightBlockBase;

        for (index = 0; index < 4UL; ++index) {
            ULONG globalAmbient = record[lightControlIndex - 8UL + index];
            ULONG eyeVector = record[lightControlIndex - 4UL + index];

            if (!ValidFloat(globalAmbient) || !ValidFloat(eyeVector))
                return FALSE;
            state->GlobalAmbient[index] = globalAmbient;
            state->EyeVector[index] = eyeVector;
        }
        state->LightControl = lightControl;
        for (index = 0; index < RADEON3D_MATERIAL_DWORDS; ++index) {
            ULONG value = record[lightControlIndex + 1UL + index];

            if (!ValidFloat(value))
                return FALSE;
            state->Material[index] = value;
        }
        for (light = 0; light < 8UL; ++light) {
            if (!(enabledLights & (1UL << light)))
                continue;
            for (index = 0; index < RADEON3D_EXEC_LIGHT_BLOCK_DWORDS;
                 ++index) {
                ULONG value = record[block + index];

                if (!ValidFloat(value))
                    return FALSE;
                state->Lights[light][index] = value;
            }
            block += RADEON3D_EXEC_LIGHT_BLOCK_DWORDS;
        }
    }
    if (!EmitExecuteStateCached(emitter, state)) {
        if (emitter->CommitVbuf)
            emitter->FailStage = 23UL;
        return FALSE;
    }
#if defined(R68K_SPRITES) && R68K_SPRITES
    /* Points wider than a pixel under TCL: the R200 sizes only the
     * point-sprite primitive (Mesa r200_tcl.c HW_POINTS); plain point
     * lists always rasterise one pixel. Size from state, constant
     * (Mesa's default R200_PS_SE_SEL_STATE | R200_PS_MULT_CONST). */
    if (hardwareTcl && primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_POINT_LIST) {
        ULONG size = (state->TransformFlags &
                      RADEON3D_TRANSFORM_POINT_SIZE_MASK) >>
                     RADEON3D_TRANSFORM_POINT_SIZE_SHIFT;
        if (size > 16UL) {
            if (emitter->SpriteSize != size) {
                union { float f; ULONG u; } px;
                ULONG vport[4], att[12];
                px.f = (float)size * (1.0f / 16.0f);
                vport[0] = 0x3f800000UL; vport[1] = 0x3f800000UL;
                vport[2] = px.u;         vport[3] = 0x3f800000UL;
                att[0] = 0; att[1] = 0; att[2] = 0x3f800000UL; att[3] = 0;
                att[4] = 0; att[5] = 0; att[6] = 0xbf800000UL; att[7] = 0;
                att[8] = 0x3f800000UL; att[9] = 0x44ffe000UL;
                att[10] = 0; att[11] = 0;
                if (!ExecuteEmitRegister(emitter, 0x22c4UL,
                                         (1UL << 16) | 4UL) ||
                    !ExecuteEmitVectorBlock(emitter, 0x68UL, 1UL, vport, 4UL) ||
                    !ExecuteEmitVectorBlock(emitter, 0xbcUL, 1UL, att, 12UL))
                    return FALSE;
                emitter->SpriteSize = size;
            }
            primitiveType = 0x0bUL;   /* R200_VF_PRIM_POINT_SPRITES */
        }
    }
#endif
#if MGLPPC_PROFILE
    EMIT_PHASE(1, phaseStart);
    phaseStart = EmitTb();
    {
        BOOL ok = EmitExecuteVertices(emitter, vertices, vertexCount, useDepth,
                                      textured, fragmentStatePresent,
                                      extendedVertex, hardwareTcl,
                                      normalVertex, compactVertex,
                                      vertexState,
                                      primitiveType, color);
        EMIT_PHASE(2, phaseStart);
        return ok;
    }
#else
#if defined(__m68k__) || defined(__mc68000__)
    if (!EmitExecuteVertices(emitter, vertices, vertexCount, useDepth,
                             textured, fragmentStatePresent,
                             extendedVertex, hardwareTcl,
                             normalVertex, compactVertex,
                             vertexState,
                             primitiveType, color))
        return FALSE;
    if (emitter->CommitVbuf && hardwareTcl && !normalVertex && !lighting &&
        !texGen && length == headerDwords && length <= 48UL) {
        ULONG i;
        for (i = 0; i < length; ++i)
            emitter->FastRec[i] = record[i];
        emitter->FastLength = length;
        emitter->FastPrim = primitiveType;
        emitter->FastVertexState = vertexState;
        emitter->FastUseDepth = useDepth;
        emitter->FastTextured = textured;
        emitter->FastFragment = fragmentStatePresent;
        emitter->FastExtended = extendedVertex;
        emitter->FastCompact = compactVertex;
        emitter->FastValid = TRUE;
    }
    return TRUE;
#else
    return EmitExecuteVertices(emitter, vertices, vertexCount, useDepth,
                               textured, fragmentStatePresent,
                               extendedVertex, hardwareTcl,
                               normalVertex, compactVertex,
                               vertexState,
                               primitiveType, color);
#endif
#endif
}
BOOL Radeon3DEmitVbufDraw(                                struct Radeon3DEmitter *emitter,
                                ULONG commitOffset, ULONG vertexCount,
                                ULONG primitiveType)
{
    const struct Radeon3DEmitState *state = emitter->Live;
    ULONG vertexStride;
    ULONG options;
    BOOL textured;
    BOOL useDepth;

    if (!emitter->CommitVbuf || !emitter->StateValid || !state->HardwareTcl)
        return FALSE;
    options = state->Options;
    vertexStride = (options & RADEON3D_DRAW_COMPACT_VERTEX)
        ? (state->NormalVertex ? 10UL :
           (state->VertexState & RADEON3D_VERTEX_TEXTURE1) ? 9UL :
           (options & RADEON3D_DRAW_NO_W)
               ? ((options & RADEON3D_DRAW_NO_Z) ? 3UL : 4UL) +
                 ((options & RADEON3D_DRAW_TEXTURED) ? 2UL : 0UL) +
                 ((options & RADEON3D_DRAW_TEXTURED) &&
                  (options & RADEON3D_DRAW_PALETTE) && MGLPPCPalVar < 2UL ? 2UL : 0UL)
               : 7UL)
        : (state->NormalVertex ? RADEON3D_EXEC_HW_TCL_NORMAL_VERTEX_DWORDS
                               : RADEON3D_EXEC_HW_TCL_VERTEX_DWORDS);
    if ((primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_POINT_LIST
             ? !vertexCount
             : (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_LIST ||
                primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_STRIP ||
                primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_LOOP)
                   ? vertexCount < 2UL
                   : vertexCount < 3UL) ||
        (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_TRI_LIST &&
         vertexCount % 3UL) ||
        (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_LINE_LIST &&
         vertexCount % 2UL) ||
        (primitiveType == R200_CP_VC_CNTL_PRIM_TYPE_QUADS &&
         (vertexCount < 4UL || vertexCount % 4UL)) ||
        commitOffset >= emitter->CommitSegmentBytes || !vertexStride ||
        vertexCount > (emitter->CommitSegmentBytes - commitOffset) /
                          (vertexStride * 4UL)) {
        emitter->FailStage = 72UL;
        return FALSE;
    }
    emitter->CommitVbufAddress = emitter->CommitSegmentGpuBase + commitOffset;
    textured = (options & RADEON3D_DRAW_TEXTURED) != 0;
    useDepth = (options & (RADEON3D_DRAW_DEPTH_LESS |
                           RADEON3D_DRAW_DEPTH_WRITE)) != 0;
    return EmitExecuteVertices(
        emitter, NULL, vertexCount, useDepth, textured,
        state->FragmentStatePresent, state->ExtendedVertex,
        state->HardwareTcl, state->NormalVertex,
        (options & RADEON3D_DRAW_COMPACT_VERTEX) != 0,
        state->VertexState, primitiveType,
        state->ColorValid ? &state->Color : NULL);
}

BOOL Radeon3DEmitReuseDraw(                                 struct Radeon3DEmitter *emitter,
                                 const ULONG *record, ULONG length,
                                 ULONG primitiveType)
{
    ULONG commitOffset;

    if (length != RADEON3D_EXEC_REUSE_DWORDS)
        return FALSE;
    emitter->CommitIndexOffset = 0;
    emitter->CommitStream = NULL;
    commitOffset =
        emitter->CommitVertexOffsets[emitter->CommitDrawIndex++];
    return Radeon3DEmitVbufDraw(emitter, commitOffset, record[2],
                               primitiveType);
}
BOOL Radeon3DEmitPrimitiveType(ULONG opcode, ULONG *primitiveType)
{
    static const UBYTE primitives[] = {
        R200_CP_VC_CNTL_PRIM_TYPE_TRI_LIST,
        R200_CP_VC_CNTL_PRIM_TYPE_TRI_STRIP,
        R200_CP_VC_CNTL_PRIM_TYPE_TRI_FAN,
        R200_CP_VC_CNTL_PRIM_TYPE_QUADS,
        R200_CP_VC_CNTL_PRIM_TYPE_POINT_LIST,
        R200_CP_VC_CNTL_PRIM_TYPE_LINE_LIST,
        R200_CP_VC_CNTL_PRIM_TYPE_LINE_STRIP,
        R200_CP_VC_CNTL_PRIM_TYPE_LINE_LOOP
    };

    if (!primitiveType || opcode < RADEON3D_EXEC_DRAW_TRIANGLES ||
        opcode > RADEON3D_EXEC_DRAW_LINE_LOOP)
        return FALSE;
    *primitiveType = primitives[opcode - RADEON3D_EXEC_DRAW_TRIANGLES];
    return TRUE;
}
BOOL Radeon3DEmitStream(struct Radeon3DEmitter *emitter,
                        const ULONG *records, ULONG recordDwords)
{
    ULONG index = 0;

    if (emitter->InterfaceVersion < 2UL)
        return FALSE;
    while (index < recordDwords) {
        ULONG opcode;
        ULONG length;

        if (recordDwords - index < 2UL)
            return FALSE;
        /* One load each: the chain is the caller's live buffer, so the
         * opcode that selects the builder must be the same value the
         * builder is dispatched for. */
        opcode = records[index];
        length = records[index + 1UL];
        if (length < 2UL || length > recordDwords - index)
            return FALSE;
        if (opcode == RADEON3D_EXEC_CLEAR) {
            BOOL commitVbuf = emitter->CommitVbuf;
            emitter->FastValid = FALSE;
            BOOL emitted;

            /* Clear builds its own projected rectangle; only draw records
             * consume client vertices from the streaming segment. */
            emitter->CommitVbuf = FALSE;
            emitted = Radeon3DEmitClear(emitter, records + index,
                                       length);
            emitter->CommitVbuf = commitVbuf;
            if (!emitted)
                return FALSE;
        } else if (opcode == RADEON3D_EXEC_DRAW_TRIANGLES) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_TRI_LIST))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 7UL &&
                   opcode == RADEON3D_EXEC_DRAW_TRI_STRIP) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_TRI_STRIP))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 7UL &&
                   opcode == RADEON3D_EXEC_DRAW_TRI_FAN) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_TRI_FAN))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 8UL &&
                   opcode == RADEON3D_EXEC_DRAW_QUADS) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_QUADS))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 9UL &&
                   opcode == RADEON3D_EXEC_DRAW_POINTS) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_POINT_LIST))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 9UL &&
                   opcode == RADEON3D_EXEC_DRAW_LINES) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_LINE_LIST))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 9UL &&
                   opcode == RADEON3D_EXEC_DRAW_LINE_STRIP) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                 R200_CP_VC_CNTL_PRIM_TYPE_LINE_STRIP))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 9UL &&
                   opcode == RADEON3D_EXEC_DRAW_LINE_LOOP) {
            if (!Radeon3DEmitDraw(emitter, records + index, length,
                                  R200_CP_VC_CNTL_PRIM_TYPE_LINE_LOOP))
                return FALSE;
        } else if (emitter->InterfaceVersion >= 14UL && emitter->CommitVbuf &&
                   opcode >= RADEON3D_EXEC_REUSE_TRIANGLES &&
                   opcode <= RADEON3D_EXEC_REUSE_LINE_LOOP) {
            ULONG primitiveType;

            if (!Radeon3DEmitPrimitiveType(
                    opcode - RADEON3D_EXEC_REUSE_TRIANGLES +
                        RADEON3D_EXEC_DRAW_TRIANGLES,
                    &primitiveType))
                return FALSE;
            if (!Radeon3DEmitReuseDraw(
                    emitter,  records + index, length,
                    primitiveType))
                return FALSE;
        } else
            return FALSE;
        index += length;
    }
    return index == recordDwords && emitter->Count;
}
