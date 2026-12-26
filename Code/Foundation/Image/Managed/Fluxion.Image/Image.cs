// SPDX-License-Identifier: MIT OR Apache-2.0
using System.Runtime.CompilerServices;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;

namespace Fluxion.Image;

/// <summary>What a call said. The numbers are the C core's.</summary>
public enum ImageStatus
{
    /// <summary>It worked.</summary>
    Ok = 0,
    /// <summary>Neither a PNG's nor a JPEG's first bytes.</summary>
    UnknownFormat = 1,
    /// <summary>The file ends before it should.</summary>
    Truncated = 2,
    /// <summary>A header that describes no picture.</summary>
    BadHeader = 3,
    /// <summary>A colour type or component count not read.</summary>
    UnsupportedColour = 4,
    /// <summary>No image data: no IDAT, no frame or scan.</summary>
    MissingImageData = 5,
    /// <summary>The coded data says nothing the format can say.</summary>
    CorruptImageData = 6,
    /// <summary>More pixels than the options allow.</summary>
    ImageTooLarge = 7,
    /// <summary>Not a PNG, where one was asked for.</summary>
    NotAPng = 8,
    /// <summary>A PNG chunk whose CRC does not match.</summary>
    BadChecksum = 9,
    /// <summary>An interlaced PNG.</summary>
    UnsupportedInterlace = 10,
    /// <summary>A PNG row filter that does not exist.</summary>
    BadFilter = 11,
    /// <summary>A palette PNG without its palette.</summary>
    MissingPalette = 12,
    /// <summary>Not a JPEG, where one was asked for.</summary>
    NotAJpeg = 13,
    /// <summary>Arithmetic, lossless or hierarchical JPEG.</summary>
    UnsupportedCoding = 14,
    /// <summary>A JPEG of other than eight bits a sample.</summary>
    UnsupportedPrecision = 15,
    /// <summary>A JPEG scan that uses a table never given.</summary>
    MissingTable = 16,
    /// <summary>An argument the core refused.</summary>
    InvalidArgument = 17,
    /// <summary>A buffer too small.</summary>
    BufferTooSmall = 18,
    /// <summary>A width or height of zero.</summary>
    EmptyImage = 19,
    /// <summary>Fewer pixels than the width, height and row pitch say.</summary>
    PixelsTooShort = 20,
    /// <summary>A side a JPEG cannot say, or a PNG past 2 GiB of rows.</summary>
    TooLarge = 21,
    /// <summary>The destination refused the bytes.</summary>
    WriteFailed = 22,
}

/// <summary>What a file is, from its first bytes.</summary>
public enum ImageKind
{
    /// <summary>No kind read here.</summary>
    None = 0,
    /// <summary>A PNG.</summary>
    Png = 1,
    /// <summary>A JPEG.</summary>
    Jpeg = 2,
    /// <summary>A TGA: colour-mapped, true colour or grey, raw or run-length coded.</summary>
    Tga = 3,
    /// <summary>A BMP: 1 to 32 bits a pixel, masks, RLE8 and RLE4.</summary>
    Bmp = 4,
    /// <summary>A QOI.</summary>
    Qoi = 5,
    /// <summary>A Radiance HDR: linear light past one. See <see cref="Image.DecodeFloat"/>.</summary>
    Hdr = 6,
}

/// <summary>How the bytes of one pixel handed in are laid out.</summary>
public enum PixelFormat
{
    /// <summary>Red, green, blue, alpha; one byte each.</summary>
    Rgba8 = 0,
    /// <summary>Red, green, blue; one byte each.</summary>
    Rgb8 = 1,
}

/// <summary>Which row of the pixels handed in is the top of the picture.</summary>
public enum Origin
{
    /// <summary>The first row is the top.</summary>
    TopLeft = 0,
    /// <summary>The first row is the bottom: what glReadPixels hands back.</summary>
    BottomLeft = 1,
}

/// <summary>How finely a JPEG keeps the colour against the brightness.</summary>
public enum Chroma
{
    /// <summary>Half each way (4:2:0): what cameras write, a third smaller.</summary>
    Half = 0,
    /// <summary>The same (4:4:4): for hard coloured edges.</summary>
    Full = 1,
}

/// <summary>A call that failed, and what it said.</summary>
public sealed class ImageException : Exception
{
    /// <summary>The status the core gave.</summary>
    public ImageStatus Status { get; }

