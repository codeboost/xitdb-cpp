//! C ABI for xitdb. this is the only zig code in the bindings: it exposes
//! the low level cursor/path api through plain C structs and functions.
//! the high level data structures (HashMap, ArrayList, ...) are rebuilt on
//! top of it in include/xitdb.hpp, the same way lib.zig builds them on top
//! of `readPath` and `writePath`.
//!
//! keep the declarations here in sync with include/xitdb.h.

const std = @import("std");
const xitdb = @import("xitdb");

// the hash size must be known at compile time, so the bindings fix it at
// 160 bits (enough for SHA-1, which `xitdb_sha1` provides).
pub const HashInt = u160;
pub const HASH_SIZE = @divExact(@bitSizeOf(HashInt), 8);

const MAX_PATH_PARTS = 16;
const STREAM_BUFFER_SIZE = 4096;

const allocator = std.heap.c_allocator;

fn DB(comptime kind: xitdb.DatabaseKind) type {
    return xitdb.Database(kind, HashInt);
}

// C structs

pub const Slot = extern struct {
    value: u64,
    tag: u8,
    full: u8,
};

pub const Cursor = extern struct {
    db: ?*Handle,
    slot: Slot,
    position: u64,
    frozen_at: u64,
    has_position: u8,
    writable: u8,
    transaction_id: u64,
};

pub const Hash = extern struct {
    bytes: [HASH_SIZE]u8,
};

const DataKind = enum(c_int) {
    none,
    slot,
    uint,
    int,
    float,
    bytes,
};

pub const Data = extern struct {
    kind: c_int,
    slot: Slot,
    uint_value: u64,
    int_value: i64,
    float_value: f64,
    bytes: ?[*]const u8,
    bytes_len: usize,
    format_tag: [2]u8,
    has_format_tag: u8,
};

const PartKind = enum(c_int) {
    array_list_init,
    array_list_get,
    array_list_append,
    array_list_slice,
    linked_array_list_init,
    linked_array_list_get,
    linked_array_list_append,
    linked_array_list_slice,
    linked_array_list_concat,
    linked_array_list_insert,
    linked_array_list_remove,
    hash_map_init,
    hash_map_get,
    hash_map_remove,
    sorted_map_init,
    sorted_map_get,
    sorted_map_get_index,
    sorted_map_remove,
    write,
    ctx,
};

const Target = enum(c_int) {
    value,
    key,
    kv_pair,
};

pub const Callback = *const fn (cursor: *Cursor, userdata: ?*anyopaque) callconv(.c) c_int;

pub const PathPart = extern struct {
    kind: c_int,
    target: c_int,
    index: i64,
    offset: u64,
    size: u64,
    counted: u8,
    set: u8,
    hash: Hash,
    key: ?[*]const u8,
    key_len: usize,
    list: Slot,
    data: Data,
    callback: ?Callback,
    userdata: ?*anyopaque,
};

const LockKind = enum(u8) {
    none,
    shared,
    exclusive,
};

pub const FileOptions = extern struct {
    read_only: u8,
    truncate: u8,
    buffered: u8,
    fsync: u8,
    lock: u8,
    lock_nonblocking: u8,
    hash_id: [4]u8,
    buffer_max_size: u64,
};

const default_file_options: FileOptions = .{
    .read_only = 0,
    .truncate = 0,
    .buffered = 1,
    .fsync = 1,
    .lock = @backingInt(LockKind.exclusive),
    .lock_nonblocking = 0,
    .hash_id = "sha1".*,
    .buffer_max_size = 0,
};

pub const ReplicaStateInfo = extern struct {
    committed_size: u64,
    checksum: u64,
};

pub const Sink = *const fn (bytes: [*]const u8, len: usize, userdata: ?*anyopaque) callconv(.c) c_int;
pub const Source = *const fn (buffer: [*]u8, capacity: usize, out_len: *usize, userdata: ?*anyopaque) callconv(.c) c_int;

pub const HeaderInfo = extern struct {
    file_id: u64,
    hash_id: [4]u8,
    hash_size: u16,
    version: u16,
};

// handles

