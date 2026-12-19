// SPDX-License-Identifier: MIT OR Apache-2.0
// The C3 module against the test pictures the Zig tests read, and what the C
// and C# tests check. Run with `zig build test-c3 -Dc3c=<path to c3c>`.
module fluxion::foundation::image::tests;
import fluxion::foundation::image;
import std::core::test;
import std::math;

// A picture with something in it: gradients, a hard edge, an alpha.
fn char[] picture(uint w, uint h)
{
	char[] p = mem::alloc_array(char, (sz)w * h * 4);
	for (uint y = 0; y < h; y++)
	{
		for (uint x = 0; x < w; x++)
		{
			usz i = ((usz)y * w + x) * 4;
			p[i] = (char)(x * 255 / (w - 1));
			p[i + 1] = (char)(y * 255 / (h - 1));
			p[i + 2] = x > w / 2 ? 200 : 40;
			p[i + 3] = (char)(x + y);
		}
	}
	return p;
}

// What libjpeg-turbo read from each: they differ by little more than the
// rounding of two inverse DCTs, as the Zig tests allow.
fn void expect_like_libjpeg(char[] file, char[] reference)
{
	image::Picture got = image::load(file, mem)!!;
	defer free(got.pixels);
	image::Picture want = image::load(reference, mem)!!;
	defer free(want.pixels);
	assert(got.kind == JPEG && want.kind == PNG);
	assert(got.width == want.width && got.height == want.height);
	uint worst;
	ulong total;
	foreach (i, a : got.pixels)
	{
		char b = want.pixels[i];
		if (i % 4 == 3)
		{
			assert(a == 255);
			continue;
		}
		uint apart = a > b ? a - b : b - a;
		worst = max(worst, apart);
		total += apart;
	}
	double mean = (double)total / ((double)got.width * got.height * 3);
	test::@check(worst <= 4 && mean <= 0.25, "%d apart at worst, %f on average", worst, mean);
}

fn void jpegs_read_as_libjpeg_reads_them() @test
{
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/baseline_444.jpg"), $embed("../../../Data/UnitTests/Image/baseline_444.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/baseline_422.jpg"), $embed("../../../Data/UnitTests/Image/baseline_422.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/baseline_420.jpg"), $embed("../../../Data/UnitTests/Image/baseline_420.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/progressive_420.jpg"), $embed("../../../Data/UnitTests/Image/progressive_420.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/progressive_444.jpg"), $embed("../../../Data/UnitTests/Image/progressive_444.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/restart_420.jpg"), $embed("../../../Data/UnitTests/Image/restart_420.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/progressive_restart.jpg"), $embed("../../../Data/UnitTests/Image/progressive_restart.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/grey.jpg"), $embed("../../../Data/UnitTests/Image/grey.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/grey_progressive.jpg"), $embed("../../../Data/UnitTests/Image/grey_progressive.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/cmyk.jpg"), $embed("../../../Data/UnitTests/Image/cmyk.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/orientation_6.jpg"), $embed("../../../Data/UnitTests/Image/orientation_6.png"));
	expect_like_libjpeg($embed("../../../Data/UnitTests/Image/orientation_3.jpg"), $embed("../../../Data/UnitTests/Image/orientation_3.png"));

	// Stored 23 across and 37 down; shown 37 across.
	image::Plan p = image::jpeg_plan($embed("../../../Data/UnitTests/Image/orientation_6.jpg"))!!;
	assert(p.width == 37 && p.height == 23);
}

fn void png_every_pixel_back() @test
{
	char[] pixels = picture(97, 61);
	defer free(pixels);
	image::Source src = image::source(pixels, 97, 61);
	char[] png = image::encode_png(&src, &&(image::PngOptions){ .keep_alpha = 1 }, mem)!!;
	defer free(png);
	assert(image::kind_of(png) == PNG);
	uint[2] wh = image::size(png)!!;
	assert(wh[0] == 97 && wh[1] == 61);
	image::Picture back = image::load(png, mem)!!;
	defer free(back.pixels);
	assert(back.width == 97 && back.height == 61 && back.kind == PNG);
	test::@check(back.pixels == pixels, "PNG pixels");

	// Without the alpha it comes back opaque.
	char[] rgb = image::encode_png(&src, null, mem)!!;
	defer free(rgb);
	image::Picture opaque = image::load(rgb, mem)!!;
	defer free(opaque.pixels);
	for (usz i = 3; i < opaque.pixels.len; i += 4) assert(opaque.pixels[i] == 255);

	// Every level gives the same picture.
	for (int level = 0; level <= 9; level++)
	{
		char[] at = image::encode_png(&src, &&(image::PngOptions){ 1, level }, mem)!!;
		defer free(at);
		image::Picture again = image::load(at, mem)!!;
		defer free(again.pixels);
		test::@check(again.pixels == pixels, "PNG level %d", level);
	}

	// Into the caller's memory, with the caller's scratch; and a buffer too
	// small or a writer that refuses stops it.
	char[] scratch = mem::alloc_array(char, (sz)image::png_encode_scratch(&src)!!);
	defer free(scratch);
	char[64] small;
	image::Buffer out = image::buffer(&small);
	test::@error(image::png_encode(&src, null, scratch, &&out.writer()), image::WRITE_FAILED);
	image::Writer no = { fn CInt(void* context, void* bytes, usz length) => 1, null };
	test::@error(image::png_encode(&src, null, scratch, &no), image::WRITE_FAILED);
	test::@error(image::png_encode(&src, null, scratch[:10], &no), image::BUFFER_TOO_SMALL);
}

