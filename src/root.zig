// SPDX-License-Identifier: BSD-2-Clause

//! Fluxion Image - pixels, and the files they travel in.
//!
//! Two pieces written as well as read, and one door into every kind:
//!
//!   `png`   A PNG, read and written: a frame saved so it can be looked at,
//!           and a texture loaded so it can be drawn.
//!   `jpeg`  A JPEG, read and written: a photo or a painting as a texture,
//!           and a screenshot small enough to keep.
//!
//!   `decode` and `readFile` read those and TGA, BMP, QOI and Radiance HDR,
//!   whichever the file's first bytes say it is - not its name, which a
//!   person can get wrong. `decodeFloat` reads an HDR's light as it is, past
//!   one where it is.
//!
//! ```zig
//! // Out, to be looked at.
//! try image.png.writeFile(gpa, io, "frame.png", .{
//!     .width = 960,
//!     .height = 540,
//!     .pixels = pixels,          // RGBA, eight bits a channel
//!     .row_pitch = 960 * 4,
//!     .origin = .bottom_left,    // what glReadPixels hands back
//! }, .{});
//!
//! // In, to be drawn: any kind `decode` reads.
//! var atlas = try image.readFile(gpa, io, "atlas.png", .{});
//! defer atlas.deinit(gpa);
//! const texture = try device.createTexture(.{
//!     .width = atlas.width,
//!     .height = atlas.height,
//!     .data = atlas.pixels,
//! });
//! ```
//!
//! **A frame is not one shape.** OpenGL reads pixels back bottom row first;
//! Direct3D and Vulkan top row first. A driver pads rows to suit itself, so
//! the distance from one row to the next is a fact the caller knows and this
//! library does not guess. Both are fields of `Image`, and a program that
//! knows which GPU it is talking to fills them in once.
//!
//! **What comes back from a file is one shape.** RGBA, eight bits a channel,
//! top row first, tightly packed - whatever the file held. That is what a
//! texture wants, and a caller that had to branch on what an exporter chose
//! would be doing the decoder's job.
//!
//! Nothing here allocates except through the allocator it is handed. What
//! `encode` takes it borrows; what `decode` returns it owns, until `deinit`.

const std = @import("std");
const native = @import("native.zig");

pub const png = @import("png.zig");
pub const jpeg = @import("jpeg.zig");

/// A rectangle of pixels somebody else owns. See `png`.
pub const Image = png.Image;

/// Which corner row zero is. See `png`.
pub const Origin = png.Origin;

/// How the bytes of a pixel are laid out. See `png`.
pub const Format = png.Format;

/// A picture read from a file, and the memory it lives in. See `png`.
pub const Decoded = png.Decoded;

/// Everything reading one can fail with: a PNG's troubles, a JPEG's, and a
/// file of no kind read here.
pub const DecodeError = png.DecodeError || jpeg.DecodeError || error{
    /// The first bytes are those of no kind `decode` reads.
    UnknownFormat,
};

/// How far to trust a file this program did not write. See `png`.
pub const DecodeOptions = png.DecodeOptions;

/// The kinds of file `decode` reads.
pub const Kind = enum {
    png,
    jpeg,
    /// Truevision's: colour-mapped, true colour or grey, raw or run-length coded.
    tga,
    /// Windows' bitmap: 1 to 32 bits a pixel, masks, and RLE8 and RLE4.
    bmp,
    /// The Quite OK Image format.
    qoi,
    /// Radiance's RGBE: light, linear and past one. See `decodeFloat`.
    hdr,
};

/// The file names each kind is saved under, lower case, with the dot.
pub fn extensions(kind: Kind) []const []const u8 {
    return switch (kind) {
        .png => &.{".png"},
        .jpeg => &.{ ".jpg", ".jpeg" },
        .tga => &.{".tga"},
        .bmp => &.{".bmp"},
        .qoi => &.{".qoi"},
        .hdr => &.{".hdr"},
    };
}

/// What a file's first bytes say it is, if it is one `decode` reads. A TGA
/// has no signature: a file is taken for one only when it is no other kind
/// and its header holds together.
pub fn kindOf(bytes: []const u8) ?Kind {
    return switch (native.fx_image_kind_of(bytes.ptr, bytes.len)) {
        .png => .png,
        .jpeg => .jpeg,
        .tga => .tga,
        .bmp => .bmp,
        .qoi => .qoi,
        .hdr => .hdr,
        else => null,
    };
}

