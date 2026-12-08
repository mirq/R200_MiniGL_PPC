# Textures — paths, formats, residency and costs

Texture handling is split between the PPC frontend (objects, dirty tracking,
conversion, staging) and the 68k host/backend (P96 bitmap allocation, upload,
cache maintenance). This document describes the current paths and the measured
costs that shaped them.

## 1. Texture objects

Each texture in the frontend keeps:

- image/shadow backing storage and dimensions/format;
- `dirtyLevelMask` + dirty rectangles (level-aware updates);
- `residentGeneration` / `deviceEpoch` (residency is invalidated by device
  resets, not just by content changes);
- the P96 surface handle once uploaded;
- `contentSerial`, `lastUseSerial`, `Fence` (residency lifetime tracking);
- `queuedBatchSerial` / `MarkTextureQueued` (uploads deferred into a draw
  batch).

There is one texture namespace per context; `glGenTextures`/`glDeleteTextures`
manage it. Eviction is ownership- and fence-based: `ReapDeferredSurfaces`
releases only surfaces whose owning slot is no longer live, and releasing an
unrelated surface resets that object's recorded fence — a bug that caused
spurious waits was fixed by dropping historical-fence reuse entirely.

## 2. Upload paths

| Path | Trigger | Wire mechanism | When to use |
|---|---|---|---|
| Deferred `glTexImage2D` | client uploads levels | CPU backing in the frontend, full upload at first draw (`EnsureTextureResident`) | small/rare uploads, initial level load |
| Direct fill | `TEXTURE_DIRECT_BEGIN`/`COMMIT`/`ABORT` | lease a writable surface; PPC converts and writes the aperture; commit publishes it | large dynamic textures where a copy can be avoided |
| Shared staging | `TEXTURE_UPLOAD_SHARED` | PPC fills a `MEMF_PUBLIC` buffer, host invalidates and uploads; ≤2 MiB, chunked at 16000 words on Exec | moderate uploads with predictable timing |
| Shared subimage | `TEXTURE_SUBIMAGE_SHARED` | tight rows (alignment 1) into an existing surface; requires the native `0x4d47500c` tag `0x54580100` + `SUBIMAGE_DIRECT_BGRA` | lightmap/frame updates (the frame-260 fix) |
| Shared readback | `READ_PIXELS_SHARED` | host writes pixels into PPC staging; RGBA/UBYTE, ≤2 MiB | probes, verification |
| Batched two-tile | `TEXTURE_DIRECT_BEGIN2`/`COMMIT2` | deferred pair of direct fills | **opt-in, currently a regression** (`MGLPPC_BATCH=1`) |

Choosing a path (the batched two-tile variant is opt-in and currently a
measured regression):

```mermaid
flowchart TB
    A["texture update"] --> B{"what is being updated?"}
    B -->|initial level load| C["deferred glTexImage2D<br/>CPU backing, upload at first draw"]
    B -->|large image, copy avoidable| D["TEXTURE_DIRECT_BEGIN / COMMIT"]
    B -->|moderate buffer| E["TEXTURE_UPLOAD_SHARED<br/>MEMF_PUBLIC staging, <= 2 MiB"]
    B -->|sub-rectangle update| F["TEXTURE_SUBIMAGE_SHARED<br/>tight rows, native BGRA path"]
    B -->|read pixels back| G["READ_PIXELS_SHARED<br/>RGBA / UBYTE, <= 2 MiB"]
    D --> H{"MGLPPC_BATCH = 1?"}
    H -->|yes| I["BEGIN2 / COMMIT2 two-tile<br/>slower on current host"]
    H -->|no| J["single-tile direct fill"]
```

### 2.1 Direct fill

`BEGIN(name, w, h, requestedFormat)` with `BGRA32=0` or `RGB565=1` returns
CPU address, pitch, byte count, epoch and granted format in the reply. The PPC
converts its source pixels and writes the leased aperture directly, then
`COMMIT` publishes with a token and epoch. `ABORT` releases the lease. The
frontend keeps a shadow copy for verification/correction; removing the shadow
write from the steady path was one of the largest upload wins (see §4).

The lease is validated against the device epoch on commit: a stale epoch is
rejected rather than written.

