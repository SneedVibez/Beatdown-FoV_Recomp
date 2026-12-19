# Texture replacements

This is a player's option: a folder of PNG files, each drawn instead of the texture it names. The pack is the
player's own, made on their PC from their own game. For example, the engine's texture dump writes a port's decoded
textures (below), and an upscaler or hand edits turn them into replacements. Nothing of a game ships with the engine or
a port.

## Making a pack: the texture dump

`bozo/render/texture_dump.h` writes the textures a port gives it, each once, as `<identity>.png`: the name its
replacement takes. A player runs the game with it on, plays through what they want in the pack, upscales or edits the
files and puts them in the pack's folder.

- **Switch:** `PS2X_TEXTURE_DUMP`, read at the first use: unset, empty or `0` off; `1` the user folder's
  `texture_dump` (bozo_app sets it when it makes the user folder; without one `$PS2X_USER_DIR/texture_dump`, else the
  current folder's); anything else the folder itself. A launcher sets this one variable for any port.
  `TextureDump::configure` does the same from code (a port's own option).
- **A port's part:** call `TextureDump::instance().note(texture, source)` where it decodes a texture (once per
  decode, not per draw). Only `Texture::asset` textures are written, as only those are replaced. `source` is the
  port's own columns for the index, tab-separated (TEX0, TEXA, the record it came from), named once with
  `setSourceColumns`. Off, `note` costs an atomic load.
- **Files:** RGBA PNG (`bozo/render/png_write.h`, stored deflate: written on the caller's thread with no compression
  to wait for), the texels exactly as the `Texture` holds them, alpha included as the port decoded it (a PS2 game's
  GS alpha, `0x80` opaque): read back, a file has the same identity. Tools that want straight alpha double it and keep
  the values over `0x80`.
- **index.tsv:** a line per file: identity, width, height, the largest alpha, then the port's columns.
- **Once:** a texture is written once per run, and a file already in the folder (an earlier run's) is kept, so a
  dump grows over several sessions.

## Files

- **Name:** each file is `<identity>.png`, with 16 hex digits. The identity is `textureIdentity`
  (`bozo/render/texture_replace.h`): the XXH64 of the texture's level-0 RGBA, seeded with the XXH64 of
  `{width, height}`. It is the same value the draw-list hash gives that texture, so a port's dump can name files
  by it.
- **Size:** the texture's own size, or 2, 4 or 8 times it each way, with the same factor both ways and no side
  over 8192. Any other size is refused once, with a message.
- **Texels:** as the port's `Texture` holds them. For a PS2 game, alpha is the GS's (`0x80` is 1.0, up to `0xff`).
  The PNG reader (`bozo/render/png_read.h`, written from the specification) reads 8-bit images of every colour
  type that are not interlaced.
- **Scope:** only a port's texture assets (`Texture::asset`) are replaced, never movie frames, render targets or
  frame reads.

## DDS files (BC7)

A replacement can also be `<identity>.dds`: BC7 blocks the GPU takes as they are. It is read in about 1 ms instead
of a PNG's decode (about 25 ms for Soulcalibur III's 4x pack), and holds a quarter of the memory on the CPU and the GPU
(Soulcalibur III: 1557 replacements in 629 MB, against 437 in 1040 MB as PNG).

- **Format:** a DX10 header with `DXGI_FORMAT_BC7_UNORM` (98; `_SRGB`, 99, is read as UNORM), one 2D image, and the
  whole mip chain down to 1 x 1: the GPU cannot make levels for a compressed texture. Anything else is refused with a
  message.
- **Size:** as a PNG's. Its levels are its own: the texture's own levels are not used under it.
- **Over a PNG:** when a folder holds both for the same identity, the DDS is taken.
- **Alpha:** the texels as a PNG would hold them (a PS2 game's GS alpha, `0x80` is 1.0); the overlay scales it in its
  shader, since compressed blocks cannot be changed when sent.
- **Driver:** used where the driver takes BC7 (GL 4.2, or `ARB_texture_compression_bptc`), tried once at start;
  elsewhere a DDS replacement is not used and the texture is drawn as it is.
- **Making them:** `tools/texture_dds.py <folder>` writes `<identity>.dds` beside each PNG (BC7 through `etcpak`,
  levels halved as the engine halves them), resuming where it stopped.

## Settings

| Where | Name | Values |
|---|---|---|
| video.ini | `texture_pack` | a folder; `off`; unset: `texture_pack` in the user folder when it exists |
| environment | `PS2X_TEXTURE_PACK` | the same, over the file |
| Settings window (F2), Video tab | Texture pack | on / off (`texture_pack = off`), applies at once; shown when there is a pack |
| environment | `PS2X_TEXTURE_PACK_RELOAD=1` | lists the folder again every 2 s on its own thread; changed files are read and drawn again (development) |
| environment | `PS2X_TEXTURE_STATS=1` | logs replacements loaded, refused and kept, with texture memory, every 10 s |
| environment | `PS2X_TEXTURE_DUMP` | `1` or a folder: the texture dump (above) |

## Loading and frame time

- Worker threads read and decode the files (cores / 4, one or two threads). Until a replacement is ready, the
  texture is drawn as it was: as it is, or from its upscaled copy. The present thread never waits for a file.
- The workers of both replacements and texture upscaling run at the lowest thread priority (Windows
  `THREAD_PRIORITY_LOWEST`, nice 10 elsewhere): they use what the game and the present thread leave.
- While a replacement is being read, no upscaled copy of the same texture is made (it would be dropped).
- `PS2X_TEXTURE_STATS` also counts the textures sent to the GPU since the last line (uploads and MB).
- A replacement takes precedence over texture upscaling (`texture-upscale.md`). Textures without a replacement
  still get upscaled.
- A larger copy gets the upscaled copy's mip layout: levels 1..k-1 halved from it, level k the texture's own
  level 0, then the texture's own levels.
- Larger copies sent to the GPU are limited to 4 MB per present. This covers replacements and upscaled copies
  alike, and the first one of a present always goes. Copies that finish together are therefore spread over
  several presents and never take a frame's time.
  - Without a limit, TMB's one-player route at 4x upscaling dropped to 31 presents/s for about 20 s while its
    arena's copies arrived.
  - At 12 MB, a full pack's first 150 MB still stalled presentation at the start of a match.
- A larger copy already on the GPU is shared by content. A game's texture manager gives a texture a new key when
  it moves it in its VRAM (TMB's TEX0), and a slot with the new key takes the copy that is already there instead
  of sending it again. Copies no slot uses are kept, least recently used dropped first, up to 512 MB, and are
  dropped when the replacements change.
- A material drawn without mip levels samples a larger copy down to the texture's own size (level k). A minified
  draw then looks as it did, and a magnified one gets the detail. The larger level alone would alias and cost
  bandwidth where the texture is far away.
- Loaded copies are kept on the CPU up to 512 MB, least recently used dropped first, so a texture drawn again
  later does not read its file again.

## Tests

`tests/render/texture_replace_tests.cpp` (no GPU, CI) covers:
- the PNG reader, against zlib streams made by Python's zlib: dynamic and fixed Huffman, stored blocks, all five
  row filters, RGBA, RGB, grey with alpha, and palette with tRNS;
- refusal of cut or wrong files;
- replacements read by the workers: 4x levels and the mean of a halved texel, same-size files, a refused 3x,
  non-assets, and a rescan after a change and after a removal;
- DDS files: a BC7 DDS read over a PNG of the same texture with its whole chain, and refusal of one without its
  chain, of another format, and of a refused size.

`tests/render/texture_dump_tests.cpp` (no GPU, CI) covers the PNG writer (RGBA and RGB read back, a UTF-8 path) and
the dump: off until set, `1`'s folder, each texture once and assets only, every file read back with its identity, the
index's lines, an earlier run's file kept, a folder that cannot be made, and a dumped file taken back as a pack's 2x
replacement.
