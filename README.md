# Fluxion Image

Pixels, and the files they travel in. A C core, with APIs for Zig 0.17, C#
(.NET 10) and C3.

| Module | What it is |
| --- | --- |
| `png` | A PNG, read and written: a frame saved so it can be looked at, and a texture loaded so it can be drawn. |
| `jpeg` | A JPEG, read and written: a photo or a painting as a texture, and a screenshot small enough to keep. |

`image.decode` and `image.readFile` read those and four more - TGA, BMP, QOI
and Radiance HDR - by what the file's first bytes say it is rather than by
its name, which a person can get wrong. `image.decodeFloat` reads an HDR's
light as it is, past one where it is.

```zig
// Out, to be looked at.
try image.png.writeFile(gpa, io, "frame.png", .{
    .width = 960,
    .height = 540,
    .pixels = pixels,          // RGBA, eight bits a channel
    .row_pitch = 960 * 4,
    .origin = .bottom_left,    // what glReadPixels hands back
}, .{});

// In, to be drawn: any of the six.
var atlas = try image.readFile(gpa, io, "atlas.png", .{});
defer atlas.deinit(gpa);
const texture = try device.createTexture(.{
    .width = atlas.width,
    .height = atlas.height,
    .data = atlas.pixels,
});
```

**A frame is not one shape.** OpenGL reads pixels back bottom row first;
Direct3D and Vulkan top row first. A driver pads its rows to suit itself, so
the distance from one row to the next is a fact the caller knows and this
library does not guess. Both are fields of `Image`, checked before a byte is
read, and a program that knows which GPU it is talking to fills them in once.

**What comes back from a file is one shape.** RGBA, eight bits a channel, top
row first, tightly packed, whatever the file held. A caller that had to branch
on whether a picture happened to be greyscale or palettised would be doing the
decoder's job, and that one shape is what `createTexture` takes.

**The alpha is dropped on the way out unless asked for.** A frame is opaque,
and three channels is a quarter less to compress. `keep_alpha` writes four.

**The two halves are not the same size, and should not be.** Writing one is
what a frame or a texture needs. Reading one is reading what somebody else's
exporter produced, and there is no choosing not to:

| Read | Written |
| --- | --- |
| Greyscale, palette, RGB, greyscale with alpha, RGBA | RGB and RGBA |
| One, two, four, eight and sixteen bits a sample | Eight |
| All five row filters | Whichever of the five leaves a row smallest; none for a row of runs |
| `tRNS`, as a palette's alphas or as one transparent colour | Nothing to say |
| Image data split across any number of `IDAT` chunks | Chunks of up to half a MiB |
| Everything else walked past: gamma, text, timestamps | Not written |

The rows are deflated with hash chains, greedily below level 8 and lazily
from it; level 6 is the default, and `level` in the options picks another,
1 fastest to 9 smallest.

**A JPEG is read as cameras, phones and paint programs write it:**

| Read | Refused by name |
| --- | --- |
| Baseline, extended sequential and progressive Huffman coding | Arithmetic coding |
| Grey, YCbCr, RGB, and CMYK or YCCK with Adobe's marker | Lossless and hierarchical files |
| Any sampling of the colour against the brightness | Twelve bits a sample |
| Restart markers, and a file cut short - as far as it got | |
| Exif's orientation: a phone's sideways photo comes out upright | |

It comes out as a PNG does - RGBA, top row first, the alpha 255 - and like
libjpeg's own reading: a float inverse DCT, colour halved across or down
brought back by libjpeg's triangle filters, and its fixed-point YCbCr to RGB.
Against libjpeg-turbo the test pictures differ by three steps in a channel at
worst, and by well under one in a hundred on average. A four-megapixel photo
takes about 38 ms in a release build.

**A JPEG is written baseline, in colour**, the kind everything reads, from the
same `Image` a PNG is written from:

```zig
try image.jpeg.writeFile(io, "shot.jpg", frame, .{ .quality = 85 });          // colour halved both ways, as cameras keep it
const bytes = try image.jpeg.encodeAlloc(gpa, frame, .{ .chroma = .full });   // kept whole, for text and pixel art
```

