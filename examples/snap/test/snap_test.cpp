// Tests for snap.
//
//   zig build test

#include "cli.hpp"
#include "sha1.hpp"
#include "store.hpp"
#include "tree.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace snap;

static int failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ") failed\n"; \
            failures++;                                                               \
        }                                                                             \
    } while (0)

#define CHECK_EQ(actual, expected)                                                                   \
    do {                                                                                             \
        const auto &actual_ = (actual);                                                              \
        const auto &expected_ = (expected);                                                          \
        if (!(actual_ == expected_)) {                                                               \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK_EQ(" #actual ", " #expected ") failed\n" \
                      << "  actual:   " << actual_ << "\n"                                           \
                      << "  expected: " << expected_ << "\n";                                        \
            failures++;                                                                              \
        }                                                                                            \
    } while (0)

// checks that `expr` throws an `exception`
#define CHECK_THROWS(expr, exception)                                                          \
    do {                                                                                       \
        bool thrown = false;                                                                   \
        try {                                                                                  \
            (void)(expr);                                                                      \
        } catch (const exception &) {                                                          \
            thrown = true;                                                                     \
        }                                                                                      \
        if (!thrown) {                                                                         \
            std::cerr << __FILE__ << ":" << __LINE__ << ": expected " #exception " from " #expr "\n"; \
            failures++;                                                                        \
        }                                                                                      \
    } while (0)

// utilities

/// A fresh directory that is deleted at the end of the test.
struct TempDir {
    fs::path path;

    TempDir() {
        std::random_device random;
        path = fs::temp_directory_path() / ("snap-test-" + std::to_string(random()) + std::to_string(random()));
        fs::create_directories(path);
        path = fs::canonical(path);
    }
    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
};

/// Writes `content` to `path`, creating parent directories. When `mtime`
/// (milliseconds since the epoch) is given, it becomes the file's mtime.
static void writeFile(const fs::path &path, const std::string &content, std::optional<int64_t> mtime = std::nullopt) {
    using namespace std::chrono;
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
    if (mtime) fs::last_write_time(path, file_clock::from_sys(sys_time<milliseconds>(milliseconds(*mtime))));
}

/// Keeps trees in an in-memory database, one per transaction.
struct Trees {
    xitdb::Database db = xitdb::Database::openMemory();

    xitdb::ReadCursor store(const Node &node) {
        const xitdb::WriteArrayList history(db.rootCursor());
        history.appendContext(std::nullopt, [&](xitdb::WriteCursor &cursor) { write(cursor, node); });
        return *history.getCursor(-1);
    }
};

static std::string hashAt(const xitdb::ReadCursor &tree, const std::string &path) { return hex(readFile(*nodeAt(tree, path)).hash.value()); }

static std::string names(const xitdb::ReadCursor &dir) {
    std::string result;
    for (const auto &[name, node] : readDir(dir)) result += name + (isDir(node) ? "/ " : " ");
    return result;
}

static std::string describe(const std::vector<Change> &changes) {
    std::string result;
    for (const Change &change : changes) {
        result += change.kind == ChangeKind::Added ? "A " : change.kind == ChangeKind::Removed ? "D " : "M ";
        result += change.path + "\n";
    }
    return result;
}

static int64_t utc(int year, unsigned month, unsigned day, int hour, int minute) {
    using namespace std::chrono;
    const sys_days date = year_month_day{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
    return duration_cast<milliseconds>((date + hours{hour} + minutes{minute}).time_since_epoch()).count();
}

static const int64_t t0 = utc(2026, 9, 15, 10, 0);
static const int64_t t1 = utc(2026, 9, 15, 11, 30);

// sha1

static void testSha1MatchesXitdbInChunksOfAnySize() {
    std::string data;
    for (int i = 0; i < 1000; i++) data += static_cast<char>(i * 31);

    for (const size_t length : {0, 1, 55, 56, 57, 63, 64, 65, 119, 120, 128, 1000}) {
        for (const size_t chunk : {1, 7, 64, 1000}) {
            Sha1 sha1;
            for (size_t offset = 0; offset < length; offset += chunk) {
                sha1.update(data.data() + offset, std::min(chunk, length - offset));
            }
            const Digest digest = sha1.finish();
            const xitdb::Hash expected = xitdb::sha1(std::string_view(data).substr(0, length));
            CHECK(std::equal(digest.begin(), digest.end(), expected.bytes.begin()));
        }
    }

    Sha1 sha1;
    sha1.update("hello", 5);
    CHECK_EQ(hex(sha1.finish()), "aaf4c61ddcc5e8a2dabede0f3b482cd9aea9434d");
}

// tree

static void testScanDescribesFilesAndDirectories() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello", 1700000000000);
    writeFile(dir.path / "sub/b.txt", "world!", 1700000001000);
    fs::create_directories(dir.path / "empty");
    fs::create_symlink("a.txt", dir.path / "link");

    Trees trees;
    const xitdb::ReadCursor tree = trees.store(scan(dir.path));

    CHECK_EQ(names(tree), "a.txt empty/ sub/ ");
    const FileNode a = readFile(*nodeAt(tree, "a.txt"));
    CHECK_EQ(a.size, 5u);
    CHECK_EQ(a.mtime, 1700000000000);
    CHECK_EQ(hex(a.hash.value()), "aaf4c61ddcc5e8a2dabede0f3b482cd9aea9434d");

    CHECK_EQ(names(*nodeAt(tree, "empty")), "");
    CHECK_EQ(names(*nodeAt(tree, "sub")), "b.txt ");
    const FileNode b = readFile(*nodeAt(tree, "sub/b.txt"));
    CHECK_EQ(b.size, 6u);
    CHECK_EQ(b.mtime, 1700000001000);
    CHECK_EQ(hex(b.hash.value()), "a6794c8314ad6aeb08ed149660ee3fefbcda5e6c");
}

/// Takes away all permissions from `path` until the end of the test, so
/// that it can't be read. TempDir can only clean up after they're restored.
struct Unreadable {
    fs::path path;
    fs::perms before;
    explicit Unreadable(fs::path p) : path(std::move(p)), before(fs::status(path).permissions()) {
        fs::permissions(path, fs::perms::none);
    }
    ~Unreadable() { fs::permissions(path, before); }
    Unreadable(const Unreadable &) = delete;
    Unreadable &operator=(const Unreadable &) = delete;
};

static std::string describe(const std::vector<Skipped> &skipped) {
    std::string result;
    for (const Skipped &entry : skipped) result += entry.path.string() + ": " + entry.reason + "\n";
    return result;
}

static void testScanSkipsAndReportsWhatItCannotRead() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello");
    writeFile(dir.path / "locked/x.txt", "x");
    writeFile(dir.path / "secret.txt", "s");
    const Unreadable lockedDir(dir.path / "locked");
    const Unreadable secretFile(dir.path / "secret.txt");

    std::vector<Skipped> skipped;
    ScanProgress progress;
    ScanOptions options;
    options.skipped = &skipped;
    options.progress = &progress;
    Trees trees;
    const xitdb::ReadCursor tree = trees.store(scan(dir.path, std::nullopt, options));

    CHECK_EQ(names(tree), "a.txt ");
    CHECK_EQ(describe(skipped), (dir.path / "locked").string() + ": Permission denied\n" +
                                    (dir.path / "secret.txt").string() + ": Permission denied\n");
    // a skipped file is done with too, so that the scan gets to 100%. the
    // files in the locked directory were never listed, so never counted.
    CHECK_EQ(progress.counts().listedFiles, 2u);
    CHECK_EQ(progress.counts().files, 2u);
}

static void testScanOfAnUnchangedDirectoryIsThePreviousTreeItself() {
    TempDir dir;
    writeFile(dir.path / "same/a.txt", "hello", 1700000000000);
    writeFile(dir.path / "changed/b.txt", "world!", 1700000001000);

    Trees trees;
    const xitdb::ReadCursor prev = trees.store(scan(dir.path));
    const Node next = scan(dir.path, prev);
    CHECK(std::holds_alternative<StoredNode>(next));
    CHECK(trees.store(next).slot() == prev.slot());
}

static void testScanKeepsThePreviousNodeForDirectoriesWithoutChanges() {
    TempDir dir;
    writeFile(dir.path / "same/a.txt", "hello", 1700000000000);
    writeFile(dir.path / "changed/b.txt", "world!", 1700000001000);
    writeFile(dir.path / "changed/c.txt", "untouched", 1700000001000);

    Trees trees;
    const xitdb::ReadCursor prev = trees.store(scan(dir.path));
    writeFile(dir.path / "changed/b.txt", "hello, world", 1700000002000);
    const Node scanned = scan(dir.path, prev);

    // only the path to the change is described
    const DirNode &root = std::get<DirNode>(scanned);
    CHECK(root.base == prev.slot());
    CHECK_EQ(root.puts.size(), 1u);
    CHECK_EQ(root.puts[0].name, "changed");
    const DirNode &changed = std::get<DirNode>(root.puts[0].node);
    CHECK_EQ(changed.puts.size(), 1u);
    CHECK_EQ(changed.puts[0].name, "b.txt");

    const xitdb::ReadCursor next = trees.store(scanned);
    CHECK(next.slot() != prev.slot());
    CHECK(nodeAt(next, "same")->slot() == nodeAt(prev, "same")->slot());
    CHECK(nodeAt(next, "changed")->slot() != nodeAt(prev, "changed")->slot());
    CHECK(nodeAt(next, "changed/c.txt")->slot() == nodeAt(prev, "changed/c.txt")->slot());
    CHECK_EQ(hashAt(next, "changed/b.txt"), "b7e23ec29af22b0b4e41da31e868d57226121c84");

    // and the previous tree is still what it was
    CHECK_EQ(hashAt(prev, "changed/b.txt"), "a6794c8314ad6aeb08ed149660ee3fefbcda5e6c");
}

// Like git's index: a file whose size and mtime are unchanged is not read
// again, so an in-place edit that preserves both keeps the previous hash.
static void testScanTrustsSizeAndMtimeOfAPreviouslySeenFile() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello", 1700000000000);

    Trees trees;
    const xitdb::ReadCursor prev = trees.store(scan(dir.path));
    writeFile(dir.path / "a.txt", "HELLO", 1700000000000);
    const xitdb::ReadCursor next = trees.store(scan(dir.path, prev));
    CHECK_EQ(hashAt(next, "a.txt"), "aaf4c61ddcc5e8a2dabede0f3b482cd9aea9434d");
}

