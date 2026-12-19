// SPDX-License-Identifier: MIT OR Apache-2.0

//! Reading and writing PNGs and JPEGs, timed, on pictures made here and the
//! ones in `Data/UnitTests/Image`.
//!
//!   zig build bench                                  timings, printed
//!   zig build bench -- --out image.json              and written as fluxion-bench-v1
//!   zig build bench -- --write-manifest m.json       what every picture decodes to
//!   zig build bench -- --check-manifest m.json       ...and whether it still does
//!   zig build bench -- --reuse                       reading into kept memory: one
//!                                                    `image.Scratch` and one pixel
//!                                                    buffer, as a loader thread keeps
//!
//! The pictures are made by this program from a fixed seed, so every run and
//! every machine reads the same bytes: photographs (smooth fields and grain),
//! a sprite atlas (flat colour, hard edges, alpha), and every colour type and
//! bit depth PNG has, each row filtered by whichever of the five filters
//! makes it smallest, as a real exporter does. The manifest is the hash of
//! what each one decodes to, so a decoder rewritten underneath the same API
//! can be held to giving exactly the same pixels.

const std = @import("std");
const builtin = @import("builtin");
const image = @import("fluxion_image");

const Allocator = std.mem.Allocator;
const Io = std.Io;

const testdata = [_][]const u8{
    "baseline_420.jpg",   "baseline_420.png",   "baseline_422.jpg",    "baseline_422.png",
    "baseline_444.jpg",   "baseline_444.png",   "cmyk.jpg",            "cmyk.png",
    "grey.jpg",           "grey.png",           "grey_progressive.jpg", "grey_progressive.png",
    "orientation_3.jpg",  "orientation_3.png",  "orientation_6.jpg",   "orientation_6.png",
    "progressive_420.jpg", "progressive_420.png", "progressive_444.jpg", "progressive_444.png",
    "progressive_restart.jpg", "progressive_restart.png", "restart_420.jpg", "restart_420.png",
};

/// One timed thing: one or more encoded files, each decoded per operation.
const Case = struct {
    name: []const u8,
    files: []const []const u8,
    /// Names for the manifest, one per file.
    labels: []const []const u8,
    /// Pixels decoded per operation, for megapixels a second.
    pixels: u64,
};

