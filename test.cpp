// Tests for the C++ bindings. These check that the bindings faithfully
// expose xitdb, not xitdb itself, which has its own tests.
//
//   zig build test

#include "xitdb.hpp"

#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace xitdb;

static int failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ") failed\n"; \
            failures++;                                                               \
        }                                                                             \
    } while (0)

// checks that `expr` throws an xitdb::Error with the given name
#define CHECK_ERROR(expr, name)                                                                     \
    do {                                                                                            \
        std::string thrown = "nothing";                                                             \
        try {                                                                                       \
            (void)(expr);                                                                           \
        } catch (const Error &err) {                                                                \
            thrown = err.what();                                                                    \
        }                                                                                           \
        if (thrown != (name)) {                                                                     \
            std::cerr << __FILE__ << ":" << __LINE__ << ": expected " << (name) << ", got " << thrown << "\n"; \
            failures++;                                                                             \
        }                                                                                           \
    } while (0)

static std::vector<std::string> readAll(Iterator iter) {
    std::vector<std::string> items;
    for (const ReadCursor &item : iter) items.push_back(item.readBytes());
    return items;
}

static std::vector<std::string> readAllKeys(Iterator iter) {
    std::vector<std::string> keys;
    for (const ReadCursor &entry : iter) keys.push_back(entry.readKeyValuePair().keyCursor.readBytes());
    return keys;
}

using Strings = std::vector<std::string>;

// runs `fn` in a transaction against a top-level history list
static void transact(Database &db, const std::function<void(const WriteHashMap &)> &fn) {
    const WriteArrayList history(db.rootCursor());
    history.appendContext(history.getSlot(-1), [&](WriteCursor &cursor) { fn(WriteHashMap(cursor)); });
}

static ReadHashMap latest(Database &db) {
    return ReadHashMap(*ReadArrayList(db.rootCursor()).getCursor(-1));
}

static void testScalars(Database &db) {
    const std::string longText(1000, 'x');
    const std::string withZero("a\0b", 3);

    transact(db, [&](const WriteHashMap &moment) {
        moment.put(sha1("uint"), Uint{UINT64_MAX});
        moment.put(sha1("int"), Int{-42});
        moment.put(sha1("float"), Float{-1.5});
        moment.put(sha1("short"), "hello");
        moment.put(sha1("long"), longText);
        moment.put(sha1("zero"), withZero);
        moment.put(sha1("empty"), "");
        moment.put(sha1("tagged-short"), Bytes{"hi", FormatTag{'a', 'b'}});
        moment.put(sha1("tagged-long"), Bytes{longText, FormatTag{'c', 'd'}});
    });

    const ReadHashMap moment = latest(db);
    CHECK(moment.getCursor(sha1("uint"))->readUint() == UINT64_MAX);
    CHECK(moment.getCursor(sha1("int"))->readInt() == -42);
    CHECK(moment.getCursor(sha1("float"))->readFloat() == -1.5);
    CHECK_ERROR(moment.getCursor(sha1("int"))->readUint(), "UnexpectedTag");
    CHECK_ERROR(moment.getCursor(sha1("int"))->readBytes(), "UnexpectedTag");

    // byte arrays of 8 bytes or fewer are stored inline in the slot
    CHECK(moment.getCursor(sha1("short"))->tag() == Tag::ShortBytes);
    CHECK(moment.getCursor(sha1("short"))->readBytes() == "hello");
    CHECK(moment.getCursor(sha1("short"))->count() == 5);
    CHECK(moment.getCursor(sha1("long"))->tag() == Tag::Bytes);
    CHECK(moment.getCursor(sha1("long"))->readBytes() == longText);
    CHECK(moment.getCursor(sha1("zero"))->readBytes() == withZero);
    CHECK(moment.getCursor(sha1("empty"))->readBytes().empty());
    CHECK(moment.getCursor(sha1("long"))->readBytes(1000) == longText);
    CHECK_ERROR(moment.getCursor(sha1("long"))->readBytes(999), "StreamTooLong");

    CHECK(!moment.getCursor(sha1("short"))->readBytesObject().formatTag);
    const BytesObject taggedShort = moment.getCursor(sha1("tagged-short"))->readBytesObject();
    CHECK(taggedShort.value == "hi");
    CHECK((taggedShort.formatTag == FormatTag{'a', 'b'}));
    const BytesObject taggedLong = moment.getCursor(sha1("tagged-long"))->readBytesObject();
    CHECK(taggedLong.value == longText);
    CHECK((taggedLong.formatTag == FormatTag{'c', 'd'}));

    CHECK(!moment.getCursor(sha1("missing")));
    CHECK(!moment.getSlot(sha1("missing")));
}

