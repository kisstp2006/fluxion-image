// SPDX-License-Identifier: BSD-2-Clause

//! Reading a JPEG, and writing one: see `jpeg_write.zig` for that.
//!
//! ```zig
//! var photo = try jpeg.readFile(gpa, io, "photo.jpg", .{});
//! defer photo.deinit(gpa);
//! try jpeg.writeFile(io, "copy.jpg", .{ .width = photo.width, .height = photo.height, .pixels = photo.pixels, .row_pitch = photo.width * 4 }, .{ .quality = 85 });
//! ```
//!
//! **What comes out is what a PNG gives: RGBA, eight bits a channel, top row
//! first.** The alpha is always 255, since a JPEG has none. Grey, colour
//! (YCbCr or plain RGB) and CMYK files are all turned into that one shape, so
//! a caller never asks which it was.
//!
//! **Read: every JPEG a camera, a phone or a paint program writes.** That is
//! Huffman coding in all its orders - baseline, extended sequential, and
//! progressive, whose picture arrives in several passes - with eight bits a
//! sample, any sampling of the colour against the brightness, restart markers,
//! and the Adobe marker that says a four-channel file is CMYK or YCCK. A
//! phone's sideways photo comes out upright: the orientation its Exif data
//! gives is applied.
//!
//! **Refused by name:** arithmetic coding, lossless and hierarchical JPEGs,
//! and twelve bits a sample. Almost nothing writes them, and an error saying
//! which is a better answer than a wrong picture.
//!
//! **How it is read.** Every scan's coefficients go into one store per
//! component, whichever order the file sends them in; once the file is read,
//! each block is dequantised and turned back into pixels by a float inverse
//! DCT, the colour is brought up to the picture's size the way libjpeg does
//! it by default - by a triangle filter where it was halved, so an edge in
//! the colour does not come out as steps - and turned into RGB.
//!
//! A file cut short gives the picture as far as it got, as a browser shows
//! it; one with nothing to show fails.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const testing = std.testing;

const png = @import("png.zig");
const native = @import("native.zig");
const write = @import("jpeg_write.zig");

/// How a JPEG is written: its quality and how finely its colour is kept.
pub const EncodeOptions = write.EncodeOptions;
pub const EncodeError = write.EncodeError;
/// Write a baseline JPEG of an `Image`, into a writer, into memory, or
/// into a file.
pub const encode = write.encode;
pub const encodeAlloc = write.encodeAlloc;
pub const writeFile = write.writeFile;

/// A decoded picture, and the memory it lives in: the same as a PNG's.
pub const Decoded = png.Decoded;

/// How far to trust a file this program did not write. `max_pixels` is what
/// counts here; a JPEG has no checksums to verify.
pub const DecodeOptions = png.DecodeOptions;

/// The bytes every JPEG starts with: a start-of-image marker, and the first
/// byte of the marker after it.
pub const signature = [_]u8{ 0xFF, 0xD8, 0xFF };

pub const DecodeError = error{
    /// The first bytes are not a JPEG's.
    NotAJpeg,
    /// The file ends before there is anything to show.
    Truncated,
    /// A frame header that describes no picture: no width or no height, a
    /// sampling factor out of range, or a second frame.
    BadHeader,
    /// Arithmetic coding, or a lossless or hierarchical file.
    UnsupportedCoding,
    /// Samples of other than eight bits.
    UnsupportedPrecision,
    /// Other than one, three or four components.
    UnsupportedColour,
    /// A scan uses a Huffman or quantisation table the file never gave.
    MissingTable,
    /// No frame, or no scan.
    MissingImageData,
    /// A segment or the coded data does not say anything a JPEG can say.
    CorruptImageData,
    /// The header claims more pixels than `DecodeOptions.max_pixels`.
    ImageTooLarge,
} || Allocator.Error;

/// Read a JPEG. The caller owns what comes back and frees it with `deinit`.
pub fn decode(gpa: Allocator, bytes: []const u8) DecodeError!Decoded {
    return decodeWith(gpa, bytes, .{});
}

pub fn decodeWith(gpa: Allocator, bytes: []const u8, options: DecodeOptions) DecodeError!Decoded {
    // The C core reads it: first what it will take, then into memory from
    // here. See `Code/Foundation/Image/Implementation/jpeg.inc`.
    const o: native.DecodeOptions = .{
        .max_pixels = options.max_pixels,
        .verify_checksums = @intFromBool(options.verify_checksums),
    };
    var plan: native.Plan = .{};
    try checkStatus(native.fx_image_jpeg_plan(bytes.ptr, bytes.len, &o, &plan));
    const pixels = try gpa.alloc(u8, @intCast(plan.pixels_size));
    errdefer gpa.free(pixels);
    const scratch = try gpa.alignedAlloc(u8, .of(u64), @intCast(plan.scratch_size));
    defer gpa.free(scratch);
    try checkStatus(native.fx_image_decode(bytes.ptr, bytes.len, &plan, pixels.ptr, scratch.ptr));
    return .{ .width = plan.width, .height = plan.height, .pixels = pixels };
}

