# snap — directory snapshots with cheap history and fast diffs

`snap` records snapshots of a directory tree (names, sizes, mtimes and content hashes) in a
single [xitdb](../../README.md) file and lets you list, browse and diff them. It exists to
show three things xitdb makes easy that a relational store makes hard:

- **Unchanged data costs nothing to keep.** A snapshot of a tree that has not changed adds a
  few hundred bytes to the file, not a copy of every row. The new snapshot simply points at
  the previous one's subtrees.
- **Old snapshots are values, read lazily.** `snap ls --at 3 some/dir` reads one directory
  node out of snapshot 3. It does not load the tree, and it does not need a `snapshot_id`
  column on every row.
- **Diffs cost the size of the change, not the size of the trees.** Two snapshots that share
  a subtree store it at the same location on disk, so `snap diff` skips it without reading it.

It is a port of the [Clojure example](../../../xitdb-clj/examples/snap) of the same name.

## Usage

With Zig, from the top of the repository:

```bash
zig build snap -- take ~/projects/xitdbcpp/src
```

That is a debug build. For large trees, a release build scans about 3 times as fast:

```bash
zig build snap -Doptimize=ReleaseFast -- take /Volumes/Footage
```


`zig build` also installs it as `zig-out/bin/snap`. With CMake it is built along with
everything else, as `examples/snap/snap` in the build directory, or by itself:

```bash
cmake -S examples/snap -B build/snap -DCMAKE_BUILD_TYPE=Release && cmake --build build/snap
```