static void testHashCollections(Database &db) {
    transact(db, [](const WriteHashMap &moment) {
        const WriteHashMap map(moment.putCursor(sha1("map")));
        map.putKey(sha1("a"), "a");
        map.put(sha1("a"), Uint{1});
        map.putKey(sha1("b"), "b");
        map.put(sha1("b"), Uint{2});
        CHECK(map.remove(sha1("b")));
        CHECK(!map.remove(sha1("b")));

        const WriteCountedHashMap counted(moment.putCursor(sha1("counted-map")));
        counted.put(sha1("a"), Uint{1});
        counted.put(sha1("b"), Uint{2});
        counted.put(sha1("b"), Uint{3});
        CHECK(counted.count() == 2);
        CHECK(counted.getCursor(sha1("b"))->readUint() == 3);
        CHECK(!counted.getSlot(sha1("missing")));
        CHECK(counted.getKeyValuePair(sha1("a"))->valueCursor.readUint() == 1);

        const WriteHashSet set(moment.putCursor(sha1("set")));
        set.put(sha1("a"), "a");
        set.put(sha1("b"), "b");
        CHECK(set.remove(sha1("a")));

        const WriteCountedHashSet countedSet(moment.putCursor(sha1("counted-set")));
        countedSet.put(sha1("a"), "a");
        countedSet.put(sha1("a"), "a");
        countedSet.put(sha1("b"), "b");
        CHECK(countedSet.count() == 2);
        CHECK(countedSet.contains(sha1("a")));
        CHECK(countedSet.getCursor(sha1("b"))->readBytes() == "b");
    });

    const ReadHashMap moment = latest(db);

    const ReadHashMap map(*moment.getCursor(sha1("map")));
    CHECK(map.getCursor(sha1("a"))->readUint() == 1);
    CHECK(map.getKeyCursor(sha1("a"))->readBytes() == "a");
    CHECK(!map.getCursor(sha1("b")));
    const auto pair = map.getKeyValuePair(sha1("a"));
    CHECK(pair && pair->keyCursor.readBytes() == "a" && pair->valueCursor.readUint() == 1 && pair->hash == sha1("a"));
    CHECK((readAllKeys(map.iterator()) == Strings{"a"}));

    const ReadCountedHashMap counted(*moment.getCursor(sha1("counted-map")));
    CHECK(counted.count() == 2);
    CHECK(counted.getCursor(sha1("b"))->readUint() == 3);

    const ReadHashSet set(*moment.getCursor(sha1("set")));
    CHECK(!set.contains(sha1("a")));
    CHECK(set.contains(sha1("b")));
    CHECK(set.getCursor(sha1("b"))->readBytes() == "b");

    const ReadCountedHashSet countedSet(*moment.getCursor(sha1("counted-set")));
    CHECK(countedSet.count() == 2);

    // the wrong kind of collection is an error, but a missing one is just empty
    CHECK_ERROR(ReadArrayList(*moment.getCursor(sha1("map"))), "UnexpectedTag");
    CHECK_ERROR(ReadCountedHashMap(*moment.getCursor(sha1("map"))), "UnexpectedTag");
}

static void testLists(Database &db) {
    transact(db, [](const WriteHashMap &moment) {
        const WriteArrayList list(moment.putCursor(sha1("list")));
        for (const char *item : {"a", "b", "c", "d"}) list.append(item);
        list.put(0, "A");
        list.put(-1, "D");
        list.slice(3);

        const WriteLinkedArrayList other(moment.putCursor(sha1("other")));
        other.append("y");
        other.append("z");

        const WriteLinkedArrayList linked(moment.putCursor(sha1("linked")));
        for (const char *item : {"a", "b", "c", "d", "e"}) linked.append(item);
        linked.insert(1, "inserted");
        linked.remove(0);
        linked.slice(1, 3);
        linked.concat(other.slot());
    });

    const ReadHashMap moment = latest(db);

    const ReadArrayList list(*moment.getCursor(sha1("list")));
    CHECK(list.count() == 3);
    CHECK((readAll(list.iterator()) == Strings{"A", "b", "c"}));
    CHECK((readAll(list.iteratorFrom(1)) == Strings{"b", "c"}));
    CHECK((readAll(list.iteratorFrom(-1)) == Strings{"c"}));
    CHECK(list.getCursor(-1)->readBytes() == "c");
    CHECK(!list.getCursor(3));

    const ReadLinkedArrayList linked(*moment.getCursor(sha1("linked")));
    CHECK((readAll(linked.iterator()) == Strings{"b", "c", "d", "y", "z"}));
    CHECK((readAll(linked.iteratorFrom(3)) == Strings{"y", "z"}));
    CHECK(linked.count() == 5);
}