const Result = struct {
    name: []const u8,
    ns_median: u64,
    ns_p95: u64,
    iters: u64,
    pixels: u64,
    bytes: u64,
};

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    const io = init.io;
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);

    var testdata_dir: []const u8 = "Data/UnitTests/Image";
    var out_path: ?[]const u8 = null;
    var write_manifest: ?[]const u8 = null;
    var check_manifest: ?[]const u8 = null;
    var rounds: usize = 9;
    var only: ?[]const u8 = null;
    var dump_dir: ?[]const u8 = null;
    var reuse = false;
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const a = args[i];
        const value = if (i + 1 < args.len) args[i + 1] else "";
        if (std.mem.eql(u8, a, "--testdata")) {
            testdata_dir = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--out")) {
            out_path = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--write-manifest")) {
            write_manifest = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--check-manifest")) {
            check_manifest = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--dump")) {
            dump_dir = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--only")) {
            only = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--quick")) {
            rounds = 5;
        } else if (std.mem.eql(u8, a, "--reuse")) {
            reuse = true;
        } else {
            std.debug.print("unknown argument: {s}\n", .{a});
            return error.BadArgument;
        }
    }

    var stdout_buffer: [4096]u8 = undefined;
    var stdout: Io.File.Writer = .init(.stdout(), io, &stdout_buffer);
    const out = &stdout.interface;
    defer out.flush() catch {};

    // ------------------------------------------------------------- pictures
    var prng = std.Random.DefaultPrng.init(0x5eed_1a6e);
    const random = prng.random();

    const photo = try makePhoto(arena, 2048, 2048, random);
    const photo1k = try makePhoto(arena, 1024, 1024, random);
    const atlas = try makeAtlas(arena, 2048, 2048, random);

    var cases: std.ArrayList(Case) = .empty;

    try addPng(arena, &cases, "png-photo-rgb8-2048", photo, .rgb8);
    try addPng(arena, &cases, "png-photo-rgba8-2048", photo, .rgba8);
    try addPng(arena, &cases, "png-atlas-rgba8-2048", atlas, .rgba8);
    try addPng(arena, &cases, "png-photo-rgb16-1024", photo1k, .rgb16);
    try addPng(arena, &cases, "png-photo-rgba16-1024", photo1k, .rgba16);
    try addPng(arena, &cases, "png-photo-grey8-2048", photo, .grey8);
    try addPng(arena, &cases, "png-photo-grey16-1024", photo1k, .grey16);
    try addPng(arena, &cases, "png-photo-greya8-1024", photo1k, .grey_alpha8);
    try addPng(arena, &cases, "png-photo-pal8-1024", photo1k, .palette8);
    try addPng(arena, &cases, "png-photo-pal4-1024", photo1k, .palette4);
    try addPng(arena, &cases, "png-photo-grey1-2048", photo, .grey1);
    try addPng(arena, &cases, "png-photo-grey2-1024", photo1k, .grey2);

    // What the engine's own capture writes: filter 0, the library's encoder.
    {
        const bytes = try image.png.encodeAlloc(arena, atlas.asImage(), .{ .keep_alpha = true });
        try cases.append(arena, one(arena, "png-written-rgba8-2048", bytes, 2048 * 2048));
    }

    // Sixty-four small icons, one operation reading all of them.
    {
        const n = 64;
        const files = try arena.alloc([]const u8, n);
        const labels = try arena.alloc([]const u8, n);
        for (0..n) |k| {
            const icon = try makeAtlas(arena, 64, 64, random);
            files[k] = try encodePng(arena, icon, if (k % 2 == 0) .rgba8 else .palette8);
            labels[k] = try std.fmt.allocPrint(arena, "png-icons-64x64/{d}", .{k});
        }
        try cases.append(arena, .{ .name = "png-icons-64x64", .files = files, .labels = labels, .pixels = n * 64 * 64 });
    }

    // JPEGs, from the photograph.
    {
        const rgb = try toRgb(arena, photo);
        const img: image.Image = .{ .width = photo.width, .height = photo.height, .pixels = rgb, .row_pitch = @as(usize, photo.width) * 3, .format = .rgb8 };
        try cases.append(arena, one(arena, "jpeg-photo-420-q90-2048", try image.jpeg.encodeAlloc(arena, img, .{ .quality = 90, .chroma = .half }), 2048 * 2048));
        try cases.append(arena, one(arena, "jpeg-photo-444-q95-2048", try image.jpeg.encodeAlloc(arena, img, .{ .quality = 95, .chroma = .full }), 2048 * 2048));
        try cases.append(arena, one(arena, "jpeg-photo-420-q75-2048", try image.jpeg.encodeAlloc(arena, img, .{ .quality = 75, .chroma = .half }), 2048 * 2048));
    }

    // The test pictures: progressive, restart markers, CMYK, 4:2:2, EXIF.
    {
        var jpegs: std.ArrayList([]const u8) = .empty;
        var jpeg_labels: std.ArrayList([]const u8) = .empty;
        var pngs: std.ArrayList([]const u8) = .empty;
        var png_labels: std.ArrayList([]const u8) = .empty;
        var jpeg_pixels: u64 = 0;
        var png_pixels: u64 = 0;
        for (testdata) |name| {
            const path = try std.fmt.allocPrint(arena, "{s}/{s}", .{ testdata_dir, name });
            const bytes = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(16 << 20));
            var d = try image.decode(gpa, bytes);
            defer d.deinit(gpa);
            const px = @as(u64, d.width) * d.height;
            const label = try std.fmt.allocPrint(arena, "testdata/{s}", .{name});
            if (std.mem.endsWith(u8, name, ".jpg")) {
                try jpegs.append(arena, bytes);
                try jpeg_labels.append(arena, label);
                jpeg_pixels += px;
            } else {
                try pngs.append(arena, bytes);
                try png_labels.append(arena, label);
                png_pixels += px;
            }
        }
        try cases.append(arena, .{ .name = "jpeg-testdata-all", .files = jpegs.items, .labels = jpeg_labels.items, .pixels = jpeg_pixels });
        try cases.append(arena, .{ .name = "png-testdata-all", .files = pngs.items, .labels = png_labels.items, .pixels = png_pixels });
    }

    // Every picture as a file, for looking at with something else.
    if (dump_dir) |dir| {
        for (cases.items) |case| for (case.files, case.labels) |bytes, label| {
            var name: [256]u8 = undefined;
            var n: usize = 0;
            for (label) |ch| {
                name[n] = if (ch == '/') '_' else ch;
                n += 1;
            }
            const ext: []const u8 = if (image.kindOf(bytes) == .jpeg) ".jpg" else ".png";
            const path = try std.fmt.allocPrint(arena, "{s}/{s}{s}", .{ dir, name[0..n], ext });
            try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = bytes });
        };
        try out.print("pictures written to {s}\n", .{dir});
        return;
    }

    // ------------------------------------------------------------- manifest
    if (write_manifest != null or check_manifest != null) {
        var m: Io.Writer.Allocating = .init(gpa);
        defer m.deinit();
        const w = &m.writer;
        try w.writeAll("{\n");
        var first = true;
        for (cases.items) |case| for (case.files, case.labels) |bytes, label| {
            var d = image.decode(gpa, bytes) catch |err| {
                std.debug.print("{s}: {t}\n", .{ label, err });
                return err;
            };
            defer d.deinit(gpa);
            const h = std.hash.XxHash64.hash(0, d.pixels);
            try w.print("{s}  \"{s}\": \"{d}x{d} {x:0>16}\"", .{ if (first) "" else ",\n", label, d.width, d.height, h });
            first = false;
        };
        try w.writeAll("\n}\n");

        if (write_manifest) |path| {
            try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = m.written() });
            try out.print("manifest: {s}\n", .{path});
        }
        if (check_manifest) |path| {
            const want = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(16 << 20));
            if (!std.mem.eql(u8, want, m.written())) {
                try reportDifferences(out, want, m.written());
                try out.flush();
                std.process.exit(1);
            }
            try out.print("manifest: every picture decodes to the same pixels as {s}\n", .{path});
        }
    }

    // ------------------------------------------------------------- timings
    var results: std.ArrayList(Result) = .empty;
    var kept: Kept = .{};
    defer kept.deinit(gpa);
    try out.print("{s:<28}{s:>12}{s:>12}{s:>10}\n", .{ "case", "median", "p95", "MP/s" });
    for (cases.items) |case| {
        if (only) |o| if (std.mem.indexOf(u8, case.name, o) == null) continue;
        const r = try timeDecode(gpa, io, case, rounds, if (reuse) &kept else null);
        try results.append(arena, r);
        try printResult(out, r);
    }

    // Writing, from the same pictures.
    {
        const encode_cases = [_]struct { name: []const u8, kind: enum { png_rgba, png_rgb, jpeg420 } }{
            .{ .name = "encode-png-atlas-rgba8-2048", .kind = .png_rgba },
            .{ .name = "encode-png-photo-rgb8-2048", .kind = .png_rgb },
            .{ .name = "encode-jpeg-photo-420-q90-2048", .kind = .jpeg420 },
        };
        for (encode_cases) |ec| {
            if (only) |o| if (std.mem.indexOf(u8, ec.name, o) == null) continue;
            const src = if (ec.kind == .png_rgba) atlas else photo;
            var samples: [32]u64 = undefined;
            var bytes_out: usize = 0;
            for (0..rounds) |r| {
                const start = Io.Timestamp.now(io, .awake);
                const encoded = switch (ec.kind) {
                    .png_rgba => try image.png.encodeAlloc(gpa, src.asImage(), .{ .keep_alpha = true }),
                    .png_rgb => try image.png.encodeAlloc(gpa, src.asImage(), .{}),
                    .jpeg420 => try image.jpeg.encodeAlloc(gpa, src.asImage(), .{ .quality = 90 }),
                };
                samples[r] = nanosSince(io, start);
                bytes_out = encoded.len;
                gpa.free(encoded);
            }
            const r = summarise(ec.name, samples[0..rounds], 1, @as(u64, src.width) * src.height, bytes_out);
            try results.append(arena, r);
            try printResult(out, r);
        }
    }

    if (out_path) |path| {
        var j: Io.Writer.Allocating = .init(gpa);
        defer j.deinit();
        const w = &j.writer;
        try w.print("{{\"schema\": \"fluxion-bench-v1\", \"lib\": \"image\", \"machine\": {{\"cpu\": \"{s}\", \"arch\": \"{s}\"}}, \"optimize\": \"{s}\", \"rounds\": {d},\n \"results\": [\n", .{
            builtin.cpu.model.name, @tagName(builtin.cpu.arch), @tagName(builtin.mode), rounds,
        });
        for (results.items, 0..) |r, k| {
            const mps = @as(f64, @floatFromInt(r.pixels)) / (@as(f64, @floatFromInt(r.ns_median)) / 1e9) / 1e6;
            const median: f64 = @floatFromInt(r.ns_median);
            const spread = if (r.ns_median > 0) 100 * (@as(f64, @floatFromInt(r.ns_p95)) - median) / median else 0;
            try w.print("  {{\"lib\": \"image\", \"case\": \"{s}\", \"better\": \"lower\", \"ns_median\": {d}, \"ns_p95\": {d}, \"bytes\": {d}, \"iters\": {d}, \"extra\": {{\"spread_pct\": {d:.2}, \"pixels\": {d}, \"mpix_s\": {d:.2}}}}}{s}\n", .{
                r.name, r.ns_median, r.ns_p95, r.bytes, r.iters, spread, r.pixels, mps, if (k + 1 < results.items.len) "," else "",
            });
        }
        try w.writeAll(" ]}\n");
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = j.written() });
        try out.print("wrote {s}\n", .{path});
    }
}