pub const Handle = struct {
    // each database gets its own Io so that separate instances can be
    // used from separate threads. `init_single_threaded` spawns nothing
    // and installs no signal handlers in the host process.
    threaded: std.Io.Threaded,
    file: ?std.Io.File,
    buffer: std.Io.Writer.Allocating,
    read_only: bool,
    transaction_id: u64 = 0,
    callback_depth: usize = 0,
    unfinished_writers: usize = 0,
    db: union(xitdb.DatabaseKind) {
        memory: DB(.memory),
        file: DB(.file),
        buffered_file: DB(.buffered_file),
    },

    fn create() !*Handle {
        const handle = try allocator.create(Handle);
        handle.* = .{
            .threaded = .init_single_threaded,
            .file = null,
            .buffer = .init(allocator),
            .read_only = false,
            .db = undefined,
        };
        return handle;
    }

    fn destroy(handle: *Handle) void {
        if (handle.file) |file| file.close(handle.threaded.io());
        handle.buffer.deinit();
        handle.threaded.deinit();
        allocator.destroy(handle);
    }

    fn openFile(handle: *Handle, path: [*:0]const u8, opts: FileOptions) !void {
        const io = handle.threaded.io();
        const lock: std.Io.File.Lock = switch (std.enums.fromInt(LockKind, opts.lock) orelse return error.InvalidLockKind) {
            .none => .none,
            .shared => .shared,
            .exclusive => .exclusive,
        };
        handle.read_only = opts.read_only != 0;
        handle.file = if (handle.read_only)
            try std.Io.Dir.cwd().openFile(io, std.mem.span(path), .{
                .mode = .read_only,
                .lock = lock,
                .lock_nonblocking = opts.lock_nonblocking != 0,
            })
        else
            try std.Io.Dir.cwd().createFile(io, std.mem.span(path), .{
                .read = true,
                .truncate = opts.truncate != 0,
                .lock = lock,
                .lock_nonblocking = opts.lock_nonblocking != 0,
            });
    }

    fn bufferedFileOpts(handle: *Handle, opts: FileOptions) xitdb.InitOptsBufferedFile {
        var init_opts: xitdb.InitOptsBufferedFile = .{
            .fsync = opts.fsync != 0,
            .file = handle.file.?,
            .buffer = &handle.buffer,
            .hash_id = hashId(opts),
        };
        if (opts.buffer_max_size != 0) init_opts.max_size = opts.buffer_max_size;
        return init_opts;
    }
};

fn hashId(opts: FileOptions) ?xitdb.HashId {
    if (std.mem.allEqual(u8, &opts.hash_id, 0)) return null;
    return .fromBytes(&opts.hash_id);
}

fn ReaderState(comptime kind: xitdb.DatabaseKind) type {
    return struct {
        cursor: DB(kind).Cursor(.read_only),
        reader: DB(kind).Cursor(.read_only).Reader,
        buffer: [STREAM_BUFFER_SIZE]u8,
    };
}

pub const Reader = union(xitdb.DatabaseKind) {
    memory: ReaderState(.memory),
    file: ReaderState(.file),
    buffered_file: ReaderState(.buffered_file),
};

fn WriterState(comptime kind: xitdb.DatabaseKind) type {
    return struct {
        handle: *Handle,
        cursor: DB(kind).Cursor(.read_write),
        writer: DB(kind).Cursor(.read_write).Writer,
        transaction_id: u64,
        finished: bool = false,
        buffer: [STREAM_BUFFER_SIZE]u8,
    };
}

pub const Writer = union(xitdb.DatabaseKind) {
    memory: WriterState(.memory),
    file: WriterState(.file),
    buffered_file: WriterState(.buffered_file),
};

// Keep two levels with the handle. Only deeper trees need another allocation.
fn IteratorStack(comptime T: type, comptime max_depth: usize) type {
    return struct {
        const Self = @This();
        local: [2]T = undefined,
        local_len: usize = 0,
        heap: std.ArrayList(T) = .empty,

        pub fn init(len: usize) !Self {
            std.debug.assert(len == 0);
            return .{};
        }

        pub fn deinit(self: *Self) void {
            self.heap.deinit(allocator);
        }

        pub fn slice(self: *Self) []T {
            return if (self.heap.capacity == 0) self.local[0..self.local_len] else self.heap.items;
        }

        pub fn append(self: *Self, level: T) !void {
            if (self.slice().len == max_depth) return error.Overflow;
            if (self.heap.capacity == 0) {
                if (self.local_len < self.local.len) {
                    self.local[self.local_len] = level;
                    self.local_len += 1;
                    return;
                }
                try self.heap.ensureTotalCapacity(allocator, self.local_len + 1);
                self.heap.appendSliceAssumeCapacity(self.local[0..self.local_len]);
            }
            try self.heap.append(allocator, level);
        }

        pub fn pop(self: *Self) ?T {
            if (self.heap.capacity != 0) return self.heap.pop();
            if (self.local_len == 0) return null;
            self.local_len -= 1;
            return self.local[self.local_len];
        }
    };
}

fn BindingIter(comptime kind: xitdb.DatabaseKind) type {
    return DB(kind).IteratorWithStack(.read_only, IteratorStack);
}

pub const Iter = struct {
    handle: *Handle,
    state: union(xitdb.DatabaseKind) {
        memory: BindingIter(.memory),
        file: BindingIter(.file),
        buffered_file: BindingIter(.buffered_file),
    },
};

// errors

threadlocal var last_error_name: [*:0]const u8 = "";

fn check(result: anyerror!void) c_int {
    result catch |err| {
        last_error_name = @errorName(err).ptr;
        return @intFromError(err);
    };
    return 0;
}

// conversions

fn toSlot(slot: Slot) !xitdb.Slot {
    return .{
        .value = slot.value,
        .tag = std.enums.fromInt(xitdb.Tag, slot.tag) orelse return error.InvalidEnumTag,
        .full = slot.full != 0,
    };
}