static void testSortedCollections(Database &db) {
    transact(db, [](const WriteHashMap &moment) {
        const WriteSortedMap map(moment.putCursor(sha1("sorted-map")));
        for (const char *key : {"dave", "alice", "carol", "dan", "bob", "eve"}) map.put(key, key);
        CHECK(map.remove("eve"));
        CHECK(!map.remove("eve"));

        const WriteSortedSet set(moment.putCursor(sha1("sorted-set")));
        for (const char *key : {"b", "c", "a", "b"}) set.put(key);
    });

    const ReadHashMap moment = latest(db);

    const ReadSortedMap map(*moment.getCursor(sha1("sorted-map")));
    CHECK(map.count() == 5);
    CHECK((readAllKeys(map.iterator()) == Strings{"alice", "bob", "carol", "dan", "dave"}));
    CHECK((readAllKeys(map.iteratorFrom("c")) == Strings{"carol", "dan", "dave"}));
    CHECK((readAllKeys(map.iteratorFromIndex(3)) == Strings{"dan", "dave"}));
    CHECK(map.getCursor("dan")->readBytes() == "dan");
    CHECK(!map.getCursor("zed"));
    CHECK(map.getIndexKeyValuePair(0)->keyCursor.readBytes() == "alice");
    CHECK(map.getIndexKeyValuePair(-1)->keyCursor.readBytes() == "dave");
    CHECK(map.rank("carol") == 2);
    CHECK(map.rank("zed") == 5);

    // sorted map entries have no hash
    const auto entry = map.cursor().readPath({path::sortedMapGetKvPair("dan")});
    CHECK(entry && entry->tag() == Tag::SortedKvPair);
    CHECK(map.getKeyValuePair("dan")->hash == Hash{});

    const ReadSortedSet set(*moment.getCursor(sha1("sorted-set")));
    CHECK(set.count() == 3);
    CHECK(set.contains("a"));
    CHECK(!set.contains("d"));
    CHECK(set.rank("c") == 2);
    CHECK((readAllKeys(set.iterator()) == Strings{"a", "b", "c"}));
    // a sorted set's entries are its keys
    CHECK((readAll(set.iterator()) == Strings{"a", "b", "c"}));
}

// the "Cloning and Undoing" section of xitdb's README
static void testCloneAndFreeze(Database &db) {
    enum class Freeze { Nothing, Database, Cursor };
    const auto buildCities = [&](const WriteHashMap &moment, Freeze freeze) {
        const WriteArrayList bigCities(moment.putCursor(sha1("big-cities")));
        bigCities.append("New York, NY");
        bigCities.append("Los Angeles, CA");

        if (freeze == Freeze::Database) db.freeze();

        WriteCursor citiesCursor = moment.putCursor(sha1("cities"));
        citiesCursor.write(bigCities.slot());
        if (freeze == Freeze::Cursor) citiesCursor.freeze();

        const WriteArrayList cities(citiesCursor);
        cities.append("Charleston, SC");
        cities.append("Louisville, KY");
    };
    const auto countOf = [&](const char *key) { return ReadArrayList(*latest(db).getCursor(sha1(key))).count(); };

    const WriteArrayList history(db.rootCursor());
    const uint64_t before = history.count();
    const auto undo = [&] {
        history.append(history.getSlot(static_cast<int64_t>(before) - 1));
        CHECK(!latest(db).getCursor(sha1("cities")));
    };

    // data made in the same transaction is still mutable, so the clone's
    // changes show up in the original
    transact(db, [&](const WriteHashMap &moment) { buildCities(moment, Freeze::Nothing); });
    CHECK(countOf("cities") == 4);
    CHECK(countOf("big-cities") == 4);
    undo();

    // freezing the database makes everything written so far immutable
    transact(db, [&](const WriteHashMap &moment) { buildCities(moment, Freeze::Database); });
    CHECK(countOf("cities") == 4);
    CHECK(countOf("big-cities") == 2);
    undo();

    // so does freezing the clone's cursor, but only for writes through it
    // (and through the cursors made from it)
    transact(db, [&](const WriteHashMap &moment) { buildCities(moment, Freeze::Cursor); });
    CHECK(countOf("cities") == 4);
    CHECK(countOf("big-cities") == 2);

    transact(db, [](const WriteHashMap &moment) {
        const WriteArrayList original(moment.putCursor(sha1("original")));
        original.append("1");

        WriteCursor frozen = moment.putCursor(sha1("frozen"));
        frozen.write(original.slot());
        frozen.freeze();
        WriteArrayList(frozen).append("2");

        WriteCursor thawed = moment.putCursor(sha1("thawed"));
        thawed.write(original.slot());
        WriteArrayList(thawed).append("3");
    });
    const auto itemsOf = [&](const char *key) { return readAll(ReadArrayList(*latest(db).getCursor(sha1(key))).iterator()); };
    CHECK((itemsOf("frozen") == Strings{"1", "2"}));
    CHECK((itemsOf("thawed") == Strings{"1", "3"}));
    CHECK((itemsOf("original") == Strings{"1", "3"}));

    // there's nothing to freeze outside of a transaction
    CHECK_ERROR(db.freeze(), "ExpectedTxStart");
    WriteCursor root = db.rootCursor();
    CHECK_ERROR(root.freeze(), "ExpectedTxStart");
}