`quality` runs from 1 to 100 and means what libjpeg's does: the standard's
tables scaled as libjpeg scales them, with the standard's Huffman tables, so
a file comes out within a few bytes of the size libjpeg-turbo writes at the
same setting, and reads back as close. A JPEG has no alpha: the colour is
written as it is.

**The other four are read, not written**, as the tools that make textures
write them:

| | Read |
| --- | --- |
| TGA | Colour-mapped, true colour and grey; raw and run-length coded; 8, 15, 16, 24 and 32 bits; any corner first. It has no signature, so a file is taken for one only when it is no other kind and its header holds together. |
| BMP | The OS/2 header and Windows' 40- to 124-byte ones; 1, 2, 4, 8, 16, 24 and 32 bits; bit masks, alpha among them; RLE8 and RLE4, with what no run reaches left transparent; top row first or last. A BMP holding a PNG or a JPEG is refused by name. |
| QOI | All of it. |
| HDR | Radiance's RGBE, run-length coded a channel at a time or flat with the old runs, top row first or last. XYZE is refused by name. |

A 32-bit TGA or BMP whose alpha is nought throughout was written with its
fourth byte as padding, and comes out opaque. A file cut short gives what it
had and an error saying so.

An HDR holds light, linear and past one. `decode` clamps it to one and
encodes it with the sRGB curve, as a texture of colour is read back through;
`decodeFloat` keeps it - each channel the mantissa over 256 times two to the
exponent, as Greg Ward's `rgbe.c` reads it - for a sky or an environment.
Any other kind comes back as floats too, its bytes over 255.

Nothing here allocates except through the allocator it is handed. What
`encode` takes it borrows; what `decode` returns it owns, until `deinit`.

**A loader reading picture after picture keeps its memory.** `decode` asks
for a picture's working memory and gives it back, and fresh pages cost the
system time to hand out as they are first touched - 8-14 ms for a 2048²
picture before a byte is decoded. A `Scratch` is kept instead, one per thread
that decodes, and grows to the largest picture it has seen:

```zig
var scratch: image.Scratch = .{};
defer scratch.deinit(gpa);
const p = try image.plan(bytes, .{});
try image.decodeInto(gpa, &p, bytes, staging[0..p.pixels_len], &scratch); // into the caller's pixels
// or image.decodeScratch(gpa, bytes, .{}, &scratch), which allocates the pixels as decode does
```

Bytes already checked - a pak whose contents were hashed when it was built -
can be read with `.verify_checksums = false`, which skips PNG's CRCs and
zlib's Adler-32; the pixels are the same either way.

## Install

```bash
zig fetch --save git+https://github.com/kisstp2006/fluxion-image
```

Or, for a checkout next to your project, add to `build.zig.zon`:

```zig
.dependencies = .{
    .fluxion_image = .{ .path = "../fluxion-image" },
},
```

Either way, wire it up in `build.zig`:

```zig
const fluxion = b.dependency("fluxion_image", .{
    .target = target,
    .optimize = optimize,
});
exe_mod.addImport("fluxion_image", fluxion.module("fluxion_image"));
```

```zig
const image = @import("fluxion_image");
```

It has no dependencies. The C core is compiled with the module, by Zig.

## From C, from C#, and from C3

Everything that is not Zig sits where the engine keeps its foundation
modules:

| Path | What it is |
| --- | --- |
| `Code/Foundation/Image/fluxion_image.h` | The C API, installed as `fluxion_image.h`. |
| `Code/Foundation/Image/Implementation/` | The C core. |
| `Code/Foundation/Image/C3/` | The C3 module, `fluxion::foundation::image`. |
| `Code/Foundation/Image/Managed/` | The C# binding, `Fluxion.Image`. |
| `UnitTests/FoundationTest/Image/` | The C, C3 and C# tests. |
| `Tools/` | The build's helper scripts and generators, and the benchmark (`Tools/Bench/`, `zig build bench`). |
| `Data/` | The examples (`Data/Samples/`) and the tests' fixed inputs (`Data/UnitTests/Image/`). |

The Zig API in `src/` is a layer over the same core.

Everything is done by the C core: `fluxion_image.h` and
`Implementation/fluxion_image.c`, C11, one translation unit. It allocates
nothing - reading is planned first, and the caller hands over the pixels and the
scratch the plan asks for - and keeps no state between calls, so any thread
may call it.