// sampled hashes

/// Samples files over 100 bytes: 10 bytes from every 100.
static ScanOptions sampling(Hashing hashing = Hashing::Sampled) {
    ScanOptions options;
    options.sampleAbove = 100;
    options.sampleEvery = 100;
    options.sampleSize = 10;
    options.hashing = hashing;
    return options;
}

static std::string letters(size_t n) {
    std::string result;
    for (size_t i = 0; i < n; i++) result += static_cast<char>('a' + i % 26);
    return result;
}

static std::string sha1Hex(std::string_view data) {
    Sha1 sha1;
    sha1.update(data.data(), data.size());
    return hex(sha1.finish());
}

static void testScanSamplesFilesAboveTheThreshold() {
    TempDir dir;
    const std::string big = letters(450);
    writeFile(dir.path / "big.bin", big, 1700000000000);
    writeFile(dir.path / "small.bin", letters(100), 1700000000000);

    Trees trees;
    const xitdb::ReadCursor tree = trees.store(scan(dir.path, std::nullopt, sampling()));

    // the size as 8 big-endian bytes, then 10 bytes from every 100, then
    // the last 10
    Sha1 expected;
    const char size[8] = {0, 0, 0, 0, 0, 0, 1, static_cast<char>(450 - 256)};
    expected.update(size, sizeof size);
    for (const size_t offset : {0, 100, 200, 300, 400, 440}) expected.update(big.data() + offset, 10);
    const FileNode file = readFile(*nodeAt(tree, "big.bin"));
    CHECK_EQ(hex(file.hash.value()), hex(expected.finish()));
    CHECK_EQ(file.sampling.value_or("none"), "10/100");

    // up to the threshold, every byte is hashed
    CHECK(!readFile(*nodeAt(tree, "small.bin")).sampling);
    CHECK_EQ(hashAt(tree, "small.bin"), sha1Hex(letters(100)));
}

// the trade-off: a change between the samples goes unnoticed
static void testASampledHashChangesWithTheSampledBytesOnly() {
    TempDir dir;
    Trees trees;
    const auto hashWith = [&](size_t changedByte) {
        std::string big = letters(450);
        if (changedByte < big.size()) big[changedByte] = '#';
        writeFile(dir.path / "big.bin", big, 1700000000000);
        return hashAt(trees.store(scan(dir.path, std::nullopt, sampling())), "big.bin");
    };
    const std::string unchanged = hashWith(SIZE_MAX);
    CHECK_EQ(hashWith(150), unchanged);
    CHECK(hashWith(205) != unchanged);
    CHECK(hashWith(445) != unchanged);
}

// a file that ends just after a sample still gets its whole last block
// hashed: 405 bytes are sampled at 0, 100, 200, 300, 400 (5 bytes) and 395
static void testASampledHashCoversTheWholeLastBlock() {
    TempDir dir;
    Trees trees;
    const auto hashWith = [&](size_t changedByte) {
        std::string big = letters(405);
        if (changedByte < big.size()) big[changedByte] = '#';
        writeFile(dir.path / "big.bin", big, 1700000000000);
        return hashAt(trees.store(scan(dir.path, std::nullopt, sampling())), "big.bin");
    };
    const std::string unchanged = hashWith(SIZE_MAX);
    CHECK(hashWith(397) != unchanged);
    CHECK(hashWith(402) != unchanged);
    CHECK_EQ(hashWith(390), unchanged);
}

static void testAFullHashScanHashesEveryByteOfLargeFiles() {
    TempDir dir;
    writeFile(dir.path / "big.bin", letters(450), 1700000000000);

    Trees trees;
    const xitdb::ReadCursor tree = trees.store(scan(dir.path, std::nullopt, sampling(Hashing::Full)));
    CHECK(!readFile(*nodeAt(tree, "big.bin")).sampling);
    CHECK_EQ(hashAt(tree, "big.bin"), sha1Hex(letters(450)));
}