static void testTransactions(Database &db) {
    const WriteArrayList history(db.rootCursor());
    const uint64_t before = history.count();

    // exceptions pass through the Zig frames between appendContext and the
    // lambda, and abort the transaction
    bool caught = false;
    try {
        history.appendContext(history.getSlot(-1), [](WriteCursor &cursor) {
            WriteHashMap(cursor).put(sha1("doomed"), Uint{1});
            throw std::logic_error("nope");
        });
    } catch (const std::logic_error &err) {
        caught = std::string(err.what()) == "nope";
    }
    CHECK(caught);
    CHECK(history.count() == before);
    CHECK(!latest(db).getCursor(sha1("doomed")));

    // so do xitdb's own errors
    CHECK_ERROR(history.appendContext(history.getSlot(-1), [](WriteCursor &cursor) { (void)WriteArrayList(cursor); }),
                "UnexpectedTag");
    CHECK(history.count() == before);

    // committed moments can't be changed in place, only appended to: a
    // cursor into one outlives the transaction that made it
    WriteCursor late = history.putCursor(-1);
    CHECK_ERROR(late.write(Uint{1}), "ExpectedTxStart");
    CHECK_ERROR(WriteHashMap{late}, "ExpectedTxStart");
    CHECK(history.count() == before);
}

static void testUnfinishedWriterRollsBack(Database &db) {
    WriteArrayList history(db.rootCursor());
    const auto before = db.replicaState();
    CHECK_ERROR(history.appendContext({}, [](WriteCursor &entry) {
        auto writer = entry.writer();
        writer.write(std::string(1024 * 1024, 'x'));
    }), "UnfinishedWriter");
    CHECK(db.replicaState() == before);
    // Abandoning a writer in a nested callback also aborts the outer commit.
    CHECK_ERROR(history.appendContext({}, [](WriteCursor &entry) {
        WriteArrayList nested(entry);
        nested.appendContext({}, [](WriteCursor &child) { auto writer = child.writer(); });
    }), "UnfinishedWriter");
    CHECK(db.replicaState() == before);
}

static void testStreams(Database &db) {
    transact(db, [](const WriteHashMap &moment) {
        WriteCursor cursor = moment.putCursor(sha1("stream"));
        Writer writer = cursor.writer();
        for (int i = 0; i < 5000; i++) writer.write("0123456789");
        writer.finish(FormatTag{'s', 't'});
        CHECK(cursor.tag() == Tag::Bytes);
        CHECK(cursor.count() == 50000);
    });

    const ReadCursor cursor = *latest(db).getCursor(sha1("stream"));
    CHECK(cursor.count() == 50000);

    Reader reader = cursor.reader();
    CHECK(reader.size() == 50000);
    std::string contents;
    char buffer[777];
    while (const size_t n = reader.read(buffer, sizeof buffer)) contents.append(buffer, n);
    CHECK(contents.size() == 50000);
    CHECK(contents.compare(49990, 10, "0123456789") == 0);

    reader.seek(25);
    CHECK(reader.read(buffer, 5) == 5);
    CHECK(std::string(buffer, 5) == "56789");

    CHECK((cursor.readBytesObject().formatTag == FormatTag{'s', 't'}));
}

