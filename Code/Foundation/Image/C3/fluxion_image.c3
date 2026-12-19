// SPDX-License-Identifier: MIT OR Apache-2.0
<*
 Fluxion Image for C3: PNGs and JPEGs read into RGBA and written from it;
 TGAs, BMPs, QOIs and Radiance HDRs read. Through its C core
 (Code/Foundation/Image/fluxion_image.h): link the static library (`zig build native` ->
 zig-out/lib/fluxion_image_static.lib or libfluxion_image_static.a) or the
 shared one.

 ```c3
 import fluxion::foundation::image;

 image::Picture atlas = image::load(bytes, mem)!;   // RGBA, top row first
 defer free(atlas.pixels);

 image::Source frame = image::source(pixels, 960, 540, origin: BOTTOM_LEFT);
 char[] png = image::encode_png(&frame, &&(image::PngOptions){ .keep_alpha = 1 }, mem)!;
 ```

 Or with the caller's memory, as the core works: `plan`, then `decode` into
 `plan.pixels_size` bytes with `plan.scratch_size` bytes of scratch.

 Every fallible function returns an Optional whose excuse names what the C
 core said: `image::TRUNCATED`, `image::NOT_A_PNG` and the rest.
*>
module fluxion::foundation::image;

// ------------------------------------------------------------------- C ABI

const uint ABI_VERSION = 1;

enum Kind : uint
{
	NONE,
	PNG,
	JPEG,
	TGA,
	BMP,
	QOI,
	<* Radiance RGBE: light past one; see `decode_float`. *>
	HDR,
}

enum Format : uint
{
	RGBA8,
	RGB8,
}

enum Origin : uint
{
	TOP_LEFT,
	<* What glReadPixels hands back. *>
	BOTTOM_LEFT,
}

enum Chroma : uint
{
	<* 4:2:0, what cameras write, a third smaller. *>
	HALF,
	<* 4:4:4, for hard coloured edges. *>
	FULL,
}

<* fx_image_decode_options. Start from `image::default_decode_options()`. *>
struct DecodeOptions
{
	ulong max_pixels;
	CInt verify_checksums;
}

<* What reading a file will take: hand it, unchanged, to `decode` with the same bytes. *>
struct Plan
{
	uint width;
	uint height;
	Kind kind;
	uint reserved0;
	<* width * height * 4 *>
	ulong pixels_size;
	ulong scratch_size;
	ulong[8] internal;
}

<* A rectangle of pixels the caller owns. *>
struct Source
{
	uint width;
	uint height;
	void* pixels;
	ulong pixels_size;
	ulong row_pitch;
	Format format;
	Origin origin;
}

<* Called with the file's bytes in order; 0 when it took them all. *>
alias WriteFn = fn CInt(void* context, void* bytes, usz length);

struct Writer
{
	WriteFn write;
	void* context;
}

<* Memory the caller owns, as a writer: see `Buffer.writer`. *>
struct Buffer
{
	void* data;
	usz capacity;
	usz length;
}

struct PngOptions
{
	uint keep_alpha;
	<* 1, fastest, to 9, smallest; 0 for the default, 6. *>
	int level;
}

struct JpegOptions
{
	<* 1, smallest, to 100, least lost. *>
	uint quality;
	Chroma chroma;
}

extern fn DecodeOptions fx_image_default_decode_options();
extern fn uint fx_image_abi_version();
extern fn Kind fx_image_kind_of(void* bytes, usz length);
extern fn CInt fx_image_size(void* bytes, usz length, uint* width, uint* height);
extern fn CInt fx_image_plan_decode(void* bytes, usz length, DecodeOptions* options, Plan* plan);
extern fn CInt fx_image_png_plan(void* bytes, usz length, DecodeOptions* options, Plan* plan);
extern fn CInt fx_image_jpeg_plan(void* bytes, usz length, DecodeOptions* options, Plan* plan);
extern fn CInt fx_image_decode(void* bytes, usz length, Plan* plan, void* pixels, void* scratch);
extern fn CInt fx_image_decode_float(void* bytes, usz length, Plan* plan, void* pixels, void* scratch);
extern fn CInt fx_image_buffer_write(void* buffer, void* bytes, usz length);
extern fn CInt fx_image_png_encode_scratch(Source* source, PngOptions* options, ulong* scratch_size);
extern fn ulong fx_image_png_encode_bound(Source* source, PngOptions* options);
extern fn CInt fx_image_png_encode(Source* source, PngOptions* options, void* scratch, Writer* writer);
extern fn ulong fx_image_jpeg_encode_bound(Source* source, JpegOptions* options);
extern fn CInt fx_image_jpeg_encode(Source* source, JpegOptions* options, Writer* writer);

