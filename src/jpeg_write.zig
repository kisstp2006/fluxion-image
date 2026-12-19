// SPDX-License-Identifier: MIT OR Apache-2.0

//! Writing a JPEG: baseline, eight bits a sample, in colour - the kind every
//! program reads. Taken from the same `Image` a PNG is written from, so a
//! frame read back from the GPU goes out as either.
//!
//! ```zig
//! try jpeg.writeFile(io, "shot.jpg", .{
//!     .width = 960,
//!     .height = 540,
//!     .pixels = pixels,
//!     .row_pitch = 960 * 4,
//! }, .{ .quality = 85 });
//! ```
//!
//! **A JPEG has no alpha**: the colour is written as it is, and what was see-through
//! comes back opaque. **Quality** is the scale a paint program's slider
//! means: the standard's tables, scaled the way libjpeg scales them, so a
//! file written at 85 here is about the size of one written at 85 there.
//! The colour is kept at half the brightness's resolution each way by
//! default, as cameras keep it; `chroma = .full` keeps hard coloured edges -
//! text, pixel art - sharp, in a larger file.
//!
//! The standard's Huffman tables are used, so the file is written in one
//! pass without looking at it first.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const testing = std.testing;

const png = @import("png.zig");
const native = @import("native.zig");

const Image = png.Image;

pub const EncodeOptions = struct {
    /// From 1, the smallest file and the most lost, to 100, the least lost.
    /// 75 to 95 for a photo or a screenshot.
    quality: u8 = 90,
    chroma: Chroma = .half,

    pub const Chroma = enum {
        /// Half the brightness's resolution each way (4:2:0): what cameras
        /// write, a third smaller.
        half,
        /// The same resolution (4:4:4): for hard coloured edges.
        full,
    };
};

pub const EncodeError = error{
    /// `pixels` is shorter than `row_pitch * height`, or a row is narrower
    /// than the width says.
    PixelsTooShort,
    /// `width` or `height` is zero.
    EmptyImage,
    /// A side longer than 65535 pixels, which a JPEG cannot say.
    TooLarge,
} || Io.Writer.Error;

/// Encode `image` as a JPEG into `w`. The work is the C core's: see
/// `Code/Foundation/Image/Implementation/jpeg_write.inc`.
pub fn encode(w: *Io.Writer, image: Image, options: EncodeOptions) EncodeError!void {
    const source = native.sourceOf(image);
    const o: native.JpegOptions = .{ .quality = options.quality, .chroma = switch (options.chroma) {
        .half => 0,
        .full => 1,
    } };
    var sink: native.IoWriter = .{ .w = w };
    const writer = sink.writer();
    return switch (native.fx_image_jpeg_encode(&source, &o, &writer)) {
        .ok => {},
        .empty_image => error.EmptyImage,
        .too_large => error.TooLarge,
        .pixels_too_short => error.PixelsTooShort,
        .write_failed => error.WriteFailed,
        else => unreachable, // an argument the wrapper always gets right
    };
}

/// Encode into memory the caller owns.
pub fn encodeAlloc(gpa: Allocator, image: Image, options: EncodeOptions) (EncodeError || Allocator.Error)![]u8 {
    var out: Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    encode(&out.writer, image, options) catch |err| switch (err) {
        error.WriteFailed => return error.OutOfMemory,
        else => |e| return e,
    };
    return out.toOwnedSlice();
}

/// Encode straight into a file at `path`, made or truncated.
pub fn writeFile(io: Io, path: []const u8, image: Image, options: EncodeOptions) !void {
    var file = try Io.Dir.cwd().createFile(io, path, .{});
    defer file.close(io);
    var buffer: [4096]u8 = undefined;
    var out = file.writer(io, &buffer);
    try encode(&out.interface, image, options);
    try out.interface.flush();
}

// -------------------------------------------------------------------------
// Tests
// -------------------------------------------------------------------------

const jpeg = @import("jpeg.zig");