```c
fx_image_plan plan;
if (fx_image_plan_decode(bytes, length, NULL, &plan) == FX_IMAGE_OK) {
    void *pixels = malloc(plan.pixels_size), *scratch = malloc(plan.scratch_size);
    fx_image_decode(bytes, length, &plan, pixels, scratch);
    // or, as floats, into plan.pixels_size * 4 bytes:
    // fx_image_decode_float(bytes, length, &plan, light, scratch);
}

fx_image_buffer out = {memory, capacity, 0};
fx_image_writer writer = {fx_image_buffer_write, &out};
fx_image_jpeg_options jpeg = {85, FX_IMAGE_CHROMA_HALF};
fx_image_jpeg_encode(&source, &jpeg, &writer);
```

`zig build native` builds it as a shared library (`fluxion_image.dll`,
`libfluxion_image.so`, `.dylib`) and a static one, with the header. The C#
binding in `Code/Foundation/Image/Managed/Fluxion.Image` loads the shared one:

```csharp
using Fluxion.Image;

DecodedImage atlas = Image.DecodeFile("atlas.png");            // RGBA, top row first
DecodedFloatImage sky = Image.DecodeFloatFile("sky.hdr");       // linear light, past one
byte[] png = Image.EncodePng(frame, 960, 540, new PngOptions { KeepAlpha = true });
Image.EncodeJpeg(stream, frame, 960, 540, new JpegOptions { Quality = 85 },
                 origin: Origin.BottomLeft);                    // what glReadPixels hands back
```

A failure throws `ImageException`, whose `Status` is the core's; a stream that
throws while being written to has its own exception passed on. An
`ImageDecoder` keeps its scratch from one picture to the next, as `Scratch`
does, and `DecodeInto` reads into a buffer of the caller's.

From C the same holds: a scratch kept, grown when a plan's `scratch_size` is
bigger than it, and handed to every `fx_image_decode` costs nothing after the
first.

The C3 module is `Code/Foundation/Image/C3/fluxion_image.c3`, `module
fluxion::foundation::image`, linked
against the static library; a status comes back as a fault:

```c3
image::Picture atlas = image::load(bytes, mem)!;      // RGBA, top row first
defer free(atlas.pixels);

image::Source frame = image::source(pixels, 960, 540, origin: BOTTOM_LEFT);
char[] png = image::encode_png(&frame, &&(image::PngOptions){ .keep_alpha = 1 }, mem)!;
```

`plan`, `decode` and `decode_float` take the caller's pixels and scratch as
slices, and `png_encode` and `jpeg_encode` any `image::Writer`. On Windows
c3c links with the MSVC toolchain: build the static library for it
(`-Dtarget=x86_64-windows-msvc`).

## How fast

Against the Zig implementation this one replaced, on the same machine, from
`zig build bench -Doptimize=ReleaseFast` (milliseconds, the median):

| | Before | Now | |
| --- | --- | --- | --- |
| PNG, 2048² RGB photo, read | 127.5 | 46.1 | 2.8× |
| PNG, 2048² RGBA atlas, read | 57.1 | 14.8 | 3.9× |
| PNG, every other colour type and depth, read | | | 1.6-3.5× |
| JPEG, 2048² 4:2:0 at 90, read | 84.1 | 37.9 | 2.2× |
| JPEG, 2048² 4:4:4 at 95, read | 103.5 | 47.9 | 2.2× |
| PNG, 2048² atlas, written | 163.9 (389,611 bytes) | 93.7 (370,696 bytes) | 1.7×, 5% smaller |
| PNG, 2048² photo, written | 380.8 (11,491,098 bytes) | 206.5 (5,526,715 bytes) | 1.8×, half the size |
| JPEG, 2048² at 90, written | 80.7 | 38.6 | 2.1×, the same bytes |

Reading into kept memory - one `Scratch` and one pixel buffer, as a loader
thread keeps them (`zig build bench -- --reuse`) - takes the system's handing
out of fresh pages away as well: the RGB photo in 40.0, the atlas in 8.7 and
the JPEG at 90 in 24.2.

The four kinds only read, against `stb_image` 2.28 on the same 2048² photo
(milliseconds, the median of nine; stb reads neither a QOI nor, from memory,
a BMP without a palette):