fn one(arena: Allocator, name: []const u8, bytes: []const u8, pixels: u64) Case {
    const files = arena.alloc([]const u8, 1) catch @panic("out of memory");
    const labels = arena.alloc([]const u8, 1) catch @panic("out of memory");
    files[0] = bytes;
    labels[0] = name;
    return .{ .name = name, .files = files, .labels = labels, .pixels = pixels };
}

fn nanosSince(io: Io, start: Io.Timestamp) u64 {
    const elapsed = start.durationTo(Io.Timestamp.now(io, .awake));
    return @intCast(elapsed.nanoseconds);
}

/// Each round decodes every file of the case `reps` times, `reps` chosen so
/// a round takes at least 30 ms; the result is per operation.
fn timeDecode(gpa: Allocator, io: Io, case: Case, rounds: usize, kept: ?*Kept) !Result {
    var bytes: u64 = 0;
    for (case.files) |f| bytes += f.len;

    // Warm up, and find how many operations make a round.
    const start = Io.Timestamp.now(io, .awake);
    try decodeAll(gpa, case, kept);
    const once = @max(nanosSince(io, start), 1);
    const reps: u64 = @max(1, (30 * std.time.ns_per_ms) / once);

    var samples: [32]u64 = undefined;
    for (0..rounds) |r| {
        const t = Io.Timestamp.now(io, .awake);
        for (0..reps) |_| try decodeAll(gpa, case, kept);
        samples[r] = nanosSince(io, t) / reps;
    }
    return summarise(case.name, samples[0..rounds], reps * rounds, case.pixels, bytes);
}

