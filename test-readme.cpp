// The examples of README.md (the high-level API) and README-LOWLEVEL.md (the
// low-level one), in the order the two documents give them, with the
// results they claim. If you change an example in either file, change it
// here too.
//
//   zig build test

#include "xitdb-api.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

static int failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ") failed\n"; \
            failures++;                                                               \
        }                                                                             \
    } while (0)

using Strings = std::vector<std::string>;

static std::filesystem::path makeTempDir() {
    std::random_device random;
    for (;;) {
        const auto name = "xitdb-readme-test-" + std::to_string(random()) + "-" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / name;
        if (std::filesystem::create_directory(dir)) return dir;
    }
}

// both documents use the same users, and the same key function

struct User {
    const char *id;
    const char *username;
    const char *name;
};

// inserted in arbitrary order; the index will sort them alphabetically
static const User newUsers[] = {
    {"user000000000001", "dave", "Dave Smith"},  {"user000000000002", "alice", "Alice Jones"},
    {"user000000000003", "carol", "Carol White"}, {"user000000000004", "dan", "Dan Brown"},
    {"user000000000005", "bob", "Bob Lee"},       {"user000000000006", "eve", "Eve Adams"},
};

// build a SortedMap key that sorts by score. the big-endian score makes byte
// order match numeric order; the user id is appended so two users with the
// same score still get distinct keys.
static std::string orderKey(uint64_t score, std::string_view userId) {
    std::string key(8, '\0');
    for (int i = 0; i < 8; i++) key[i] = static_cast<char>(score >> (56 - 8 * i));
    key += userId;
    return key;
}

// README-LOWLEVEL.md

namespace readme_lowlevel {

using xitdb::sha1;

static void run(const std::filesystem::path &dir) {
    const std::string mainPath = (dir / "main.db").string();
    const std::string compactPath = (dir / "compact.db").string();

    // ## Example

    // open the file, creating it if it doesn't exist. this also acquires an
    // exclusive lock on it, held until `db` is destroyed
    xitdb::Database db = xitdb::Database::openFile(mainPath);

    // the top-level data structure is an ArrayList, so each transaction is
    // stored as an item in it, and past copies of the db stay readable
    const xitdb::WriteArrayList history(db.rootCursor());

    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);

        moment.put(sha1("foo"), "foo");
        moment.put(sha1("bar"), "bar");

        const xitdb::WriteArrayList fruits(moment.putCursor(sha1("fruits")));
        fruits.append("apple");
        fruits.append("pear");
        fruits.append("grape");

        const xitdb::WriteArrayList people(moment.putCursor(sha1("people")));

        const xitdb::WriteHashMap alice(people.appendCursor());
        alice.put(sha1("name"), "Alice");
        alice.put(sha1("age"), xitdb::Uint{25});