fn fromSlot(slot: xitdb.Slot) Slot {
    return .{
        .value = slot.value,
        .tag = @backingInt(slot.tag),
        .full = @intFromBool(slot.full),
    };
}

fn toSlotPointer(cursor: Cursor) !xitdb.SlotPointer {
    return .{
        .position = if (cursor.has_position != 0) cursor.position else null,
        .slot = try toSlot(cursor.slot),
    };
}

/// `zig_cursor` is a read-only or read-write `DB(kind).Cursor`
fn fromZigCursor(handle: *Handle, zig_cursor: anytype, writable: bool) Cursor {
    const slot_ptr = zig_cursor.slot_ptr;
    return .{
        .db = handle,
        .slot = fromSlot(slot_ptr.slot),
        .position = slot_ptr.position orelse 0,
        .frozen_at = zig_cursor.frozen_at,
        .has_position = @intFromBool(slot_ptr.position != null),
        .writable = @intFromBool(writable),
        .transaction_id = if (writable) handle.transaction_id else 0,
    };
}

fn toHashInt(hash: Hash) HashInt {
    return std.mem.readInt(HashInt, &hash.bytes, .big);
}

fn fromHashInt(hash: HashInt) Hash {
    var out: Hash = undefined;
    std.mem.writeInt(HashInt, &out.bytes, hash, .big);
    return out;
}

fn toBytes(ptr: ?[*]const u8, len: usize) ![]const u8 {
    if (len == 0) return &.{};
    return (ptr orelse return error.NullPointer)[0..len];
}

fn toData(comptime kind: xitdb.DatabaseKind, data: Data) !DB(kind).WriteableData {
    return switch (std.enums.fromInt(DataKind, data.kind) orelse return error.InvalidDataKind) {
        .none => .{ .slot = null },
        .slot => .{ .slot = try toSlot(data.slot) },
        .uint => .{ .uint = data.uint_value },
        .int => .{ .int = data.int_value },
        .float => .{ .float = data.float_value },
        .bytes => if (data.has_format_tag != 0)
            .{ .bytes_object = .{ .value = try toBytes(data.bytes, data.bytes_len), .format_tag = data.format_tag } }
        else
            .{ .bytes = try toBytes(data.bytes, data.bytes_len) },
    };
}

/// runs the C callback given in a `ctx` path part. this is how a
/// transaction's body is executed (see `ArrayList.appendContext`).
fn CallbackCtx(comptime kind: xitdb.DatabaseKind) type {
    return struct {
        handle: *Handle,
        callback: Callback,
        userdata: ?*anyopaque,

        pub fn run(self: @This(), cursor: *DB(kind).Cursor(.read_write)) !void {
            self.handle.callback_depth += 1;
            defer self.handle.callback_depth -= 1;
            var c_cursor = fromZigCursor(self.handle, cursor.*, true);
            if (self.callback(&c_cursor, self.userdata) != 0) return error.CallbackFailed;
            if (self.handle.callback_depth == 1 and self.handle.unfinished_writers != 0)
                return error.UnfinishedWriter;
            if (c_cursor.db != self.handle or c_cursor.writable == 0) return error.WriteNotAllowed;
            if (c_cursor.transaction_id != self.handle.transaction_id) return error.ExpectedTxStart;
            // the callback may have written to the cursor itself, or frozen it
            cursor.slot_ptr = try toSlotPointer(c_cursor);
            cursor.frozen_at = c_cursor.frozen_at;
        }
    };
}

fn Path(comptime kind: xitdb.DatabaseKind) type {
    return DB(kind).PathPart(CallbackCtx(kind));
}

fn toPathPart(comptime kind: xitdb.DatabaseKind, handle: *Handle, part: PathPart) !Path(kind) {
    const target = std.enums.fromInt(Target, part.target) orelse return error.InvalidTarget;
    return switch (std.enums.fromInt(PartKind, part.kind) orelse return error.InvalidPathPart) {
        .array_list_init => .array_list_init,
        .array_list_get => .{ .array_list_get = part.index },
        .array_list_append => .array_list_append,
        .array_list_slice => .{ .array_list_slice = .{ .size = part.size } },
        .linked_array_list_init => .linked_array_list_init,
        .linked_array_list_get => .{ .linked_array_list_get = part.index },
        .linked_array_list_append => .linked_array_list_append,
        .linked_array_list_slice => .{ .linked_array_list_slice = .{ .offset = part.offset, .size = part.size } },
        .linked_array_list_concat => .{ .linked_array_list_concat = .{ .list = try toSlot(part.list) } },
        .linked_array_list_insert => .{ .linked_array_list_insert = part.index },
        .linked_array_list_remove => .{ .linked_array_list_remove = part.index },
        .hash_map_init => .{ .hash_map_init = .{ .counted = part.counted != 0, .set = part.set != 0 } },
        .hash_map_get => .{ .hash_map_get = switch (target) {
            .value => .{ .value = toHashInt(part.hash) },
            .key => .{ .key = toHashInt(part.hash) },
            .kv_pair => .{ .kv_pair = toHashInt(part.hash) },
        } },
        .hash_map_remove => .{ .hash_map_remove = toHashInt(part.hash) },
        .sorted_map_init => .{ .sorted_map_init = .{ .set = part.set != 0 } },
        .sorted_map_get => .{ .sorted_map_get = switch (target) {
            .value => .{ .value = try toBytes(part.key, part.key_len) },
            .key => .{ .key = try toBytes(part.key, part.key_len) },
            .kv_pair => .{ .kv_pair = try toBytes(part.key, part.key_len) },
        } },
        .sorted_map_get_index => .{ .sorted_map_get_index = part.index },
        .sorted_map_remove => .{ .sorted_map_remove = try toBytes(part.key, part.key_len) },
        .write => .{ .write = try toData(kind, part.data) },
        .ctx => .{ .ctx = .{
            .handle = handle,
            .callback = part.callback orelse return error.NullPointer,
            .userdata = part.userdata,
        } },
    };
}