/// What `--reuse` keeps from one decode to the next.
const Kept = struct {
    scratch: image.Scratch = .{},
    pixels: []u8 = &.{},

    fn deinit(self: *Kept, gpa: Allocator) void {
        self.scratch.deinit(gpa);
        gpa.free(self.pixels);
    }
};

fn decodeAll(gpa: Allocator, case: Case, kept: ?*Kept) !void {
    for (case.files) |f| {
        if (kept) |k| {
            const p = try image.plan(f, .{});
            if (k.pixels.len < p.pixels_len) {
                gpa.free(k.pixels);
                k.pixels = &.{};
                k.pixels = try gpa.alloc(u8, p.pixels_len);
            }
            try image.decodeInto(gpa, &p, f, k.pixels[0..p.pixels_len], &k.scratch);
            continue;
        }
        var d = try image.decode(gpa, f);
        d.deinit(gpa);
    }
}

fn summarise(name: []const u8, samples: []u64, iters: u64, pixels: u64, bytes: u64) Result {
    std.mem.sort(u64, samples, {}, std.sort.asc(u64));
    const p95_index = @min(samples.len - 1, (samples.len * 95 + 99) / 100 - 1);
    return .{ .name = name, .ns_median = samples[samples.len / 2], .ns_p95 = samples[p95_index], .iters = iters, .pixels = pixels, .bytes = bytes };
}