// ------------------------------------------------------------------ status

excuse
{
	UNKNOWN_FORMAT,
	TRUNCATED,
	BAD_HEADER,
	UNSUPPORTED_COLOUR,
	MISSING_IMAGE_DATA,
	CORRUPT_IMAGE_DATA,
	IMAGE_TOO_LARGE,
	NOT_A_PNG,
	BAD_CHECKSUM,
	UNSUPPORTED_INTERLACE,
	BAD_FILTER,
	MISSING_PALETTE,
	NOT_A_JPEG,
	UNSUPPORTED_CODING,
	UNSUPPORTED_PRECISION,
	MISSING_TABLE,
	INVALID_ARGUMENT,
	BUFFER_TOO_SMALL,
	EMPTY_IMAGE,
	PIXELS_TOO_SHORT,
	TOO_LARGE,
	WRITE_FAILED,
}

<* The excuses in fx_image_status order, from 1. *>
const fault[22] STATUS_FAULTS @local = {
	UNKNOWN_FORMAT, TRUNCATED, BAD_HEADER, UNSUPPORTED_COLOUR, MISSING_IMAGE_DATA, CORRUPT_IMAGE_DATA,
	IMAGE_TOO_LARGE, NOT_A_PNG, BAD_CHECKSUM, UNSUPPORTED_INTERLACE, BAD_FILTER, MISSING_PALETTE,
	NOT_A_JPEG, UNSUPPORTED_CODING, UNSUPPORTED_PRECISION, MISSING_TABLE, INVALID_ARGUMENT,
	BUFFER_TOO_SMALL, EMPTY_IMAGE, PIXELS_TOO_SHORT, TOO_LARGE, WRITE_FAILED,
};

<*
 The excuse for a non-zero fx_image_status.
*>
fn fault status_fault(CInt status) => status >= 1 && status <= STATUS_FAULTS.len ? STATUS_FAULTS[status - 1] : INVALID_ARGUMENT;

macro void? check(CInt status) @local
{
	if (status != 0) return status_fault(status)~;
}

fn uint abi_version() => fx_image_abi_version();

// ----------------------------------------------------------------- reading

<* Max pixels 64 Mi, checksums verified. *>
fn DecodeOptions default_decode_options() => fx_image_default_decode_options();

<* What the first bytes say it is. *>
fn Kind kind_of(char[] bytes) => fx_image_kind_of(bytes.ptr, bytes.len);

<* Width and height from the header alone. *>
fn uint[2]? size(char[] bytes)
{
	uint[2] wh;
	check(fx_image_size(bytes.ptr, bytes.len, &wh[0], &wh[1]))!;
	return wh;
}

<* What decoding `bytes` takes; `options` null for the defaults. *>
fn Plan? plan(char[] bytes, DecodeOptions* options = null)
{
	Plan p;
	check(fx_image_plan_decode(bytes.ptr, bytes.len, options, &p))!;
	return p;
}

<* The same, refusing anything but a PNG with NOT_A_PNG. *>
fn Plan? png_plan(char[] bytes, DecodeOptions* options = null)
{
	Plan p;
	check(fx_image_png_plan(bytes.ptr, bytes.len, options, &p))!;
	return p;
}

<* The same, refusing anything but a JPEG with NOT_A_JPEG. *>
fn Plan? jpeg_plan(char[] bytes, DecodeOptions* options = null)
{
	Plan p;
	check(fx_image_jpeg_plan(bytes.ptr, bytes.len, options, &p))!;
	return p;
}

<*
 Decode into `pixels` (`plan.pixels_size` bytes: RGBA, top row first) with
 `plan.scratch_size` bytes of `scratch`. A file cut short is TRUNCATED, and
 `pixels` holds what it had.
*>
fn void? decode(char[] bytes, Plan* plan, char[] pixels, char[] scratch)
{
	if (pixels.len < plan.pixels_size || scratch.len < plan.scratch_size) return BUFFER_TOO_SMALL~;
	return check(fx_image_decode(bytes.ptr, bytes.len, plan, pixels.ptr, scratch.ptr));
}