fn toPath(comptime kind: xitdb.DatabaseKind, handle: *Handle, parts: ?[*]const PathPart, len: usize, buffer: *[MAX_PATH_PARTS]Path(kind)) ![]const Path(kind) {
    if (len > MAX_PATH_PARTS) return error.PathTooLong;
    if (len == 0) return buffer[0..0];
    const c_parts = (parts orelse return error.NullPointer)[0..len];
    for (c_parts, buffer[0..len]) |c_part, *part| {
        part.* = try toPathPart(kind, handle, c_part);
    }
    return buffer[0..len];
}

fn readCursor(comptime kind: xitdb.DatabaseKind, db: *DB(kind), cursor: Cursor) !DB(kind).Cursor(.read_only) {
    return .{ .slot_ptr = try toSlotPointer(cursor), .db = db, .frozen_at = cursor.frozen_at };
}

// A root cursor follows new commits. Pin one commit before inspecting its
// type and using it to dispatch a second operation.
fn snapshot(comptime kind: xitdb.DatabaseKind, db: *DB(kind), cursor: Cursor) !DB(kind).Cursor(.read_only) {
    const current = try readCursor(kind, db, cursor);
    return try current.readPath(void, &.{}) orelse .{ .db = db, .slot_ptr = .{ .position = null, .slot = .{} } };
}

fn writeCursor(comptime kind: xitdb.DatabaseKind, db: *DB(kind), cursor: Cursor) !DB(kind).Cursor(.read_write) {
    if (cursor.writable == 0) return error.WriteNotAllowed;
    if (cursor.transaction_id != 0 and
        (db.tx_start == null or cursor.transaction_id != cursor.db.?.transaction_id))
        return error.ExpectedTxStart;
    return .{ .slot_ptr = try toSlotPointer(cursor), .db = db, .frozen_at = cursor.frozen_at };
}

// database

fn openFile(path: [*:0]const u8, opts_maybe: ?*const FileOptions) !*Handle {
    const opts = if (opts_maybe) |opts| opts.* else default_file_options;

    const handle = try Handle.create();
    errdefer handle.destroy();
    try handle.openFile(path, opts);

    if (opts.buffered != 0) {
        handle.db = .{ .buffered_file = try DB(.buffered_file).init(handle.threaded.io(), handle.bufferedFileOpts(opts)) };
    } else {
        handle.db = .{ .file = try DB(.file).init(handle.threaded.io(), .{
            .fsync = opts.fsync != 0,
            .file = handle.file.?,
            .hash_id = hashId(opts),
        }) };
    }
    return handle;
}

fn openMemory(bytes: ?[*]const u8, len: usize, hash_id: ?*const [4]u8) !*Handle {
    const handle = try Handle.create();
    errdefer handle.destroy();
    try handle.buffer.writer.writeAll(try toBytes(bytes, len));
    handle.db = .{ .memory = try DB(.memory).init(handle.threaded.io(), .{
        .buffer = &handle.buffer,
        .hash_id = if (hash_id) |id| .fromBytes(id) else .fromBytes("sha1"),
    }) };
    return handle;
}

fn compact(source: *Handle, path: [*:0]const u8, opts_maybe: ?*const FileOptions) !*Handle {
    var opts = if (opts_maybe) |opts| opts.* else default_file_options;
    // the target is always rebuilt from scratch
    opts.read_only = 0;
    opts.truncate = 1;

    const target = try Handle.create();
    errdefer target.destroy();
    try target.openFile(path, opts);

    var offset_map = std.AutoHashMap(u64, u64).init(allocator);
    defer offset_map.deinit();

    var target_opts = target.bufferedFileOpts(opts);
    // keep the source's hash id unless one was explicitly requested
    if (opts_maybe == null) target_opts.hash_id = null;

    switch (source.db) {
        inline else => |*db| {
            target.db = .{ .buffered_file = try db.compact(.buffered_file, target_opts, &offset_map) };
        },
    }
    // upstream builds the target with the source's Io, which lives in the
    // source handle and is freed when it is closed. the target must use its
    // own so that it can outlive the source.
    const io = target.threaded.io();
    target.db.buffered_file.io = io;
    target.db.buffered_file.core.file.io = io;
    return target;
}