fn printResult(out: *Io.Writer, r: Result) !void {
    const mps = @as(f64, @floatFromInt(r.pixels)) / (@as(f64, @floatFromInt(r.ns_median)) / 1e9) / 1e6;
    try out.print("{s:<34}{d:>9.3} ms{d:>9.3} ms{d:>9.1}\n", .{
        r.name, @as(f64, @floatFromInt(r.ns_median)) / 1e6, @as(f64, @floatFromInt(r.ns_p95)) / 1e6, mps,
    });
}

fn reportDifferences(out: *Io.Writer, want: []const u8, got: []const u8) !void {
    var a = std.mem.splitScalar(u8, want, '\n');
    var b = std.mem.splitScalar(u8, got, '\n');
    var bad: usize = 0;
    while (true) {
        const x = a.next();
        const y = b.next();
        if (x == null and y == null) break;
        const xs = x orelse "";
        const ys = y orelse "";
        if (!std.mem.eql(u8, std.mem.trimEnd(u8, xs, ","), std.mem.trimEnd(u8, ys, ","))) {
            try out.print("MISMATCH\n  want {s}\n  got  {s}\n", .{ xs, ys });
            bad += 1;
        }
    }
    try out.print("manifest: {d} pictures decode differently\n", .{bad});
}

// -------------------------------------------------------------------------
// Pictures
// -------------------------------------------------------------------------

/// RGBA, eight bits a channel.
const Picture = struct {
    width: u32,
    height: u32,
    pixels: []u8,

    fn asImage(self: Picture) image.Image {
        return .{ .width = self.width, .height = self.height, .pixels = self.pixels, .row_pitch = @as(usize, self.width) * 4 };
    }
};

fn clampByte(v: f32) u8 {
    return @intFromFloat(std.math.clamp(v, 0, 255));
}

