// SPDX-License-Identifier: MIT OR Apache-2.0

//! The C core's API, as `Code/Foundation/Image/fluxion_image.h` declares it. The Zig API in
//! `root.zig`, `png.zig` and `jpeg.zig` is over this.

pub const Status = enum(c_int) {
    ok = 0,
    unknown_format = 1,
    truncated = 2,
    bad_header = 3,
    unsupported_colour = 4,
    missing_image_data = 5,
    corrupt_image_data = 6,
    image_too_large = 7,
    not_a_png = 8,
    bad_checksum = 9,
    unsupported_interlace = 10,
    bad_filter = 11,
    missing_palette = 12,
    not_a_jpeg = 13,
    unsupported_coding = 14,
    unsupported_precision = 15,
    missing_table = 16,
    invalid_argument = 17,
    buffer_too_small = 18,
    empty_image = 19,
    pixels_too_short = 20,
    too_large = 21,
    write_failed = 22,
    _,
};

pub const Kind = enum(c_int) { none = 0, png = 1, jpeg = 2, tga = 3, bmp = 4, qoi = 5, hdr = 6, _ };

pub const DecodeOptions = extern struct {
    max_pixels: u64,
    verify_checksums: c_int,
};

pub const Plan = extern struct {
    width: u32 = 0,
    height: u32 = 0,
    kind: u32 = 0,
    reserved0: u32 = 0,
    pixels_size: u64 = 0,
    scratch_size: u64 = 0,
    internal: [8]u64 = @splat(0),
};

pub extern fn fx_image_abi_version() u32;
pub extern fn fx_image_kind_of(bytes: ?*const anyopaque, length: usize) Kind;
pub extern fn fx_image_size(bytes: ?*const anyopaque, length: usize, width: *u32, height: *u32) Status;
pub extern fn fx_image_plan_decode(bytes: ?*const anyopaque, length: usize, options: ?*const DecodeOptions, plan: *Plan) Status;
pub extern fn fx_image_png_plan(bytes: ?*const anyopaque, length: usize, options: ?*const DecodeOptions, plan: *Plan) Status;
pub extern fn fx_image_jpeg_plan(bytes: ?*const anyopaque, length: usize, options: ?*const DecodeOptions, plan: *Plan) Status;
pub extern fn fx_image_decode(bytes: ?*const anyopaque, length: usize, plan: *const Plan, pixels: ?*anyopaque, scratch: ?*anyopaque) Status;
pub extern fn fx_image_decode_float(bytes: ?*const anyopaque, length: usize, plan: *const Plan, pixels: ?*anyopaque, scratch: ?*anyopaque) Status;

pub const Source = extern struct {
    width: u32,
    height: u32,
    pixels: ?*const anyopaque,
    pixels_size: u64,
    row_pitch: u64,
    format: u32,
    origin: u32,
};

pub const WriteFn = *const fn (context: ?*anyopaque, bytes: ?*const anyopaque, length: usize) callconv(.c) c_int;

pub const Writer = extern struct {
    write: WriteFn,
    context: ?*anyopaque,
};

pub const Buffer = extern struct {
    data: ?*anyopaque,
    capacity: usize,
    length: usize,
};

pub const PngOptions = extern struct {
    keep_alpha: u32 = 0,
    level: i32 = 0,
};

pub const JpegOptions = extern struct {
    quality: u32 = 90,
    chroma: u32 = 0,
};

pub extern fn fx_image_buffer_write(buffer: ?*anyopaque, bytes: ?*const anyopaque, length: usize) c_int;
pub extern fn fx_image_png_encode_scratch(source: *const Source, options: ?*const PngOptions, scratch_size: *u64) Status;
pub extern fn fx_image_png_encode_bound(source: *const Source, options: ?*const PngOptions) u64;
pub extern fn fx_image_png_encode(source: *const Source, options: ?*const PngOptions, scratch: ?*anyopaque, writer: *const Writer) Status;
pub extern fn fx_image_jpeg_encode_bound(source: *const Source, options: ?*const JpegOptions) u64;
pub extern fn fx_image_jpeg_encode(source: *const Source, options: ?*const JpegOptions, writer: *const Writer) Status;

const std = @import("std");

/// An `std.Io.Writer` as the C core's writer.
pub const IoWriter = struct {
    w: *std.Io.Writer,
    failed: ?std.Io.Writer.Error = null,

    pub fn writer(self: *IoWriter) Writer {
        return .{ .write = write, .context = self };
    }

    fn write(context: ?*anyopaque, bytes: ?*const anyopaque, length: usize) callconv(.c) c_int {
        const self: *IoWriter = @ptrCast(@alignCast(context.?));
        if (length == 0) return 0;
        const slice = @as([*]const u8, @ptrCast(bytes.?))[0..length];
        self.w.writeAll(slice) catch |err| {
            self.failed = err;
            return -1;
        };
        return 0;
    }
};

/// A picture as the C core's source. `image` is a `png.Image`.
pub fn sourceOf(image: anytype) Source {
    return .{
        .width = image.width,
        .height = image.height,
        .pixels = if (image.pixels.len == 0) null else image.pixels.ptr,
        .pixels_size = image.pixels.len,
        .row_pitch = image.row_pitch,
        .format = switch (image.format) {
            .rgba8 => 0,
            .rgb8 => 1,
        },
        .origin = switch (image.origin) {
            .top_left => 0,
            .bottom_left => 1,
        },
    };
}
