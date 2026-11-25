// A tour of xitdb from C++. It follows the examples in xitdb's README.
//
//   zig build run

#include "xitdb.hpp"

#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

using xitdb::sha1;

// Hash maps are keyed by hash, so the key itself is only stored if we ask
// for it with putKey. Storing it lets us get it back when iterating.
static void put(const xitdb::WriteHashMap &map, std::string_view key, const xitdb::Data &value) {
    map.putKey(sha1(key), key);
    map.put(sha1(key), value);
}

// The same, for when the value is a nested collection: returns a cursor to
// where the value goes, which a collection can then be initialized on.
static xitdb::WriteCursor putCursor(const xitdb::WriteHashMap &map, std::string_view key) {
    map.putKey(sha1(key), key);
    return map.putCursor(sha1(key));
}

// Prints any value as JSON by looking at the tag of the cursor's slot.
static void print(const xitdb::ReadCursor &cursor) {
    using xitdb::Tag;
    switch (cursor.tag()) {
    case Tag::None:
        std::cout << "null";
        break;
    case Tag::Uint:
        std::cout << cursor.readUint();
        break;
    case Tag::Int:
        std::cout << cursor.readInt();
        break;
    case Tag::Float:
        std::cout << cursor.readFloat();
        break;
    case Tag::Bytes:
    case Tag::ShortBytes:
        std::cout << '"' << cursor.readBytes() << '"';
        break;
    case Tag::ArrayList:
    case Tag::LinkedArrayList: {
        const char *separator = "";
        std::cout << '[';
        for (const xitdb::ReadCursor &item : cursor.iterator()) {
            std::cout << separator;
            print(item);
            separator = ", ";
        }
        std::cout << ']';
        break;
    }
    case Tag::HashMap:
    case Tag::CountedHashMap:
    case Tag::SortedMap: {
        const char *separator = "";
        std::cout << '{';
        for (const xitdb::ReadCursor &entry : cursor.iterator()) {
            // maps yield key/value pairs when iterated
            const xitdb::KeyValuePair pair = entry.readKeyValuePair();
            std::cout << separator << '"' << pair.keyCursor.readBytes() << "\": ";
            print(pair.valueCursor);
            separator = ", ";
        }
        std::cout << '}';
        break;
    }
    default:
        std::cout << "?";
    }
}

static void printLatest(xitdb::Database &db, const char *label) {
    const xitdb::ReadArrayList history(db.rootCursor());
    std::cout << label << " (moment " << history.count() - 1 << "):\n  ";
    print(*history.getCursor(-1));
    std::cout << "\n\n";
}

