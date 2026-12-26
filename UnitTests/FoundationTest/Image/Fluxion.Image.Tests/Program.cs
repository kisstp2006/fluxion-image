// SPDX-License-Identifier: MIT OR Apache-2.0
using Fluxion.Image;
using Img = Fluxion.Image.Image;

int failures = 0;

void True(bool condition, string what)
{
    if (condition) return;
    Console.Error.WriteLine($"failed: {what}");
    failures++;
}

void Throws(ImageStatus status, Action action, string what)
{
    try
    {
        action();
        True(false, $"{what}: nothing thrown");
    }
    catch (ImageException e)
    {
        True(e.Status == status, $"{what}: {e.Status}, not {status}");
    }
}

// A picture with something in it: gradients, a hard edge, an alpha.
static byte[] Picture(int w, int h)
{
    var p = new byte[w * h * 4];
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            int i = (y * w + x) * 4;
            p[i] = (byte)(x * 255 / (w - 1));
            p[i + 1] = (byte)(y * 255 / (h - 1));
            p[i + 2] = (byte)(x > w / 2 ? 200 : 40);
            p[i + 3] = (byte)(x + y);
        }
    return p;
}

// A PNG, every pixel back as it went in, alpha kept.
{
    var pixels = Picture(97, 61);
    var png = Img.EncodePng(pixels, 97, 61, new PngOptions { KeepAlpha = true });
    True(Img.KindOf(png) == ImageKind.Png, "kind of a PNG");
    True(Img.SizeOf(png) == (97, 61), "size of a PNG");
    var back = Img.Decode(png);
    True(back.Width == 97 && back.Height == 61 && back.Kind == ImageKind.Png, "PNG header");
    True(back.Pixels.AsSpan().SequenceEqual(pixels), "PNG pixels");

    // One that a program made itself says what it holds.
    var made = new DecodedImage(97, 61, pixels);
    True(made.Width == 97 && made.Height == 61 && made.Kind == ImageKind.None && made.Pixels == pixels, "a picture of the program's own");
    try
    {
        _ = new DecodedImage(97, 60, pixels);
        True(false, "a picture of its own holds as many pixels as it says");
    }
    catch (ArgumentException)
    {
    }

    // And light of its own.
    var light = new DecodedFloatImage(2, 1, [1, 2, 300, 1, 0, 0, 0, 1]);
    True(light.Width == 2 && light.Height == 1 && light.Kind == ImageKind.None && light.Pixels[2] == 300, "light of the program's own");
    try
    {
        _ = new DecodedFloatImage(2, 2, light.Pixels);
        True(false, "light of its own holds as many floats as it says");
    }
    catch (ArgumentException)
    {
    }

    // Without the alpha it comes back opaque.
    var opaque = Img.Decode(Img.EncodePng(pixels, 97, 61));
    bool allOpaque = true;
    for (int i = 3; i < opaque.Pixels.Length; i += 4) allOpaque &= opaque.Pixels[i] == 255;
    True(allOpaque, "a PNG without alpha is opaque");

    // Every level gives the same picture.
    for (int level = 0; level <= 9; level++)
    {
        var at = Img.Decode(Img.EncodePng(pixels, 97, 61, new PngOptions { KeepAlpha = true, Level = level }));
        True(at.Pixels.AsSpan().SequenceEqual(pixels), $"PNG level {level}");
    }
}

// Three channels, bottom row first, rows padded: read as the arguments say.
{
    const int w = 5, h = 3, pitch = 5 * 3 + 7;
    var rgb = new byte[pitch * h];
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            int i = y * pitch + x * 3;
            rgb[i] = (byte)(x * 50);
            rgb[i + 1] = (byte)(y * 100);
            rgb[i + 2] = 7;
        }
    var back = Img.Decode(Img.EncodePng(rgb, w, h, null, PixelFormat.Rgb8, Origin.BottomLeft, pitch));
    bool right = true;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            int o = (y * w + x) * 4, i = (h - 1 - y) * pitch + x * 3;
            right &= back.Pixels[o] == rgb[i] && back.Pixels[o + 1] == rgb[i + 1] && back.Pixels[o + 2] == rgb[i + 2] && back.Pixels[o + 3] == 255;
        }
    True(right, "RGB, bottom row first, padded rows");
}

// A JPEG, close to the picture, at either chroma.
foreach (var chroma in new[] { Chroma.Half, Chroma.Full })
{
    var pixels = Picture(64, 48);
    var jpeg = Img.EncodeJpeg(pixels, 64, 48, new JpegOptions { Quality = 90, Chroma = chroma });
    True(Img.KindOf(jpeg) == ImageKind.Jpeg, "kind of a JPEG");
    var back = Img.Decode(jpeg);
    True(back.Width == 64 && back.Height == 48 && back.Kind == ImageKind.Jpeg, "JPEG header");
    long sum = 0;
    for (int i = 0; i < pixels.Length; i += 4)
        for (int c = 0; c < 3; c++) sum += Math.Abs(back.Pixels[i + c] - pixels[i + c]);
    True(sum / (64 * 48 * 3) < 4, $"JPEG {chroma} close to the picture");

    // A lower quality is a smaller file.
    True(Img.EncodeJpeg(pixels, 64, 48, new JpegOptions { Quality = 20, Chroma = chroma }).Length < jpeg.Length, "quality and size");
}