    /// <summary>An exception for a status.</summary>
    public ImageException(ImageStatus status) : base($"Fluxion.Image: {status}") => Status = status;
}

/// <summary>What reading may take.</summary>
public sealed record DecodeOptions
{
    /// <summary>The most pixels a file may claim. 64 Mi by default.</summary>
    public ulong MaxPixels { get; init; } = 64ul << 20;

    /// <summary>Check every PNG chunk against its CRC. On by default.</summary>
    public bool VerifyChecksums { get; init; } = true;
}

/// <summary>How a PNG is written.</summary>
public sealed record PngOptions
{
    /// <summary>Write four channels rather than three: on for a texture, off for a frame.</summary>
    public bool KeepAlpha { get; init; }

    /// <summary>1, fastest, to 9, smallest; 0 for the default, 6.</summary>
    public int Level { get; init; }
}

/// <summary>How a JPEG is written.</summary>
public sealed record JpegOptions
{
    /// <summary>1, smallest, to 100, least lost; 75 to 95 for a photo. 90 by default.</summary>
    public int Quality { get; init; } = 90;

    /// <summary>Half by default.</summary>
    public Chroma Chroma { get; init; } = Chroma.Half;
}

/// <summary>A decoded picture: RGBA, eight bits a channel, top row first, tightly packed.</summary>
public sealed class DecodedImage
{
    /// <summary>Pixels across.</summary>
    public int Width { get; }

    /// <summary>Pixels down.</summary>
    public int Height { get; }

    /// <summary>What the file was.</summary>
    public ImageKind Kind { get; }

    /// <summary>Width * Height * 4 bytes.</summary>
    public byte[] Pixels { get; }

    /// <summary>
    /// A picture that something else than this library read, or made:
    /// width * height * 4 bytes, and of no kind read here.
    /// </summary>
    public DecodedImage(int width, int height, byte[] pixels) : this(width, height, ImageKind.None, pixels)
    {
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(width);
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(height);
        ArgumentNullException.ThrowIfNull(pixels);
        if (pixels.Length != (long)width * height * BytesPerPixel)
            throw new ArgumentException($"{width} by {height} pixels of RGBA are not {pixels.Length} bytes", nameof(pixels));
    }

    private const int BytesPerPixel = 4;

    internal DecodedImage(int width, int height, ImageKind kind, byte[] pixels)
    {
        Width = width;
        Height = height;
        Kind = kind;
        Pixels = pixels;
    }
}

/// <summary>A picture decoded as floats: RGBA, four a pixel, top row first, tightly packed.</summary>
public sealed class DecodedFloatImage
{
    /// <summary>Pixels across.</summary>
    public int Width { get; }

    /// <summary>Pixels down.</summary>
    public int Height { get; }

    /// <summary>What the file was.</summary>
    public ImageKind Kind { get; }

    /// <summary>
    /// Width * Height * 4 floats: an HDR's linear light as it is, past one
    /// where it is; any other kind's eight-bit values over 255.
    /// </summary>
    public float[] Pixels { get; }

    /// <summary>
    /// Light that something else than this library read, or made: width *
    /// height * 4 floats, linear, and of no kind read here.
    /// </summary>
    public DecodedFloatImage(int width, int height, float[] pixels) : this(width, height, ImageKind.None, pixels)
    {
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(width);
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(height);
        ArgumentNullException.ThrowIfNull(pixels);
        if (pixels.Length != (long)width * height * FloatsPerPixel)
            throw new ArgumentException($"{width} by {height} pixels of RGBA are not {pixels.Length} floats", nameof(pixels));
    }

    private const int FloatsPerPixel = 4;

    internal DecodedFloatImage(int width, int height, ImageKind kind, float[] pixels)
    {
        Width = width;
        Height = height;
        Kind = kind;
        Pixels = pixels;
    }
}

/// <summary>
/// PNGs and JPEGs, read into RGBA and written from it; TGAs, BMPs, QOIs and
/// Radiance HDRs, read. Every method may be called from any thread.
/// </summary>
public static unsafe class Image
{
    private static readonly DecodeOptions DefaultDecode = new();
    private static readonly PngOptions DefaultPng = new();
    private static readonly JpegOptions DefaultJpeg = new();