A full-image `glTexSubImage2D` of a level-0-only texture with a
non-mipmapped minification filter (Quake 3 RoQ cinematics: 512x256 RGBA every
frame) starts a retained shadow on the spot, since it overwrites the whole
image, and sets the mirror's `levelCount` to 1 to match what the direct
commit publishes (a mismatch fails the reply check, so draws keep the stale
surface and the video freezes on an early frame). The update then takes the
shadow patch + direct recommit path: ~18 ms per frame instead of ~280 ms on
the shared subimage path (68k copy), and the cinematic loop runs 26.5 -> 33
FPS. `glTexImage2D` cannot route RGBA this way because mip levels may follow
it; by the first subimage the filter and level set are known.

Partial updates work the same way. A level-0 `glTexImage2D` of a
power-of-two texture on the shared path keeps the canonical BGRA image it has
just staged as the retained shadow (a `memcpy`, no second conversion). A later
mip level frees that shadow again. The subimage fast path takes a shadow only
while the texture has exactly one defined level and a non-mipmapped
minification filter. It sets `levelCount` to 1 before the re-commit, and the
row pool then copies only the changed rows. Before this, a client that defines
a texture once and then updates parts of it (WiiStation's GlesGpu: 256x256
RGBA texture pages, many small updates a frame) sent every update down the
shared path, where the 68k copies the whole image. Measured on the A4000/7410
in a Silent Hill town scene: texture upload 63 ms -> ~0 ms per frame, the
scene 9.4 -> 30 FPS.

A level-0 power-of-two RGBA (or RGB, BGRA, ARGB) `glTexImage2D` also takes
the direct path, if the client has already set a non-mipmapped
`GL_TEXTURE_MIN_FILTER` itself (`minFilterSet`): then no mip level is coming.
Quake sets its filters after uploading, so it keeps the shared path. The
direct path requires a retained shadow for these textures. A texture that
holds one direct level, whether created like this or re-committed by the
subimage path or the row pool, is marked `directSingleLevel`. If a mip level
arrives for it after all, level 0 is first rebuilt on the shared path from the
shadow; the native side refuses levels on a direct texture. Before, every RGBA
creation took the shared path (~90 ms per 256x256, 68k copy). WiiStation,
which creates its texture pages this way, measured on the A4000/7410:
- Texture work when entering a Silent Hill scene: 7.0 -> 2.8 ms a frame.
- That stretch: 19.3 -> 21.0 FPS.

`R200_SHADOW_TOTAL_MAX`, the cap on all retained shadows, is 32 MiB (it was 4
MiB). That holds 128 such 256x256 pages, or every lightmap atlas of a Quake
map with room to spare. A texture whose shadow does not fit under the cap keeps
the shared path.

### 2.2 Batched two-tile (diagnostics)

The protocol and both sides implement BEGIN2/COMMIT2 (capability bit 14,
mailbox whitelisted). It is pixel-correct but slower on the current host:
deferred pair completion waits ~13 ms for service while an immediate BEGIN is
answered in ~0.6 ms, and the Silent Hill pattern measured 29.3–29.6 FPS
batched versus 62.5–66.4 FPS single-tile. Default is single-tile; the batched
path is capability-gated and dead code when `MGLPPC_BATCH` is unset. Do not
flip the default without fixing the deferred-service latency.

## 3. Formats and conversion

- The frontend uses OpenGL token values (ABI 5); the native library uses the
  classic numbering. `WireTranslateRequest` maps the target, internalformat,
  format and type words of every upload/subimage/readback command
  (`backend_r200/generated/r200_wire_enum.h`, generated from both headers);
  see [transport-protocol.md](transport-protocol.md#11-gl-enum-values-on-the-wire-abi-5).
- Eligible source formats: `GL_RGB`, `GL_RGBA`, `GL_BGRA`, `GL_ARGB`,
  `GL_ALPHA`, `GL_LUMINANCE`, `GL_LA` as `GL_UNSIGNED_BYTE`, plus 565/4444 as
  16-bit halfwords (big-endian on the wire). `COLOR_INDEX` is excluded because
  palettes are not synchronized.
- `MGLPPCTextureSpan`/`MGLPPCTextureRect` in the protocol header are the
  shared byte-math helpers — use them rather than open-coding pitch math.
- Channel order bugs are silent swaps on a big-endian machine. `tests/`
  contains enum parity and pixel verification tests; keep them passing.

## 3.0 S3TC textures and static textures (2026-11-30)

`GL_MGL_texture_compression_s3tc` (listed with CP emission only):
`glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, blocks)`
with `fmt` `GL_COMPRESSED_RGBA_S3TC_DXT1_EXT` (0x83F1) or
`GL_COMPRESSED_RGBA_S3TC_DXT5_EXT` (0x83F3) uploads level 0 of a power-of-two
texture, 16 to 2048 texels wide and 4 to 2048 high, as its S3TC blocks.

- No new command: the frontend asks the direct path for a BGRA32 *container*
  of the same byte size (DXT5 `w/2 x h/2`, DXT1 `w/2 x h/4` texels), writes
  the blocks into it in file order with 32-bit stores, and marks the texture
  `sampleFormat` (`RADEON3D_TEX_SAMPLE_DXT1/DXT5`, bits 14-15 of the texture
  state word). The emitter then writes `PP_TXFORMAT` DXT1 (12) or DXT45 (15)
  with `ALPHA_IN_MAP` (Mesa 7.11.2 `r200_reg.h`) and sizes the texture from
  the image, not the container. The host and the 68k library see an ordinary
  BGRA32 direct texture.
- The R200 decodes a DXT5 colour block by DXT1's rule (with `c0 <= c1`,
  index 2 the average and index 3 black). The frontend stores such a block
  as the same block with `c0 > c1` (endpoints swapped, indices 0-1 and 2-3
  exchanged); equal endpoints get index 0 everywhere.