static void testFiles(const std::string &path, const std::string &compactPath) {
    uint64_t fileId = 0;
    {
        Database db = Database::openFile(path, [] {
            FileOptions opts;
            opts.truncate = true;
            return opts;
        }());
        CHECK(db.rootCursor().tag() == Tag::None);
        fileId = db.header().fileId;

        testScalars(db);
        testHashCollections(db);
        testLists(db);
        testSortedCollections(db);
        testCloneAndFreeze(db);
        testTransactions(db);
        testUnfinishedWriterRollsBack(db);
        testStreams(db);

        const Header header = db.header();
        CHECK((header.hashId == std::array<char, 4>{'s', 'h', 'a', '1'}));
        CHECK(header.hashSize == XITDB_HASH_SIZE);
        CHECK(header.version == 2);
        CHECK(header.fileId == fileId);
        CHECK(db.rootCursor().tag() == Tag::ArrayList);

        // a second, read-only instance sees committed data while the writer
        // is still open, but can't write
        FileOptions readOnly;
        readOnly.readOnly = true;
        Database reader = Database::openFile(path, readOnly);
        CHECK(latest(reader).getCursor(sha1("uint"))->readUint() == UINT64_MAX);
        CHECK_ERROR(WriteArrayList(reader.rootCursor()), "WriteNotAllowed");

        // a second writer would have to wait for the lock
        FileOptions nonblocking;
        nonblocking.lockNonblocking = true;
        CHECK_ERROR(Database::openFile(path, nonblocking), "WouldBlock");

        // compaction keeps only the latest moment
        Database compacted = db.compact(compactPath);
        CHECK(ReadArrayList(compacted.rootCursor()).count() == 1);
        CHECK(latest(compacted).getCursor(sha1("long"))->readBytes() == std::string(1000, 'x'));
        CHECK(ReadArrayList(*latest(compacted).getCursor(sha1("big-cities"))).count() == 2);
    }

    // everything is still there after reopening, and can be added to
    {
        Database db = Database::openFile(path);
        // the file id is random, chosen when the database is created
        // the file id is random, chosen when the database is created
        CHECK(db.header().fileId == fileId);
        CHECK(Database::openFile(compactPath).header().fileId != fileId);
        const uint64_t before = ReadArrayList(db.rootCursor()).count();
        CHECK(latest(db).getCursor(sha1("int"))->readInt() == -42);
        transact(db, [](const WriteHashMap &moment) { moment.put(sha1("int"), Int{7}); });
        CHECK(ReadArrayList(db.rootCursor()).count() == before + 1);
        CHECK(latest(db).getCursor(sha1("int"))->readInt() == 7);
    }

    CHECK_ERROR(Database::openFile("/nonexistent-dir/x.db"), "FileNotFound");

    std::remove(path.c_str());
    std::remove(compactPath.c_str());
}

static void testMemory() {
    Database db = Database::openMemory();
    testScalars(db);
    testHashCollections(db);
    testLists(db);
    testSortedCollections(db);
    testCloneAndFreeze(db);
    testTransactions(db);
    testUnfinishedWriterRollsBack(db);
    testStreams(db);

    // an in-memory database is just bytes, and can be loaded back from them
    const std::string bytes(db.memoryBytes());
    Database copy = Database::openMemory(bytes);
    CHECK(latest(copy).getCursor(sha1("int"))->readInt() == -42);
    CHECK(ReadArrayList(copy.rootCursor()).count() == ReadArrayList(db.rootCursor()).count());

    CHECK_ERROR(Database::openMemory(std::string(64, 'x')), "InvalidDatabase");

    // without a top-level list, each write to the root is its own transaction
    Database plain = Database::openMemory();
    const WriteHashMap map(plain.rootCursor());
    map.put(sha1("a"), Uint{1});
    map.put(sha1("b"), Uint{2});
    CHECK(ReadHashMap(plain.rootCursor()).getCursor(sha1("a"))->readUint() == 1);

    // and compaction keeps the whole root
    {
        Database compacted = plain.compact("plain-compact.db");
        CHECK(compacted.rootCursor().tag() == Tag::HashMap);
        CHECK(ReadHashMap(compacted.rootCursor()).getCursor(sha1("b"))->readUint() == 2);
    }
    std::remove("plain-compact.db");
}