    /// <summary>What the first bytes say the file is.</summary>
    public static ImageKind KindOf(ReadOnlySpan<byte> bytes)
    {
        fixed (byte* p = bytes) return (ImageKind)Native.KindOf(p, (nuint)bytes.Length);
    }

    /// <summary>Width and height from the header alone.</summary>
    public static (int Width, int Height) SizeOf(ReadOnlySpan<byte> bytes)
    {
        uint width, height;
        fixed (byte* p = bytes) Check(Native.Size(p, (nuint)bytes.Length, &width, &height));
        return (checked((int)width), checked((int)height));
    }

    /// <summary>
    /// Decode a file of any kind read here, whichever it is, as RGBA bytes.
    /// An HDR's light is clamped to one and encoded with the sRGB curve.
    /// </summary>
    public static DecodedImage Decode(ReadOnlySpan<byte> bytes, DecodeOptions? options = null)
    {
        options ??= DefaultDecode;
        Native.DecodeOptions o = new() { MaxPixels = options.MaxPixels, VerifyChecksums = options.VerifyChecksums ? 1 : 0 };
        Native.Plan plan;
        fixed (byte* p = bytes)
        {
            Check(Native.PlanDecode(p, (nuint)bytes.Length, &o, &plan));
            if (plan.PixelsSize > (ulong)Array.MaxLength) throw new ImageException(ImageStatus.ImageTooLarge);
            byte[] pixels = GC.AllocateUninitializedArray<byte>((int)plan.PixelsSize);
            void* scratch = plan.ScratchSize == 0 ? null : NativeMemory.Alloc(checked((nuint)plan.ScratchSize));
            try
            {
                fixed (byte* px = pixels) Check(Native.Decode(p, (nuint)bytes.Length, &plan, px, scratch));
            }
            finally
            {
                NativeMemory.Free(scratch);
            }
            return new DecodedImage((int)plan.Width, (int)plan.Height, (ImageKind)plan.Kind, pixels);
        }
    }

    /// <summary>Decode a file.</summary>
    public static DecodedImage DecodeFile(string path, DecodeOptions? options = null) => Decode(File.ReadAllBytes(path), options);

    /// <summary>
    /// Decode a file of any kind read here as floats: an HDR's light kept as
    /// it is, past one where it is.
    /// </summary>
    public static DecodedFloatImage DecodeFloat(ReadOnlySpan<byte> bytes, DecodeOptions? options = null)
    {
        options ??= DefaultDecode;
        Native.DecodeOptions o = new() { MaxPixels = options.MaxPixels, VerifyChecksums = options.VerifyChecksums ? 1 : 0 };
        Native.Plan plan;
        fixed (byte* p = bytes)
        {
            Check(Native.PlanDecode(p, (nuint)bytes.Length, &o, &plan));
            if (plan.PixelsSize > (ulong)Array.MaxLength) throw new ImageException(ImageStatus.ImageTooLarge);
            float[] pixels = GC.AllocateUninitializedArray<float>((int)plan.PixelsSize);
            void* scratch = plan.ScratchSize == 0 ? null : NativeMemory.Alloc(checked((nuint)plan.ScratchSize));
            try
            {
                fixed (float* px = pixels) Check(Native.DecodeFloat(p, (nuint)bytes.Length, &plan, px, scratch));
            }
            finally
            {
                NativeMemory.Free(scratch);
            }
            return new DecodedFloatImage((int)plan.Width, (int)plan.Height, (ImageKind)plan.Kind, pixels);
        }
    }

    /// <summary>Decode a file as floats.</summary>
    public static DecodedFloatImage DecodeFloatFile(string path, DecodeOptions? options = null) =>
        DecodeFloat(File.ReadAllBytes(path), options);

    /// <summary>
    /// Encode pixels as a PNG. <paramref name="rowPitch"/> is the bytes from
    /// one row to the next, 0 for tightly packed.
    /// </summary>
    public static byte[] EncodePng(ReadOnlySpan<byte> pixels, int width, int height, PngOptions? options = null,
                                   PixelFormat format = PixelFormat.Rgba8, Origin origin = Origin.TopLeft, int rowPitch = 0)
    {
        using var memory = new MemoryStream();
        EncodePng(memory, pixels, width, height, options, format, origin, rowPitch);
        return memory.ToArray();
    }