/// Smooth colour fields with grain over them, and an alpha that falls off
/// from the middle: what a photograph or a painted texture compresses like.
fn makePhoto(arena: Allocator, w: u32, h: u32, random: std.Random) !Picture {
    const px = try arena.alloc(u8, @as(usize, w) * h * 4);
    const a1 = random.float(f32) * 0.02 + 0.004;
    const a2 = random.float(f32) * 0.02 + 0.004;
    const a3 = random.float(f32) * 0.05 + 0.01;
    const scale = 2048.0 / @as(f32, @floatFromInt(w));
    for (0..h) |y| for (0..w) |x| {
        const fx = @as(f32, @floatFromInt(x)) * scale;
        const fy = @as(f32, @floatFromInt(y)) * scale;
        const grain = (random.float(f32) - 0.5) * 14;
        const r = 128 + 70 * @sin(fx * a1 + fy * 0.003) + 30 * @sin(fy * a3) + grain;
        const g = 120 + 60 * @sin(fy * a2 + fx * 0.002) + 40 * @sin((fx + fy) * 0.011) + grain;
        const b = 110 + 80 * @sin((fx - fy) * 0.006) + 20 * @sin(fx * a3) + grain;
        const dx = fx - 1024;
        const dy = fy - 1024;
        const alpha = 255 - @min(255, @sqrt(dx * dx + dy * dy) / 5.5);
        const o = (y * w + x) * 4;
        px[o] = clampByte(r);
        px[o + 1] = clampByte(g);
        px[o + 2] = clampByte(b);
        px[o + 3] = clampByte(alpha);
    };
    return .{ .width = w, .height = h, .pixels = px };
}

/// Sprites on a grid: flat colours, discs with outlines, transparent
/// around them - long runs and hard edges, as a sprite sheet has.
fn makeAtlas(arena: Allocator, w: u32, h: u32, random: std.Random) !Picture {
    const px = try arena.alloc(u8, @as(usize, w) * h * 4);
    @memset(px, 0);
    const cell: u32 = 64;
    var cy: u32 = 0;
    while (cy < h) : (cy += cell) {
        var cx: u32 = 0;
        while (cx < w) : (cx += cell) {
            const fill = [3]u8{ random.int(u8), random.int(u8), random.int(u8) };
            const edge = [3]u8{ fill[0] / 3, fill[1] / 3, fill[2] / 3 };
            const radius: f32 = 12 + random.float(f32) * 18;
            const stripes = random.boolean();
            for (0..cell) |yy| for (0..cell) |xx| {
                const x = cx + @as(u32, @intCast(xx));
                const y = cy + @as(u32, @intCast(yy));
                if (x >= w or y >= h) continue;
                const dx = @as(f32, @floatFromInt(xx)) - 32;
                const dy = @as(f32, @floatFromInt(yy)) - 32;
                const d = @sqrt(dx * dx + dy * dy);
                const o = (@as(usize, y) * w + x) * 4;
                if (d < radius - 2) {
                    const shade: u8 = if (stripes and (xx / 4) % 2 == 0) 30 else 0;
                    px[o] = fill[0] -| shade;
                    px[o + 1] = fill[1] -| shade;
                    px[o + 2] = fill[2] -| shade;
                    px[o + 3] = 255;
                } else if (d < radius) {
                    px[o] = edge[0];
                    px[o + 1] = edge[1];
                    px[o + 2] = edge[2];
                    px[o + 3] = 255;
                } else if (d < radius + 1.5) {
                    px[o + 3] = 96; // a soft halo
                }
            };
        }
    }
    return .{ .width = w, .height = h, .pixels = px };
}

fn toRgb(arena: Allocator, p: Picture) ![]u8 {
    const n = @as(usize, p.width) * p.height;
    const rgb = try arena.alloc(u8, n * 3);
    for (0..n) |k| @memcpy(rgb[k * 3 ..][0..3], p.pixels[k * 4 ..][0..3]);
    return rgb;
}

// -------------------------------------------------------------------------
// A PNG writer for every colour type and depth, with real filter choice
// -------------------------------------------------------------------------

const Kind = enum { rgb8, rgba8, rgb16, rgba16, grey8, grey16, grey_alpha8, palette8, palette4, grey1, grey2 };

fn addPng(arena: Allocator, cases: *std.ArrayList(Case), name: []const u8, p: Picture, kind: Kind) !void {
    try cases.append(arena, one(arena, name, try encodePng(arena, p, kind), @as(u64, p.width) * p.height));
}

fn luma(px: []const u8) u8 {
    return @intCast((@as(u32, px[0]) * 77 + @as(u32, px[1]) * 150 + @as(u32, px[2]) * 29) >> 8);
}