// unchanged size and mtime aren't enough to keep a sampled hash when a
// full one is asked for. a full one is kept either way.
static void testAFullHashScanReplacesSampledHashes() {
    TempDir dir;
    writeFile(dir.path / "big.bin", letters(450), 1700000000000);

    Trees trees;
    const xitdb::ReadCursor sampled = trees.store(scan(dir.path, std::nullopt, sampling()));
    const Node full = scan(dir.path, sampled, sampling(Hashing::Full));
    CHECK(!std::holds_alternative<StoredNode>(full));
    const xitdb::ReadCursor next = trees.store(full);
    CHECK_EQ(hashAt(next, "big.bin"), sha1Hex(letters(450)));

    CHECK(std::holds_alternative<StoredNode>(scan(dir.path, next, sampling())));
}

// a sampled hash and a full hash of the same file differ, so diff only
// compares hashes of the same kind, and otherwise size and mtime
static void testDiffComparesSampledAndFullHashesBySizeAndMtime() {
    TempDir dir;
    writeFile(dir.path / "big.bin", letters(450), 1700000000000);

    Trees trees;
    const xitdb::ReadCursor sampled = trees.store(scan(dir.path, std::nullopt, sampling()));
    const xitdb::ReadCursor full = trees.store(scan(dir.path, sampled, sampling(Hashing::Full)));
    CHECK_EQ(describe(diff(sampled, full).changes), "");

    writeFile(dir.path / "big.bin", letters(450), 1700000001000);
    const xitdb::ReadCursor touched = trees.store(scan(dir.path, full, sampling()));
    CHECK_EQ(describe(diff(full, touched).changes), "M big.bin\n");
}

static void testScanGivesTheSameTreeWithAnyNumberOfJobs() {
    TempDir dir;
    for (int i = 0; i < 12; i++) {
        const std::string name = "f" + std::to_string(i);
        writeFile(dir.path / name, letters(static_cast<size_t>(i) * 40), 1700000000000);
        writeFile(dir.path / "sub" / name, letters(static_cast<size_t>(i) * 7), 1700000000000);
    }
    for (int i = 0; i < 6; i++) writeFile(dir.path / "sub" / ("d" + std::to_string(i)) / "deeper/x", letters(10));
    writeFile(dir.path / "sub/secret", "s");
    const Unreadable secret(dir.path / "sub/secret");

    Trees trees;
    const auto scanWith = [&](unsigned jobs, std::vector<Skipped> &skipped) {
        ScanOptions options = sampling();
        options.jobs = jobs;
        options.listJobs = jobs;
        options.skipped = &skipped;
        // small files and the others are hashed from two queues: this
        // puts f3 to f11, of 120 bytes and more, in the second one
        options.smallUpTo = 100;
        ScanProgress progress;
        options.progress = &progress;
        const xitdb::ReadCursor tree = trees.store(scan(dir.path, std::nullopt, options));
        // every file but the unreadable one, whichever queue it was in
        CHECK_EQ(progress.counts().hashed, 30u);
        CHECK_EQ(progress.counts().files, 31u);
        return tree;
    };
    std::vector<Skipped> skippedOne;
    const xitdb::ReadCursor one = scanWith(1, skippedOne);
    for (const unsigned jobs : {2u, 5u, 32u}) {
        std::vector<Skipped> skipped;
        const xitdb::ReadCursor many = scanWith(jobs, skipped);
        CHECK_EQ(describe(diff(one, many).changes), "");
        CHECK_EQ(describe(skipped), describe(skippedOne));
    }
    CHECK_EQ(names(one), "f0 f1 f10 f11 f2 f3 f4 f5 f6 f7 f8 f9 sub/ ");
    CHECK_EQ(describe(skippedOne), (dir.path / "sub/secret").string() + ": Permission denied\n");
}

static void testScanFollowsEntriesThatAreRemovedOrChangeType() {
    TempDir dir;
    writeFile(dir.path / "gone.txt", "gone", 1700000000000);
    writeFile(dir.path / "gone-dir/x.txt", "gone", 1700000000000);
    writeFile(dir.path / "file-then-dir", "file", 1700000000000);
    writeFile(dir.path / "dir-then-file/x.txt", "dir", 1700000000000);
    writeFile(dir.path / "kept.txt", "kept", 1700000000000);

    Trees trees;
    const xitdb::ReadCursor prev = trees.store(scan(dir.path));

    fs::remove(dir.path / "gone.txt");
    fs::remove_all(dir.path / "gone-dir");
    fs::remove(dir.path / "file-then-dir");
    writeFile(dir.path / "file-then-dir/y.txt", "dir", 1700000001000);
    fs::remove_all(dir.path / "dir-then-file");
    writeFile(dir.path / "dir-then-file", "file", 1700000001000);
    const xitdb::ReadCursor next = trees.store(scan(dir.path, prev));

    CHECK_EQ(names(next), "dir-then-file file-then-dir/ kept.txt ");
    CHECK_EQ(names(*nodeAt(next, "file-then-dir")), "y.txt ");
    CHECK_EQ(readFile(*nodeAt(next, "dir-then-file")).size, 4u);
    CHECK_EQ(names(prev), "dir-then-file/ file-then-dir gone-dir/ gone.txt kept.txt ");

    const Diff result = diff(prev, next);
    CHECK_EQ(describe(result.changes), "M dir-then-file\nM file-then-dir\nD gone-dir/\nD gone.txt\n");
    CHECK_EQ(result.compared, 1u);
    CHECK_EQ(result.skipped, 1u);
}

static FileNode file(uint8_t hash) {
    FileNode node{1, 1, Digest{}, std::nullopt};
    (*node.hash)[0] = hash;
    return node;
}

static DirNode directory(std::vector<DirNode::Entry> entries) {
    DirNode node;
    node.puts = std::move(entries);
    return node;
}

static void testDiffReportsAddedRemovedAndModifiedPathsInOrder() {
    Trees trees;
    const xitdb::ReadCursor before = trees.store(directory({
        {"kept.txt", file(1)},
        {"gone.txt", file(2)},
        {"sub", directory({{"changed.txt", file(3)}})},
    }));
    const xitdb::ReadCursor after = trees.store(directory({
        {"kept.txt", file(1)},
        {"new.txt", file(4)},
        {"sub", directory({{"changed.txt", file(5)}})},
        {"newdir", directory({{"inside.txt", file(6)}})},
    }));

    const Diff result = diff(before, after);
    CHECK_EQ(describe(result.changes), "D gone.txt\nA new.txt\nA newdir/\nM sub/changed.txt\n");
    CHECK_EQ(result.compared, 2u);
    CHECK_EQ(result.skipped, 0u);
}

static void testNodeAtResolvesASlashSeparatedPath() {
    Trees trees;
    const xitdb::ReadCursor root = trees.store(directory({
        {"a.txt", file(1)},
        {"sub", directory({{"b.txt", file(2)}})},
    }));

    CHECK(nodeAt(root, "")->slot() == root.slot());
    CHECK(nodeAt(root, "/")->slot() == root.slot());
    CHECK(readFile(*nodeAt(root, "sub/b.txt")).hash == file(2).hash);
    CHECK(readFile(*nodeAt(root, "/sub//b.txt")).hash == file(2).hash);
    CHECK(isDir(*nodeAt(root, "sub/")));
    CHECK(!nodeAt(root, "sub/missing.txt"));
    CHECK(!nodeAt(root, "a.txt/not-a-dir"));
}

// store