- The container's rows must be unpadded: the direct path pads rows to 32
  bytes, so the minimum width is 16 for both formats (DXT5 8 failed with
  `GL_INVALID_OPERATION`, as designed).
- Such a texture has no shadow and takes no `glTexSubImage2D`
  (`GL_INVALID_OPERATION`), no further level and no readback. Direct textures
  are never eviction candidates (`FindEvictionCandidate` skips `direct`), so
  nothing needs the CPU copy to bring the image back.
- Measured on the A4000's Radeon 9200 with `examples/r200_dxt_probe.c` and
  `tools/dxt_probe_expect.py`: DXT1 16/64/512 and DXT5 16/64/256 match the
  S3TC decode on every compared pixel within 12 per channel (16-bit screen;
  worst 9-10). In OpenCMR2's Sweden stage 1 the GL holds 16.7 MiB of texture
  data instead of 34.1 MiB, and no 4 MB RGBA conversion buffer is needed.

`GL_MGL_texture_static`: `glTexParameteri(GL_TEXTURE_2D, MGL_TEXTURE_STATIC,
GL_TRUE)` (0x7021) before `glTexImage2D` lets a level-0 RGBA upload on the
direct path keep no shadow: the client promises to replace the texture only
whole. A later `glTexSubImage2D` still works through the shared path (slow);
a later mip level fails with `GL_INVALID_OPERATION`, because the level-0
rebuild needs the shadow. Without the parameter every direct upload keeps
its shadow, as before.

`GL_MGL_texture_packed_1555` (2026-12-08):
`glTexParameteri(GL_TEXTURE_2D, MGL_TEXTURE_PACKED_1555, GL_TRUE)` (0x7022)
makes a BGRA texture of W x H a container of a 2W x H ARGB1555 image. Each
32-bit texel holds two 16-bit ones, the left one in its first two bytes,
each little-endian (bit 15 alpha, then red, green, blue). Uploads stay BGRA
in container coordinates; every path (pool, direct, shadow) keeps the byte
order, as for S3TC. The draw state reports twice the width
(`SampledTextureWidth`) and samples `RADEON3D_TEX_SAMPLE_ARGB1555`
(`R200_TXFORMAT_ARGB1555`, alpha in map): one level, power-of-two sizes.
Half the video memory and bus traffic of BGRA for 15-bit texels.
WiiStation's atlas main/semi planes (2048 x 512, texels with alpha 0 or
255) use it: in a Tekken 3 fight the upload time of the slow frames fell
20-50 %. A client must write a pair together, so a rectangle with an odd
edge rewrites the neighbouring texel from its own copy.

## 3.1 Framebuffer copies and mipmap generation

- `glCopyTexImage2D`/`glCopyTexSubImage2D` (R200) read the rectangle back
  through `READ_PIXELS_SHARED` in strips of at most
  `MGLPPC_READ_PIXELS_MAX_BYTES` and upload it through the normal
  `glTexImage2D`/`glTexSubImage2D` path, with pixel-store state forced tight
  and restored. Every copy is therefore a GPU drain plus two transfers; the
  cost has not been measured. A GPU colour-to-texture copy would need a new
  Radeon3D service operation.
- `gluBuild2DMipmaps` (generic) box-filters `GL_UNSIGNED_BYTE` images to a
  power of two and uploads every level through the normal path.