/// A picture with something in it: soft gradients, a hard edge, and colour.
fn testPicture(comptime width: u32, comptime height: u32) [width * height * 4]u8 {
    var out: [width * height * 4]u8 = undefined;
    for (0..height) |y| for (0..width) |x| {
        const i = (y * width + x) * 4;
        out[i + 0] = @intCast(x * 255 / (width - 1));
        out[i + 1] = @intCast(y * 255 / (height - 1));
        out[i + 2] = if (x > width / 2) 200 else 40;
        out[i + 3] = 255;
    };
    return out;
}

fn meanError(a: []const u8, b: []const u8) f64 {
    var sum: u64 = 0;
    var count: u64 = 0;
    var i: usize = 0;
    while (i < a.len) : (i += 4) {
        for (0..3) |c| sum += @abs(@as(i32, a[i + c]) - @as(i32, b[i + c]));
        count += 3;
    }
    return @as(f64, @floatFromInt(sum)) / @as(f64, @floatFromInt(count));
}

test "a picture written is read back close to what it was, at either chroma" {
    const gpa = testing.allocator;
    const pixels = testPicture(37, 23);
    const image: Image = .{ .width = 37, .height = 23, .pixels = &pixels, .row_pitch = 37 * 4 };
    for ([_]EncodeOptions.Chroma{ .half, .full }) |chroma| {
        const bytes = try encodeAlloc(gpa, image, .{ .quality = 92, .chroma = chroma });
        defer gpa.free(bytes);
        try testing.expect(std.mem.startsWith(u8, bytes, &jpeg.signature));
        try testing.expect(std.mem.endsWith(u8, bytes, &.{ 0xFF, 0xD9 }));

        var back = try jpeg.decode(gpa, bytes);
        defer back.deinit(gpa);
        try testing.expectEqual(@as(u32, 37), back.width);
        try testing.expectEqual(@as(u32, 23), back.height);
        try testing.expect(meanError(&pixels, back.pixels) < 3);
    }
}

test "a lower quality is a smaller file, and still the picture" {
    const gpa = testing.allocator;
    const pixels = testPicture(64, 48);
    const image: Image = .{ .width = 64, .height = 48, .pixels = &pixels, .row_pitch = 64 * 4 };
    const good = try encodeAlloc(gpa, image, .{ .quality = 95 });
    defer gpa.free(good);
    const poor = try encodeAlloc(gpa, image, .{ .quality = 10 });
    defer gpa.free(poor);
    try testing.expect(poor.len < good.len);

    var back = try jpeg.decode(gpa, poor);
    defer back.deinit(gpa);
    try testing.expect(meanError(&pixels, back.pixels) < 12);
}

test "three channels and a bottom row first are read as the image says" {
    const gpa = testing.allocator;
    // Two rows of three: red over blue, the bottom row first, padded to 12.
    const pixels = [_]u8{
        0,   0, 255, 0,   0, 255, 0,   0, 255, 9, 9, 9,
        255, 0, 0,   255, 0, 0,   255, 0, 0,   9, 9, 9,
    };
    const bytes = try encodeAlloc(gpa, .{ .width = 3, .height = 2, .pixels = &pixels, .row_pitch = 12, .format = .rgb8, .origin = .bottom_left }, .{ .quality = 100, .chroma = .full });
    defer gpa.free(bytes);
    var back = try jpeg.decode(gpa, bytes);
    defer back.deinit(gpa);
    try testing.expect(back.pixels[0] > 200 and back.pixels[2] < 60);
    try testing.expect(back.pixels[3 * 4 + 2] > 200 and back.pixels[3 * 4] < 60);
}

test "a picture with no pixels, or too few, is refused" {
    const gpa = testing.allocator;
    try testing.expectError(error.EmptyImage, encodeAlloc(gpa, .{ .width = 0, .height = 4, .pixels = &.{}, .row_pitch = 0 }, .{}));
    try testing.expectError(error.PixelsTooShort, encodeAlloc(gpa, .{ .width = 4, .height = 4, .pixels = &@as([20]u8, @splat(0)), .row_pitch = 16 }, .{}));
    try testing.expectError(error.TooLarge, encodeAlloc(gpa, .{ .width = 70000, .height = 1, .pixels = &.{}, .row_pitch = 280000 }, .{}));
}
