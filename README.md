# xitdbcpp

C++17 bindings for [xitdb](https://github.com/xit-vcs/xitdb), an embedded immutable database written in Zig.

```cpp
#include "xitdb.hpp"
using xitdb::sha1;

xitdb::Database db = xitdb::Database::openFile("main.db");

// the top-level list holds every copy ("moment") of the database
const xitdb::WriteArrayList history(db.rootCursor());

// a transaction: start from the last moment and change it
history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
    const xitdb::WriteHashMap moment(cursor);
    moment.put(sha1("foo"), "foo");
    moment.put(sha1("answer"), xitdb::Uint{42});

    const xitdb::WriteArrayList fruits(moment.putCursor(sha1("fruits")));
    fruits.append("apple");
    fruits.append("pear");
});

// read the latest moment
const xitdb::ReadHashMap moment(*history.getCursor(-1));
std::string foo = moment.getCursor(sha1("foo"))->readBytes();
uint64_t answer = moment.getCursor(sha1("answer"))->readUint();
```

[main.cpp](main.cpp) is a longer tour: nested collections, iteration, cloning, undo, aborting a
transaction, sorted indexes with pagination and prefix search, streaming large values,
compaction, and in-memory databases. [test.cpp](test.cpp) also shows cursor-scoped
`freeze`, `runContext` and replication.

## Examples

Small programs in [examples](examples). Each one runs on its own and prints what it does.

| | |
| --- | --- |
| [ledger](examples/ledger.cpp) | Money transfers between accounts. A transfer that fails leaves no trace, and every past balance can still be read: the history is the audit log. `zig build ledger` |

[snap](../snap), a separate project next to this one, is a complete program built on these
bindings: snapshots of a directory tree, with cheap history and fast diffs. It shows
structural sharing, reading old values lazily, and cloning.

## Building

You need Zig 0.17.0. The first build downloads xitdb at the commit pinned in
`build.zig.zon` into `zig-pkg/`.

To build against a local checkout of xitdb instead, for instance while changing both,
pass `--fork`:

```bash
zig build test --fork=../xitdb
```

To move to a newer xitdb, pin its commit (the full hash):

```bash
zig fetch --save=xitdb "git+https://github.com/xit-vcs/xitdb#<commit>"
```

```bash
zig build run    # build and run main.cpp
```

```bash
zig build test   # run the tests in test.cpp, and the examples
```

That compiles the C++ with the clang that is bundled with Zig. To use your own toolchain
instead, there's a CMake build that only uses Zig for the Zig part:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build && ./build/xitdb-example
```

To use xitdb from your own CMake project, `add_subdirectory()` this directory and link
against the `xitdb` target.

For any other build system, `zig build install-obj -Doptimize=ReleaseFast` writes
`zig-out/lib/xitdb.o`. Add that object and the `include` directory to your build; it has no
dependencies besides libc. (There's also a `zig-out/lib/libxitdb.a`, but Apple's linker
rejects the archives Zig creates, so prefer the object unless you link with Zig.)

## How it's put together

| File | |
| --- | --- |
| [src/capi.zig](src/capi.zig) | The only Zig code. Exports xitdb's low level API (cursors and paths) with a C ABI. |
| [include/xitdb.h](include/xitdb.h) | The C declarations for it. Usable from plain C. |
| [include/xitdb.hpp](include/xitdb.hpp) | Header-only C++ layer: RAII, exceptions, `std::optional`, and the collection types. |

In xitdb, `HashMap`, `ArrayList` and friends are thin wrappers over two functions, `readPath`
and `writePath`, which follow a list of steps ("get this key", "append", "write this
value") from a cursor. The C ABI exposes exactly that, and `xitdb.hpp` rebuilds the
collections on top the same way `lib.zig` does. The result is a small ABI (about 40
functions) that still covers the whole library.

## Coming from the Zig API

The C++ API mirrors the Zig one, so [xitdb's README](https://github.com/xit-vcs/xitdb#readme) is the best
documentation. The translation is mechanical:

| Zig | C++ |
| --- | --- |
| `DB.Cursor(.read_only)` / `(.read_write)` | `xitdb::ReadCursor` / `xitdb::WriteCursor` |
| `try DB.HashMap(.read_only).init(cursor)` | `xitdb::ReadHashMap map(cursor)` |
| `try DB.HashMap(.read_write).init(cursor)` | `xitdb::WriteHashMap map(cursor)` |
| `.{ .uint = 1 }`, `.{ .int = -1 }`, `.{ .float = 1.5 }` | `xitdb::Uint{1}`, `xitdb::Int{-1}`, `xitdb::Float{1.5}` |
| `.{ .bytes = "foo" }` | `"foo"`, or any `std::string` / `std::string_view` |
| `.{ .bytes_object = .{ .value = v, .format_tag = "bi".* } }` | `xitdb::Bytes{v, xitdb::FormatTag{'b', 'i'}}` |
| `.{ .slot = list.slot() }` | `list.slot()` |
| `hashInt("foo")` | `xitdb::sha1("foo")` |
| `(try map.getCursor(h)).?` | `*map.getCursor(h)` (it's a `std::optional`) |
| `try list.appendContext(data, Ctx{})` | `list.appendContext(data, [&](xitdb::WriteCursor &c) { ... })` |
| `try db.runContext(Ctx{})` | `db.runContext([&](xitdb::WriteCursor &c) { ... })` |
| `try cursor.freeze()` | `cursor.freeze()` |
| `try cursor.db.freeze()` | `db.freeze()` |
| `try db.readCommitted(start, end, &writer)` | `db.readCommitted(start, end)`, or pass `[&](std::string_view chunk) { ... }` |
| `try db.applyReplicated(start, &reader, len)` | `db.applyReplicated(start, bytes)`, or `(start, len, [&](char *buf, size_t cap) { ...; return n; })` |
| `while (try iter.next()) \|c\|` | `for (const xitdb::ReadCursor &c : list.iterator())` |
| `error.UnexpectedTag` | `xitdb::Error` whose `what()` is `"UnexpectedTag"` |

All eight collections are there, each as a `Read*` and a `Write*` class: `HashMap`,
`HashSet`, `CountedHashMap`, `CountedHashSet`, `ArrayList`, `LinkedArrayList`, `SortedMap`
and `SortedSet`.

## Things to know

* **Hashes are fixed at 160 bits.** Zig picks the hash size at compile time
  (`Database(.file, u160)`), so a C ABI has to pick one. `xitdb::sha1` is provided, but xitdb
  never hashes anything itself, so any 160-bit hash works. To change the size, edit `HashInt`
  in `src/capi.zig` and `XITDB_HASH_SIZE` in `xitdb.h`.
* **Hash maps don't store your keys** unless you ask: `put` only stores the value under the
  key's hash. Call `putKey` as well if you want to read keys back when iterating.
  `main.cpp` has a two-line helper that does both.
* **Values aren't copied until they're written.** `xitdb::Data` holds a `string_view`, so
  pass strings straight to `put`/`append`/`write` rather than storing a `Data` for later.
* **Cursors and collections are cheap values** that refer to their `Database` and must not
  outlive it.
* **Every write that starts at the root is a transaction.** With a history list, that's
  `appendContext`. With any other root, such as a `HashMap`, each write commits on its own,
  so group them with `Database::runContext`. Write cursors obtained inside a transaction
  can't be written through after it ends (`ExpectedTxStart`).
* **Exceptions thrown inside `appendContext` or `runContext` abort the transaction** and are
  rethrown to the caller. (They're carried across the Zig frames in between rather than unwound through them.)
* **Streaming writes:** call `Writer::finish()` before returning from the transaction. An unfinished writer
  aborts the whole transaction with `UnfinishedWriter`, including bytes already flushed to storage.
* **Threads:** a `Database` isn't thread safe, but reads never block writes. Give each reader
  thread its own instance, opened with `FileOptions::readOnly`. (Opening a file for writing
  can write to it, as an empty file becomes a new database.) Writes must come from one
  place at a time, so a writable `Database` holds an exclusive file lock while it's open.