// a root cursor is only a snapshot of the root slot, but everything read
// through it sees the latest commit
static void testRetainedRootReadsLatestBytesAndIndex() {
    auto db = Database::openMemory();
    auto retained = db.rootCursor();
    db.rootCursor().write(Bytes{"coffee", FormatTag{'c', 'f'}});
    CHECK(retained.readBytesObject().value == "coffee");
    CHECK((retained.readBytesObject().formatTag == FormatTag{'c', 'f'}));
    char bytes[8];
    size_t len = 0;
    uint8_t tag[2], hasTag;
    CHECK(xitdb_cursor_read_bytes(&retained.raw(), reinterpret_cast<uint8_t *>(bytes),
                                  sizeof bytes, &len, &tag, &hasTag) == XITDB_OK);
    CHECK(len == 6 && std::string_view(bytes, len) == "coffee");
    db.rootCursor().write({});
    WriteSortedSet(db.rootCursor()).put("a");
    const auto first = retained.iteratorFromIndex(0).next();
    CHECK(first && first->readBytes() == "a");
}

static void testRootCursor() {
    Database db = Database::openMemory();
    const WriteCursor stale = db.rootCursor();
    WriteCursor root = db.rootCursor();
    root.write(Uint{5});
    CHECK(stale.tag() == Tag::Uint);
    CHECK(stale.readUint() == 5);
    CHECK(stale.slot() == root.slot());

    // the same goes for collections that hold a root cursor
    root.write(std::nullopt);
    const WriteArrayList history(db.rootCursor());
    history.append("a");
    history.append("b");
    CHECK(history.slot() == db.rootCursor().slot());
    CHECK(history.readOnly().slot() == db.rootCursor().slot());
}

// every write to a root map is a transaction of its own, so a key must be
// written in the same one as its lookup
static void testDuplicateRootSetInsertKeepsCommit() {
    auto check = [](Database &db, auto put) {
        put();
        const auto before = db.replicaState();
        put();
        CHECK(db.replicaState() == before);
        db.runContext([&](WriteCursor &) { CHECK_ERROR(put(), "NestedTopLevelWrite"); });
    };
    auto hashes = Database::openMemory();
    WriteHashSet set(hashes.rootCursor());
    check(hashes, [&] { set.put(sha1("x"), "x"); });
    auto counted = Database::openMemory();
    WriteCountedHashSet countedSet(counted.rootCursor());
    check(counted, [&] { countedSet.put(sha1("x"), "x"); });
    auto sorted = Database::openMemory();
    WriteSortedSet sortedSet(sorted.rootCursor());
    check(sorted, [&] { sortedSet.put("x"); });
}

static void testRootHashCollections() {
    Database mapDb = Database::openMemory();
    const WriteHashMap map(mapDb.rootCursor());
    map.put(sha1("key"), Uint{1});
    map.putKey(sha1("key"), "key");
    map.putKey(sha1("key"), "ignored");
    const auto pair = map.getKeyValuePair(sha1("key"));
    CHECK(pair && pair->keyCursor.readBytes() == "key" && pair->valueCursor.readUint() == 1);

    Database setDb = Database::openMemory();
    const WriteHashSet set(setDb.rootCursor());
    set.put(sha1("a"), "a");
    set.put(sha1("a"), "ignored");
    CHECK(set.getCursor(sha1("a"))->readBytes() == "a");
}

// a transaction on a root that isn't a history list
static void testRunContext() {
    Database db = Database::openMemory();
    const WriteHashMap map(db.rootCursor());
    map.put(sha1("a"), Uint{0});

    const auto batch = [](bool fail) {
        return [fail](WriteCursor &cursor) {
            const WriteHashMap root(cursor);
            root.put(sha1("a"), Uint{1});
            root.put(sha1("b"), Uint{2});
            if (fail) throw std::logic_error("nope");
        };
    };

    // a failed transaction leaves nothing behind
    const std::string before(db.memoryBytes());
    bool caught = false;
    try {
        db.runContext(batch(true));
    } catch (const std::logic_error &) {
        caught = true;
    }
    CHECK(caught);
    CHECK(map.getCursor(sha1("a"))->readUint() == 0);
    CHECK(!map.getCursor(sha1("b")));
    CHECK(db.memoryBytes() == before);

    // a successful one commits everything at once
    db.runContext(batch(false));
    CHECK(map.getCursor(sha1("a"))->readUint() == 1);
    CHECK(map.getCursor(sha1("b"))->readUint() == 2);

    // writes to the root from inside it would commit early
    CHECK_ERROR(db.runContext([&](WriteCursor &) { map.put(sha1("c"), Uint{3}); }), "NestedTopLevelWrite");
    CHECK(!map.getCursor(sha1("c")));
}