static void testTakeRecordsASnapshotThatListsAndReadsBack() {
    TempDir work;
    const fs::path treeDir = work.path / "tree";
    writeFile(treeDir / "a.txt", "hello", 1700000000000);

    Store store((work.path / "snap.xdb").string());
    CHECK_EQ(store.snapshots().size(), 0u);
    CHECK(!store.snapshot(0));
    CHECK_EQ(store.take(treeDir, t0), 0u);

    const std::vector<Snapshot> all = store.snapshots();
    CHECK_EQ(all.size(), 1u);
    CHECK_EQ(all[0].id, 0u);
    CHECK_EQ(all[0].root, treeDir.string());
    CHECK_EQ(all[0].takenAt, t0);

    const FileNode a = readFile(*nodeAt(store.snapshot(0)->tree, "a.txt"));
    CHECK_EQ(a.size, 5u);
    CHECK_EQ(a.mtime, 1700000000000);
    CHECK_EQ(hex(a.hash.value()), "aaf4c61ddcc5e8a2dabede0f3b482cd9aea9434d");
    CHECK(!store.snapshot(1));
}

/// 30 directories with 20 files each.
static void writeGrid(const fs::path &dir) {
    for (int d = 0; d < 30; d++) {
        for (int f = 0; f < 20; f++) {
            char name[32];
            std::snprintf(name, sizeof name, "dir%02d/file%02d.txt", d, f);
            writeFile(dir / name, "content " + std::to_string(d) + "/" + std::to_string(f), 1700000000000);
        }
    }
}

static void testARepeatSnapshotOfAnUnchangedTreeBarelyGrowsTheDatabase() {
    TempDir work;
    const fs::path treeDir = work.path / "tree";
    const fs::path dbFile = work.path / "snap.xdb";
    writeGrid(treeDir);

    uintmax_t sizeAfterFirst = 0;
    {
        Store store(dbFile.string());
        store.take(treeDir, t0);
    }
    sizeAfterFirst = fs::file_size(dbFile);
    {
        Store store(dbFile.string());
        store.take(treeDir, t0);
    }
    // the first snapshot stores the whole tree
    CHECK(sizeAfterFirst > 100000);
    // the second only points at the first
    CHECK(fs::file_size(dbFile) - sizeAfterFirst < 1024);
}

static void testDiffBetweenSnapshotsReportsTheChangeAndSkipsSharedSubtrees() {
    TempDir work;
    const fs::path treeDir = work.path / "tree";
    writeGrid(treeDir);

    Store store((work.path / "snap.xdb").string());
    store.take(treeDir, t0);
    writeFile(treeDir / "dir07/file03.txt", "edited", 1700000009000);
    store.take(treeDir, t0);

    const Diff result = diff(store.snapshot(0)->tree, store.snapshot(1)->tree);
    CHECK_EQ(describe(result.changes), "M dir07/file03.txt\n");
    CHECK_EQ(result.compared, 2u);
    // 29 other directories, and the 19 other files of dir07
    CHECK_EQ(result.skipped, 48u);
}

static void testTakeRejectsAPathThatIsNotADirectory() {
    TempDir work;
    writeFile(work.path / "file.txt", "not a dir");

    Store store((work.path / "snap.xdb").string());
    CHECK_THROWS(store.take(work.path / "file.txt"), std::invalid_argument);
    CHECK_THROWS(store.take(work.path / "missing"), std::invalid_argument);
    CHECK_EQ(store.snapshots().size(), 0u);
}

static void testPreviousSnapshotIsTheLatestEarlierSnapshotOfTheSameRoot() {
    TempDir work;
    writeFile(work.path / "a/a.txt", "hello", 1700000000000);
    writeFile(work.path / "b/b.txt", "world!", 1700000001000);

    Store store((work.path / "snap.xdb").string());
    store.take(work.path / "a", t0);
    store.take(work.path / "b", t0);
    store.take(work.path / "a", t1);
    // skips the snapshot of b in between
    CHECK_EQ(store.previousSnapshot(2)->id, 0u);
    // b has no earlier snapshot
    CHECK(!store.previousSnapshot(1));
    CHECK(!store.previousSnapshot(0));
    CHECK(!store.previousSnapshot(3));
}

static void testAReadOnlyStoreReadsWhileAnotherOneHoldsTheWriteLock() {
    TempDir work;
    writeFile(work.path / "tree/a.txt", "hello", 1700000000000);
    const std::string dbFile = (work.path / "snap.xdb").string();

    // a database that doesn't exist yet has no snapshots, and stays that way
    CHECK_EQ(Store(dbFile, Store::Mode::ReadOnly).snapshots().size(), 0u);
    CHECK(!fs::exists(dbFile));

    Store writer(dbFile);
    writer.take(work.path / "tree", t0);
    Store reader(dbFile, Store::Mode::ReadOnly);
    CHECK_EQ(reader.snapshots().size(), 1u);
    CHECK_THROWS(reader.take(work.path / "tree", t0), std::logic_error);
}

// cli

struct Result {
    int code;
    std::string output;
};

static Result run(const std::vector<std::string> &args, std::optional<int64_t> now = std::nullopt) {
    std::ostringstream out;
    const int code = snap::run(args, out, out, now);
    return {code, out.str()};
}

#define CHECK_RUN(result, expectedCode, expectedOutput) \
    do {                                                \
        const Result result_ = (result);                \
        CHECK_EQ(result_.output, (expectedOutput));     \
        CHECK_EQ(result_.code, (expectedCode));         \
    } while (0)

static void testTakeThenListShowsTheSnapshot() {
    TempDir work;
    const std::string treeDir = (work.path / "tree").string();
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(work.path / "tree/a.txt", "hello", 1700000000000);

    CHECK_RUN(run({"--db", db, "take", treeDir}, t0), 0, "Snapshot 0 of " + treeDir + "\n");
    CHECK_RUN(run({"--db", db, "list"}), 0, "0  2026-09-15T10:00:00.000Z  " + treeDir + "\n");
}

static void testLsListsADirectoryInsideASnapshot() {
    TempDir work;
    const fs::path treeDir = work.path / "tree";
    const std::string tree = treeDir.string();
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(treeDir / "a.txt", "hello", 1700000000000);
    writeFile(treeDir / "sub/b.txt", "world!", 1700000001000);

    CHECK_RUN(run({"--db", db, "ls"}), 1, "No snapshot yet\n");
    run({"--db", db, "take", tree}, t0);
    writeFile(treeDir / "sub/c.txt", "hello, world", 1700000002123);
    run({"--db", db, "take", tree}, t1);

    // a path on disk is listed from the latest snapshot that has it, after
    // a line that says which snapshot, and of which directory
    const std::string latest = "Snapshot 1 of " + tree + "\n";
    CHECK_RUN(run({"--db", db, "ls", tree}), 0,
              latest + "         5  2023-11-14T22:13:20.000Z  a.txt\n"
                       "         -                            sub/\n");
    CHECK_RUN(run({"--db", db, "ls", tree + "/sub"}), 0,
              latest + "         6  2023-11-14T22:13:21.000Z  b.txt\n"
                       "        12  2023-11-14T22:13:22.123Z  c.txt\n");
    // --at selects an older snapshot, and a path inside it
    CHECK_RUN(run({"--db", db, "ls", "--at", "0", "sub"}), 0,
              "Snapshot 0 of " + tree + "\n         6  2023-11-14T22:13:21.000Z  b.txt\n");
    CHECK_RUN(run({"--db", db, "ls", "--at", "0"}), 0,
              "Snapshot 0 of " + tree +
                  "\n"
                  "         5  2023-11-14T22:13:20.000Z  a.txt\n"
                  "         -                            sub/\n");
    // a file is listed by itself
    CHECK_RUN(run({"--db", db, "ls", tree + "/sub/b.txt"}), 0, latest + "         6  2023-11-14T22:13:21.000Z  sub/b.txt\n");
    // a missing path or snapshot is an error
    CHECK_RUN(run({"--db", db, "ls", tree + "/sub/nope.txt"}), 1, latest + "No such path: sub/nope.txt\n");
    CHECK_RUN(run({"--db", db, "ls", work.path.string()}), 1, "No snapshot of " + work.path.string() + "\n");
    CHECK_RUN(run({"--db", db, "ls", tree + "2"}), 1, "No snapshot of " + tree + "2\n");
    CHECK_RUN(run({"--db", db, "ls", "--at", "7"}), 1, "No snapshot 7\n");
    CHECK_RUN(run({"--db", db, "ls", "--at", "latest"}), 1, "No snapshot latest\n");
}