fn encodePng(arena: Allocator, p: Picture, kind: Kind) ![]u8 {
    const w: usize = p.width;
    const h: usize = p.height;
    const colour: u8, const depth: u8, const channels: usize = switch (kind) {
        .rgb8 => .{ 2, 8, 3 },
        .rgba8 => .{ 6, 8, 4 },
        .rgb16 => .{ 2, 16, 3 },
        .rgba16 => .{ 6, 16, 4 },
        .grey8 => .{ 0, 8, 1 },
        .grey16 => .{ 0, 16, 1 },
        .grey_alpha8 => .{ 4, 8, 2 },
        .palette8 => .{ 3, 8, 1 },
        .palette4 => .{ 3, 4, 1 },
        .grey1 => .{ 0, 1, 1 },
        .grey2 => .{ 0, 2, 1 },
    };
    const stride = (w * channels * depth + 7) / 8;
    const bpp = @max(1, channels * depth / 8);
    const rows = try arena.alloc(u8, stride * h);
    @memset(rows, 0);

    for (0..h) |y| {
        const row = rows[y * stride ..][0..stride];
        for (0..w) |x| {
            const s = p.pixels[(y * w + x) * 4 ..][0..4];
            switch (kind) {
                .rgb8 => @memcpy(row[x * 3 ..][0..3], s[0..3]),
                .rgba8 => @memcpy(row[x * 4 ..][0..4], s),
                .rgb16, .rgba16 => {
                    const n: usize = if (kind == .rgb16) 3 else 4;
                    for (0..n) |c| {
                        // The low byte varies, so a decoder that read it would be caught.
                        const v: u16 = @as(u16, s[c]) << 8 | @as(u16, @truncate(x *% 7 +% y *% 13 +% c));
                        std.mem.writeInt(u16, row[(x * n + c) * 2 ..][0..2], v, .big);
                    }
                },
                .grey8 => row[x] = luma(s),
                .grey16 => std.mem.writeInt(u16, row[x * 2 ..][0..2], @as(u16, luma(s)) << 8 | @as(u16, @truncate(x ^ y)), .big),
                .grey_alpha8 => {
                    row[x * 2] = luma(s);
                    row[x * 2 + 1] = s[3];
                },
                .palette8 => row[x] = (s[0] >> 5) << 5 | (s[1] >> 5) << 2 | (s[2] >> 6),
                .palette4 => {
                    const index: u8 = (s[0] >> 7) << 3 | (s[1] >> 6) << 1 | (s[2] >> 7);
                    row[x / 2] |= if (x % 2 == 0) index << 4 else index;
                },
                .grey1 => {
                    const dither: u8 = @truncate(((x * 37) ^ (y * 91)) & 0xff);
                    if (luma(s) > dither) row[x / 8] |= @as(u8, 0x80) >> @intCast(x % 8);
                },
                .grey2 => {
                    const v: u8 = luma(s) >> 6;
                    row[x / 4] |= v << @intCast(6 - 2 * (x % 4));
                },
            }
        }
    }

    // Filter each row with whichever filter gives the smallest sum of
    // absolute values - the heuristic libpng and most exporters use.
    const filtered = try arena.alloc(u8, (stride + 1) * h);
    const trial = try arena.alloc(u8, stride);
    const zero = try arena.alloc(u8, stride);
    @memset(zero, 0);
    for (0..h) |y| {
        const cur = rows[y * stride ..][0..stride];
        const up = if (y == 0) zero else rows[(y - 1) * stride ..][0..stride];
        var best_sum: u64 = std.math.maxInt(u64);
        var best: u8 = 0;
        for (0..5) |f| {
            var sum: u64 = 0;
            for (0..stride) |k| {
                const v = filterByte(@intCast(f), cur, up, k, bpp);
                sum += if (v < 128) v else 256 - @as(u64, v);
            }
            if (sum < best_sum) {
                best_sum = sum;
                best = @intCast(f);
            }
        }
        const dst = filtered[y * (stride + 1) ..][0 .. stride + 1];
        dst[0] = best;
        for (0..stride) |k| trial[k] = filterByte(best, cur, up, k, bpp);
        @memcpy(dst[1..], trial);
    }

    // zlib, at the default level.
    const scratch = try arena.alloc(u8, filtered.len + filtered.len / 8 + 64 * 1024);
    var deflated: Io.Writer = .fixed(scratch);
    const window = try arena.alloc(u8, std.compress.flate.max_window_len);
    var compress: std.compress.flate.Compress = try .init(&deflated, window, .zlib, .default);
    try compress.writer.writeAll(filtered);
    try compress.finish();
    const idat = deflated.buffered();

    var file: Io.Writer.Allocating = .init(arena);
    const fw = &file.writer;
    try fw.writeAll(&image.png.signature);
    var header: [13]u8 = undefined;
    std.mem.writeInt(u32, header[0..4], p.width, .big);
    std.mem.writeInt(u32, header[4..8], p.height, .big);
    header[8] = depth;
    header[9] = colour;
    header[10] = 0;
    header[11] = 0;
    header[12] = 0;
    try chunk(fw, "IHDR", &header);
    if (colour == 3) {
        var plte: [256 * 3]u8 = undefined;
        var trns: [256]u8 = undefined;
        const entries: usize = if (depth == 8) 256 else 16;
        for (0..entries) |e| {
            if (depth == 8) {
                plte[e * 3] = @intCast((e >> 5) << 5 | 0x10);
                plte[e * 3 + 1] = @intCast(((e >> 2) & 7) << 5 | 0x10);
                plte[e * 3 + 2] = @intCast((e & 3) << 6 | 0x20);
            } else {
                plte[e * 3] = if (e & 8 != 0) 0xC0 else 0x40;
                plte[e * 3 + 1] = @intCast(((e >> 1) & 3) * 85);
                plte[e * 3 + 2] = if (e & 1 != 0) 0xC0 else 0x40;
            }
            trns[e] = @intCast(255 - (e * 7) % 200);
        }
        try chunk(fw, "PLTE", plte[0 .. entries * 3]);
        try chunk(fw, "tRNS", trns[0 .. entries / 2]); // the first half translucent
    }
    // Image data in 64 KiB chunks, as most writers split it.
    var at: usize = 0;
    while (at < idat.len) {
        const n = @min(64 * 1024, idat.len - at);
        try chunk(fw, "IDAT", idat[at..][0..n]);
        at += n;
    }
    try chunk(fw, "IEND", "");
    return file.written();
}