        const xitdb::WriteHashMap bob(people.appendCursor());
        bob.put(sha1("name"), "Bob");
        bob.put(sha1("age"), xitdb::Uint{42});
    });

    {
        // get the most recent copy of the database, like a moment
        // in time. the -1 index will return the last index in the list.
        const xitdb::ReadHashMap moment(*history.getCursor(-1));

        const std::string foo = moment.getCursor(sha1("foo"))->readBytes();
        CHECK(foo == "foo");

        const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));
        const std::string apple = fruits.getCursor(0)->readBytes();
        CHECK(apple == "apple");

        // a key that isn't there
        CHECK(!moment.getCursor(sha1("baz")));
        CHECK(moment.getCursor(sha1("bar"))->readBytes() == "bar");
        const xitdb::ReadArrayList people(*moment.getCursor(sha1("people")));
        CHECK(xitdb::ReadHashMap(*people.getCursor(1)).getCursor(sha1("age"))->readUint() == 42);
    }

    // if the lambda throws, the transaction doesn't complete
    {
        const uint64_t before = history.count();
        bool thrown = false;
        try {
            history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
                const xitdb::WriteHashMap moment(cursor);
                moment.remove(sha1("fruits"));
                throw std::runtime_error("changed my mind");
            });
        } catch (const std::runtime_error &) {
            thrown = true;
        }
        CHECK(thrown);
        CHECK(history.count() == before);
        CHECK(xitdb::ReadHashMap(*history.getCursor(-1)).getCursor(sha1("fruits")).has_value());
    }

    // ## Initializing a Database
    {
        // unbuffered
        xitdb::FileOptions opts;
        opts.buffered = false;
        xitdb::Database unbuffered = xitdb::Database::openFile((dir / "unbuffered.db").string(), opts);
        CHECK(unbuffered.rootCursor().tag() == xitdb::Tag::None);

        // in memory, with a HashMap at the top
        xitdb::Database memory = xitdb::Database::openMemory();
        const xitdb::WriteHashMap root(memory.rootCursor());

        // one transaction for both writes
        memory.runContext([](xitdb::WriteCursor &cursor) {
            const xitdb::WriteHashMap root(cursor);
            root.put(sha1("width"), xitdb::Uint{640});
            root.put(sha1("height"), xitdb::Uint{480});
        });
        CHECK(root.getCursor(sha1("width"))->readUint() == 640);

        // the bytes of an in-memory database are the database
        const std::string_view bytes = memory.memoryBytes();
        xitdb::Database received = xitdb::Database::openMemory(bytes);
        const xitdb::ReadHashMap receivedRoot(received.rootCursor());
        CHECK(receivedRoot.getCursor(sha1("height"))->readUint() == 480);
    }

    // ## Types
    std::string randomNumber(32, '\0');
    {
        std::mt19937_64 prng(12345);
        for (char &byte : randomNumber) byte = static_cast<char>(prng());
    }
    history.appendContext(history.getSlot(-1), [&](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);
        moment.put(sha1("random-number"), xitdb::Bytes{randomNumber, xitdb::FormatTag{'b', 'i'}});
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));
        const xitdb::BytesObject number = moment.getCursor(sha1("random-number"))->readBytesObject();
        CHECK((number.formatTag == xitdb::FormatTag{'b', 'i'}));
        CHECK(number.value == randomNumber);
        CHECK(number.value.size() == 32);
    }

    // ## Cloning and Undoing
    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);

        const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));

        // create a new key called "food" whose initial value is
        // based on the "fruits" list
        xitdb::WriteCursor foodCursor = moment.putCursor(sha1("food"));
        foodCursor.write(fruits.slot());

        const xitdb::WriteArrayList food(foodCursor);
        food.append("eggs");
        food.append("rice");
        food.append("fish");
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));

        // the food list includes the fruits
        const xitdb::ReadArrayList food(*moment.getCursor(sha1("food")));
        CHECK(food.count() == 6);

        // ...but the fruits list hasn't been changed
        const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));
        CHECK(fruits.count() == 3);
    }

    const int64_t historyIndex = static_cast<int64_t>(history.count()) - 1;

    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);

        const xitdb::WriteArrayList bigCities(moment.putCursor(sha1("big-cities")));
        bigCities.append("New York, NY");
        bigCities.append("Los Angeles, CA");

        // create a new key called "cities" whose initial value is
        // based on the "big-cities" list
        xitdb::WriteCursor citiesCursor = moment.putCursor(sha1("cities"));
        citiesCursor.write(bigCities.slot());

        const xitdb::WriteArrayList cities(citiesCursor);
        cities.append("Charleston, SC");
        cities.append("Louisville, KY");
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));

        // the cities list contains all four
        const xitdb::ReadArrayList cities(*moment.getCursor(sha1("cities")));
        CHECK(cities.count() == 4);

        // ..but so does big-cities! we did not intend to mutate this
        const xitdb::ReadArrayList bigCities(*moment.getCursor(sha1("big-cities")));
        CHECK(bigCities.count() == 4);
    }

    // undo
    history.append(history.getSlot(historyIndex));
    CHECK(!xitdb::ReadHashMap(*history.getCursor(-1)).getCursor(sha1("cities")));
    CHECK(*history.getSlot(-1) == *history.getSlot(historyIndex));

    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);

        const xitdb::WriteArrayList bigCities(moment.putCursor(sha1("big-cities")));
        bigCities.append("New York, NY");
        bigCities.append("Los Angeles, CA");

        // create a new key called "cities" whose initial value is
        // based on the "big-cities" list
        xitdb::WriteCursor citiesCursor = moment.putCursor(sha1("cities"));
        citiesCursor.write(bigCities.slot());

        // freeze here, so writes to cities won't mutate big-cities
        citiesCursor.freeze();

        const xitdb::WriteArrayList cities(citiesCursor);
        cities.append("Charleston, SC");
        cities.append("Louisville, KY");
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));

        // the cities list contains all four
        const xitdb::ReadArrayList cities(*moment.getCursor(sha1("cities")));
        CHECK(cities.count() == 4);

        // and big-cities only contains the original two
        const xitdb::ReadArrayList bigCities(*moment.getCursor(sha1("big-cities")));
        CHECK(bigCities.count() == 2);
    }

    // ## Sorting and Paginating
    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);

        // the primary store: a HashMap from user id to the user's fields
        const xitdb::WriteHashMap idToUser(moment.putCursor(sha1("id->user")));

        // the secondary index: a SortedMap ordered alphabetically by username.
        // there's no CREATE INDEX here, so we maintain it ourselves on every write.
        const xitdb::WriteSortedMap usernameToId(moment.putCursor(sha1("username->id")));

        for (const User &user : newUsers) {
            // write the user into the primary map under its id
            const xitdb::WriteHashMap userMap(idToUser.putCursor(sha1(user.id)));
            userMap.put(sha1("username"), user.username);
            userMap.put(sha1("name"), user.name);

            // add an entry to the secondary index: the key is the username (the
            // sort key), and the value is the user id we'll use to look it back up.
            usernameToId.put(user.username, user.id);
        }
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));
        const xitdb::ReadHashMap idToUser(*moment.getCursor(sha1("id->user")));
        const xitdb::ReadSortedMap usernameToId(*moment.getCursor(sha1("username->id")));

        Strings page;
        {
            // a web request would supply these; here we just grab the first page
            const uint64_t pageSize = 2;
            const uint64_t after = 0;

            // seek straight to the start of the page, then walk forward one
            // entry at a time
            xitdb::Iterator iter = usernameToId.iteratorFromIndex(static_cast<int64_t>(after));
            for (uint64_t i = 0; i < pageSize; i++) {
                const std::optional<xitdb::ReadCursor> entry = iter.next();
                if (!entry) break;

                // the index entry's value is the user id; use it to read the
                // full user out of the primary map
                const std::string userId = entry->readKeyValuePair().valueCursor.readBytes();
                const xitdb::ReadHashMap user(*idToUser.getCursor(sha1(userId)));
                const std::string name = user.getCursor(sha1("name"))->readBytes();

                // a real app would render this into the page's HTML
                page.push_back(name);
            }
        }
        CHECK((page == Strings{"Alice Jones", "Bob Lee"}));
        CHECK(usernameToId.count() == 6);

        Strings suggestions;
        {
            // the user typed "da" into an @-mention box; find everyone whose
            // username starts with it
            const std::string prefix = "da";
            for (const xitdb::ReadCursor &entry : usernameToId.iteratorFrom(prefix)) {
                // the key is the username; stop once we've walked past the prefix
                const std::string username = entry.readKeyValuePair().keyCursor.readBytes();
                if (username.compare(0, prefix.size(), prefix) != 0) break;

                // a real app would offer this as a suggestion
                suggestions.push_back(username);
            }
        }
        CHECK((suggestions == Strings{"dan", "dave"}));
    }
    CHECK(orderKey(2, "user000000000001") < orderKey(10, "user000000000001"));
    CHECK(orderKey(7, "user000000000001") < orderKey(7, "user000000000002"));
    CHECK(orderKey(7, "user000000000001").size() == 24);

    // ## Large Byte Arrays
    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);

        xitdb::WriteCursor longTextCursor = moment.putCursor(sha1("long-text"));
        xitdb::Writer writer = longTextCursor.writer();
        for (int i = 0; i < 50; i++) writer.write("hello, world!\n");
        writer.finish(); // remember to call this!
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));

        xitdb::Reader reader = moment.getCursor(sha1("long-text"))->reader();
        char buffer[1024];
        size_t lines = 0;
        while (const size_t n = reader.read(buffer, sizeof buffer)) {
            lines += static_cast<size_t>(std::count(buffer, buffer + n, '\n'));
        }
        CHECK(lines == 50);
        CHECK(reader.size() == 50 * 14);
    }

    // ## Iterators
    // store the keys of each person's fields, so they can be read back
    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);
        const xitdb::WriteArrayList people(moment.putCursor(sha1("people")));
        for (int64_t i = 0; i < static_cast<int64_t>(people.count()); i++) {
            const xitdb::WriteHashMap person(people.putCursor(i));
            person.putKey(sha1("name"), "name");
            person.putKey(sha1("age"), "age");
        }
    });
    {
        std::ostringstream out;
        Strings lines;

        const xitdb::ReadHashMap moment(*history.getCursor(-1));
        const xitdb::ReadArrayList people(*moment.getCursor(sha1("people")));

        for (const xitdb::ReadCursor &personCursor : people.iterator()) {
            const xitdb::ReadHashMap person(personCursor);
            for (const xitdb::ReadCursor &entry : person.iterator()) {
                const xitdb::KeyValuePair pair = entry.readKeyValuePair();
                const std::string key = pair.keyCursor.readBytes();

                switch (pair.valueCursor.tag()) {
                case xitdb::Tag::ShortBytes:
                case xitdb::Tag::Bytes:
                    out << key << ": " << pair.valueCursor.readBytes() << "\n";
                    break;
                case xitdb::Tag::Uint:
                    out << key << ": " << pair.valueCursor.readUint() << "\n";
                    break;
                case xitdb::Tag::Int:
                    out << key << ": " << pair.valueCursor.readInt() << "\n";
                    break;
                case xitdb::Tag::Float:
                    out << key << ": " << pair.valueCursor.readFloat() << "\n";
                    break;
                default:
                    throw std::runtime_error("unexpected tag");
                }
            }
        }

        std::istringstream in(out.str());
        for (std::string line; std::getline(in, line);) lines.push_back(line);
        std::sort(lines.begin(), lines.end());
        CHECK((lines == Strings{"age: 25", "age: 42", "name: Alice", "name: Bob"}));

        // starting part way
        Strings fromOne;
        const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));
        for (const xitdb::ReadCursor &fruit : fruits.iteratorFrom(1)) fromOne.push_back(fruit.readBytes());
        CHECK((fromOne == Strings{"pear", "grape"}));
    }

    // ## Hashing
    {
        const xitdb::Hash hash = xitdb::sha1("foo");
        CHECK(hash.bytes.size() == 20);
        CHECK(hash == xitdb::sha1("foo") && hash != xitdb::sha1("bar"));

        const xitdb::Header header = db.header();
        CHECK(header.hashSize == 20);
        CHECK((header.hashId == std::array<char, 4>{'s', 'h', 'a', '1'}));

        xitdb::FileOptions opts;
        opts.hashId = {'s', 'h', 'a', '1'};
        xitdb::Database other = xitdb::Database::openFile((dir / "hash.db").string(), opts);
        CHECK(std::string(other.header().hashId.data(), 4) == "sha1");
    }

    // ## Compaction
    {
        xitdb::Database compactDb = db.compact(compactPath);

        // read from the new compacted db
        const xitdb::ReadArrayList compactHistory(compactDb.rootCursor());
        CHECK(compactHistory.count() == 1);
        CHECK(history.count() > 1);
        const xitdb::ReadHashMap moment(*compactHistory.getCursor(-1));
        CHECK(xitdb::ReadArrayList(*moment.getCursor(sha1("cities"))).count() == 4);
        CHECK(std::filesystem::file_size(compactPath) < std::filesystem::file_size(mainPath));
    }
    // evicting one person: clear the slot
    history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);
        const xitdb::WriteArrayList people(moment.putCursor(sha1("people")));
        const int64_t aliceId = 0;
        people.put(aliceId, xitdb::Data());
    });
    {
        const xitdb::ReadHashMap moment(*history.getCursor(-1));
        const xitdb::ReadArrayList people(*moment.getCursor(sha1("people")));
        CHECK(people.count() == 2);
        CHECK(people.getCursor(0)->tag() == xitdb::Tag::None);
        CHECK(xitdb::ReadHashMap(*people.getCursor(1)).getCursor(sha1("name"))->readBytes() == "Bob");
    }

    // ## Replication
    {
        xitdb::Database &source = db;
        xitdb::Database replica = xitdb::Database::openMemory();

        // on the replica: describe what it already has
        const xitdb::ReplicaState state = replica.replicaState();

        // on the source: decide which bytes to send
        const uint64_t start = source.replicationStart(state);
        const uint64_t end = source.committedSize();

        // on the source: read those bytes
        const std::string bytes = source.readCommitted(start, end);

        // on the replica: apply them
        replica.applyReplicated(start, bytes);

        CHECK(start == 0);
        CHECK(replica.replicaState() == source.replicaState());
        CHECK(xitdb::ReadArrayList(replica.rootCursor()).count() == history.count());

        // a later sync only sends what is new
        history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
            xitdb::WriteHashMap(cursor).put(sha1("foo"), "changed");
        });
        const uint64_t start2 = source.replicationStart(replica.replicaState());
        CHECK(start2 == end);

        // streamed, without holding the bytes in memory
        std::string wire;
        source.readCommitted(start2, source.committedSize(), [&](std::string_view chunk) { wire.append(chunk); });
        size_t sent = 0;
        replica.applyReplicated(start2, wire.size(), [&](char *buffer, size_t capacity) {
            const size_t n = std::min(capacity, wire.size() - sent);
            std::copy_n(wire.data() + sent, n, buffer);
            sent += n;
            return n;
        });
        const xitdb::ReadArrayList replicated(replica.rootCursor());
        CHECK(xitdb::ReadHashMap(*replicated.getCursor(-1)).getCursor(sha1("foo"))->readBytes() == "changed");
    }

    // ## Thread Safety
    {
        xitdb::FileOptions opts;
        opts.readOnly = true;
        xitdb::Database reader = xitdb::Database::openFile(mainPath, opts);
        const xitdb::ReadArrayList readerHistory(reader.rootCursor());
        CHECK(readerHistory.count() == history.count());
        CHECK(xitdb::ReadHashMap(*readerHistory.getCursor(-1)).getCursor(sha1("foo"))->readBytes() == "changed");
    }
}

} // namespace readme_lowlevel