// Into a stream, and a stream that throws gives its own exception.
{
    var pixels = Picture(16, 16);
    using var memory = new MemoryStream();
    Img.EncodePng(memory, pixels, 16, 16);
    True(memory.ToArray().AsSpan().SequenceEqual(Img.EncodePng(pixels, 16, 16)), "a stream gets the same bytes");
    try
    {
        Img.EncodeJpeg(new BrokenStream(), pixels, 16, 16);
        True(false, "a broken stream: nothing thrown");
    }
    catch (IOException e)
    {
        True(e.Message == "broken", "a broken stream's own exception");
    }
}

// What is refused, and what it is called.
Throws(ImageStatus.EmptyImage, () => Img.EncodePng(new byte[16], 0, 4), "PNG of no width");
Throws(ImageStatus.PixelsTooShort, () => Img.EncodePng(new byte[15], 2, 2), "PNG of too few pixels");
Throws(ImageStatus.PixelsTooShort, () => Img.EncodeJpeg(new byte[15], 2, 2), "JPEG of too few pixels");
Throws(ImageStatus.TooLarge, () => Img.EncodeJpeg([], 70000, 1), "JPEG too wide");
Throws(ImageStatus.UnknownFormat, () => Img.Decode("not a picture"u8), "not a picture");
Throws(ImageStatus.UnknownFormat, () => Img.Decode([]), "nothing");
{
    var png = Img.EncodePng(Picture(8, 8), 8, 8);
    Throws(ImageStatus.ImageTooLarge, () => Img.Decode(png, new DecodeOptions { MaxPixels = 10 }), "more pixels than allowed");
    Throws(ImageStatus.Truncated, () => Img.Decode(png.AsSpan(0, 20)), "a PNG cut short");
}
True(Img.KindOf("nope"u8) == ImageKind.None, "kind of nothing");

// The read-only kinds: two pixels each, red, then half-transparent blue.
{
    byte[] tga = [0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 1, 0, 32, 0x28, 0, 0, 255, 255, 255, 0, 0, 128];
    byte[] qoi = [.. "qoif"u8, 0, 0, 0, 2, 0, 0, 0, 1, 4, 0, 0xFF, 255, 0, 0, 255, 0xFF, 0, 0, 255, 128, 0, 0, 0, 0, 0, 0, 0, 1];
    foreach (var (bytes, kind) in new[] { (tga, ImageKind.Tga), (qoi, ImageKind.Qoi) })
    {
        var read = Img.Decode(bytes);
        True(read.Kind == kind && Img.KindOf(bytes) == kind && read.Width == 2, $"{kind} header");
        True(read.Pixels.AsSpan().SequenceEqual(new byte[] { 255, 0, 0, 255, 0, 0, 255, 128 }), $"{kind} pixels");
    }
    byte[] hdr = [.. "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n"u8, 192, 0, 0, 129, 128, 128, 128, 127];
    var light = Img.DecodeFloat(hdr);
    True(light.Kind == ImageKind.Hdr && light.Pixels.AsSpan().SequenceEqual(new float[] { 1.5f, 0, 0, 1, 0.25f, 0.25f, 0.25f, 1 }),
         "HDR light past one, as floats");
    True(Img.Decode(hdr).Pixels.AsSpan().SequenceEqual(new byte[] { 255, 0, 0, 255, 137, 137, 137, 255 }), "HDR as sRGB bytes");
}

// A decoder that keeps its memory gives what Decode gives, picture after picture.
{
    using var decoder = new ImageDecoder();
    var pictures = new[]
    {
        Img.EncodePng(Picture(97, 61), 97, 61, new PngOptions { KeepAlpha = true }),
        Img.EncodeJpeg(Picture(64, 48), 64, 48),
        Img.EncodePng(Picture(13, 200), 13, 200),
        Img.EncodeJpeg(Picture(300, 7), 300, 7, new JpegOptions { Chroma = Chroma.Full }),
    };
    foreach (var file in pictures)
    {
        var want = Img.Decode(file);
        var got = decoder.Decode(file);
        True(got.Width == want.Width && got.Kind == want.Kind && got.Pixels.AsSpan().SequenceEqual(want.Pixels), "a kept decoder's picture");
        var into = new byte[want.Pixels.Length + 8];
        var (w, h, kind) = decoder.DecodeInto(file, into);
        True(w == want.Width && h == want.Height && kind == want.Kind && into.AsSpan(0, want.Pixels.Length).SequenceEqual(want.Pixels),
             "decoded into the caller's pixels");
        Throws(ImageStatus.BufferTooSmall, () => decoder.DecodeInto(file, new byte[want.Pixels.Length - 1]), "pixels too few");
    }
    decoder.Shrink();
    True(decoder.Decode(pictures[0]).Width == 97, "a decoder after letting go");
}

if (failures != 0)
{
    Console.Error.WriteLine($"{failures} failed");
    return 1;
}
Console.WriteLine("Fluxion.Image C#: all passed");
return 0;

sealed class BrokenStream : Stream
{
    public override bool CanRead => false;
    public override bool CanSeek => false;
    public override bool CanWrite => true;
    public override long Length => 0;
    public override long Position { get => 0; set { } }
    public override void Flush() { }
    public override int Read(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new IOException("broken");
    public override void Write(ReadOnlySpan<byte> buffer) => throw new IOException("broken");
}