| | stb_image | Here | |
| --- | --- | --- | --- |
| TGA, 32-bit, raw | 11.9 | 7.6 | 1.6× |
| TGA, 32-bit, run-length coded | 74.6 | 10.4 | 7.2× |
| BMP, 24-bit | | 9.1 | |
| QOI | | 37.1 | |
| HDR, as floats | 272.6 | 60.8 | 4.5× |
| HDR, as sRGB bytes | 1008.2 | 56.5 | 17.9× |

Every picture the benchmark reads decodes to exactly the pixels it did
before, and the JPEG writer writes the same file, byte for byte: the same
floats, summed in the same order, with only how many are worked on at once
changed. The hot loops use SSE2 (AVX where the compiler is allowed it), and
a build with `-DFX_IMAGE_NO_SIMD` gives the same output.

## Where it sits

`MIT OR Apache-2.0`, at your option, as every Fluxion library is. The examples
of `fluxion-gl` and `fluxion-d3d` use it to save a frame; the libraries
themselves do not, and a program that depends on either never fetches this.

## The tests read files this library did not write

Three of them decode PNGs another program produced: Python's `zlib` did the
compressing, and the row filters were applied a second time from the
specification rather than from the code being tested. What they check is
therefore the decoder against the format, not the decoder against the encoder
sitting next to it - which is the only way a round trip proves anything.

Between them they cover a different filter on every row, a four-bit palette
with a transparency table, and sixteen bits a channel. The rest of the suite
builds PNGs by hand for the cases no encoder would produce: a damaged CRC, a
chunk that overruns the file, an interlaced picture, a filter number the
format does not have, an index past the end of a palette, and a header
claiming ten gigapixels.

The JPEG tests are twelve small pictures in `Data/UnitTests/Image`, written by
Pillow's libjpeg-turbo, each beside a PNG of what libjpeg-turbo reads back
from it: baseline and progressive, the colour kept whole, halved across and
halved both ways, restart markers in both orders, grey, CMYK, and two photos
stored turned with Exif saying so. The rest cut a file short, change its
coding or its precision to ones this refuses, and read Exif's orientation in
both byte orders.

The writer's tests read what it writes back with the reader here, at both
samplings of the colour and at two qualities, from four channels and three,
top row first and bottom row first.

The TGA, BMP, QOI and HDR readers were checked against fifty-one files
written from the formats' specifications by a separate program, covering
every bit depth, header, coding and orientation listed above. They give the
expected pixels exactly. They were also compared with `stb_image` wherever
stb reads the file. The HDRs agree to the bit. Where they differ, stb is
the one that is off: it truncates five-bit channels where this rounds, it
ignores a TGA's right-to-left bit and its colour map's first index, it
misreads an OS/2 palette's length, and it reads past a BMP's palette. They
were then damaged two hundred thousand ways, with UBSan on and every buffer
ending against a page that may not be touched. None of those decodes read or
wrote out of bounds.

`zig build test-native` runs the C API from C - planning, decoding, both
writers into a buffer and into a writer that refuses - `zig build
test-managed` runs the C# binding's tests against the shared library, and
`zig build test-c3` the C3 module's against the static one, the JPEGs in
`Data/UnitTests/Image` among them.

## Build

```bash
zig build test          # run the test suite
zig build test-native   # the C API, from C
zig build test-managed  # the C# binding, against the shared library (needs the .NET 10 SDK)
zig build test-c3       # the C3 module, against the static library (-Dc3c=<path> if c3c is not on PATH)
zig build native        # the shared and static libraries, and the header
zig build bench -Doptimize=ReleaseFast
zig build example       # write zig-out/gradient.png, and read it back
zig build docs          # generate API docs into zig-out/docs
```

On an x86-64 computer it is built for processors with AVX2 and FMA (x86-64-v3),
whichever computer that is. `-Dcpu=` names another, `-Dcpu=native` its own; with
`-Dtarget=` alone it is the plainest of that kind.

The C core is compiled optimised even in a Debug build - unoptimised it reads
a picture eight to eighteen times slower, which a program being debugged should
not have to wait for. `-Dc-debug=true` compiles it as the Zig is, at -O0 with
UBSan, for stepping through it.

## Licence

`MIT OR Apache-2.0`, at your option. See [LICENSE-MIT](LICENSE-MIT) and [LICENSE-APACHE](LICENSE-APACHE).