<*
 The same as floats, `plan.pixels_size` of them: an HDR's linear light as it
 is, any other kind its eight-bit values over 255.
*>
fn void? decode_float(char[] bytes, Plan* plan, float[] pixels, char[] scratch)
{
	if (pixels.len < plan.pixels_size || scratch.len < plan.scratch_size) return BUFFER_TOO_SMALL~;
	return check(fx_image_decode_float(bytes.ptr, bytes.len, plan, pixels.ptr, scratch.ptr));
}

<* A decoded picture: RGBA, eight bits a channel, top row first, tightly packed. *>
struct Picture
{
	uint width;
	uint height;
	Kind kind;
	<* width * height * 4 bytes, from the allocator `load` was given. *>
	char[] pixels;
}

<* Decode a file of any kind read here, the pixels from `allocator`. *>
fn Picture? load(char[] bytes, Allocator allocator, DecodeOptions* options = null)
{
	Plan p = plan(bytes, options)!;
	char[] pixels = alloc::alloc_array(allocator, char, (sz)p.pixels_size);
	char[] scratch = mem::alloc_array(char, (sz)p.scratch_size);
	defer free(scratch.ptr);
	if (catch f = decode(bytes, &p, pixels, scratch))
	{
		alloc::free(allocator, pixels.ptr);
		return f~;
	}
	return { p.width, p.height, p.kind, pixels };
}

// ----------------------------------------------------------------- writing

<* Pixels the caller owns; `row_pitch` 0 for tightly packed. *>
fn Source source(char[] pixels, uint width, uint height, Format format = RGBA8, Origin origin = TOP_LEFT, usz row_pitch = 0)
{
	ulong pitch = row_pitch ?: (ulong)width * (format == RGBA8 ? 4UL : 3UL);
	return { width, height, pixels.ptr, pixels.len, pitch, format, origin };
}

fn Buffer buffer(char[] memory) => { memory.ptr, memory.len, 0 };
<* A writer appending to the buffer, refusing what would not fit. *>
fn Writer Buffer.writer(&self) => { &fx_image_buffer_write, self };
fn char[] Buffer.written(&self) => ((char*)self.data)[:self.length];

<* The scratch `png_encode` needs. *>
fn ulong? png_encode_scratch(Source* source, PngOptions* options = null)
{
	ulong size;
	check(fx_image_png_encode_scratch(source, options, &size))!;
	return size;
}

<* The most bytes the file can take; 0 for a source the encoder refuses. *>
fn ulong png_encode_bound(Source* source, PngOptions* options = null) => fx_image_png_encode_bound(source, options);

<* `options` null for RGB at the default level. *>
fn void? png_encode(Source* source, PngOptions* options, char[] scratch, Writer* writer)
{
	if (scratch.len < png_encode_scratch(source, options)!) return BUFFER_TOO_SMALL~;
	return check(fx_image_png_encode(source, options, scratch.ptr, writer));
}

fn ulong jpeg_encode_bound(Source* source, JpegOptions* options = null) => fx_image_jpeg_encode_bound(source, options);

<* `options` null for quality 90, 4:2:0. *>
fn void? jpeg_encode(Source* source, JpegOptions* options, Writer* writer)
{
	return check(fx_image_jpeg_encode(source, options, writer));
}

<* A PNG in memory from `allocator`. *>
fn char[]? encode_png(Source* source, PngOptions* options, Allocator allocator)
{
	char[] scratch = mem::alloc_array(char, (sz)png_encode_scratch(source, options)!);
	defer free(scratch.ptr);
	char[] file = alloc::alloc_array(allocator, char, (sz)png_encode_bound(source, options));
	Buffer out = buffer(file);
	if (catch f = png_encode(source, options, scratch, &&out.writer()))
	{
		alloc::free(allocator, file.ptr);
		return f~;
	}
	return out.written();
}

<* A JPEG in memory from `allocator`. *>
fn char[]? encode_jpeg(Source* source, JpegOptions* options, Allocator allocator)
{
	char[] file = alloc::alloc_array(allocator, char, (sz)jpeg_encode_bound(source, options));
	Buffer out = buffer(file);
	if (catch f = jpeg_encode(source, options, &&out.writer()))
	{
		alloc::free(allocator, file.ptr);
		return f~;
	}
	return out.written();
}