The database lives at `$SNAP_DB`, then `~/.snap-cpp.xdb`, or wherever `--db FILE` says. (Not
`~/.snap.xdb`, which belongs to the Clojure version. The two lay out their data differently,
and each refuses the other's file.)


```
snap [--db FILE] COMMAND [ARGS]

  take [--full-hash | --no-hash] [--jobs N] [DIR]
                       snapshot DIR (default: current directory) and
                       summarize what changed since its previous snapshot.
                       Files over 16 MiB get a sampled hash of 64 KiB from
                       every 10 MiB, unless --full-hash. --no-hash records
                       only sizes and mtimes. N files (default 8) are
                       hashed at a time.
  list                 list snapshots
  ls                   list the directories that have snapshots, and the
                       latest snapshot of each
  ls PATH              list PATH, a directory or file on disk, in the
                       latest snapshot of a directory that holds it
  ls --at ID [PATH]    list PATH inside snapshot ID (default: its root)
  ls --root DIR [PATH] list PATH inside the latest snapshot of DIR
  diff ID ID           compare two snapshots
```

A session, taken against a copy of xitdb-clj's `src` directory. Paths are shortened, and the
size of the database is added after each `take`; the numbers are real.

```
$ snap take src
Snapshot 0 of /…/demo/src
   [db size: 10762 bytes]

$ snap take src          # nothing changed since snapshot 0
Snapshot 1 of /…/demo/src
Since snapshot 0: no changes. Compared 0 directories, skipped 1 shared subtree.
   [db size: 11484 bytes]
```

The second snapshot added 722 bytes for a 19-file tree. Every `take` after the first diffs
the new snapshot against the previous snapshot of the same directory and prints a summary.
Here the diff did not compare any directory: the two snapshots share their root node, so
there was nothing to walk.

Now edit one file, add one, delete one, and snapshot again:

```
$ snap take src
Snapshot 2 of /…/demo/src
Since snapshot 1: 1 added, 1 modified, 1 removed. Compared 2 directories, skipped 10 shared subtrees.
   [db size: 13522 bytes]

$ snap diff 0 2
M  xitdb/common.clj
A  xitdb/new_ns.clj
D  xitdb/snapshot.clj
3 changes. Compared 2 directories, skipped 10 shared subtrees.

$ snap ls --at 0 xitdb/snapshot.clj
Snapshot 0 of /…/demo/src
       847  2026-09-15T08:41:39.931Z  xitdb/snapshot.clj

$ snap ls src/xitdb/util
Snapshot 2 of /…/demo/src
      5280  2026-09-21T10:03:04.724Z  collection.clj
     18968  2026-09-21T10:03:04.724Z  conversion.clj
      ...
```

Only the directory containing the changes was compared. The unchanged files in it, and the
untouched `util/` directory, were skipped by comparing pointers. The deleted file is still
readable from snapshot 0.

One database can hold snapshots of several directories, such as several drives. `ls`
on its own lists them, with the latest snapshot of each:

```
$ snap ls
5  2026-11-25T22:05:42.295Z  /Volumes/T7 Shield/
4  2026-11-25T22:05:17.369Z  /Volumes/T9/
```

`ls PATH` takes a path on disk, like `take`, and lists it from the latest snapshot of the
directory that holds it: `snap ls /Volumes/T9/GoPro2026`. The drive needn't be mounted.
With `--at ID` or `--root DIR`, PATH is a path inside that snapshot, or inside the latest
snapshot of DIR, as in `snap ls --at 0 xitdb/snapshot.clj` above. `ls` always starts by
saying which snapshot it lists, and of which directory.

It scales the way you'd hope. A first snapshot of 2,000 files (460 MB) takes 1.4 seconds,
nearly all of it hashing, and makes a 1.1 MB database. The next one takes 70 milliseconds
and 632 bytes, and the diff between them 2 milliseconds.

### External drives

On an external drive, listing directories can take longer than anything else. On a 1 TB
exFAT SSD over USB with 33,000 directories and 192,000 files, listing them took 32 seconds
with `std::filesystem`, about 1 ms per directory: macOS runs exFAT as a file system
extension in user space, and each listing is a round trip to it. Reading sizes and mtimes
cost nothing on top.

So `take` lists the whole tree first, 4 directories at a time, and on macOS with
`getattrlistbulk`, which returns the names, types, sizes and mtimes of many entries per
call. On that drive, that takes 7.9 seconds: 14 with one directory at a time, and no
better than 7.7 with up to 32. While it lists, the progress line says
`Listing: 12345 files in 678 directories`.

### Large files

Hashing every byte of a drive full of video means reading all of it, so by default a file
over 16 MiB gets a sampled hash instead: SHA-1 over its size, 64 KiB from every 10 MiB, and
its last 64 KiB, where formats like mp4 keep their index. That reads about 0.6% of a large
file, and no more than 1.3% of any.
A re-encode, trim or re-export almost always changes the size or a sampled block, but an
in-place change between the samples goes unnoticed, and so does corruption there. When
that matters, `take --full-hash` hashes every byte. It also replaces the sampled hashes
that earlier snapshots recorded, even of files whose size and mtime didn't change, and later
sampled snapshots keep those full hashes.

Each file records whether its hash is sampled. `diff` only compares hashes of the same kind;
between a sampled and a full one, it compares size and mtime instead.

`take --no-hash` reads no file at all, only directories, and records sizes and mtimes. It
shows how fast the scan itself is, and is enough when only additions, removals and
size or mtime changes matter. It keeps the hashes that earlier snapshots recorded for
unchanged files, and a later `take` without it hashes the files that have none. `diff`
compares a file without a hash by size and mtime.

On 20,000 small files in 200 directories, a first `take` takes:

| | debug build | ReleaseFast |
|---|---|---|
| default | 1.6 s | 0.59 s |
| `--no-hash` | 0.61 s | 0.13 s |

Files are hashed 8 at a time (`--jobs N`), from anywhere in the tree, rather than a directory
at a time: most directories hold few files, which leaves little to do at once. On the exFAT
SSD above, where opening a file takes a round trip to the drive, small files in directories
of 17 or more were read at 2,100 a second one at a time, 11,700 with 8, and no faster with
16; in directories of up to 4, at 1,100 and 2,600. Files of a few MiB were read at 340 to
740 MB/s, depending on where they are, whatever the number.

Files of up to 64 KiB are hashed while larger ones are being read, rather than in their
turn, because opening them fits in between the reads: on that drive, 4,000 small files and
1 GB of files of a few MiB took 0.30 and 3.22 seconds apart, and 3.28 at the same time. A
quarter of the jobs read the larger files meanwhile.

On a spinning disk, parallel reads of large files compete for the head, so `--jobs 1` can
be faster there.

A `take` that lasts more than half a second shows its progress on stderr, when stderr is a
terminal: one line, redrawn four times a second, such as

```
12.3%  Scanned 1463 of 11887 files in 49 directories, hashed 1440 (4.9 GB, avg 50.9 MB/s)  footage/day3
```

The tree is listed before it is scanned, so the total is known: the percentage is the share
of its files that are done with, whether kept from the previous snapshot, hashed or
skipped. The size is what was read to hash files, which for sampled ones is only their samples, and
`avg` the average speed of that since the listing ended. It shows after the first second.

When the scan is done, the line is replaced by a summary with the time it took, of which
the listing (see [External drives](#external-drives)):

```
Scanned 191680 files in 32901 directories, hashed 1234 (5.6 GB, avg 1.3 GB/s) in 12.3 s (listing 7.90 s)
```

On 3 GiB of files already in the page cache, a Debug build takes 0.6 seconds with
`--full-hash` (1.5 with `--jobs 1`) and 0.02 seconds sampled. From a drive, a full hash goes at
the drive's speed.

## How it works

The top level of the database is xitdb's usual history, an `ArrayList` with one item per
transaction. Each item is the whole database at that moment:

```
HashMap
  "snapshots" -> ArrayList of
      HashMap
        "root"     -> "/abs/path"
        "taken-at" -> int, milliseconds since the epoch
        "tree"     -> node
```

A tree node is one of two collections, and the tag of its slot says which:

```
directory   SortedMap   name -> node
file        HashMap     "size" -> uint, "mtime" -> int, "hash" -> 20 bytes of sha1
                        (none after --no-hash), "sampling" -> "65536/10485760"
                        for a sampled hash only
```

A `SortedMap` keeps its keys in order, so `ls` prints names as it iterates, and `diff` pairs
up the entries of two directories in one pass over both. A snapshot's id is its index in
the list, and each `take` is one transaction.

The three source files map onto the three properties above:

- [`scan`](src/tree.cpp) lists the directory's whole tree in parallel (see
  [External drives](#external-drives)), then walks the listing with the previous snapshot's tree in hand. It
  returns a tree in memory that describes only what has to be written: whatever didn't
  change is represented by the slot where the previous snapshot stored it. A file whose
  size and mtime are unchanged becomes such a `StoredNode` without being read again (like
  git's index), unless it has a sampled hash and a full one is wanted, and so does a
  directory whose every child did. The files that do need hashing are collected from the
  whole tree and hashed in parallel, before any directory's node is built.

  [`write`](src/tree.cpp) then stores that tree, and this is the whole trick behind the 722
  bytes: writing a slot stores a pointer, not a copy. A directory with changes inside it is
  written as a *clone* of its previous version, which is again just its slot, followed by
  a `put` or `remove` for each entry that differs. xitdb copies only the parts of the map
  that those touch, and the previous version is unaffected.
- [`Store`](src/store.cpp) opens the database and appends snapshots. A `Snapshot` holds a
  cursor to its tree rather than the tree, so `ls` reads only the nodes on its path.
  `previousSnapshot` finds the earlier snapshot of the same directory that `take`
  summarizes against, so one database can hold snapshots of several directories. Only
  `take` opens the file for writing. The other commands open it read-only, which takes no
  lock, so they work while a `take` is running.
- [`diff`](src/tree.cpp) walks two trees, and before descending into a pair of nodes it
  compares their slots. Equal slots mean the two snapshots share that subtree, so it is
  skipped and counted.

[`cli.cpp`](src/cli.cpp) is the command line, and [`sha1.hpp`](src/sha1.hpp) a streaming
SHA-1 for hashing files in constant memory (`xitdb::sha1` wants its whole input at once).
On Apple platforms it is CommonCrypto's `CC_SHA1`, which uses the CPU's SHA-1 instructions:
about 3 GB/s on an M4 Pro, against 470 MB/s for the portable version in a release build and
33 MB/s in a debug one.

xitdb only needs C++17. snap is built as C++20 for two things in `<chrono>`: converting a
file's mtime to system time exactly (`file_clock::to_sys`), and the calendar types that
format it.

## Limitations

- Symbolic links and special files (sockets, devices…) are skipped.
- A file edited in place with the same size and mtime keeps its old hash, the same trade-off
  git's index makes.
- A sampled hash (see [Large files](#large-files)) misses changes between its samples.
- A file or directory that can't be read, such as the `.Spotlight-V100` directory that macOS
  keeps at the top of a volume, is left out of the snapshot, and `take` lists it on stderr as
  `Skipped PATH: REASON`. If an earlier snapshot had it, the new one records it as removed.
  Only the directory given to `take` itself being unreadable fails the whole `take`.
- If the database is inside the directory being snapshotted, it is recorded like any other
  file, and shows up as modified in every snapshot.
- Snapshots are never deleted. To reclaim space, `xitdb::Database::compact` writes the
  latest moment to a new file, dropping the transaction history (but not the list of
  snapshots, which is part of the moment).

## Tests

[`test/snap_test.cpp`](test/snap_test.cpp) runs as part of `zig build test`, and of `ctest`
in a CMake build directory.