fn void rgb_bottom_row_first_padded() @test
{
	const uint W = 5;
	const uint H = 3;
	const uint PITCH = 5 * 3 + 7;
	char[PITCH * H] rgb;
	for (uint y = 0; y < H; y++)
	{
		for (uint x = 0; x < W; x++)
		{
			uint i = y * PITCH + x * 3;
			rgb[i] = (char)(x * 50);
			rgb[i + 1] = (char)(y * 100);
			rgb[i + 2] = 7;
		}
	}
	image::Source src = image::source(&rgb, W, H, RGB8, BOTTOM_LEFT, PITCH);
	char[] png = image::encode_png(&src, null, mem)!!;
	defer free(png);
	image::Picture back = image::load(png, mem)!!;
	defer free(back.pixels);
	for (uint y = 0; y < H; y++)
	{
		for (uint x = 0; x < W; x++)
		{
			uint o = (y * W + x) * 4;
			uint i = (H - 1 - y) * PITCH + x * 3;
			assert(back.pixels[o] == rgb[i] && back.pixels[o + 1] == rgb[i + 1] && back.pixels[o + 2] == rgb[i + 2] && back.pixels[o + 3] == 255);
		}
	}
}

fn void jpeg_close_at_either_chroma() @test
{
	char[] pixels = picture(64, 48);
	defer free(pixels);
	image::Source src = image::source(pixels, 64, 48);
	foreach (chroma : (image::Chroma[2]){ HALF, FULL })
	{
		char[] jpeg = image::encode_jpeg(&src, &&(image::JpegOptions){ 90, chroma }, mem)!!;
		defer free(jpeg);
		assert(image::kind_of(jpeg) == JPEG);
		image::Picture back = image::load(jpeg, mem)!!;
		defer free(back.pixels);
		assert(back.width == 64 && back.height == 48 && back.kind == JPEG);
		long sum;
		for (usz i = 0; i < pixels.len; i += 4)
		{
			for (usz c = 0; c < 3; c++)
			{
				sum += math::abs((int)back.pixels[i + c] - (int)pixels[i + c]);
				assert(back.pixels[i + 3] == 255);
			}
		}
		test::@check(sum / (64 * 48 * 3) < 4, "JPEG close to the picture");

		// A lower quality is a smaller file.
		char[] low = image::encode_jpeg(&src, &&(image::JpegOptions){ 20, chroma }, mem)!!;
		defer free(low);
		assert(low.len < jpeg.len);
	}
}

fn void read_only_kinds() @test
{
	// Two pixels each: red, then half-transparent blue.
	char[*] tga = x"00 00 02 00 00 00 00 00 00 00 00 00 02 00 01 00 20 28 00 00 ff ff ff 00 00 80";
	char[*] qoi = x"71 6f 69 66 00 00 00 02 00 00 00 01 04 00 ff ff 00 00 ff ff 00 00 ff 80 00 00 00 00 00 00 00 01";
	char[8] want = { 255, 0, 0, 255, 0, 0, 255, 128 };
	image::Picture t = image::load(&tga, mem)!!;
	defer free(t.pixels);
	assert(t.kind == TGA && image::kind_of(&tga) == TGA && t.width == 2);
	test::@check(t.pixels == want[..], "TGA pixels");
	image::Picture q = image::load(&qoi, mem)!!;
	defer free(q.pixels);
	assert(q.kind == QOI && image::kind_of(&qoi) == QOI && q.width == 2);
	test::@check(q.pixels == want[..], "QOI pixels");

	char[*] hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n" +++ x"c0 00 00 81 80 80 80 7f";
	image::Plan p = image::plan(&hdr)!!;
	assert(p.kind == HDR);
	char[] scratch = mem::alloc_array(char, (sz)p.scratch_size);
	defer free(scratch);
	float[8] light;
	image::decode_float(&hdr, &p, &light, scratch)!!;
	test::@check(light == (float[8]){ 1.5, 0, 0, 1, 0.25, 0.25, 0.25, 1 }, "HDR light past one, as floats");
	char[8] srgb;
	image::decode(&hdr, &p, &srgb, scratch)!!;
	test::@check(srgb == (char[8]){ 255, 0, 0, 255, 137, 137, 137, 255 }, "HDR as sRGB bytes");
	test::@error(image::decode(&hdr, &p, srgb[:7], scratch), image::BUFFER_TOO_SMALL);
}

fn void what_is_refused() @test
{
	char[16] none;
	test::@error(image::encode_png(&&image::source(&none, 0, 4), null, mem), image::EMPTY_IMAGE);
	test::@error(image::encode_png(&&image::source(none[:15], 2, 2), null, mem), image::PIXELS_TOO_SHORT);
	test::@error(image::encode_jpeg(&&image::source(none[:15], 2, 2), null, mem), image::PIXELS_TOO_SHORT);
	test::@error(image::encode_jpeg(&&image::source({}, 70000, 1), null, mem), image::TOO_LARGE);
	test::@error(image::load("not a picture", mem), image::UNKNOWN_FORMAT);
	test::@error(image::load({}, mem), image::UNKNOWN_FORMAT);
	test::@error(image::png_plan("not a picture"), image::NOT_A_PNG);
	test::@error(image::jpeg_plan("GIF89a"), image::NOT_A_JPEG);
	assert(image::kind_of("nope") == NONE);

	char[] pixels = picture(8, 8);
	defer free(pixels);
	char[] png = image::encode_png(&&image::source(pixels, 8, 8), null, mem)!!;
	defer free(png);
	image::DecodeOptions few = image::default_decode_options();
	few.max_pixels = 10;
	test::@error(image::load(png, mem, &few), image::IMAGE_TOO_LARGE);
	test::@error(image::load(png[:20], mem), image::TRUNCATED);
	assert(image::abi_version() == image::ABI_VERSION);
}