static void testLsWithoutAPathListsTheSnapshottedDirectories() {
    TempDir work;
    const fs::path a = work.path / "a";
    const fs::path b = work.path / "b";
    const fs::path inner = a / "inner";
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(a / "a.txt", "hello", 1700000000000);
    writeFile(inner / "i.txt", "inside", 1700000001000);
    writeFile(b / "b.txt", "world!", 1700000001000);
    run({"--db", db, "take", b.string()}, t0);
    run({"--db", db, "take", a.string()}, t0);
    run({"--db", db, "take", inner.string()}, t0);
    run({"--db", db, "take", b.string()}, t1);

    // each directory once, in order, with its latest snapshot
    CHECK_RUN(run({"--db", db, "ls"}), 0,
              "1  2026-09-15T10:00:00.000Z  " + a.string() +
                  "/\n"
                  "2  2026-09-15T10:00:00.000Z  " +
                  inner.string() +
                  "/\n"
                  "3  2026-09-15T11:30:00.000Z  " +
                  b.string() + "/\n");

    // a path in two snapshotted directories comes from the innermost one
    CHECK_RUN(run({"--db", db, "ls", inner.string()}), 0,
              "Snapshot 2 of " + inner.string() + "\n         6  2023-11-14T22:13:21.000Z  i.txt\n");
    CHECK_RUN(run({"--db", db, "ls", a.string()}), 0,
              "Snapshot 1 of " + a.string() +
                  "\n"
                  "         5  2023-11-14T22:13:20.000Z  a.txt\n"
                  "         -                            inner/\n");

    // a relative path is relative to the current directory, as for take
    const fs::path cwd = fs::current_path();
    fs::current_path(work.path);
    const Result relative = run({"--db", db, "ls", "b"});
    fs::current_path(cwd);
    CHECK_EQ(relative.output, "Snapshot 3 of " + b.string() + "\n         6  2023-11-14T22:13:21.000Z  b.txt\n");

    // and a directory that's gone, like an unmounted drive, is still listed
    fs::remove_all(b);
    CHECK_RUN(run({"--db", db, "ls", (b / "b.txt").string()}), 0,
              "Snapshot 3 of " + b.string() + "\n         6  2023-11-14T22:13:21.000Z  b.txt\n");
}

static void testLsRootSelectsTheLatestSnapshotOfADirectory() {
    TempDir work;
    const fs::path a = work.path / "a";
    const fs::path b = work.path / "b";
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(a / "a.txt", "hello", 1700000000000);
    writeFile(b / "b.txt", "world!", 1700000001000);
    run({"--db", db, "take", a.string()}, t0);
    run({"--db", db, "take", b.string()}, t0);
    writeFile(a / "a2.txt", "again", 1700000002000);
    run({"--db", db, "take", a.string()}, t1);
    run({"--db", db, "take", b.string()}, t1);

    const std::string latestOfA = "Snapshot 2 of " + a.string() +
                                  "\n"
                                  "         5  2023-11-14T22:13:20.000Z  a.txt\n"
                                  "         5  2023-11-14T22:13:22.000Z  a2.txt\n";
    CHECK_RUN(run({"--db", db, "ls", "--root", a.string()}), 0, latestOfA);
    // the same directory, written another way
    CHECK_RUN(run({"--db", db, "ls", "--root", a.string() + "/"}), 0, latestOfA);
    CHECK_RUN(run({"--db", db, "ls", "--root", (b / ".." / "a").string()}), 0, latestOfA);
    // with a path inside it
    CHECK_RUN(run({"--db", db, "ls", "--root", a.string(), "a.txt"}), 0,
              "Snapshot 2 of " + a.string() + "\n         5  2023-11-14T22:13:20.000Z  a.txt\n");
    // a directory that's gone, like an unmounted drive, still has its snapshots
    fs::remove_all(b);
    CHECK_RUN(run({"--db", db, "ls", "--root", b.string()}), 0,
              "Snapshot 3 of " + b.string() + "\n         6  2023-11-14T22:13:21.000Z  b.txt\n");
    // one that was never snapshotted is an error
    CHECK_RUN(run({"--db", db, "ls", "--root", work.path.string()}), 1, "No snapshot of " + work.path.string() + "\n");
    // --root and --at both choose a snapshot, so they don't go together
    CHECK_RUN(run({"--db", db, "ls", "--root", a.string(), "--at", "0"}), 2, std::string(usage) + "\n");
}

static void writeThreeFiles(const fs::path &treeDir) {
    writeFile(treeDir / "a.txt", "hello", 1700000000000);
    writeFile(treeDir / "sub/b.txt", "world!", 1700000001000);
    writeFile(treeDir / "keep/k.txt", "kept", 1700000001000);
}

static void addModifyAndRemove(const fs::path &treeDir) {
    fs::remove(treeDir / "a.txt");
    writeFile(treeDir / "new.txt", "new", 1700000003000);
    writeFile(treeDir / "sub/b.txt", "hello, world", 1700000002000);
}

static void testDiffPrintsChangesAndASummaryOfTheComparison() {
    TempDir work;
    const fs::path treeDir = work.path / "tree";
    const std::string db = (work.path / "snap.xdb").string();
    writeThreeFiles(treeDir);
    run({"--db", db, "take", treeDir.string()}, t0);
    addModifyAndRemove(treeDir);
    run({"--db", db, "take", treeDir.string()}, t1);

    CHECK_RUN(run({"--db", db, "diff", "0", "1"}), 0,
              "D  a.txt\n"
              "A  new.txt\n"
              "M  sub/b.txt\n"
              "3 changes. Compared 2 directories, skipped 1 shared subtree.\n");
    CHECK_RUN(run({"--db", db, "diff", "1", "1"}), 0, "No changes. Compared 0 directories, skipped 1 shared subtree.\n");
    CHECK_RUN(run({"--db", db, "diff", "0", "7"}), 1, "No snapshot 7\n");
    CHECK_RUN(run({"--db", db, "diff", "x", "1"}), 1, "No snapshot x\n");
}

static void testAnUnknownOrIncompleteCommandPrintsUsage() {
    TempDir work;
    const std::string db = (work.path / "snap.xdb").string();
    const std::string expected = std::string(usage) + "\n";

    CHECK_RUN(run({"--db", db, "frobnicate"}), 2, expected);
    CHECK_RUN(run({"--db", db}), 2, expected);
    CHECK_RUN(run({"--db", db, "diff", "0"}), 2, expected);
    // usage does not create a database, and neither does reading
    CHECK_RUN(run({"--db", db, "list"}), 0, "");
    CHECK(!fs::exists(db));
}

