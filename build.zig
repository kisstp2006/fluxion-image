// SPDX-License-Identifier: MIT OR Apache-2.0

const std = @import("std");

/// The C core, its C3 module and its C# binding, where the engine keeps its
/// foundation modules; their tests beside the engine's.
const module_dir = "Code/Foundation/Image";
const tests_dir = "UnitTests/FoundationTest/Image";

const c_flags = [_][]const u8{ "-std=c11", "-Wall", "-Wextra", "-Werror", "-ffp-contract=off" };
/// After Zig's own flags, so they win: the C core as a release build compiles
/// it. A Debug build of the program around it is for stepping through that
/// program, and the core at -O0 with UBSan is 8-18 times slower - a picture
/// that takes 40 ms takes 700. Without the sanitizer, the runtime flag
/// Zig passes for it goes unused, which is no warning worth failing on.
const c_optimised = [_][]const u8{ "-O2", "-fno-sanitize=undefined", "-fno-stack-protector", "-Wno-unused-command-line-argument" };

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{ .default_target = oldestProcessor(b) });
    const optimize = b.standardOptimizeOption(.{});
    // The C core is optimised even in a Debug build, unless asked not to.
    const c_debug = b.option(bool, "c-debug", "Build the C core as the Zig is, -O0 and UBSan in Debug, rather than optimised") orelse false;
    const core_flags = cFlags(b, optimize, c_debug, &.{});

    // The importable module. Consumers do:
    //   const image = @import("fluxion_image");
    const mod = b.addModule("fluxion_image", .{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = optimize,
        // The C needs nothing from the C library but its headers' types;
        // the SIMD headers want stdlib.h, where there is one.
        .link_libc = target.result.os.tag != .freestanding,
    });
    // The C core: everything the Zig API reads and writes with.
    mod.addIncludePath(b.path(module_dir));
    useFoundation(b, mod);
    mod.addCSourceFile(.{ .file = b.path(module_dir ++ "/Implementation/fluxion_image.c"), .flags = core_flags });

    // zig build test. The tests embed their pictures by file name.
    for ([_][]const u8{ "baseline_420", "baseline_422", "baseline_444", "cmyk", "grey", "grey_progressive", "orientation_3", "orientation_6", "progressive_420", "progressive_444", "progressive_restart", "restart_420" }) |name| {
        for ([_][]const u8{ ".jpg", ".png" }) |kind| {
            const file = b.fmt("{s}{s}", .{ name, kind });
            mod.addAnonymousImport(file, .{ .root_source_file = b.path(b.fmt("Data/UnitTests/Image/{s}", .{file})) });
        }
    }
    const tests = b.addTest(.{
        .name = "fluxion-image-tests",
        .root_module = mod,
    });
    const run_tests = b.addRunArtifact(tests);
    const test_step = b.step("test", "Run the library test suite");
    test_step.dependOn(&run_tests.step);

    // zig build example
    const example_mod = b.createModule(.{
        .root_source_file = b.path("Data/Samples/demo.zig"),
        .target = target,
        .optimize = optimize,
        .imports = &.{.{ .name = "fluxion_image", .module = mod }},
    });
    const example = b.addExecutable(.{
        .name = "fluxion-image-demo",
        .root_module = example_mod,
    });
    b.installArtifact(example);

    const run_example = b.addRunArtifact(example);
    run_example.step.dependOn(b.getInstallStep());
    const example_step = b.step("example", "Build and run the demo program");
    example_step.dependOn(&run_example.step);

    // zig build bench [-- --out image.json --check-manifest m.json]: reading
    // and writing timed, on pictures made from a fixed seed and the test
    // pictures. Always optimised, the library with it: a debug build's
    // timings say nothing, so the bench gets its own optimised copy.
    const bench_optimize: std.lang.Optimize = if (optimize == .debug) .fast else optimize;
    const bench_lib = b.createModule(.{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = bench_optimize,
        .link_libc = target.result.os.tag != .freestanding,
    });
    bench_lib.addIncludePath(b.path(module_dir));
    useFoundation(b, bench_lib);
    bench_lib.addCSourceFile(.{ .file = b.path(module_dir ++ "/Implementation/fluxion_image.c"), .flags = &c_flags });
    const bench_mod = b.createModule(.{
        .root_source_file = b.path("Tools/Bench/bench.zig"),
        .target = target,
        .optimize = bench_optimize,
        .imports = &.{.{ .name = "fluxion_image", .module = bench_lib }},
    });
    const bench = b.addExecutable(.{ .name = "fluxion-image-bench", .root_module = bench_mod });
    const run_bench = b.addRunArtifact(bench);
    run_bench.addArg("--testdata");
    run_bench.addDirectoryArg(b.path("Data/UnitTests/Image"));
    run_bench.addPassthruArgs();
    b.step("bench", "Time reading and writing PNGs and JPEGs").dependOn(&run_bench.step);

    // zig build native: the C core alone, as a shared library (what C# and
    // any other language loads) and a static one, with its header. C only;
    // Zig is the compiler driver here and nothing of it is linked in.
    const static = b.addLibrary(.{ .name = "fluxion_image_static", .linkage = .static, .root_module = cModule(b, target, optimize, cFlags(b, optimize, c_debug, &.{"-ffreestanding"}), false) });
    const shared = b.addLibrary(.{ .name = "fluxion_image", .linkage = .dynamic, .root_module = cModule(b, target, optimize, cFlags(b, optimize, c_debug, &.{ "-DFX_IMAGE_SHARED", "-DFX_IMAGE_BUILD" }), true) });
    shared.installHeader(b.path(module_dir ++ "/fluxion_image.h"), "fluxion_image.h");
    shared.installHeader(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/fluxion_basics.h"), "fluxion_basics.h");
    const install_shared = b.addInstallArtifact(shared, .{});
    const install_static = b.addInstallArtifact(static, .{});
    const native_step = b.step("native", "Build the C core as a shared and a static library");
    native_step.dependOn(&install_shared.step);
    native_step.dependOn(&install_static.step);

    // zig build test-native: the C API from C, against the static library.
    const c_test_mod = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
    c_test_mod.addIncludePath(b.path(module_dir));
    useFoundation(b, c_test_mod);
    c_test_mod.addCSourceFile(.{ .file = b.path(tests_dir ++ "/native_c.c"), .flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" } });
    c_test_mod.linkLibrary(static);
    const c_tests = b.addExecutable(.{ .name = "fluxion-image-c-tests", .root_module = c_test_mod });
    const native_tests = b.step("test-native", "Run the C API tests");
    native_tests.dependOn(&b.addRunArtifact(c_tests).step);

    // zig build test-managed: the shared library, and the C# binding's tests
    // run against it (.NET 10).
    const dotnet = b.option([]const u8, "dotnet", "Path to the .NET SDK executable") orelse "dotnet";
    const managed = b.addSystemCommand(&.{ dotnet, "run", "--project" });
    managed.addFileArg(b.path(tests_dir ++ "/Fluxion.Image.Tests/Fluxion.Image.Tests.csproj"));
    managed.addArgs(&.{ "--configuration", "Release" });
    managed.addDirectoryArg2(.{ .relative = .{ .base = if (target.result.os.tag == .windows) .install_bin else .install_lib } }, .{ .prefix = "--property:FluxionImageNativeDir=" });
    managed.step.dependOn(&install_shared.step);
    b.step("test-managed", "Build the shared library and run the C# tests against it").dependOn(&managed.step);

    // zig build test-c3: the C3 module's tests, linked against the static
    // library. c3c is looked for on PATH unless -Dc3c says where.
    const c3c = b.option([]const u8, "c3c", "Path to the C3 compiler (c3c)") orelse "c3c";
    const c3 = b.addSystemCommand(&.{ c3c, "compile-test", "--test-quiet" });
    c3.addFileArg2(b.path(module_dir ++ "/C3/fluxion_image.c3"), .{ .make_absolute = true });
    c3.addFileArg2(b.path(tests_dir ++ "/image_test.c3"), .{ .make_absolute = true });
    // c3c links with the MSVC toolchain on Windows, whose stack probe is
    // __chkstk, not MinGW's ___chkstk_ms: there the library is built for it.
    const c3_static = if (target.result.os.tag == .windows and target.result.abi != .msvc) msvc: {
        var query = target.query;
        query.abi = .msvc;
        break :msvc b.addLibrary(.{ .name = "fluxion_image_static", .linkage = .static, .root_module = cModule(b, b.resolveTargetQuery(query), optimize, cFlags(b, optimize, c_debug, &.{"-ffreestanding"}), false) });
    } else static;
    c3.addArg("-l");
    c3.addFileArg2(c3_static.getEmittedBin(), .{ .make_absolute = true });
    c3.addArg("--obj-out");
    _ = c3.addOutputDirectoryArg2("c3-obj", .{ .make_absolute = true });
    c3.addArg("-o");
    _ = c3.addOutputFileArg2("fluxion-image-c3-tests", .{ .make_absolute = true });
    // c3c leaves a build/ directory wherever it runs; somewhere that is not
    // the source tree.
    const c3_scratch = b.addWriteFiles();
    _ = c3_scratch.add("README", "c3c working directory");
    c3.setCwd(c3_scratch.getDirectory());
    b.step("test-c3", "Build the static library and run the C3 module's tests against it").dependOn(&c3.step);

    // zig build docs -> zig-out/docs
    const docs_lib = b.addLibrary(.{
        .name = "fluxion-image",
        .root_module = mod,
    });
    const install_docs = b.addInstallDirectory(.{
        .source_dir = docs_lib.getEmittedDocs(),
        .install_dir = .prefix,
        .install_subdir = "docs",
    });
    const docs_step = b.step("docs", "Generate API documentation into zig-out/docs");
    docs_step.dependOn(&install_docs.step);
}

/// The C core's flags: optimised in a Debug build unless `c_debug`, and `extra`.
fn cFlags(b: *std.Build, optimize: std.lang.Optimize, c_debug: bool, extra: []const []const u8) []const []const u8 {
    const optimised: []const []const u8 = if (optimize == .debug and !c_debug) &c_optimised else &.{};
    return std.mem.concat(b.allocator, []const u8, &.{ &c_flags, optimised, extra }) catch @panic("out of memory");
}

/// The C core on its own: for a shared library, its API exported. The
/// static one is built without a C library: it takes nothing from one but
/// memcpy and memset, which the program it is linked into supplies, and a
/// consumer's C library settings (the Android NDK's libc file) do not reach
/// a dependency's own library, so with none to find there is none to miss.
/// It is compiled freestanding (-ffreestanding), so the SIMD headers do not
/// ask for stdlib.h for _mm_malloc, which it does not use.
fn cModule(b: *std.Build, target: std.Build.ResolvedTarget, optimize: std.lang.Optimize, flags: []const []const u8, shared: bool) *std.Build.Module {
    const m = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = shared and target.result.os.tag != .freestanding, .pic = true });
    m.addIncludePath(b.path(module_dir));
    useFoundation(b, m);
    m.addCSourceFile(.{
        .file = b.path(module_dir ++ "/Implementation/fluxion_image.c"),
        .flags = flags,
    });
    return m;
}

/// The Fluxion Foundation's headers: fluxion_basics.h, which the C header
/// includes, and fluxion_test.h, which the C tests do.
fn useFoundation(b: *std.Build, m: anytype) void {
    const foundation = b.dependency("fluxion_foundation", .{});
    m.addIncludePath(foundation.path("Code/Foundation/Basics"));
    m.addIncludePath(foundation.path("Code/Foundation/Testing"));
}

/// The oldest processor the library runs on, stated so that it does not depend
/// on the building computer's own: x86-64-v3 (AVX2 and FMA), as the games
/// compiled ahead of time are for. `-Dcpu` names another. A computer of another
/// kind builds for itself.
fn oldestProcessor(b: *std.Build) std.Target.Query {
    if (b.graph.host.result.cpu.arch != .x86_64) return .{};
    return .{ .cpu_model = .{ .explicit = &std.Target.x86.cpu.x86_64_v3 } };
}