fn filterByte(f: u8, cur: []const u8, up: []const u8, k: usize, bpp: usize) u8 {
    const a: u8 = if (k >= bpp) cur[k - bpp] else 0;
    const b: u8 = up[k];
    const c: u8 = if (k >= bpp) up[k - bpp] else 0;
    const x = cur[k];
    return switch (f) {
        0 => x,
        1 => x -% a,
        2 => x -% b,
        3 => x -% @as(u8, @intCast((@as(u16, a) + b) / 2)),
        else => x -% paeth(a, b, c),
    };
}

fn paeth(a: u8, b: u8, c: u8) u8 {
    const p = @as(i16, a) + b - c;
    const pa = @abs(p - a);
    const pb = @abs(p - b);
    const pc = @abs(p - c);
    if (pa <= pb and pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

fn chunk(w: *Io.Writer, kind: *const [4]u8, data: []const u8) !void {
    var len: [4]u8 = undefined;
    std.mem.writeInt(u32, &len, @intCast(data.len), .big);
    try w.writeAll(&len);
    try w.writeAll(kind);
    try w.writeAll(data);
    var crc = std.hash.Crc32.init();
    crc.update(kind);
    crc.update(data);
    var sum: [4]u8 = undefined;
    std.mem.writeInt(u32, &sum, crc.final(), .big);
    try w.writeAll(&sum);
}
