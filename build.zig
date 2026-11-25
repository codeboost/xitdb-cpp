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

    const test_step = b.step("test", "Run the tests of the C++ bindings and of the examples");
    test_step.dependOn(&b.addRunArtifact(tests).step);

    // examples/snap. everything but its main() goes in a library, which its
    // tests link against too.
    const snap_flags = &.{ "-std=c++20", "-Wall", "-Wextra" };
    const snap_core = b.addLibrary(.{
        .name = "snap-core",
        .linkage = .static,
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libcpp = true,
        }),
    });
    snap_core.root_module.addCSourceFiles(.{
        .root = b.path("examples/snap/src"),
        .files = &.{ "tree.cpp", "store.cpp", "cli.cpp" },
        .flags = snap_flags,
    });
    snap_core.root_module.addIncludePath(b.path("include"));

    const snap = b.addExecutable(.{
        .name = "snap",
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libcpp = true,
        }),
    });
    snap.root_module.addCSourceFiles(.{
        .files = &.{"examples/snap/src/main.cpp"},
        .flags = snap_flags,
    });
    snap.root_module.linkLibrary(snap_core);
    snap.root_module.linkLibrary(lib);
    b.installArtifact(snap);

    const run_snap = b.addRunArtifact(snap);
    run_snap.addPassthruArgs();
    const snap_step = b.step("snap", "Build and run examples/snap, as in `zig build snap -- take .`");
    snap_step.dependOn(&run_snap.step);

    const snap_tests = b.addExecutable(.{
        .name = "snap-test",
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libcpp = true,
        }),
    });
    snap_tests.root_module.addCSourceFiles(.{
        .files = &.{"examples/snap/test/snap_test.cpp"},
        .flags = snap_flags,
    });
    snap_tests.root_module.addIncludePath(b.path("examples/snap/src"));
    snap_tests.root_module.addIncludePath(b.path("include"));
    snap_tests.root_module.linkLibrary(snap_core);
    snap_tests.root_module.linkLibrary(lib);
    test_step.dependOn(&b.addRunArtifact(snap_tests).step);
}