export fn xitdb_file_options_default() FileOptions {
    return default_file_options;
}

export fn xitdb_open_file(path: [*:0]const u8, opts: ?*const FileOptions, out: *?*Handle) c_int {
    out.* = openFile(path, opts) catch |err| return check(err);
    return 0;
}

export fn xitdb_open_memory(bytes: ?[*]const u8, len: usize, hash_id: ?*const [4]u8, out: *?*Handle) c_int {
    out.* = openMemory(bytes, len, hash_id) catch |err| return check(err);
    return 0;
}

export fn xitdb_close(handle: ?*Handle) void {
    if (handle) |h| h.destroy();
}

export fn xitdb_compact(handle: *Handle, path: [*:0]const u8, opts: ?*const FileOptions, out: *?*Handle) c_int {
    out.* = compact(handle, path, opts) catch |err| return check(err);
    return 0;
}

export fn xitdb_root_cursor(handle: *Handle, out: *Cursor) void {
    switch (handle.db) {
        inline else => |*db| out.* = fromZigCursor(handle, db.rootCursor(), !handle.read_only),
    }
    out.transaction_id = 0;
}

export fn xitdb_freeze(handle: *Handle) c_int {
    switch (handle.db) {
        inline else => |*db| return check(db.freeze()),
    }
}

export fn xitdb_header(handle: *Handle, out: *HeaderInfo) void {
    switch (handle.db) {
        inline else => |*db| out.* = .{
            .file_id = db.header.file_id,
            .hash_id = db.header.hash_id.toBytes(),
            .hash_size = db.header.hash_size,
            .version = db.header.version,
        },
    }
}

// replication

/// a writer that hands everything written to it to a C callback
const SinkWriter = struct {
    sink: Sink,
    userdata: ?*anyopaque,
    interface: std.Io.Writer,

    fn send(self: *SinkWriter, bytes: []const u8) std.Io.Writer.Error!void {
        if (bytes.len == 0) return;
        if (self.sink(bytes.ptr, bytes.len, self.userdata) != 0) return error.WriteFailed;
    }

    fn drain(w: *std.Io.Writer, data: []const []const u8, splat: usize) std.Io.Writer.Error!usize {
        const self: *SinkWriter = @alignCast(@fieldParentPtr("interface", w));
        try self.send(w.buffered());
        w.end = 0;
        var n: usize = 0;
        for (data[0 .. data.len - 1]) |bytes| {
            try self.send(bytes);
            n += bytes.len;
        }
        const pattern = data[data.len - 1];
        for (0..splat) |_| {
            try self.send(pattern);
            n += pattern.len;
        }
        return n;
    }
};

/// a reader that gets its bytes from a C callback
/// a reader that gets its bytes from a C callback. it never asks for more
/// than `remaining` bytes, so the source can be a stream that carries more
/// than the replicated bytes.
const SourceReader = struct {
    source: Source,
    userdata: ?*anyopaque,
    remaining: u64,
    interface: std.Io.Reader,

    fn stream(r: *std.Io.Reader, w: *std.Io.Writer, limit: std.Io.Limit) std.Io.Reader.StreamError!usize {
        const self: *SourceReader = @alignCast(@fieldParentPtr("interface", r));
        if (self.remaining == 0) return error.EndOfStream;
        const dest = limit.min(.limited64(self.remaining)).slice(try w.writableSliceGreedy(1));
        var len: usize = 0;
        if (self.source(dest.ptr, dest.len, &len, self.userdata) != 0) return error.ReadFailed;
        if (len > dest.len) return error.ReadFailed;
        if (len == 0) return error.EndOfStream;
        self.remaining -= len;
        w.advance(len);
        return len;
    }
};

export fn xitdb_replica_state(handle: *Handle, out: *ReplicaStateInfo) c_int {
    switch (handle.db) {
        inline else => |*db| {
            const state = db.replicaState() catch |err| return check(err);
            out.* = .{ .committed_size = state.committed_size, .checksum = state.checksum };
            return 0;
        },
    }
}

export fn xitdb_replication_start(handle: *Handle, state: *const ReplicaStateInfo, out: *u64) c_int {
    switch (handle.db) {
        inline else => |*db| {
            out.* = db.replicationStart(.{ .committed_size = state.committed_size, .checksum = state.checksum }) catch |err| return check(err);
            return 0;
        },
    }
}

export fn xitdb_committed_size(handle: *Handle, out: *u64) c_int {
    switch (handle.db) {
        inline else => |*db| {
            out.* = db.committedSize() catch |err| return check(err);
            return 0;
        },
    }
}

fn readCommitted(handle: *Handle, start: u64, end: u64, sink: Sink, userdata: ?*anyopaque) !void {
    var buffer: [STREAM_BUFFER_SIZE]u8 = undefined;
    var writer: SinkWriter = .{
        .sink = sink,
        .userdata = userdata,
        .interface = .{ .vtable = &.{ .drain = SinkWriter.drain }, .buffer = &buffer },
    };
    switch (handle.db) {
        inline else => |*db| try db.readCommitted(start, end, &writer.interface),
    }
    try writer.interface.flush();
}

