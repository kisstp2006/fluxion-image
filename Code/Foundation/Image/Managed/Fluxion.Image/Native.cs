// SPDX-License-Identifier: MIT OR Apache-2.0
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Fluxion.Image;

/// <summary>The C core's API, as Code/Foundation/Image/fluxion_image.h declares it.</summary>
internal static unsafe partial class Native
{
    private const string Library = "fluxion_image";

    [StructLayout(LayoutKind.Sequential)]
    internal struct DecodeOptions
    {
        internal ulong MaxPixels;
        internal int VerifyChecksums;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Plan
    {
        internal uint Width;
        internal uint Height;
        internal uint Kind;
        internal uint Reserved0;
        internal ulong PixelsSize;
        internal ulong ScratchSize;
        internal fixed ulong Internal[8];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Source
    {
        internal uint Width;
        internal uint Height;
        internal void* Pixels;
        internal ulong PixelsSize;
        internal ulong RowPitch;
        internal uint Format;
        internal uint Origin;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Writer
    {
        internal delegate* unmanaged[Cdecl]<void*, void*, nuint, int> Write;
        internal void* Context;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct PngOptions
    {
        internal uint KeepAlpha;
        internal int Level;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct JpegOptions
    {
        internal uint Quality;
        internal uint Chroma;
    }

    internal const uint AbiVersionExpected = 1;

    static Native()
    {
        if (AbiVersion() != AbiVersionExpected)
            throw new BadImageFormatException("Fluxion.Image native ABI does not match the managed binding.");
    }

    [LibraryImport(Library, EntryPoint = "fx_image_abi_version")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial uint AbiVersion();

    [LibraryImport(Library, EntryPoint = "fx_image_kind_of")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int KindOf(byte* bytes, nuint length);

    [LibraryImport(Library, EntryPoint = "fx_image_size")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int Size(byte* bytes, nuint length, uint* width, uint* height);

    [LibraryImport(Library, EntryPoint = "fx_image_plan_decode")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int PlanDecode(byte* bytes, nuint length, DecodeOptions* options, Plan* plan);

    [LibraryImport(Library, EntryPoint = "fx_image_decode")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int Decode(byte* bytes, nuint length, Plan* plan, void* pixels, void* scratch);

    [LibraryImport(Library, EntryPoint = "fx_image_decode_float")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int DecodeFloat(byte* bytes, nuint length, Plan* plan, void* pixels, void* scratch);

    [LibraryImport(Library, EntryPoint = "fx_image_png_encode_scratch")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int PngEncodeScratch(Source* source, PngOptions* options, ulong* scratchSize);

    [LibraryImport(Library, EntryPoint = "fx_image_png_encode")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int PngEncode(Source* source, PngOptions* options, void* scratch, Writer* writer);

    [LibraryImport(Library, EntryPoint = "fx_image_jpeg_encode")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int JpegEncode(Source* source, JpegOptions* options, Writer* writer);
}