/// Read a file of any kind `decode` reads. The caller owns what comes back
/// and frees it with `deinit`. An HDR's light is clamped to one and encoded
/// with the sRGB curve, as a texture of colour is read back through.
pub fn decode(gpa: std.mem.Allocator, bytes: []const u8) DecodeError!Decoded {
    return decodeWith(gpa, bytes, .{});
}

pub fn decodeWith(gpa: std.mem.Allocator, bytes: []const u8, options: DecodeOptions) DecodeError!Decoded {
    return switch (kindOf(bytes) orelse return error.UnknownFormat) {
        .png => png.decodeWith(gpa, bytes, options),
        .jpeg => jpeg.decodeWith(gpa, bytes, options),
        .tga, .bmp, .qoi, .hdr => {
            var native_plan: native.Plan = .{};
            try checkStatus(native.fx_image_plan_decode(bytes.ptr, bytes.len, &nativeOptions(options), &native_plan));
            const pixels = try gpa.alloc(u8, @intCast(native_plan.pixels_size));
            errdefer gpa.free(pixels);
            const scratch = try gpa.alloc(u8, @intCast(native_plan.scratch_size));
            defer gpa.free(scratch);
            try checkStatus(native.fx_image_decode(bytes.ptr, bytes.len, &native_plan, pixels.ptr, scratch.ptr));
            return .{ .width = native_plan.width, .height = native_plan.height, .pixels = pixels };
        },
    };
}

/// Memory decoding works in, kept from one picture to the next.
///
/// `decode` asks the allocator for a picture's working memory and gives it
/// back each time - for a 2048² PNG or JPEG some 17-19 MiB, which the system
/// hands out as fresh pages, nought-filled as they are first touched: 8-14 ms
/// a picture before any decoding is done. A `Scratch` keeps it: it grows to
/// the largest picture decoded with it and is reused after that. One per
/// thread that decodes (it is not for two at once); `deinit` gives it back,
/// and `shrink` lets go of it while keeping it usable, for a loader gone idle.
pub const Scratch = struct {
    memory: []align(16) u8 = &.{},

    pub fn deinit(self: *Scratch, gpa: std.mem.Allocator) void {
        gpa.free(self.memory);
        self.* = .{};
    }

    /// Let go of the memory if it is more than `keep` bytes.
    pub fn shrink(self: *Scratch, gpa: std.mem.Allocator, keep: usize) void {
        if (self.memory.len <= keep) return;
        gpa.free(self.memory);
        self.memory = &.{};
    }

    /// At least `size` bytes of it.
    fn get(self: *Scratch, gpa: std.mem.Allocator, size: usize) std.mem.Allocator.Error![]u8 {
        if (self.memory.len < size) {
            gpa.free(self.memory);
            self.memory = &.{};
            self.memory = try gpa.alignedAlloc(u8, .fromByteUnits(16), size);
        }
        return self.memory[0..size];
    }
};

/// What reading a file will take, found from its headers by `plan`.
pub const Plan = struct {
    width: u32,
    height: u32,
    kind: Kind,
    /// The bytes `decodeInto` fills: width * height * 4.
    pixels_len: usize,
    /// The bytes it works in.
    scratch_len: usize,
    native: native.Plan,
};

/// Read a file's headers: its size, and what decoding it takes. Errors about
/// the file's structure are reported here, as `decode` would.
pub fn plan(bytes: []const u8, options: DecodeOptions) DecodeError!Plan {
    const kind = kindOf(bytes) orelse return error.UnknownFormat;
    var p: native.Plan = .{};
    try checkStatus(native.fx_image_plan_decode(bytes.ptr, bytes.len, &nativeOptions(options), &p));
    return .{
        .width = p.width,
        .height = p.height,
        .kind = kind,
        .pixels_len = std.math.cast(usize, p.pixels_size) orelse return error.ImageTooLarge,
        .scratch_len = std.math.cast(usize, p.scratch_size) orelse return error.ImageTooLarge,
        .native = p,
    };
}

/// Decode what `plan` planned into `pixels`, the caller's: RGBA, eight bits
/// a channel, top row first, `plan.pixels_len` bytes of it. `scratch` grows
/// if it must; once it is big enough, and with the caller keeping its pixels
/// too, a decode allocates nothing and touches no memory for the first time.
pub fn decodeInto(gpa: std.mem.Allocator, p: *const Plan, bytes: []const u8, pixels: []u8, scratch: *Scratch) DecodeError!void {
    std.debug.assert(pixels.len >= p.pixels_len);
    const memory = try scratch.get(gpa, p.scratch_len);
    try checkStatus(native.fx_image_decode(bytes.ptr, bytes.len, &p.native, pixels.ptr, memory.ptr));
}