export fn xitdb_read_committed(handle: *Handle, start: u64, end: u64, sink: Sink, userdata: ?*anyopaque) c_int {
    return check(readCommitted(handle, start, end, sink, userdata));
}

fn applyReplicated(handle: *Handle, start: u64, len: u64, source: Source, userdata: ?*anyopaque) !void {
    // upstream updates the in-memory header before the write to the file
    // fails, which would leave a read-only instance unable to read
    if (handle.read_only) return error.WriteNotAllowed;
    var buffer: [STREAM_BUFFER_SIZE]u8 = undefined;
    var reader: SourceReader = .{
        .source = source,
        .userdata = userdata,
        .remaining = len,
        .interface = .{ .vtable = &.{ .stream = SourceReader.stream }, .buffer = &buffer, .seek = 0, .end = 0 },
    };
    switch (handle.db) {
        inline else => |*db| try db.applyReplicated(start, &reader.interface, len),
    }
}

export fn xitdb_apply_replicated(handle: *Handle, start: u64, len: u64, source: Source, userdata: ?*anyopaque) c_int {
    return check(applyReplicated(handle, start, len, source, userdata));
}

/// the contents of an in-memory database. the pointer is invalidated by
/// the next write.
export fn xitdb_memory_bytes(handle: *Handle, out_ptr: *?[*]const u8, out_len: *usize) c_int {
    switch (handle.db) {
        .memory => {
            const written = handle.buffer.written();
            out_ptr.* = written.ptr;
            out_len.* = written.len;
            return 0;
        },
        else => return check(error.NotAMemoryDatabase),
    }
}

// cursor

fn readPath(cursor: Cursor, parts: ?[*]const PathPart, len: usize, out: *Cursor, found: *u8) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| {
            var buffer: [MAX_PATH_PARTS]Path(kind) = undefined;
            const path = try toPath(kind, handle, parts, len, &buffer);
            const zig_cursor = try readCursor(kind, db, cursor);
            if (try zig_cursor.readPath(CallbackCtx(kind), path)) |next| {
                out.* = fromZigCursor(handle, next, false);
                found.* = 1;
            } else {
                found.* = 0;
            }
        },
    }
}

fn writePath(cursor: Cursor, parts: ?[*]const PathPart, len: usize, out: *Cursor) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| {
            var buffer: [MAX_PATH_PARTS]Path(kind) = undefined;
            const path = try toPath(kind, handle, parts, len, &buffer);
            const zig_cursor = try writeCursor(kind, db, cursor);
            const root = cursor.transaction_id == 0;
            if (root and db.tx_start == null) {
                handle.transaction_id = try std.math.add(u64, handle.transaction_id, 1);
                handle.unfinished_writers = 0;
            }
            const next = try zig_cursor.writePath(CallbackCtx(kind), path);
            out.* = fromZigCursor(handle, next, true);
            if (root and next.slot_ptr.position == cursor.position) out.transaction_id = 0;
        },
    }
}

fn freezeCursor(cursor: *Cursor) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| {
            var zig_cursor = try writeCursor(kind, db, cursor.*);
            try zig_cursor.freeze();
            cursor.frozen_at = zig_cursor.frozen_at;
        },
    }
}

fn cursorSlot(cursor: Cursor, out: *Slot) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| out.* = fromSlot(try (try readCursor(kind, db, cursor)).slot()),
    }
}

fn count(cursor: Cursor, out: *u64) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| out.* = try (try readCursor(kind, db, cursor)).count(),
    }
}

fn readBytes(cursor: Cursor, buffer: ?[*]u8, capacity: usize, out_len: *usize, format_tag: *[2]u8, has_format_tag: *u8) !void {
    const handle = cursor.db orelse return error.NullPointer;
    const dest: []u8 = if (capacity == 0) &.{} else (buffer orelse return error.NullPointer)[0..capacity];
    switch (handle.db) {
        inline else => |*db, kind| {
            const zig_cursor = try snapshot(kind, db, cursor);
            // an unset value reads as an empty byte array
            if (zig_cursor.slot_ptr.slot.tag == .none) {
                out_len.* = 0;
                has_format_tag.* = 0;
                return;
            }
            const bytes = try zig_cursor.readBytesObject(dest);
            out_len.* = bytes.value.len;
            has_format_tag.* = @intFromBool(bytes.format_tag != null);
            if (bytes.format_tag) |tag| format_tag.* = tag;
        },
    }
}

fn readKeyValuePair(cursor: Cursor, key: *Cursor, value: *Cursor, hash: *Hash) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| {
            const kv_pair = try (try readCursor(kind, db, cursor)).readKeyValuePair();
            key.* = fromZigCursor(handle, kv_pair.key_cursor, false);
            value.* = fromZigCursor(handle, kv_pair.value_cursor, false);
            hash.* = fromHashInt(kv_pair.hash);
        },
    }
}