static void testTakeOfAMissingDirectoryIsAnError() {
    TempDir work;
    const std::string db = (work.path / "snap.xdb").string();
    const std::string missing = (work.path / "nope").string();

    CHECK_RUN(run({"--db", db, "take", missing}), 1, "Not a directory: " + missing + "\n");
    // nothing was recorded
    CHECK_RUN(run({"--db", db, "list"}), 0, "");
}

// The Clojure version of snap writes databases whose header says "clj1",
// and whose layout is different.
static void testADatabaseWrittenByAnotherProgramIsRefusedAndLeftAlone() {
    TempDir work;
    const std::string db = (work.path / "other.xdb").string();
    writeFile(work.path / "tree/a.txt", "hello", 1700000000000);
    {
        xitdb::FileOptions options;
        options.hashId = {'c', 'l', 'j', '1'};
        xitdb::Database other = xitdb::Database::openFile(db, options);
        const xitdb::WriteArrayList history(other.rootCursor());
        history.appendContext(std::nullopt, [](xitdb::WriteCursor &cursor) { cursor.write("not a snapshot"); });
    }
    const uintmax_t size = fs::file_size(db);

    const std::string expected = db + " was written by another program (its hash id is \"clj1\", not \"sha1\"). "
                                      "Choose another file with --db or $SNAP_DB.\n";
    CHECK_RUN(run({"--db", db, "take", (work.path / "tree").string()}), 1, expected);
    CHECK_RUN(run({"--db", db, "list"}), 1, expected);
    CHECK_EQ(fs::file_size(db), size);
}

static void testTakeSummarizesChangesSinceThePreviousSnapshotOfTheSameDirectory() {
    TempDir work;
    const fs::path treeDir = work.path / "tree";
    const std::string db = (work.path / "snap.xdb").string();
    writeThreeFiles(treeDir);
    run({"--db", db, "take", treeDir.string()}, t0);
    addModifyAndRemove(treeDir);

    // counts by kind of change, then the comparison stats
    CHECK_RUN(run({"--db", db, "take", treeDir.string()}, t1), 0,
              "Snapshot 1 of " + treeDir.string() +
                  "\n"
                  "Since snapshot 0: 1 added, 1 modified, 1 removed. "
                  "Compared 2 directories, skipped 1 shared subtree.\n");
    // an unchanged tree says so
    CHECK_RUN(run({"--db", db, "take", treeDir.string()}, t1), 0,
              "Snapshot 2 of " + treeDir.string() +
                  "\n"
                  "Since snapshot 1: no changes. "
                  "Compared 0 directories, skipped 1 shared subtree.\n");
    // and the first snapshot still has the file that was deleted since
    CHECK_RUN(run({"--db", db, "ls", "--at", "0", "a.txt"}), 0,
              "Snapshot 0 of " + treeDir.string() + "\n         5  2023-11-14T22:13:20.000Z  a.txt\n");
}

static void testTakeReportsWhatItSkipped() {
    TempDir work;
    const std::string treeDir = (work.path / "tree").string();
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(work.path / "tree/a.txt", "hello");
    writeFile(work.path / "tree/locked/x.txt", "x");
    const Unreadable locked(work.path / "tree/locked");

    CHECK_RUN(run({"--db", db, "take", treeDir}, t0), 0,
              "Snapshot 0 of " + treeDir + "\nSkipped " + treeDir + "/locked: Permission denied\n");
    CHECK_RUN(run({"--db", db, "ls", treeDir}), 0, run({"--db", db, "ls", treeDir + "/a.txt"}).output);
}

static void testTakeAcceptsHashingOptions() {
    TempDir work;
    const std::string treeDir = (work.path / "tree").string();
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(work.path / "tree/a.txt", "hello");

    CHECK_RUN(run({"--db", db, "take", "--full-hash", "--jobs", "3", treeDir}, t0), 0, "Snapshot 0 of " + treeDir + "\n");
    CHECK_EQ(run({"--db", db, "take", "--jobs", "0", treeDir}, t0).code, 2);
    CHECK_EQ(run({"--db", db, "take", "--jobs", "x", treeDir}, t0).code, 2);
}

// listing

// on macOS, a scan lists directories with getattrlistbulk, which gets the
// names, types, sizes and mtimes of a whole directory at once. that has to
// describe the tree exactly as std::filesystem does, or a snapshot taken
// one way would see every file as changed in a snapshot taken the other.
static void testBothWaysOfListingDescribeTheSameTree() {
    using namespace std::chrono;
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello", 1700000000000);
    writeFile(dir.path / "sub/b.txt", "world!", 1);
    writeFile(dir.path / "sub/deep/c.bin", letters(1000));
    fs::create_directories(dir.path / "empty");
    fs::create_symlink("a.txt", dir.path / "link");
    fs::create_directory_symlink("sub", dir.path / "dirlink");
    // a sub-millisecond part, which both round down
    fs::last_write_time(dir.path / "sub/deep/c.bin",
                        file_clock::from_sys(sys_time<nanoseconds>(nanoseconds(1700000000123999999))));

    Trees trees;
    ScanOptions portable = sampling(Hashing::None);
    portable.portableListing = true;
    const xitdb::ReadCursor a = trees.store(scan(dir.path, std::nullopt, portable));
    const xitdb::ReadCursor b = trees.store(scan(dir.path, std::nullopt, sampling(Hashing::None)));

    for (const xitdb::ReadCursor &tree : {a, b}) {
        CHECK_EQ(names(tree), "a.txt empty/ sub/ ");
        CHECK_EQ(names(*nodeAt(tree, "sub")), "b.txt deep/ ");
        CHECK_EQ(readFile(*nodeAt(tree, "a.txt")).mtime, 1700000000000);
        CHECK_EQ(readFile(*nodeAt(tree, "sub/b.txt")).mtime, 1);
        CHECK_EQ(readFile(*nodeAt(tree, "sub/deep/c.bin")).mtime, 1700000000123);
        CHECK_EQ(readFile(*nodeAt(tree, "sub/deep/c.bin")).size, 1000u);
    }
    CHECK_EQ(describe(diff(a, b).changes), "");
}

static void testAnUnreadableDirectoryToListIsSkippedEitherWay() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello");
    writeFile(dir.path / "locked/x.txt", "x");
    const Unreadable locked(dir.path / "locked");

    for (const bool portableListing : {true, false}) {
        std::vector<Skipped> skipped;
        ScanOptions options;
        options.portableListing = portableListing;
        options.skipped = &skipped;
        Trees trees;
        CHECK_EQ(names(trees.store(scan(dir.path, std::nullopt, options))), "a.txt ");
        CHECK_EQ(describe(skipped), (dir.path / "locked").string() + ": Permission denied\n");
    }
    // the scanned directory itself has to be readable
    const Unreadable root(dir.path);
    CHECK_THROWS(scan(dir.path), fs::filesystem_error);
}

// no hashes