    /// <summary>Encode pixels as a PNG into a stream.</summary>
    public static void EncodePng(Stream destination, ReadOnlySpan<byte> pixels, int width, int height, PngOptions? options = null,
                                 PixelFormat format = PixelFormat.Rgba8, Origin origin = Origin.TopLeft, int rowPitch = 0)
    {
        ArgumentNullException.ThrowIfNull(destination);
        options ??= DefaultPng;
        Native.PngOptions o = new() { KeepAlpha = options.KeepAlpha ? 1u : 0u, Level = options.Level };
        fixed (byte* p = pixels)
        {
            Native.Source source = SourceOf(p, pixels.Length, width, height, format, origin, rowPitch);
            ulong scratchSize;
            Check(Native.PngEncodeScratch(&source, &o, &scratchSize));
            void* scratch = NativeMemory.Alloc(checked((nuint)scratchSize));
            var sink = new Sink(destination);
            try
            {
                Native.Writer writer = sink.Writer();
                sink.Finish(Native.PngEncode(&source, &o, scratch, &writer));
            }
            finally
            {
                sink.Dispose();
                NativeMemory.Free(scratch);
            }
        }
    }

    /// <summary>
    /// Encode pixels as a JPEG. <paramref name="rowPitch"/> is the bytes from
    /// one row to the next, 0 for tightly packed. Alpha is dropped.
    /// </summary>
    public static byte[] EncodeJpeg(ReadOnlySpan<byte> pixels, int width, int height, JpegOptions? options = null,
                                    PixelFormat format = PixelFormat.Rgba8, Origin origin = Origin.TopLeft, int rowPitch = 0)
    {
        using var memory = new MemoryStream();
        EncodeJpeg(memory, pixels, width, height, options, format, origin, rowPitch);
        return memory.ToArray();
    }

    /// <summary>Encode pixels as a JPEG into a stream.</summary>
    public static void EncodeJpeg(Stream destination, ReadOnlySpan<byte> pixels, int width, int height, JpegOptions? options = null,
                                  PixelFormat format = PixelFormat.Rgba8, Origin origin = Origin.TopLeft, int rowPitch = 0)
    {
        ArgumentNullException.ThrowIfNull(destination);
        options ??= DefaultJpeg;
        if (options.Quality < 1 || options.Quality > 100) throw new ArgumentOutOfRangeException(nameof(options), "Quality is 1 to 100.");
        Native.JpegOptions o = new() { Quality = (uint)options.Quality, Chroma = (uint)options.Chroma };
        fixed (byte* p = pixels)
        {
            Native.Source source = SourceOf(p, pixels.Length, width, height, format, origin, rowPitch);
            using var sink = new Sink(destination);
            Native.Writer writer = sink.Writer();
            sink.Finish(Native.JpegEncode(&source, &o, &writer));
        }
    }

    // ---------------------------------------------------------------- inside