// a linked array list can be the history list too
static void testLinkedArrayListAppendContext() {
    Database db = Database::openMemory();
    const WriteLinkedArrayList history(db.rootCursor());
    const auto addMoment = [&](const char *key) {
        history.appendContext(history.getSlot(-1), [key](WriteCursor &cursor) { WriteHashMap(cursor).put(sha1(key), key); });
    };
    addMoment("a");
    addMoment("b");
    CHECK(history.count() == 2);
    CHECK(!ReadHashMap(*history.getCursor(0)).getCursor(sha1("b")));
    CHECK(ReadHashMap(*history.getCursor(1)).getCursor(sha1("a"))->readBytes() == "a");

    bool caught = false;
    try {
        history.appendContext(history.getSlot(-1), [](WriteCursor &) { throw std::logic_error("nope"); });
    } catch (const std::logic_error &) {
        caught = true;
    }
    CHECK(caught);
    CHECK(history.count() == 2);
}

// the four steps of a sync, from xitdb's README
static void sync(Database &source, Database &replica) {
    const ReplicaState state = replica.replicaState();
    const uint64_t start = source.replicationStart(state);
    const uint64_t end = source.committedSize();
    replica.applyReplicated(start, source.readCommitted(start, end));
}

static void testReplication(Database &source, Database &replica) {
    const auto addMoment = [&](const char *key) { transact(source, [key](const WriteHashMap &moment) { moment.put(sha1(key), key); }); };
    addMoment("a");

    // a new replica isn't a copy of the source, so it gets all of it
    CHECK(source.replicationStart(replica.replicaState()) == 0);
    sync(source, replica);
    CHECK(replica.header().fileId == source.header().fileId);
    CHECK(replica.committedSize() == source.committedSize());
    CHECK((replica.replicaState() == source.replicaState()));
    CHECK(latest(replica).getCursor(sha1("a"))->readBytes() == "a");

    // after that, only what it doesn't have yet. the bytes can be streamed
    // in chunks of any size.
    addMoment("b");
    const uint64_t start = source.replicationStart(replica.replicaState());
    const uint64_t end = source.committedSize();
    CHECK(start == replica.committedSize());
    CHECK(start < end);
    std::string bytes;
    source.readCommitted(start, end, [&](std::string_view chunk) { bytes.append(chunk); });
    CHECK(bytes.size() == end - start);
    size_t offset = 0;
    replica.applyReplicated(start, end - start, [&](char *buffer, size_t capacity) {
        const size_t n = std::min<size_t>({capacity, 7, bytes.size() - offset});
        std::memcpy(buffer, bytes.data() + offset, n);
        offset += n;
        return n;
    });
    CHECK((replica.replicaState() == source.replicaState()));
    CHECK(latest(replica).getCursor(sha1("b"))->readBytes() == "b");

    // a sync that fails part way leaves the replica at its last commit
    addMoment("c");
    const uint64_t from = source.replicationStart(replica.replicaState());
    const std::string rest = source.readCommitted(from, source.committedSize());
    size_t given = 0;
    CHECK_ERROR(replica.applyReplicated(from, rest.size(), [&](char *buffer, size_t capacity) {
        const size_t n = std::min(capacity, rest.size() / 2 - given);
        std::memcpy(buffer, rest.data() + given, n);
        given += n;
        return n;
    }), "EndOfStream");
    CHECK(!latest(replica).getCursor(sha1("c")));
    sync(source, replica);
    CHECK(latest(replica).getCursor(sha1("c"))->readBytes() == "c");

    // exceptions thrown by the callbacks are rethrown
    CHECK_ERROR(source.readCommitted(0, source.committedSize(), [](std::string_view) { throw Error(-1, "Sink"); }), "Sink");
    CHECK_ERROR(replica.applyReplicated(replica.committedSize(), 1, [](char *, size_t) -> size_t { throw Error(-1, "Source"); }),
                "Source");
    CHECK(latest(replica).getCursor(sha1("c"))->readBytes() == "c");

    CHECK_ERROR(source.readCommitted(0, source.committedSize() + 1), "InvalidRange");
}

// a compacted database doesn't depend on its source staying open
static void testCompactOutlivesSource() {
    std::optional<Database> compacted;
    {
        Database source = Database::openMemory();
        transact(source, [](const WriteHashMap &moment) { moment.put(sha1("a"), "a"); });
        compacted.emplace(source.compact("outlives-compact.db"));
    }
    transact(*compacted, [](const WriteHashMap &moment) { moment.put(sha1("b"), "b"); });
    CHECK(latest(*compacted).getCursor(sha1("a"))->readBytes() == "a");
    CHECK(latest(*compacted).getCursor(sha1("b"))->readBytes() == "b");
    compacted.reset();
    std::remove("outlives-compact.db");
}