fn sortedRank(cursor: Cursor, key: []const u8, out: *u64) !void {
    const handle = cursor.db orelse return error.NullPointer;
    switch (handle.db) {
        inline else => |*db, kind| {
            const map = try DB(kind).SortedMap(.read_only).init(try readCursor(kind, db, cursor));
            out.* = try map.rank(key);
        },
    }
}

export fn xitdb_cursor_is_idle_root(cursor: *const Cursor) u8 {
    const handle = cursor.db orelse return 0;
    if (cursor.transaction_id != 0 or cursor.writable == 0) return 0;
    return switch (handle.db) {
        inline else => |*db| @intFromBool(db.tx_start == null),
    };
}

export fn xitdb_cursor_read_path(cursor: *const Cursor, parts: ?[*]const PathPart, len: usize, out: *Cursor, found: *u8) c_int {
    return check(readPath(cursor.*, parts, len, out, found));
}

export fn xitdb_cursor_write_path(cursor: *const Cursor, parts: ?[*]const PathPart, len: usize, out: *Cursor) c_int {
    return check(writePath(cursor.*, parts, len, out));
}

/// makes writes through this cursor, and through cursors made from it
/// afterward, copy what the transaction wrote so far instead of changing it
/// in place. other cursors keep writing in place.
export fn xitdb_cursor_freeze(cursor: *Cursor) c_int {
    return check(freezeCursor(cursor));
}

/// the slot the cursor points at. a root cursor only holds a snapshot of
/// the root slot, so this reads the latest one.
export fn xitdb_cursor_slot(cursor: *const Cursor, out: *Slot) c_int {
    return check(cursorSlot(cursor.*, out));
}

export fn xitdb_cursor_count(cursor: *const Cursor, out: *u64) c_int {
    return check(count(cursor.*, out));
}

export fn xitdb_cursor_read_bytes(cursor: *const Cursor, buffer: ?[*]u8, capacity: usize, out_len: *usize, format_tag: *[2]u8, has_format_tag: *u8) c_int {
    return check(readBytes(cursor.*, buffer, capacity, out_len, format_tag, has_format_tag));
}

export fn xitdb_cursor_read_key_value_pair(cursor: *const Cursor, key: *Cursor, value: *Cursor, hash: *Hash) c_int {
    return check(readKeyValuePair(cursor.*, key, value, hash));
}

/// the number of keys in a sorted map or sorted set that are less than `key`
export fn xitdb_cursor_sorted_rank(cursor: *const Cursor, key: ?[*]const u8, key_len: usize, out: *u64) c_int {
    const slice = toBytes(key, key_len) catch |err| return check(err);
    return check(sortedRank(cursor.*, slice, out));
}

// reader

fn readerOpen(cursor: Cursor) !*Reader {
    const handle = cursor.db orelse return error.NullPointer;
    const reader = try allocator.create(Reader);
    errdefer allocator.destroy(reader);
    switch (handle.db) {
        inline else => |*db, kind| {
            reader.* = @unionInit(Reader, @tagName(kind), .{
                .cursor = try readCursor(kind, db, cursor),
                .reader = undefined,
                .buffer = undefined,
            });
            // the reader points at the cursor, so both must stay at this address
            const state = &@field(reader, @tagName(kind));
            state.reader = try state.cursor.reader(&state.buffer);
        },
    }
    return reader;
}

export fn xitdb_reader_open(cursor: *const Cursor, out: *?*Reader) c_int {
    out.* = readerOpen(cursor.*) catch |err| return check(err);
    return 0;
}

/// reads up to `len` bytes. fewer are read only at the end of the byte array.
export fn xitdb_reader_read(reader: *Reader, buffer: [*]u8, len: usize, out_len: *usize) c_int {
    switch (reader.*) {
        inline else => |*state| {
            out_len.* = state.reader.interface.readSliceShort(buffer[0..len]) catch |err| return check(err);
            return 0;
        },
    }
}

export fn xitdb_reader_seek(reader: *Reader, offset: u64) c_int {
    switch (reader.*) {
        inline else => |*state| return check(state.reader.seekTo(offset)),
    }
}

export fn xitdb_reader_size(reader: *Reader) u64 {
    switch (reader.*) {
        inline else => |*state| return state.reader.size,
    }
}

export fn xitdb_reader_close(reader: ?*Reader) void {
    if (reader) |r| allocator.destroy(r);
}

// writer

fn writerOpen(cursor: Cursor) !*Writer {
    const handle = cursor.db orelse return error.NullPointer;
    const writer = try allocator.create(Writer);
    errdefer allocator.destroy(writer);
    switch (handle.db) {
        inline else => |*db, kind| {
            writer.* = @unionInit(Writer, @tagName(kind), .{
                .handle = handle,
                .cursor = try writeCursor(kind, db, cursor),
                .writer = undefined,
                .transaction_id = cursor.transaction_id,
                .buffer = undefined,
            });
            // the writer points at the cursor, so both must stay at this address
            const state = &@field(writer, @tagName(kind));
            state.writer = try state.cursor.writer(&state.buffer);
        },
    }
    handle.unfinished_writers += 1;
    return writer;
}