/// `decodeWith`, working in `scratch` rather than in memory asked for and
/// given back each time. The pixels are the caller's, as from `decode`.
pub fn decodeScratch(gpa: std.mem.Allocator, bytes: []const u8, options: DecodeOptions, scratch: *Scratch) DecodeError!Decoded {
    const p = try plan(bytes, options);
    const pixels = try gpa.alloc(u8, p.pixels_len);
    errdefer gpa.free(pixels);
    try decodeInto(gpa, &p, bytes, pixels, scratch);
    return .{ .width = p.width, .height = p.height, .pixels = pixels };
}

/// A picture read as floats: RGBA, four a pixel, top row first.
pub const DecodedFloat = struct {
    width: u32,
    height: u32,
    /// An HDR's linear light as it is, past one where it is; any other kind's
    /// eight-bit values over 255, as stored.
    pixels: []f32,

    pub fn deinit(self: *DecodedFloat, gpa: std.mem.Allocator) void {
        gpa.free(self.pixels);
        self.* = undefined;
    }
};

/// Read a file of any kind `decode` reads, as floats: what an HDR holds is
/// light a byte cannot, and this keeps it.
pub fn decodeFloat(gpa: std.mem.Allocator, bytes: []const u8, options: DecodeOptions) DecodeError!DecodedFloat {
    var native_plan: native.Plan = .{};
    try checkStatus(native.fx_image_plan_decode(bytes.ptr, bytes.len, &nativeOptions(options), &native_plan));
    const pixels = try gpa.alloc(f32, @intCast(native_plan.pixels_size));
    errdefer gpa.free(pixels);
    const scratch = try gpa.alignedAlloc(u8, .of(u64), @intCast(native_plan.scratch_size));
    defer gpa.free(scratch);
    try checkStatus(native.fx_image_decode_float(bytes.ptr, bytes.len, &native_plan, pixels.ptr, scratch.ptr));
    return .{ .width = native_plan.width, .height = native_plan.height, .pixels = pixels };
}

fn nativeOptions(options: DecodeOptions) native.DecodeOptions {
    return .{ .max_pixels = options.max_pixels, .verify_checksums = @intFromBool(options.verify_checksums) };
}

/// The C core's answer as one of `DecodeError`.
fn checkStatus(status: native.Status) DecodeError!void {
    return switch (status) {
        .ok => {},
        .unknown_format => error.UnknownFormat,
        .truncated => error.Truncated,
        .bad_header => error.BadHeader,
        .unsupported_colour => error.UnsupportedColour,
        .missing_image_data => error.MissingImageData,
        .image_too_large => error.ImageTooLarge,
        .not_a_png => error.NotAPng,
        .bad_checksum => error.BadChecksum,
        .unsupported_interlace => error.UnsupportedInterlace,
        .bad_filter => error.BadFilter,
        .missing_palette => error.MissingPalette,
        .not_a_jpeg => error.NotAJpeg,
        .unsupported_coding => error.UnsupportedCoding,
        .unsupported_precision => error.UnsupportedPrecision,
        .missing_table => error.MissingTable,
        else => error.CorruptImageData,
    };
}

/// Read the file at `path`, of any kind `decode` reads, and decode it.
pub fn readFile(gpa: std.mem.Allocator, io: std.Io, path: []const u8, options: DecodeOptions) !Decoded {
    // Four bytes a pixel would not reach this compressed, and a file bigger
    // than it is not a texture - but for an uncompressed BMP, TGA or HDR,
    // which is four bytes a pixel and its headers.
    const limit: std.Io.Limit = .limited64(@min(options.max_pixels * 4 + 1 << 20, std.math.maxInt(usize)));
    const bytes = try std.Io.Dir.cwd().readFileAlloc(io, path, gpa, limit);
    defer gpa.free(bytes);
    return decodeWith(gpa, bytes, options);
}