// replication writes to the database, so a read-only instance rejects it
// and stays readable
static void testReplicationReadOnly() {
    FileOptions opts;
    opts.truncate = true;
    Database source = Database::openMemory();
    transact(source, [](const WriteHashMap &moment) { moment.put(sha1("a"), "a"); });
    {
        Database replica = Database::openFile("readonly-replica.db", opts);
        transact(replica, [](const WriteHashMap &moment) { moment.put(sha1("x"), "x"); });
    }
    FileOptions readOnly;
    readOnly.readOnly = true;
    Database reader = Database::openFile("readonly-replica.db", readOnly);
    const uint64_t size = reader.committedSize();
    CHECK_ERROR(reader.applyReplicated(0, source.readCommitted(0, source.committedSize())), "WriteNotAllowed");
    CHECK(reader.committedSize() == size);
    CHECK(latest(reader).getCursor(sha1("x"))->readBytes() == "x");
    CHECK(!latest(reader).getCursor(sha1("a")));
    std::remove("readonly-replica.db");
}

static void testIteratorMemoryAndDeepTraversal() {
    auto db = Database::openMemory();
    auto root = db.rootCursor();
    xitdb_iter *empty = nullptr;
    CHECK(xitdb_iter_open(&root.raw(), &empty) == XITDB_OK);
    // A shallow iterator should fit in a single 4 KiB page.
#if defined(__APPLE__)
    CHECK(malloc_size(empty) <= 4096);
#elif defined(__GLIBC__)
    CHECK(malloc_usable_size(empty) <= 4096);
#endif
    xitdb_iter_close(empty);
    db.runContext([](WriteCursor &cursor) {
        WriteArrayList list(cursor);
        for (unsigned i = 0; i < 1024; ++i) list.append(Uint{i});
    });
    ReadArrayList list(root);
    unsigned i = 0;
    for (const auto &item : list.iterator()) CHECK(item.readUint() == i++);
    CHECK(i == 1024);
    i = 253;
    for (const auto &item : list.iteratorFrom(253)) CHECK(item.readUint() == i++);
    CHECK(i == 1024);
}

static void testExpiredCursorCannotChangeHistory() {
    auto db = Database::openMemory();
    WriteArrayList history(db.rootCursor());
    std::optional<WriteCursor> expired;
    history.appendContext(Uint{7}, [&](WriteCursor &entry) { expired = entry; });
    const ReadArrayList snapshot(*db.rootCursor().readPath({}));
    history.appendContext(Uint{8}, [&](WriteCursor &) {
        CHECK_ERROR(expired->write(Uint{9}), "ExpectedTxStart");
    });
    CHECK(snapshot.getCursor(0)->readUint() == 7);
    // A path callback can return a cursor. It cannot give an expired cursor
    // a new transaction by returning it from a later write.
    history.appendContext({}, [&](WriteCursor &entry) {
        auto returnSaved = [](xitdb_cursor *out, void *saved) -> int {
            *out = static_cast<WriteCursor *>(saved)->raw();
            return 0;
        };
        CHECK_ERROR(entry.writePath({path::ctx(returnSaved, &*expired)}), "ExpectedTxStart");
    });
}

int main() {
    try {
        testFiles("test.db", "test-compact.db");
        testMemory();
        testExpiredCursorCannotChangeHistory();
        testIteratorMemoryAndDeepTraversal();
        testRootCursor();
        testRetainedRootReadsLatestBytesAndIndex();
        testRootHashCollections();
        testDuplicateRootSetInsertKeepsCommit();
        testRunContext();
        testLinkedArrayListAppendContext();
        {
            Database source = Database::openMemory();
            Database replica = Database::openMemory();
            testReplication(source, replica);
        }
        {
            FileOptions opts;
            opts.truncate = true;
            Database source = Database::openFile("source.db", opts);
            Database replica = Database::openFile("replica.db", opts);
            testReplication(source, replica);
        }
        std::remove("source.db");
        std::remove("replica.db");
        testCompactOutlivesSource();
        testReplicationReadOnly();
    } catch (const std::exception &err) {
        std::cerr << "unexpected exception: " << err.what() << "\n";
        return 1;
    }

    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all tests passed\n";
    return 0;
}