int main() {
    const std::string path = "main.db";
    const std::string compactPath = "compact.db";

    try {
        // Opens the file (creating it if needed) and holds an exclusive
        // lock on it until the Database is destroyed. We truncate so that
        // the example prints the same thing every time it runs.
        xitdb::FileOptions opts;
        opts.truncate = true;
        xitdb::Database db = xitdb::Database::openFile(path, opts);

        // The top-level data structure is an ArrayList, so each transaction
        // is stored as an item in it: a complete copy of the database at a
        // "moment" in time, which stays readable after later transactions.
        const xitdb::WriteArrayList history(db.rootCursor());

        // A transaction. We append the previous moment (there isn't one
        // yet, so getSlot returns nullopt) and then change it through the
        // cursor we're given. Nothing is visible to readers until the
        // lambda returns.
        history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
            const xitdb::WriteHashMap moment(cursor);

            put(moment, "foo", "foo");
            put(moment, "pi", xitdb::Float{3.14159});

            // collections nest arbitrarily: get a cursor to where the
            // value goes, and initialize a collection on it
            const xitdb::WriteArrayList fruits(putCursor(moment, "fruits"));
            fruits.append("apple");
            fruits.append("pear");
            fruits.append("grape");

            const xitdb::WriteArrayList people(putCursor(moment, "people"));

            const xitdb::WriteHashMap alice(people.appendCursor());
            put(alice, "name", "Alice");
            put(alice, "age", xitdb::Uint{25});

            const xitdb::WriteHashMap bob(people.appendCursor());
            put(bob, "name", "Bob");
            put(bob, "age", xitdb::Uint{42});
        });
        printLatest(db, "first transaction");

        // Reading. Everything that might be missing comes back as an optional.
        {
            const xitdb::ReadHashMap moment(*history.getCursor(-1));
            const xitdb::ReadArrayList people(*moment.getCursor(sha1("people")));
            const xitdb::ReadHashMap bob(*people.getCursor(1));
            std::cout << bob.getCursor(sha1("name"))->readBytes() << " is "
                      << bob.getCursor(sha1("age"))->readUint() << "\n";
            std::cout << "is there a \"bar\"? " << (moment.getCursor(sha1("bar")) ? "yes" : "no") << "\n\n";
        }

        // Cloning is instant. Writing a collection's slot somewhere else
        // makes both places share the same data, and changes to one never
        // affect the other.
        history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
            const xitdb::WriteHashMap moment(cursor);
            const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));

            put(moment, "food", fruits.slot());
            const xitdb::WriteArrayList food(putCursor(moment, "food"));
            food.append("eggs");
            food.append("rice");
        });
        printLatest(db, "cloned fruits into food");

        // If a transaction throws, none of it is committed.
        try {
            history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
                const xitdb::WriteHashMap moment(cursor);
                moment.remove(sha1("people"));
                throw std::runtime_error("changed my mind");
            });
        } catch (const std::runtime_error &err) {
            std::cout << "transaction aborted: " << err.what() << "\n";
        }
        printLatest(db, "nothing changed");

        // Every moment is still there, so undoing is just appending an
        // older one to the history.
        history.append(history.getSlot(0));
        printLatest(db, "reverted to moment 0");

        // Hash maps have no useful order. To list things in order, keep an
        // index in a SortedMap, whose keys are byte strings kept sorted.
        history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
            const xitdb::WriteHashMap moment(cursor);
            const xitdb::WriteSortedMap users(putCursor(moment, "username->name"));
            users.put("dave", "Dave Smith");
            users.put("alice", "Alice Jones");
            users.put("carol", "Carol White");
            users.put("dan", "Dan Brown");
            users.put("bob", "Bob Lee");
        });
        {
            const xitdb::ReadHashMap moment(*history.getCursor(-1));
            const xitdb::ReadSortedMap users(*moment.getCursor(sha1("username->name")));

            // like ORDER BY username LIMIT 2 OFFSET 2. seeking is O(log n).
            std::cout << "page 2 of " << users.count() << " users:\n";
            xitdb::Iterator page = users.iteratorFromIndex(2);
            for (int i = 0; i < 2; i++) {
                const auto entry = page.next();
                if (!entry) break;
                const xitdb::KeyValuePair pair = entry->readKeyValuePair();
                std::cout << "  " << pair.keyCursor.readBytes() << " = " << pair.valueCursor.readBytes() << "\n";
            }

            // type-ahead search: seek to the first key >= the prefix
            std::cout << "usernames starting with \"da\":\n";
            for (const xitdb::ReadCursor &entry : users.iteratorFrom("da")) {
                const std::string username = entry.readKeyValuePair().keyCursor.readBytes();
                if (username.rfind("da", 0) != 0) break;
                std::cout << "  " << username << "\n";
            }
            std::cout << "\n";
        }

        // Large byte arrays can be written and read incrementally. A format
        // tag is two bytes stored with a byte array to say how to read it.
        history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
            const xitdb::WriteHashMap moment(cursor);
            xitdb::WriteCursor text = putCursor(moment, "long-text");
            xitdb::Writer writer = text.writer();
            for (int i = 0; i < 1000; i++) writer.write("hello, world!\n");
            writer.finish(xitdb::FormatTag{'t', 'x'});
        });
        {
            const xitdb::ReadHashMap moment(*history.getCursor(-1));
            xitdb::Reader reader = moment.getCursor(sha1("long-text"))->reader();
            char buffer[256];
            size_t lines = 0;
            while (const size_t n = reader.read(buffer, sizeof buffer)) {
                for (size_t i = 0; i < n; i++) lines += buffer[i] == '\n';
            }
            std::cout << "long-text: " << reader.size() << " bytes, " << lines << " lines\n\n";
        }

        // An immutable database only grows. Compacting rebuilds it in a new
        // file with just the data reachable from the latest moment.
        {
            xitdb::Database compacted = db.compact(compactPath);
            const xitdb::ReadArrayList compactedHistory(compacted.rootCursor());
            std::cout << "history: " << history.count() << " moments, compacted: " << compactedHistory.count() << "\n";
        }

        // Databases can also live purely in memory. The top-level data can
        // be a HashMap when past copies aren't needed. Each write to it is
        // then a transaction of its own, so runContext groups several.
        {
            xitdb::Database memory = xitdb::Database::openMemory();
            const xitdb::WriteHashMap map(memory.rootCursor());
            memory.runContext([](xitdb::WriteCursor &cursor) {
                const xitdb::WriteHashMap root(cursor);
                put(root, "answer", xitdb::Int{-42});
                put(root, "question", "unknown");
            });
            std::cout << "in memory (" << memory.memoryBytes().size() << " bytes): ";
            print(map.cursor());
            std::cout << "\n";
        }
    } catch (const xitdb::Error &err) {
        std::cerr << "xitdb error: " << err.what() << "\n";
        return 1;
    }

    std::remove(path.c_str());
    std::remove(compactPath.c_str());
    return 0;
}