static void testANoHashScanRecordsOnlySizesAndMtimes() {
    TempDir dir;
    writeFile(dir.path / "small.txt", "hello", 1700000000000);
    writeFile(dir.path / "big.bin", letters(450), 1700000000000);

    Trees trees;
    ScanProgress progress;
    ScanOptions options = sampling(Hashing::None);
    options.progress = &progress;
    const xitdb::ReadCursor tree = trees.store(scan(dir.path, std::nullopt, options));
    for (const char *name : {"small.txt", "big.bin"}) {
        const FileNode file = readFile(*nodeAt(tree, name));
        CHECK(!file.hash);
        CHECK(!file.sampling);
        CHECK_EQ(file.mtime, 1700000000000);
    }
    CHECK_EQ(readFile(*nodeAt(tree, "big.bin")).size, 450u);
    CHECK_EQ(progress.counts().files, 2u);
    CHECK_EQ(progress.counts().hashed, 0u);
    CHECK_EQ(progress.counts().bytes, 0u);
}

// any hash is better than none, so a no-hash scan keeps them. a scan that
// hashes doesn't keep a file without one.
static void testANoHashScanKeepsHashesAndAHashingScanAddsThem() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello", 1700000000000);

    Trees trees;
    const xitdb::ReadCursor hashed = trees.store(scan(dir.path, std::nullopt, sampling()));
    CHECK(std::holds_alternative<StoredNode>(scan(dir.path, hashed, sampling(Hashing::None))));

    const xitdb::ReadCursor unhashed = trees.store(scan(dir.path, std::nullopt, sampling(Hashing::None)));
    CHECK(std::holds_alternative<StoredNode>(scan(dir.path, unhashed, sampling(Hashing::None))));
    const Node rehashed = scan(dir.path, unhashed, sampling());
    CHECK(!std::holds_alternative<StoredNode>(rehashed));
    CHECK_EQ(hashAt(trees.store(rehashed), "a.txt"), "aaf4c61ddcc5e8a2dabede0f3b482cd9aea9434d");
}

static void testDiffComparesAFileWithoutAHashBySizeAndMtime() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello", 1700000000000);

    Trees trees;
    const xitdb::ReadCursor unhashed = trees.store(scan(dir.path, std::nullopt, sampling(Hashing::None)));
    const xitdb::ReadCursor hashed = trees.store(scan(dir.path, unhashed, sampling()));
    CHECK_EQ(describe(diff(unhashed, hashed).changes), "");

    writeFile(dir.path / "a.txt", "HELLO", 1700000001000);
    const xitdb::ReadCursor changed = trees.store(scan(dir.path, hashed, sampling(Hashing::None)));
    CHECK_EQ(describe(diff(hashed, changed).changes), "M a.txt\n");
}

static void testTakeAcceptsNoHashButNotWithFullHash() {
    TempDir work;
    const std::string treeDir = (work.path / "tree").string();
    const std::string db = (work.path / "snap.xdb").string();
    writeFile(work.path / "tree/a.txt", "hello");

    CHECK_RUN(run({"--db", db, "take", "--no-hash", treeDir}, t0), 0, "Snapshot 0 of " + treeDir + "\n");
    CHECK_EQ(run({"--db", db, "take", "--no-hash", "--full-hash", treeDir}, t0).code, 2);
}

// progress

static void testScanCountsItsProgress() {
    TempDir dir;
    writeFile(dir.path / "a.txt", "hello", 1700000000000);
    writeFile(dir.path / "sub/b.txt", "world!", 1700000000000);
    writeFile(dir.path / "sub/big.bin", letters(450), 1700000000000);

    Trees trees;
    ScanProgress first;
    ScanOptions options = sampling();
    options.progress = &first;
    const xitdb::ReadCursor prev = trees.store(scan(dir.path, std::nullopt, options));
    ProgressCounts counts = first.counts();
    CHECK_EQ(counts.dirs, 2u);
    CHECK_EQ(counts.files, 3u);
    CHECK_EQ(counts.hashed, 3u);
    // all of the small files, and 6 samples of 10 bytes of the big one
    CHECK_EQ(counts.bytes, 5u + 6u + 60u);
    // the tree is listed before it is scanned
    CHECK_EQ(counts.listedDirs, 2u);
    CHECK_EQ(counts.listedFiles, 3u);
    CHECK(!counts.listing);

    // nothing to hash the second time
    ScanProgress second;
    options.progress = &second;
    scan(dir.path, prev, options);
    counts = second.counts();
    CHECK_EQ(counts.dirs, 2u);
    CHECK_EQ(counts.files, 3u);
    CHECK_EQ(counts.hashed, 0u);
    CHECK_EQ(counts.bytes, 0u);

    // the root's own files are hashed after its subdirectories are scanned,
    // and the root is the directory shown meanwhile
    CHECK_EQ(first.dir(), "");
}