export fn xitdb_writer_open(cursor: *const Cursor, out: *?*Writer) c_int {
    out.* = writerOpen(cursor.*) catch |err| return check(err);
    return 0;
}

fn checkWriter(state: anytype) !void {
    if (state.finished) return error.WriterFinished;
    if (state.cursor.db.tx_start == null or state.transaction_id != state.handle.transaction_id)
        return error.ExpectedTxStart;
}

export fn xitdb_writer_write(writer: *Writer, bytes: ?[*]const u8, len: usize) c_int {
    switch (writer.*) {
        inline else => |*state| {
            checkWriter(state) catch |err| return check(err);
            const slice = toBytes(bytes, len) catch |err| return check(err);
            return check(state.writer.interface.writeAll(slice));
        },
    }
}

export fn xitdb_writer_seek(writer: *Writer, offset: u64) c_int {
    switch (writer.*) {
        inline else => |*state| {
            checkWriter(state) catch |err| return check(err);
            return check(state.writer.seekTo(offset));
        },
    }
}

/// publishes the byte array in this transaction. `format_tag` may be null.
/// `out` receives the cursor, which now points at the new byte array.
export fn xitdb_writer_finish(writer: *Writer, format_tag: ?*const [2]u8, out: *Cursor) c_int {
    switch (writer.*) {
        inline else => |*state| {
            checkWriter(state) catch |err| return check(err);
            state.writer.format_tag = if (format_tag) |tag| tag.* else null;
            state.writer.finish() catch |err| return check(err);
            state.finished = true;
            state.handle.unfinished_writers -= 1;
            out.* = fromZigCursor(state.handle, state.cursor, true);
            return 0;
        },
    }
}

export fn xitdb_writer_close(writer: ?*Writer) void {
    if (writer) |w| allocator.destroy(w);
}

// iterator

const IterStart = union(enum) {
    beginning,
    index: i64,
    key: []const u8,
};

fn iterOpen(cursor: Cursor, start: IterStart) !*Iter {
    const handle = cursor.db orelse return error.NullPointer;
    const iter = try allocator.create(Iter);
    errdefer allocator.destroy(iter);
    switch (handle.db) {
        inline else => |*db, kind| {
            const ZigIter = BindingIter(kind);
            const zig_cursor = try snapshot(kind, db, cursor);
            const zig_iter = switch (start) {
                .beginning => try ZigIter.init(zig_cursor),
                .index => |index| switch (zig_cursor.slot_ptr.slot.tag) {
                    .none, .array_list => try ZigIter.initArrayListFromIndex(zig_cursor, index),
                    .linked_array_list => try ZigIter.initLinkedArrayListFromIndex(zig_cursor, index),
                    .sorted_map, .sorted_set => try ZigIter.initSortedFromIndex(zig_cursor, index),
                    else => return error.UnexpectedTag,
                },
                .key => |key| try ZigIter.initSortedFromKey(zig_cursor, key),
            };
            iter.* = .{
                .handle = handle,
                .state = @unionInit(@FieldType(Iter, "state"), @tagName(kind), zig_iter),
            };
        },
    }
    return iter;
}

export fn xitdb_iter_open(cursor: *const Cursor, out: *?*Iter) c_int {
    out.* = iterOpen(cursor.*, .beginning) catch |err| return check(err);
    return 0;
}

export fn xitdb_iter_open_from_index(cursor: *const Cursor, index: i64, out: *?*Iter) c_int {
    out.* = iterOpen(cursor.*, .{ .index = index }) catch |err| return check(err);
    return 0;
}

export fn xitdb_iter_open_from_key(cursor: *const Cursor, key: ?[*]const u8, key_len: usize, out: *?*Iter) c_int {
    const slice = toBytes(key, key_len) catch |err| return check(err);
    out.* = iterOpen(cursor.*, .{ .key = slice }) catch |err| return check(err);
    return 0;
}

export fn xitdb_iter_next(iter: *Iter, out: *Cursor, found: *u8) c_int {
    switch (iter.state) {
        inline else => |*state| {
            if (state.next() catch |err| return check(err)) |next| {
                out.* = fromZigCursor(iter.handle, next, false);
                found.* = 1;
            } else {
                found.* = 0;
            }
            return 0;
        },
    }
}

export fn xitdb_iter_close(iter: ?*Iter) void {
    if (iter) |i| {
        switch (i.state) {
            inline else => |*state| state.deinit(),
        }
        allocator.destroy(i);
    }
}

// misc

export fn xitdb_sha1(bytes: ?[*]const u8, len: usize, out: *Hash) void {
    const slice: []const u8 = if (bytes) |ptr| ptr[0..len] else &.{};
    std.crypto.hash.Sha1.hash(slice, &out.bytes, .{});
}

/// the name of the error most recently returned on this thread
export fn xitdb_last_error_name() [*:0]const u8 {
    return last_error_name;
}