// README.md

namespace readme {

using namespace xitdb::core;
using xitdb::Map;
using xitdb::SortedMap;
using xitdb::Vec;
using xitdb::nil;

static void run(const std::filesystem::path &dir) {
    const std::string mainPath = (dir / "main.db").string();
    const std::string compactPath = (dir / "compact.db").string();

    // ## Example

    // open the file, creating it if it doesn't exist. this also acquires an
    // exclusive lock on it, held until `db` is destroyed
    xitdb::Store db = xitdb::Store::open(mainPath);

    db.transact([](xitdb::Draft moment) {
        assoc(moment, "foo", "foo");
        assoc(moment, "bar", "bar");
        assoc(moment, "fruits", Vec{"apple", "pear", "grape"});
        assoc(moment, "people", Vec{
                                    Map{{"name", "Alice"}, {"age", 25}},
                                    Map{{"name", "Bob"}, {"age", 42}},
                                });
    });

    {
        // get the most recent copy of the database, like a moment in time
        const xitdb::View moment = db.deref();

        const std::string foo = get(moment, "foo").as<std::string>();
        CHECK(foo == "foo");

        const std::string apple = get_in(moment, {"fruits", 0}).as<std::string>();
        CHECK(apple == "apple");

        const int64_t age = moment["people"][1]["age"].as<int64_t>();
        CHECK(age == 42);

        // a key that isn't there reads as nil
        CHECK(get(moment, "baz").is_nil());
        CHECK(moment["people"][7]["name"].value_or("nobody") == "nobody");

        std::ostringstream out;
        out << moment;
        CHECK(out.str() == "{\"bar\" \"bar\", \"foo\" \"foo\", \"fruits\" [\"apple\" \"pear\" \"grape\"], "
                           "\"people\" [{\"age\" 25, \"name\" \"Alice\"} {\"age\" 42, \"name\" \"Bob\"}]}");
    }

    // if the function throws, the transaction doesn't complete
    {
        const uint64_t before = db.count();
        bool thrown = false;
        try {
            db.transact([](xitdb::Draft moment) {
                dissoc(moment, "fruits");
                throw std::runtime_error("changed my mind");
            });
        } catch (const std::runtime_error &) {
            thrown = true;
        }
        CHECK(thrown);
        CHECK(db.count() == before);
        CHECK(contains(db.deref(), "fruits"));
    }

    // ## Initializing a Database
    {
        // unbuffered
        xitdb::FileOptions opts;
        opts.buffered = false;
        xitdb::Store unbuffered = xitdb::Store::open((dir / "unbuffered.db").string(), opts);
        CHECK(unbuffered.count() == 0);

        // in memory
        xitdb::Store memory = xitdb::Store::memory();
        memory.reset(Map{{"width", 640}, {"height", 480}});

        // the bytes of an in-memory database are the database
        const std::string_view bytes = memory.database().memoryBytes();
        xitdb::Store received = xitdb::Store::memory(bytes);
        CHECK(get(received.deref(), "height").as<int>() == 480);
    }

    // ## Types
    std::string randomNumber(32, '\0');
    {
        std::mt19937_64 prng(12345);
        for (char &byte : randomNumber) byte = static_cast<char>(prng());
    }
    db.transact([&](xitdb::Draft moment) {
        xitdb::WriteCursor cursor = moment["random-number"].write_cursor();
        cursor.write(xitdb::Bytes{randomNumber, xitdb::FormatTag{'b', 'i'}});
    });
    {
        const xitdb::View moment = db.deref();
        const xitdb::BytesObject number = get(moment, "random-number").cursor()->readBytesObject();
        CHECK((number.formatTag == xitdb::FormatTag{'b', 'i'}));
        CHECK(number.value == randomNumber);

        // without looking at the tag, it reads as a string
        CHECK(get(moment, "random-number").as<std::string>() == randomNumber);
        CHECK(get(moment, "random-number").kind() == xitdb::Kind::String);
    }

    // ## Cloning and Undoing
    db.transact([](xitdb::Draft moment) {
        // create a new key called "food" whose initial value is
        // the "fruits" list
        assoc(moment, "food", moment["fruits"]);

        into(moment["food"], Vec{"eggs", "rice", "fish"});
    });
    {
        const xitdb::View moment = db.deref();

        // the food list includes the fruits
        CHECK(count(moment["food"]) == 6);

        // ...but the fruits list hasn't been changed
        CHECK(count(moment["fruits"]) == 3);
    }

    const uint64_t historyIndex = db.count() - 1;

    db.transact([](xitdb::Draft moment) {
        assoc(moment, "big-cities", Vec{"New York, NY", "Los Angeles, CA"});

        // create a new key called "cities" whose initial value is
        // the "big-cities" list, which was made in this same transaction
        assoc(moment, "cities", moment["big-cities"]);

        conj(moment["cities"], "Charleston, SC");
        conj(moment["cities"], "Louisville, KY");
    });
    {
        const xitdb::View moment = db.deref();

        // the cities list contains all four
        CHECK(count(moment["cities"]) == 4);

        // and big-cities only contains the original two
        CHECK(count(moment["big-cities"]) == 2);
    }

    // undo, and redo
    {
        const xitdb::View withCities = db.deref();

        db.reset(db.deref_at(historyIndex));
        CHECK(!contains(db.deref(), "cities"));
        CHECK(identical(db.deref(), db.deref_at(historyIndex)));

        db.reset(withCities);
        CHECK(count(db.deref()["cities"]) == 4);
    }

    // ## Sorting and Paginating
    db.transact([](xitdb::Draft moment) {
        // the secondary index: a SortedMap ordered alphabetically by username.
        // there's no CREATE INDEX here, so we maintain it ourselves on every write.
        assoc(moment, "username->id", SortedMap{});

        for (const User &user : newUsers) {
            // write the user into the primary map under its id
            assoc_in(moment, {"id->user", user.id}, Map{{"username", user.username}, {"name", user.name}});

            // add an entry to the secondary index: the key is the username (the
            // sort key), and the value is the user id we'll use to look it back up.
            assoc_in(moment, {"username->id", user.username}, user.id);
        }
    });
    {
        const xitdb::View moment = db.deref();
        const xitdb::View idToUser = moment["id->user"];
        const xitdb::View usernameToId = moment["username->id"];

        Strings page;
        {
            // a web request would supply these; here we just grab the first page
            const uint64_t pageSize = 2;
            const uint64_t after = 0;

            // seek straight to the start of the page, then walk forward one
            // entry at a time
            uint64_t i = 0;
            for (const auto &[username, id] : entries(usernameToId, after)) {
                if (i++ == pageSize) break;

                // the index entry's value is the user id; use it to read the
                // full user out of the primary map
                const std::string name = get_in(idToUser, {id.as<std::string>(), "name"}).as<std::string>();

                // a real app would render this into the page's HTML
                page.push_back(name);
            }
        }
        CHECK((page == Strings{"Alice Jones", "Bob Lee"}));
        CHECK(count(usernameToId) == 6);
        CHECK(count(idToUser) == 6);
        CHECK(usernameToId.kind() == xitdb::Kind::SortedMap);

        Strings suggestions;
        {
            // the user typed "da" into an @-mention box; find everyone whose
            // username starts with it
            const std::string prefix = "da";
            for (const auto &[username, id] : entries(usernameToId, prefix)) {
                // stop once we've walked past the prefix
                if (username.compare(0, prefix.size(), prefix) != 0) break;

                // a real app would offer this as a suggestion
                suggestions.push_back(username);
            }
        }
        CHECK((suggestions == Strings{"dan", "dave"}));
        CHECK(rank(usernameToId, "carol") == 2);
    }

    // ## Large Byte Arrays
    db.transact([](xitdb::Draft moment) {
        xitdb::WriteCursor longTextCursor = moment["long-text"].write_cursor();
        xitdb::Writer writer = longTextCursor.writer();
        for (int i = 0; i < 50; i++) writer.write("hello, world!\n");
        writer.finish(); // remember to call this!
    });
    {
        const xitdb::View moment = db.deref();

        xitdb::Reader reader = get(moment, "long-text").cursor()->reader();
        char buffer[1024];
        size_t lines = 0;
        while (const size_t n = reader.read(buffer, sizeof buffer)) {
            lines += static_cast<size_t>(std::count(buffer, buffer + n, '\n'));
        }
        CHECK(lines == 50);
        CHECK(count(moment["long-text"]) == 50 * 14);
    }

    // ## Iterators
    {
        std::ostringstream out;
        Strings lines;

        for (xitdb::View person : db.deref()["people"]) {
            for (const auto &[key, val] : entries(person)) {
                switch (val.kind()) {
                case xitdb::Kind::String:
                    out << key << ": " << val.as<std::string>() << "\n";
                    break;
                case xitdb::Kind::Int:
                    out << key << ": " << val.as<int64_t>() << "\n";
                    break;
                case xitdb::Kind::Float:
                    out << key << ": " << val.as<double>() << "\n";
                    break;
                default:
                    out << key << ": " << val << "\n"; // prints any value
                }
            }
        }

        std::istringstream in(out.str());
        for (std::string line; std::getline(in, line);) lines.push_back(line);
        std::sort(lines.begin(), lines.end());
        CHECK((lines == Strings{"age: 25", "age: 42", "name: Alice", "name: Bob"}));

        // starting part way
        Strings fromOne;
        for (xitdb::View fruit : seq(db.deref()["fruits"], 1)) fromOne.push_back(fruit.as<std::string>());
        CHECK((fromOne == Strings{"pear", "grape"}));
    }

    // ## Hashing
    {
        const xitdb::Header header = db.database().header();
        CHECK(header.hashSize == 20);
        CHECK(std::string(header.hashId.data(), 4) == "sha1");

        // a map's entry is at the SHA-1 of its key, which is where the
        // low-level API finds it too
        const xitdb::ReadCountedHashMap moment(*db.deref().cursor());
        CHECK(moment.getCursor(xitdb::sha1("foo"))->readBytes() == "foo");
    }

    // ## Compaction
    {
        xitdb::Store compactDb = db.compact(compactPath);

        // read from the new compacted db
        CHECK(compactDb.count() == 1);
        CHECK(db.count() > 1);
        CHECK(compactDb.deref() == db.deref());
        CHECK(std::filesystem::file_size(compactPath) < std::filesystem::file_size(mainPath));
    }
    // evicting one person: clear the slot
    db.transact([](xitdb::Draft moment) {
        const int64_t aliceId = 0;
        assoc(moment["people"], aliceId, nil);
    });
    {
        const xitdb::View people = db.deref()["people"];
        CHECK(count(people) == 2);
        CHECK(people[0].is_nil());
        CHECK(people[1]["name"] == "Bob");
    }

    // ## Replication
    {
        xitdb::Database &source = db.database();
        xitdb::Store replicaStore = xitdb::Store::memory();
        xitdb::Database &replica = replicaStore.database();

        // on the replica: describe what it already has
        const xitdb::ReplicaState state = replica.replicaState();

        // on the source: decide which bytes to send
        const uint64_t start = source.replicationStart(state);
        const uint64_t end = source.committedSize();

        // on the source: read those bytes
        const std::string bytes = source.readCommitted(start, end);

        // on the replica: apply them
        replica.applyReplicated(start, bytes);

        CHECK(start == 0);
        CHECK(replicaStore.count() == db.count());
        CHECK(replicaStore.deref() == db.deref());

        // a later sync only sends what is new
        db.swap(assoc, "foo", "changed");
        const uint64_t start2 = source.replicationStart(replica.replicaState());
        CHECK(start2 == end);
        replica.applyReplicated(start2, source.readCommitted(start2, source.committedSize()));
        CHECK(get(replicaStore.deref(), "foo") == "changed");
    }

    // ## Thread Safety
    {
        xitdb::FileOptions opts;
        opts.readOnly = true;
        xitdb::Store reader = xitdb::Store::open(mainPath, opts);
        CHECK(reader.count() == db.count());
        CHECK(get(reader.deref(), "foo") == "changed");
    }
}

} // namespace readme

int main() {
    const std::filesystem::path dir = makeTempDir();
    try {
        std::filesystem::create_directory(dir / "low");
        std::filesystem::create_directory(dir / "api");
        readme::run(dir / "api");
        readme_lowlevel::run(dir / "low");
    } catch (const std::exception &err) {
        std::cerr << "unexpected exception: " << err.what() << "\n";
        failures++;
    }
    std::filesystem::remove_all(dir);

    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all readme tests passed\n";
    return 0;
}