    private static Native.Source SourceOf(byte* pixels, int length, int width, int height, PixelFormat format, Origin origin, int rowPitch)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(width);
        ArgumentOutOfRangeException.ThrowIfNegative(height);
        ArgumentOutOfRangeException.ThrowIfNegative(rowPitch);
        if (format is not (PixelFormat.Rgba8 or PixelFormat.Rgb8)) throw new ArgumentOutOfRangeException(nameof(format));
        if (origin is not (Origin.TopLeft or Origin.BottomLeft)) throw new ArgumentOutOfRangeException(nameof(origin));
        ulong pitch = rowPitch != 0 ? (ulong)rowPitch : (ulong)width * (format == PixelFormat.Rgba8 ? 4u : 3u);
        return new Native.Source
        {
            Width = (uint)width,
            Height = (uint)height,
            Pixels = pixels,
            PixelsSize = (ulong)length,
            RowPitch = pitch,
            Format = (uint)format,
            Origin = (uint)origin,
        };
    }

    /// <summary>Where the bytes go, and what went wrong putting them there.</summary>
    private sealed class Sink : IDisposable
    {
        internal readonly Stream Stream;
        internal Exception? Error;
        private GCHandle _handle;

        internal Sink(Stream stream)
        {
            Stream = stream;
            _handle = GCHandle.Alloc(this);
        }

        internal Native.Writer Writer() => new() { Write = &WriteToSink, Context = (void*)GCHandle.ToIntPtr(_handle) };

        /// <summary>The stream's own exception if it threw, else the status's.</summary>
        internal void Finish(int status)
        {
            if (Error is not null) ExceptionDispatchInfo.Capture(Error).Throw();
            Check(status);
        }

        public void Dispose()
        {
            if (_handle.IsAllocated) _handle.Free();
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static int WriteToSink(void* context, void* bytes, nuint length)
    {
        var sink = (Sink)GCHandle.FromIntPtr((nint)context).Target!;
        try
        {
            sink.Stream.Write(new ReadOnlySpan<byte>(bytes, checked((int)length)));
            return 0;
        }
        catch (Exception e)
        {
            sink.Error = e;
            return 1;
        }
    }

    private static void Check(int status)
    {
        if (status == 0) return;
        throw new ImageException((ImageStatus)status);
    }
}

/// <summary>
/// Decoding that keeps the memory it works in from one picture to the next.
/// <see cref="Image.Decode"/> asks for that memory and gives it back each
/// time - for a 2048² PNG or JPEG some 17-19 MiB of fresh pages, which cost
/// as much to touch the first time as a small picture costs to decode. This
/// keeps it, grown to the largest picture it has decoded. One per thread
/// that decodes: it is not for two at once.
/// </summary>
public sealed unsafe class ImageDecoder : IDisposable
{
    private void* _scratch;
    private nuint _capacity;

    /// <summary>Decode a file of any kind read here, as RGBA bytes, as <see cref="Image.Decode"/> does.</summary>
    public DecodedImage Decode(ReadOnlySpan<byte> bytes, DecodeOptions? options = null)
    {
        var (width, height, kind, size) = Plan(bytes, options, out var plan);
        byte[] pixels = GC.AllocateUninitializedArray<byte>(size);
        Run(bytes, ref plan, pixels);
        return new DecodedImage(width, height, kind, pixels);
    }

    /// <summary>
    /// Decode into <paramref name="pixels"/>, the caller's, which must hold
    /// width * height * 4 bytes; with those kept too, nothing is allocated.
    /// </summary>
    public (int Width, int Height, ImageKind Kind) DecodeInto(ReadOnlySpan<byte> bytes, Span<byte> pixels,
                                                             DecodeOptions? options = null)
    {
        var (width, height, kind, size) = Plan(bytes, options, out var plan);
        if (pixels.Length < size) throw new ImageException(ImageStatus.BufferTooSmall);
        Run(bytes, ref plan, pixels);
        return (width, height, kind);
    }

    /// <summary>Let go of the memory kept, if it is more than <paramref name="keep"/> bytes.</summary>
    public void Shrink(long keep = 0)
    {
        if ((ulong)_capacity <= (ulong)Math.Max(keep, 0)) return;
        NativeMemory.Free(_scratch);
        _scratch = null;
        _capacity = 0;
    }

    /// <summary>Let go of the memory kept.</summary>
    public void Dispose() => Shrink(0);

    private static (int, int, ImageKind, int) Plan(ReadOnlySpan<byte> bytes, DecodeOptions? options, out Native.Plan plan)
    {
        options ??= new DecodeOptions();
        Native.DecodeOptions o = new() { MaxPixels = options.MaxPixels, VerifyChecksums = options.VerifyChecksums ? 1 : 0 };
        fixed (byte* p = bytes)
        fixed (Native.Plan* planned = &plan)
        {
            int status = Native.PlanDecode(p, (nuint)bytes.Length, &o, planned);
            if (status != 0) throw new ImageException((ImageStatus)status);
        }
        if (plan.PixelsSize > (ulong)Array.MaxLength) throw new ImageException(ImageStatus.ImageTooLarge);
        return ((int)plan.Width, (int)plan.Height, (ImageKind)plan.Kind, (int)plan.PixelsSize);
    }

    private void Run(ReadOnlySpan<byte> bytes, ref Native.Plan plan, Span<byte> pixels)
    {
        nuint needed = checked((nuint)plan.ScratchSize);
        if (needed > _capacity)
        {
            NativeMemory.Free(_scratch);
            _scratch = null;
            _capacity = 0;
            _scratch = NativeMemory.Alloc(needed);
            _capacity = needed;
        }
        int status;
        fixed (byte* p = bytes)
        fixed (byte* px = pixels)
        fixed (Native.Plan* planned = &plan)
            status = Native.Decode(p, (nuint)bytes.Length, planned, px, needed == 0 ? null : _scratch);
        if (status != 0) throw new ImageException((ImageStatus)status);
    }
}