## 4. Performance (measured)

All numbers from the physical machine; see
[performance.md](performance.md) for measurement classes and conditions.

### 4.1 Upload path improvement (U0 probe, 480x256x16)

Per-call cost in a 24.35 ms baseline, then after each fix:

| Stage | Before | After |
|---|---:|---:|
| barrier | 6.09 ms | 2.60 ms |
| BEGIN round trip (handler 1.56 ms incl. fence) | 4.42 ms | 3.49 ms |
| convert + write | 5.83 ms | 3.55 ms |
| COMMIT round trip | 1.04 ms | 1.13 ms |
| shadow copy | 6.89 ms | 0 ms (removed from steady path) |
| **total per call** | **24.35 ms** | **11.27 ms** |

### 4.2 Quake-era TexImage/TexSubImage (68060 + windowed 32-bit)

| Operation | Before | After |
|---|---:|---:|
| canonical PPC BGRA → native, 128 px | ~102 ms | 2–3 ms |
| TexImage 256 | ~101 ms | 7 → ~15 ms |
| TexSubImage 256 | 408–415 ms | 390 → **130 ms** |
| TexSubImage 128 | ~122 ms | **77 ms** |
| TexSubImage 128x64 luminance | n/a | 46 → **32 ms** |
| matrix-shaped upload | ~108 ms | **5–6 ms** |
| final windowed set (128 / 256 / Sub256 / Sub128 / lum / matrix) | — | 3–4 / 13 / 15 / 8 / 5 / 4–10 ms |

`HOST_SUBIMAGE` logged 157 calls at ~118 ms each, almost entirely 68060
`ConvertPixel`; the fix was to hand the host the canonical BGRA form via the
native subimage path instead of converting per pixel.

Residency rebuild of a 64 KiB texture: alloc ~0.8 ms + import ~0.2 ms +
copy-back ~11 ms (CopyMem at ~5.8 MB/s through the aperture). Avoid full
re-uploads when a subimage update is possible.

### 4.3 P96 allocation contract

- A clean draw/bind performs **zero** P96 allocations and imports.
- Direct `BEGIN` costs 1 allocation + 1 import per call; `COMMIT` costs 0/0
  because it publishes with `srcAddress = 0` (no copy).
- A resident subimage costs 1 allocation + 1 import per call plus a
  whole-backing copy — prefer the direct path for repeated updates.
- `BMF_CLEAR` is kept (allocated surfaces must never expose stale VRAM).
- The 4 MiB / 8-surface auxiliary pool is shared with depth storage; do not
  grow it without measuring both users.

## 5. Bind deferral and batching

Texture binds were a hidden per-frame cost: Quake-era loads did ~20–33
`BIND_TEXTURE` operations per frame at ~2.3 ms of 68k service each. Deferring
the bind into the next draw batch (so only actual uploads flush immediately)
cut submits/frame from 12.7 to 5.7 and removed the per-bind service cost;
per-record model cost measured ~0.9 ms + ~39 µs/record. Keep binds batched
unless a path genuinely needs immediate submission.

## 6. Rules and pitfalls

- Never write a texture surface the host may still be reading; residency is
  fence/epoch gated.
- Never bypass the epoch check on direct commit.
- Do not enable `MGLPPC_BATCH` for performance without re-measuring; it is a
  documented regression on the current host.
- `MGLPPC_NODIRECT` disables the direct paths (diagnostic A/B); use it to
  attribute an upload anomaly.
- `MGLPPC_SUBIMAGE_TIMING`-style diagnostics and the frame-260 deep profiler
  are opt-in and change timing; never mix them into quiet measurements.
- Uploads are bounded: staging ≤2 MiB, chunk ≤64 KiB on the Exec path. Split
  larger uploads at the API level rather than raising the protocol limits.
- Always verify texture uploads with `examples/r200_texture_update_test.c`
  (pixel-verified) after touching any upload path.
- A texture with a single level and a mipmap minification filter (Quake 3
  shrinks 8x8 effect textures to 1x1 at `r_picmip 3`) is mipmap-complete in
  GL. `TextureState` (`r200_texture.c`) maps the mip filter to the matching
  non-mip filter (`*_MIPMAP_*` → `NEAREST`/`LINEAR`) when only one level
  exists. The emitter rejects a mip filter with one level; before this
  (2026-10-21) the rejection latched `cpFailed` and hung Quake 3 at the first
  death in the `four` demo (gib/blood textures).
