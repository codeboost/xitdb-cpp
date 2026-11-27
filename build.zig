const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    const xitdb = b.dependency("xitdb", .{}).module("xitdb");

    // xitdb plus the C ABI in src/capi.zig, as a single object file
    const obj = b.addObject(.{
        .name = "xitdb",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/capi.zig"),
            .target = target,
            .optimize = optimize,
            .link_libc = true,
            .pic = true,
            .imports = &.{.{ .name = "xitdb", .module = xitdb }},
        }),
    });
    // xitdb's wide integer math (such as its i65 indexes) compiles to calls
    // to compiler-rt helpers like __divti3. bundling zig's copy means the
    // object doesn't depend on which of them the C++ toolchain provides.
    obj.bundle_compiler_rt = true;

    // libxitdb.a, for linking with zig
    const lib = b.addLibrary(.{
        .name = "xitdb",
        .linkage = .static,
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libc = true,
        }),
    });
    lib.root_module.addObject(obj);
    lib.installHeader(b.path("include/xitdb.h"), "xitdb.h");
    lib.installHeader(b.path("include/xitdb.hpp"), "xitdb.hpp");
    b.installArtifact(lib);

    // for other build systems (see CMakeLists.txt). they get the object
    // rather than the archive, because some linkers (such as Apple's)
    // reject the archives that zig creates.
    const install_obj = b.step("install-obj", "Install only xitdb.o, for linking without zig");
    install_obj.dependOn(&b.addInstallFile(obj.getEmittedBin(), "lib/xitdb.o").step);

    // the example, compiled with zig's bundled clang
    const exe = b.addExecutable(.{
        .name = "xitdb-example",
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libcpp = true,
        }),
    });
    exe.root_module.addCSourceFiles(.{
        .files = &.{"main.cpp"},
        .flags = &.{ "-std=c++17", "-Wall", "-Wextra" },
    });
    exe.root_module.addIncludePath(b.path("include"));
    exe.root_module.linkLibrary(lib);
    b.installArtifact(exe);

    const run = b.addRunArtifact(exe);
    run.addPassthruArgs();
    const run_step = b.step("run", "Build and run the C++ example");
    run_step.dependOn(&run.step);

    const tests = b.addExecutable(.{
        .name = "xitdb-test",
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libcpp = true,
        }),
    });
    tests.root_module.addCSourceFiles(.{
        .files = &.{"test.cpp"},
        .flags = &.{ "-std=c++17", "-Wall", "-Wextra" },
    });
    tests.root_module.addIncludePath(b.path("include"));
    tests.root_module.linkLibrary(lib);

    const test_step = b.step("test", "Run the tests in test.cpp, and the examples");
    test_step.dependOn(&b.addRunArtifact(tests).step);

    // examples/NAME.cpp, each run by `zig build NAME`. `zig build examples`
    // installs them all, and `zig build test` runs them, to catch breakage.
    const examples_step = b.step("examples", "Build the programs in examples/");
    for ([_][]const u8{"ledger"}) |name| {
        const example = b.addExecutable(.{
            .name = name,
            .root_module = b.createModule(.{
                .target = target,
                .optimize = optimize,
                .link_libcpp = true,
            }),
        });
        example.root_module.addCSourceFiles(.{
            .files = &.{b.fmt("examples/{s}.cpp", .{name})},
            .flags = &.{ "-std=c++17", "-Wall", "-Wextra" },
        });
        example.root_module.addIncludePath(b.path("include"));
        example.root_module.linkLibrary(lib);
        examples_step.dependOn(&b.addInstallArtifact(example, .{}).step);

        const run_example = b.addRunArtifact(example);
        b.step(name, b.fmt("Build and run examples/{s}.cpp", .{name})).dependOn(&run_example.step);

        const test_example = b.addRunArtifact(example);
        test_example.expectExitCode(0);
        test_step.dependOn(&test_example.step);
    }
}