/// The C core's answer as one of this module's errors.
fn checkStatus(status: native.Status) DecodeError!void {
    return switch (status) {
        .ok => {},
        .not_a_jpeg => error.NotAJpeg,
        .truncated => error.Truncated,
        .bad_header => error.BadHeader,
        .unsupported_coding => error.UnsupportedCoding,
        .unsupported_precision => error.UnsupportedPrecision,
        .unsupported_colour => error.UnsupportedColour,
        .missing_table => error.MissingTable,
        .missing_image_data => error.MissingImageData,
        .image_too_large => error.ImageTooLarge,
        else => error.CorruptImageData,
    };
}

/// Read the file at `path` and decode it.
pub fn readFile(gpa: Allocator, io: Io, path: []const u8, options: DecodeOptions) !Decoded {
    // Four bytes a pixel would not reach this compressed, and a file bigger
    // than it is not a texture.
    const limit: Io.Limit = .limited64(@min(options.max_pixels * 4, std.math.maxInt(usize)));
    const bytes = try Io.Dir.cwd().readFileAlloc(io, path, gpa, limit);
    defer gpa.free(bytes);
    return decodeWith(gpa, bytes, options);
}

// -------------------------------------------------------------------------
// Tests
// -------------------------------------------------------------------------

/// Every test picture, and what libjpeg read from it: they differ by little
/// more than the rounding of two inverse DCTs.
fn expectLikeLibjpeg(comptime name: []const u8) !void {
    const file = @embedFile("testdata/" ++ name ++ ".jpg");
    const reference = @embedFile("testdata/" ++ name ++ ".png");
    var got = try decode(testing.allocator, file);
    defer got.deinit(testing.allocator);
    var want = try png.decode(testing.allocator, reference);
    defer want.deinit(testing.allocator);
    try testing.expectEqual(want.width, got.width);
    try testing.expectEqual(want.height, got.height);
    var worst: u8 = 0;
    var total: u64 = 0;
    for (got.pixels, want.pixels, 0..) |a, b, i| {
        if (i % 4 == 3) {
            try testing.expectEqual(@as(u8, 255), a);
            continue;
        }
        const apart = if (a > b) a - b else b - a;
        worst = @max(worst, apart);
        total += apart;
    }
    const mean = @as(f64, @floatFromInt(total)) / @as(f64, @floatFromInt(got.width * got.height * 3));
    if (worst > 4 or mean > 0.25) {
        std.debug.print("{s}: {d} apart at worst, {d:.3} on average\n", .{ name, worst, mean });
        return error.TestUnexpectedResult;
    }
}

test "baseline files, with the colour kept whole, halved across, and halved both ways" {
    try expectLikeLibjpeg("baseline_444");
    try expectLikeLibjpeg("baseline_422");
    try expectLikeLibjpeg("baseline_420");
}

test "progressive files, their bands and bits in several scans" {
    try expectLikeLibjpeg("progressive_420");
    try expectLikeLibjpeg("progressive_444");
}

test "restart markers, in a baseline file and a progressive one" {
    try expectLikeLibjpeg("restart_420");
    try expectLikeLibjpeg("progressive_restart");
}

test "grey files, and CMYK stored inverted as Adobe's programs write it" {
    try expectLikeLibjpeg("grey");
    try expectLikeLibjpeg("grey_progressive");
    try expectLikeLibjpeg("cmyk");
}

test "a photo stored on its side comes out as Exif says it was taken" {
    try expectLikeLibjpeg("orientation_6");
    try expectLikeLibjpeg("orientation_3");
    var turned = try decode(testing.allocator, @embedFile("testdata/orientation_6.jpg"));
    defer turned.deinit(testing.allocator);
    // Stored 23 across and 37 down; shown 37 across.
    try testing.expectEqual(@as(u32, 37), turned.width);
    try testing.expectEqual(@as(u32, 23), turned.height);
}

test "what is not a JPEG, or not one this reads, is said by name" {
    const file = @embedFile("testdata/baseline_420.jpg");
    try testing.expectError(error.NotAJpeg, decode(testing.allocator, "GIF89a"));
    try testing.expectError(error.NotAJpeg, decode(testing.allocator, &png.signature));

    // Cut off before its first scan: nothing to show.
    try testing.expectError(error.Truncated, decode(testing.allocator, file[0..200]));

    // Cut off inside it: what arrived.
    var part = try decode(testing.allocator, file[0 .. file.len - 300]);
    defer part.deinit(testing.allocator);
    try testing.expectEqual(@as(u32, 37), part.width);

    // Arithmetic coding, and twelve bits a sample.
    var changed = try testing.allocator.dupe(u8, file);
    defer testing.allocator.free(changed);
    const frame = std.mem.find(u8, changed, &.{ 0xFF, 0xC0 }).?;
    changed[frame + 1] = 0xC9;
    try testing.expectError(error.UnsupportedCoding, decode(testing.allocator, changed));
    changed[frame + 1] = 0xC0;
    changed[frame + 4] = 12;
    try testing.expectError(error.UnsupportedPrecision, decode(testing.allocator, changed));

    // A picture bigger than the caller will take.
    changed[frame + 4] = 8;
    try testing.expectError(error.ImageTooLarge, decodeWith(testing.allocator, changed, .{ .max_pixels = 100 }));
}