test "either kind of file is read by what it starts with" {
    const gpa = std.testing.allocator;
    var photo = try decode(gpa, @embedFile("testdata/baseline_420.jpg"));
    defer photo.deinit(gpa);
    try std.testing.expectEqual(@as(u32, 37), photo.width);
    var drawing = try decode(gpa, @embedFile("testdata/baseline_420.png"));
    defer drawing.deinit(gpa);
    try std.testing.expectEqual(@as(u32, 37), drawing.width);
    try std.testing.expectEqual(Kind.jpeg, kindOf(@embedFile("testdata/grey.jpg")).?);
    try std.testing.expectError(error.UnknownFormat, decode(gpa, "BM6\x00"));
}

test "a TGA, a BMP, a QOI and an HDR are read" {
    const gpa = std.testing.allocator;
    // Two pixels each: red, then half-transparent blue.
    const tga = [_]u8{ 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 1, 0, 32, 0x28 } ++
        [_]u8{ 0, 0, 255, 255, 255, 0, 0, 128 };
    const bmp = "BM" ++ [_]u8{ 62, 0, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0 } ++
        [_]u8{ 40, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 1, 0, 32, 0, 0, 0, 0, 0 } ++ @as([20]u8, @splat(0)) ++
        [_]u8{ 0, 0, 255, 255, 255, 0, 0, 128 };
    const qoi = "qoif" ++ [_]u8{ 0, 0, 0, 2, 0, 0, 0, 1, 4, 0 } ++
        [_]u8{ 0xFF, 255, 0, 0, 255, 0xFF, 0, 0, 255, 128 } ++ @as([7]u8, @splat(0)) ++ [_]u8{1};
    for ([_][]const u8{ &tga, bmp, qoi }, [_]Kind{ .tga, .bmp, .qoi }) |bytes, kind| {
        try std.testing.expectEqual(kind, kindOf(bytes).?);
        var picture = try decode(gpa, bytes);
        defer picture.deinit(gpa);
        try std.testing.expectEqual(@as(u32, 2), picture.width);
        try std.testing.expectEqualSlices(u8, &.{ 255, 0, 0, 255, 0, 0, 255, 128 }, picture.pixels);
    }

    // Light of 1.5 and 0.25: past what a byte holds, and kept as floats.
    const hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n" ++ [_]u8{ 192, 0, 0, 129, 128, 128, 128, 127 };
    try std.testing.expectEqual(Kind.hdr, kindOf(hdr).?);
    var light = try decodeFloat(gpa, hdr, .{});
    defer light.deinit(gpa);
    try std.testing.expectEqualSlices(f32, &.{ 1.5, 0, 0, 1, 0.25, 0.25, 0.25, 1 }, light.pixels);
    var shown = try decode(gpa, hdr);
    defer shown.deinit(gpa);
    try std.testing.expectEqualSlices(u8, &.{ 255, 0, 0, 255, 137, 137, 137, 255 }, shown.pixels);

    try std.testing.expectError(error.Truncated, decode(gpa, qoi[0 .. qoi.len - 13]));
}

test "a scratch kept from one picture to the next gives the same pixels" {
    const gpa = std.testing.allocator;
    var scratch: Scratch = .{};
    defer scratch.deinit(gpa);
    const files = [_][]const u8{
        @embedFile("testdata/baseline_420.jpg"), @embedFile("testdata/progressive_444.jpg"),
        @embedFile("testdata/baseline_420.png"), @embedFile("testdata/cmyk.png"),
        @embedFile("testdata/grey.jpg"),
    };
    for (files) |bytes| {
        var want = try decode(gpa, bytes);
        defer want.deinit(gpa);
        var got = try decodeScratch(gpa, bytes, .{}, &scratch);
        defer got.deinit(gpa);
        try std.testing.expectEqual(want.width, got.width);
        try std.testing.expectEqualSlices(u8, want.pixels, got.pixels);

        // And into pixels the caller keeps.
        const p = try plan(bytes, .{});
        try std.testing.expectEqual(want.width, p.width);
        const pixels = try gpa.alloc(u8, p.pixels_len);
        defer gpa.free(pixels);
        try decodeInto(gpa, &p, bytes, pixels, &scratch);
        try std.testing.expectEqualSlices(u8, want.pixels, pixels);
    }
    const kept = scratch.memory.len;
    try std.testing.expect(kept > 0);
    scratch.shrink(gpa, kept);
    try std.testing.expectEqual(kept, scratch.memory.len);
    scratch.shrink(gpa, 0);
    try std.testing.expectEqual(@as(usize, 0), scratch.memory.len);
    try std.testing.expectError(error.UnknownFormat, plan("GIF89a", .{}));
}

test {
    _ = png;
    _ = jpeg;
    _ = @import("jpeg_write.zig");
}