static void testTheProgressLineFitsTheTerminal() {
    ProgressCounts listing;
    listing.listing = true;
    listing.listedFiles = 1234;
    listing.listedDirs = 56;
    CHECK_EQ(progressLine(listing, 0, "", 80), "Listing: 1234 files in 56 directories");

    // once the tree is listed, the share of its files that are done, rounded
    // down so that 100% means all of them
    ProgressCounts scanning{1463, 49, 1440, 4'900'000'000, 11887, 3000, false};
    CHECK_EQ(progressLine(scanning, 50.9e6, "Raw Footage", 120),
             "12.3%  Scanned 1463 of 11887 files in 49 directories, hashed 1440 (4.9 GB, avg 50.9 MB/s)  Raw Footage");
    scanning.files = 11886;
    CHECK_EQ(progressLine(scanning, 0, "", 120).substr(0, 7), "99.9%  ");
    scanning.files = 11887;
    CHECK_EQ(progressLine(scanning, 0, "", 120).substr(0, 7), "100.0% ");

    const ProgressCounts counts{1234, 56, 12, 3'400'000'000};
    // the speed is an average since the scan started
    const std::string start = "Scanned 1234 files in 56 directories, hashed 12 (3.4 GB, avg 450.0 MB/s)";
    CHECK_EQ(progressLine(counts, 450e6, "footage/day3/clips", 120), start + "  footage/day3/clips");
    // the directory loses its beginning first, then the line its end
    CHECK_EQ(progressLine(counts, 450e6, "footage/day3/clips", 84), start + "  .../clips");
    CHECK_EQ(progressLine(counts, 450e6, "footage/day3/clips", 60), start.substr(0, 59));

    CHECK_EQ(progressLine({1, 1, 1, 999}, 0, "", 80), "Scanned 1 file in 1 directory, hashed 1 (999 B)");
    CHECK_EQ(progressLine({0, 0, 0, 1500}, 2e12, "", 80), "Scanned 0 files in 0 directories, hashed 0 (1.5 kB, avg 2.0 TB/s)");

    // control characters in a name can't move the cursor, and a cut never
    // splits a character
    const std::string zeros = "Scanned 0 files in 0 directories, hashed 0 (0 B)";
    CHECK_EQ(progressLine({}, 0, "a\nb\x1b[2J\x7f", 80), zeros + "  a?b?[2J?");
    // a character outside ASCII may take 2 columns, like a CJK one, so it
    // counts as 2: "été/été/day3" then takes up to 16
    const std::string accents = "\xc3\xa9t\xc3\xa9/\xc3\xa9t\xc3\xa9/day3";
    CHECK_EQ(progressLine({}, 0, accents, zeros.size() + 19), zeros + "  " + accents);
    CHECK_EQ(progressLine({}, 0, accents, zeros.size() + 15), zeros + "  ...t\xc3\xa9/day3");
    std::string wide;
    for (int i = 0; i < 20; i++) wide += "\xe7\x95\x8c";
    CHECK_EQ(progressLine({}, 0, wide, 80), zeros + "  ..." + wide.substr(0, 13 * 3));
    // bytes that aren't valid UTF-8 become '?' too, one column each
    CHECK_EQ(progressLine({}, 0, "a" + std::string(40, '\x80'), 80), zeros + "  ..." + std::string(26, '?'));
    CHECK_EQ(progressLine({}, 0, "\xe7\x95/\xc3", 80), zeros + "  ??" "/?");
}

static void testTheProgressReporterDrawsOverItsLineAndClearsItAtTheEnd() {
    ScanProgress progress;
    progress.enter("footage");
    std::ostringstream terminal;
    {
        ProgressReporter reporter(progress, terminal, 80);
        reporter.draw();
    }
    CHECK_EQ(terminal.str(), "\r\x1b[KScanned 0 files in 1 directory, hashed 0 (0 B)  footage\r\x1b[K");

    // the width is asked for at every draw, as the terminal can be resized
    std::ostringstream resized;
    size_t width = 80;
    {
        ProgressReporter reporter(progress, resized, [&] { return width; });
        reporter.draw();
        width = 20;
        reporter.draw();
    }
    CHECK_EQ(resized.str(), "\r\x1b[KScanned 0 files in 1 directory, hashed 0 (0 B)  footage\r\x1b[KScanned 0 files in \r\x1b[K");

    // an average over less than a second isn't shown, as it swings too much
    ScanProgress started;
    started.setListing(true);
    started.setListing(false);
    started.addBytes(1000);
    std::ostringstream early;
    {
        ProgressReporter reporter(started, early, 80);
        reporter.draw();
    }
    CHECK_EQ(early.str(), "\r\x1b[KScanned 0 files in 0 directories, hashed 0 (1.0 kB)\r\x1b[K");

    // at the end, the line can be replaced with a summary that stays
    std::ostringstream finished;
    {
        ProgressReporter reporter(progress, finished, 80);
        reporter.draw();
        reporter.finish("Done");
    }
    CHECK_EQ(finished.str(), "\r\x1b[KScanned 0 files in 1 directory, hashed 0 (0 B)  footage\r\x1b[KDone\n");

    // a take that's over before the first update draws nothing but its
    // summary, which goes to the terminal, while the results go to `out`
    TempDir work;
    writeFile(work.path / "tree/a.txt", "hello");
    std::ostringstream out, quick;
    CHECK_EQ(snap::run({"--db", (work.path / "snap.xdb").string(), "take", (work.path / "tree").string()}, out, out,
                       t0, &quick),
             0);
    const std::string summary = quick.str();
    const std::string start = "Scanned 1 file in 1 directory, hashed 1 (5 B";
    CHECK_EQ(summary.substr(0, start.size()), start);
    CHECK(summary.find(" s (listing ") != std::string::npos);
    CHECK_EQ(summary.substr(summary.size() - 4), " s)\n");
    CHECK_EQ(out.str(), "Snapshot 0 of " + (work.path / "tree").string() + "\n");
}

static void testTheSummarySaysHowLongItTook() {
    const ProgressCounts counts{191680, 32901, 1234, 5'600'000'000};
    // the average speed is over the time after the listing
    const std::string start = "Scanned 191680 files in 32901 directories, hashed 1234 (5.6 GB, avg ";
    CHECK_EQ(summaryLine(counts, 1.234, 0.4), start + "6.7 GB/s) in 1.23 s (listing 0.40 s)");
    CHECK_EQ(summaryLine(counts, 12.34, 7.9), start + "1.3 GB/s) in 12.3 s (listing 7.90 s)");
    CHECK_EQ(summaryLine(counts, 75.5, 61.0), start + "386.2 MB/s) in 1 min 15.5 s (listing 1 min 1.0 s)");
    CHECK_EQ(summaryLine(counts, 3725.0, 0.0), start + "1.5 MB/s) in 62 min 5.0 s (listing 0.00 s)");
    // no speed without bytes, or without time
    CHECK_EQ(summaryLine({1, 1, 0, 0}, 2.0, 1.0), "Scanned 1 file in 1 directory, hashed 0 (0 B) in 2.00 s (listing 1.00 s)");
    CHECK_EQ(summaryLine({1, 1, 1, 5}, 1.0, 1.0), "Scanned 1 file in 1 directory, hashed 1 (5 B) in 1.00 s (listing 1.00 s)");
}

int main() {
    try {
        testSha1MatchesXitdbInChunksOfAnySize();

        testScanDescribesFilesAndDirectories();
        testScanSkipsAndReportsWhatItCannotRead();
        testScanOfAnUnchangedDirectoryIsThePreviousTreeItself();
        testScanKeepsThePreviousNodeForDirectoriesWithoutChanges();
        testScanTrustsSizeAndMtimeOfAPreviouslySeenFile();
        testScanFollowsEntriesThatAreRemovedOrChangeType();
        testBothWaysOfListingDescribeTheSameTree();
        testAnUnreadableDirectoryToListIsSkippedEitherWay();
        testScanSamplesFilesAboveTheThreshold();
        testASampledHashChangesWithTheSampledBytesOnly();
        testASampledHashCoversTheWholeLastBlock();
        testAFullHashScanHashesEveryByteOfLargeFiles();
        testAFullHashScanReplacesSampledHashes();
        testDiffComparesSampledAndFullHashesBySizeAndMtime();
        testScanGivesTheSameTreeWithAnyNumberOfJobs();
        testDiffReportsAddedRemovedAndModifiedPathsInOrder();
        testNodeAtResolvesASlashSeparatedPath();

        testTakeRecordsASnapshotThatListsAndReadsBack();
        testARepeatSnapshotOfAnUnchangedTreeBarelyGrowsTheDatabase();
        testDiffBetweenSnapshotsReportsTheChangeAndSkipsSharedSubtrees();
        testTakeRejectsAPathThatIsNotADirectory();
        testPreviousSnapshotIsTheLatestEarlierSnapshotOfTheSameRoot();
        testAReadOnlyStoreReadsWhileAnotherOneHoldsTheWriteLock();

        testTakeThenListShowsTheSnapshot();
        testLsListsADirectoryInsideASnapshot();
        testLsWithoutAPathListsTheSnapshottedDirectories();
        testLsRootSelectsTheLatestSnapshotOfADirectory();
        testDiffPrintsChangesAndASummaryOfTheComparison();
        testAnUnknownOrIncompleteCommandPrintsUsage();
        testTakeOfAMissingDirectoryIsAnError();
        testADatabaseWrittenByAnotherProgramIsRefusedAndLeftAlone();
        testTakeSummarizesChangesSinceThePreviousSnapshotOfTheSameDirectory();
        testTakeReportsWhatItSkipped();
        testTakeAcceptsHashingOptions();

        testANoHashScanRecordsOnlySizesAndMtimes();
        testANoHashScanKeepsHashesAndAHashingScanAddsThem();
        testDiffComparesAFileWithoutAHashBySizeAndMtime();
        testTakeAcceptsNoHashButNotWithFullHash();

        testScanCountsItsProgress();
        testTheProgressLineFitsTheTerminal();
        testTheProgressReporterDrawsOverItsLineAndClearsItAtTheEnd();
        testTheSummarySaysHowLongItTook();
    } catch (const std::exception &error) {
        std::cerr << "unexpected exception: " << error.what() << "\n";
        return 1;
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all tests passed\n";
    return 0;
}
