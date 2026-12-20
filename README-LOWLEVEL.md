<p align="center">
  xitdb is an immutable database. This is xitdb for C++, with its low-level API.
  <br/>
  <br/>
  <b>Other flavors:</b>
  <a href="https://github.com/xit-vcs/xitdb">Zig</a> |
  <a href="https://github.com/xit-vcs/xitdb-java">Java</a> |
  <a href="https://github.com/codeboost/xitdb-clj">Clojure</a> |
  <a href="https://github.com/xit-vcs/xitdb-ts">TypeScript</a> |
  <a href="https://github.com/xit-vcs/xitdb-go">Go</a>
</p>

* Each transaction efficiently creates a new "copy" of the database, and past copies can still be read from and reverted to.
* Supports storing in a single file as well as purely in-memory use.
* Runs as a library (embedded in process).
* Incrementally reads and writes, so file-based databases can contain larger-than-memory datasets.
* Reads never block writes, and a database can be read from multiple threads/processes without locks.
* No query engine of any kind. You just write data structures (primarily an `ArrayList` and `HashMap`) that can be nested arbitrarily.
* C++17, header-only on top of one object file. No dependencies besides libc.

xitdb was originally made for the [xit version control system](https://github.com/xit-vcs/xit), but it has a lot of potential for other projects. The combination of being immutable and having an API similar to in-memory data structures is pretty powerful. Consider using it instead of SQLite for your C++ projects: it's simpler, and it creates no impedance mismatch with your program the way SQL databases do. Check out [xitdb.net](https://xitdb.net) and the video [My SQLite killer was a happy accident](https://www.youtube.com/watch?v=YRUF-EaTFFM).

This page is [README.md](README.md) again, section for section, with every example written against the low-level API in [xitdb.hpp](include/xitdb.hpp) instead of the high-level one in [xitdb-api.hpp](include/xitdb-api.hpp). Here you work with cursors and typed collections, and decide exactly what gets stored where. It mirrors xitdb's own Zig API. The two APIs read and write the same files, so you can compare the pages side by side, and mix both in one program.

If you are new to xitdb, start with [README.md](README.md). Come here when you need control over how something is stored: your own hash function, keys that aren't strings, format tags, streaming, or something other than a history list at the top of the database.

* [Example](#example)
* [Initializing a Database](#initializing-a-database)
* [Types](#types)
* [Cloning and Undoing](#cloning-and-undoing)
* [Sorting and Paginating](#sorting-and-paginating)
* [Large Byte Arrays](#large-byte-arrays)
* [Iterators](#iterators)
* [Hashing](#hashing)
* [Compaction](#compaction)
* [Replication](#replication)
* [Thread Safety](#thread-safety)
* [More Examples](#more-examples)
* [Things to Know](#things-to-know)
* [If You Know the Zig API](#if-you-know-the-zig-api)

## Example

In this example, we create a new database, write some data in a transaction, and read the data afterwards.

```cpp
#include "xitdb.hpp"
using xitdb::sha1;

// open the file, creating it if it doesn't exist. this also acquires an
// exclusive lock on it (only needed when writing), which is held until
// `db` is destroyed
xitdb::Database db = xitdb::Database::openFile("main.db");

// the top-level data structure is an ArrayList, so each transaction is
// stored as an item in it, and past copies of the db stay readable
const xitdb::WriteArrayList history(db.rootCursor());

// this is how a transaction is executed. we call history.appendContext,
// providing it with the most recent copy of the db and a function. the
// function runs before the transaction has completed, and is where we
// can write changes to the db. if it throws, the transaction will not
// complete, the data added to the file will be discarded, and the db
// will be unaffected.
//
// after this transaction, the db will look like this if represented
// as JSON (in reality the format is binary):
//
// {"foo": "foo",
//  "bar": "bar",
//  "fruits": ["apple", "pear", "grape"],
//  "people": [
//    {"name": "Alice", "age": 25},
//    {"name": "Bob", "age": 42}
//  ]}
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

// get the most recent copy of the database, like a moment
// in time. the -1 index will return the last index in the list.
const xitdb::ReadHashMap moment(*history.getCursor(-1));

// we can read the value of "foo" from the map by getting
// the cursor to "foo" and then calling readBytes on it
const std::string foo = moment.getCursor(sha1("foo"))->readBytes();   // "foo"

// to get the "fruits" list, we get the cursor to it and
// then pass it to the ReadArrayList constructor
const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));

// now we can get the first item from the fruits list and read it
const std::string apple = fruits.getCursor(0)->readBytes();   // "apple"
```

A few things in there are worth a sentence each:

* A **cursor** is a position in the database. `putCursor` gives you one to write through, creating the entry if it's missing. `getCursor` gives you one to read through.
* A **collection** such as `WriteHashMap` or `ReadArrayList` is constructed on a cursor. Each comes as a `Read*` and a `Write*` class. Constructing a `Write*` one on an empty position creates the collection there.
* Anything that might not be there comes back as a `std::optional`, which is why the reads above dereference with `*` and `->`. Check it first when a key may be missing: `if (auto c = moment.getCursor(sha1("baz"))) ...`.
* Hash maps are keyed by hash, not by string. `xitdb::sha1` turns a key into one. See [Hashing](#hashing).
* Errors are exceptions of type `xitdb::Error`, whose `what()` is the name of the error, such as `"UnexpectedTag"`.

## Initializing a Database

There are three kinds of database you can open:

* A **buffered file**, like in the example above, writes to a file while using an in-memory buffer to dramatically improve performance. This is what `Database::openFile` gives you by default, and is highly recommended for a file-based database.
* An **unbuffered file** uses no buffering when reading and writing data. This is almost never necessary, but it's useful as a benchmark comparison.
* A **memory** database works completely in memory.

```cpp
xitdb::FileOptions opts;
opts.buffered = false;
xitdb::Database unbuffered = xitdb::Database::openFile("unbuffered.db", opts);

xitdb::Database memory = xitdb::Database::openMemory();
```

`FileOptions` also controls opening read-only, truncating, whether to `fsync` when a transaction completes, and the file lock.

Since xitdb is an append-only database, the data you are writing is invisible to any reader until the very last step, when a small header at the start of the file is updated to point at it. This is how it supports transactions, despite not having any rollback journal or write-ahead log: if a transaction fails, the data it appended is simply discarded.

Usually, you want to use a top-level `ArrayList` like in the example above, because that allows you to store a reference to each copy of the database (called a "moment"), so past copies stay readable and can be reverted to. If you don't need to keep past copies, you can also use a top-level `HashMap`. Keep in mind that each write to a top-level `HashMap` is its own transaction, so if you make many writes, group them into one transaction with `runContext`:

```cpp
const xitdb::WriteHashMap root(memory.rootCursor());

memory.runContext([](xitdb::WriteCursor &cursor) {
    const xitdb::WriteHashMap root(cursor);
    root.put(sha1("width"), xitdb::Uint{640});
    root.put(sha1("height"), xitdb::Uint{480});
});
```

Since xitdb supports in-memory databases, you could use it as an over-the-wire serialization format. Much like "Cap'n Proto", xitdb has no encoding/decoding step: you just give the buffer to xitdb and it can immediately read from it. You can send it over a network and read it with xitdb on the other end.

```cpp
const std::string_view bytes = memory.memoryBytes();          // send these...

xitdb::Database received = xitdb::Database::openMemory(bytes); // ...and open them
```

## Types

In xitdb there are a variety of immutable data structures that you can nest arbitrarily:

* `HashMap` contains key-value pairs stored with a hash
* `HashSet` is like a `HashMap` that only sets the keys; it is useful when only checking for membership
* `CountedHashMap` and `CountedHashSet` are just a `HashMap` and `HashSet` that maintain a count of their contents
* `ArrayList` is a growable array
* `LinkedArrayList` is like an `ArrayList` that can also be efficiently sliced and concatenated
* `SortedMap` and `SortedSet` are like a `HashMap` and `HashSet` where the keys are byte arrays kept in lexicographic order

Each one is a pair of classes, such as `xitdb::ReadHashMap` and `xitdb::WriteHashMap`.

The `Hash`-based data structures and the `ArrayList` use the hash array mapped trie, invented by Phil Bagwell (originally made immutable and widely available by Rich Hickey in Clojure). The `LinkedArrayList`, `SortedMap`, and `SortedSet` are based on a B-tree.

"Immutable" here means that changing one of them never overwrites what was there. It writes the part that changed and shares the rest with the previous version, which is what makes keeping every past copy affordable.

There are also scalar types you can store in the above-mentioned data structures:

* A byte array: pass a string literal, a `std::string` or a `std::string_view`
* `xitdb::Uint{n}` is an unsigned 64-bit int
* `xitdb::Int{n}` is a signed 64-bit int
* `xitdb::Float{x}` is a 64-bit float

You may also want to define custom types. For example, you may want to store a big integer that can't fit in 64 bits. You could just store this as a byte array, but when reading the byte array there wouldn't be any indication that it should be interpreted as a big integer.

In xitdb, you can optionally store a format tag with a byte array. A format tag is a 2 byte tag that is stored alongside the byte array. Readers can use it to decide how to interpret the byte array. Here's an example of storing a random 256-bit number with `bi` as the format tag:

```cpp
std::string randomNumber(32, '\0');
std::mt19937_64 prng(12345);
for (char &byte : randomNumber) byte = static_cast<char>(prng());

moment.put(sha1("random-number"), xitdb::Bytes{randomNumber, xitdb::FormatTag{'b', 'i'}});
```

Then, you can read it like this:

```cpp
const xitdb::BytesObject number = moment.getCursor(sha1("random-number"))->readBytesObject();
// number.value is the 32 bytes, and number.formatTag is FormatTag{'b', 'i'}
```

There are many types you may want to store this way. Maybe an ISO-8601 date like `2026-01-01T18:55:48Z` could be stored with `dt` as the format tag. It's also great for storing custom structs. Just define the struct, serialize it as a byte array using whatever mechanism you wish, and store it with a format tag. Keep in mind that format tags can be *any* 2 bytes, so there are 65536 possible format tags.

## Cloning and Undoing

A powerful feature of immutable data is fast cloning. Any data structure can be instantly cloned and changed without affecting the original. Starting with the example code above, we can make a new transaction that creates a "food" list based on the existing "fruits" list:

```cpp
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

const xitdb::ReadHashMap moment(*history.getCursor(-1));

// the food list includes the fruits
const xitdb::ReadArrayList food(*moment.getCursor(sha1("food")));
food.count();   // 6

// ...but the fruits list hasn't been changed
const xitdb::ReadArrayList fruits(*moment.getCursor(sha1("fruits")));
fruits.count();   // 3
```

A **slot** is all it takes to refer to a whole data structure: it is a tagged 64-bit value that says where the data is. Writing a slot somewhere else makes that place point at the same data, without copying any of it.

Before we continue, let's save the latest history index, so we can revert back to this moment of the database later:

```cpp
const int64_t historyIndex = static_cast<int64_t>(history.count()) - 1;
```

There's one catch you'll run into when cloning. If we try cloning a data structure that was created in the same transaction, it doesn't seem to work:

```cpp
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

const xitdb::ReadHashMap moment(*history.getCursor(-1));

// the cities list contains all four
const xitdb::ReadArrayList cities(*moment.getCursor(sha1("cities")));
cities.count();   // 4

// ..but so does big-cities! we did not intend to mutate this
const xitdb::ReadArrayList bigCities(*moment.getCursor(sha1("big-cities")));
bigCities.count();   // 4
```

The reason that `big-cities` was mutated is because all data in a given transaction is temporarily mutable. This is a very important optimization, but in this case, it's not what we want.

To show how to fix this, let's first undo the transaction we just made. Here we use the `historyIndex` we saved before to revert back to the older database moment:

```cpp
history.append(history.getSlot(historyIndex));
```

This time, after cloning "big cities" into the "cities" list, we call `freeze` on the cursor. This tells xitdb that writes through that cursor must treat all data made so far in the transaction as immutable, so they copy it instead of changing it. Writes through other cursors aren't affected. Now it works the way we wanted:

```cpp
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
    // note: you can also freeze globally with `db.freeze()`,
    // but call it before `putCursor` creates the cities cursor
    citiesCursor.freeze();

    const xitdb::WriteArrayList cities(citiesCursor);
    cities.append("Charleston, SC");
    cities.append("Louisville, KY");
});

const xitdb::ReadHashMap moment(*history.getCursor(-1));

// the cities list contains all four
const xitdb::ReadArrayList cities(*moment.getCursor(sha1("cities")));
cities.count();   // 4

// and big-cities only contains the original two
const xitdb::ReadArrayList bigCities(*moment.getCursor(sha1("big-cities")));
bigCities.count();   // 2
```

(The high-level API does this freeze for you; see the same section of [README.md](README.md#cloning-and-undoing).)

## Sorting and Paginating

The `Hash`-based structures are great for looking data up by key, but they store their contents in hash order, which is meaningless to a human. Real apps need to show data in a sensible order (such as users listed alphabetically) one page at a time. Relational databases like SQLite have this built-in: you declare a `CREATE INDEX`, write `ORDER BY username LIMIT 20 OFFSET 40`, and the query planner maintains the index for you.

In xitdb there are no built-in indexes, so you build and maintain them yourself. That's a little more code, but the index is just another data structure: a `SortedMap` whose keys sort the way you want. You keep it in sync by writing to it in the same transaction that writes the primary data.

Why a `SortedMap` and not an `ArrayList`? An `ArrayList` keeps things in insertion order, which is only useful when the order you want *is* the order you wrote them in. The moment you want a different order (alphabetical, by score, by anything that isn't "when it arrived") you need a structure that stays sorted by a key. A `SortedMap` does, and it can seek straight to the first key greater than or equal to a given value, which is what makes type-ahead search possible.

Let's model a user directory: a collection of users we look up by id, plus a secondary index that lists them alphabetically by username. The primary store is a `HashMap` from user id to the user's fields (like a row keyed by its primary key). The secondary index is a `SortedMap` keyed by username, whose value is the user id to look up.

A `SortedMap` orders its keys lexicographically by their raw bytes. For ASCII usernames that's just alphabetical order, and since usernames are unique, every key is already distinct, so the key is simply the username itself. For a sort key that *isn't* unique, like a score, you'd append the id to keep keys distinct. See the note at the end.

Now we write some users. Note they're inserted in arbitrary order; the index sorts them, so insertion order doesn't matter. On each insert we write the user into the primary map and add an entry to the secondary index (keeping both in sync is your job, not the database's):

```cpp
struct User {
    const char *id;
    const char *username;
    const char *name;
};

// inserted in arbitrary order; the index will sort them alphabetically
const User newUsers[] = {
    {"user000000000001", "dave", "Dave Smith"},
    {"user000000000002", "alice", "Alice Jones"},
    {"user000000000003", "carol", "Carol White"},
    {"user000000000004", "dan", "Dan Brown"},
    {"user000000000005", "bob", "Bob Lee"},
    {"user000000000006", "eve", "Eve Adams"},
};

history.appendContext(history.getSlot(-1), [&](xitdb::WriteCursor &cursor) {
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
```

To display a page, we walk the `SortedMap` instead of the `HashMap`. A web app would take a `pageSize` and an `after` offset from the request (something like `/users?after=20`), so this is the xitdb equivalent of `ORDER BY username LIMIT pageSize OFFSET after`:

```cpp
const xitdb::ReadHashMap moment(*history.getCursor(-1));
const xitdb::ReadHashMap idToUser(*moment.getCursor(sha1("id->user")));
const xitdb::ReadSortedMap usernameToId(*moment.getCursor(sha1("username->id")));

// a web request would supply these; here we just grab the first page
const uint64_t pageSize = 2;
const uint64_t after = 0;

// seek straight to the start of the page, then walk forward one entry at a
// time. because SortedMap is a count-augmented B+tree, iteratorFromIndex
// finds rank `after` in O(log n) without scanning the entries it skips, so
// jumping to page 500 is just as cheap as page 1.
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
    std::cout << name << "\n";   // "Alice Jones", then "Bob Lee"
}
```

Pagination by index is only half of what the ordering buys us. Because the index is sorted by username, we can also seek straight to a *key* (the first username greater than or equal to a prefix) and walk forward only as far as the prefix matches. That's a type-ahead search (think @-mention autocomplete), and it's the thing an `ArrayList` can't do: with no sorted index, there's nothing to seek into. We use `iteratorFrom` (which takes a key) instead of `iteratorFromIndex` (which takes a rank):

```cpp
// the user typed "da" into an @-mention box; find everyone whose username
// starts with it. iteratorFrom seeks to the first key >= "da" in O(log n),
// then we walk forward until a username no longer starts with the prefix.
const std::string prefix = "da";
for (const xitdb::ReadCursor &entry : usernameToId.iteratorFrom(prefix)) {
    // the key is the username; stop once we've walked past the prefix
    const std::string username = entry.readKeyValuePair().keyCursor.readBytes();
    if (username.compare(0, prefix.size(), prefix) != 0) break;

    // a real app would offer this as a suggestion (here: "dan", then "dave")
    std::cout << username << "\n";
}
```

This works for any ordering you need: sort by a username with a string key like we did here, by score with a big-endian integer key (encode numbers big-endian so their byte order matches numeric order), or build several `SortedMap` indexes over the same primary `HashMap` to offer the data in different orders. When a sort key isn't unique (many users could share a score), append the id to keep every key distinct:

```cpp
// build a SortedMap key that sorts by score. the big-endian score makes byte
// order match numeric order; the user id is appended so two users with the
// same score still get distinct keys.
std::string orderKey(uint64_t score, std::string_view userId) {
    std::string key(8, '\0');
    for (int i = 0; i < 8; i++) key[i] = static_cast<char>(score >> (56 - 8 * i));
    key += userId;
    return key;
}
```

With xitdb you "bring your own index". It takes a bit more effort than the declarative convenience of SQL databases, but it gives you more explicit control, and avoids the common problem in SQL where queries silently become inefficient due to not using indexes. In xitdb, inefficiency is hard to miss because you are always writing your queries as imperative code and the indexes are always explicit.

## Large Byte Arrays

When reading and writing large byte arrays, you probably don't want to have all of their contents in memory at once. To incrementally write to a byte array, just get a writer from a cursor:

```cpp
xitdb::WriteCursor longTextCursor = moment.putCursor(sha1("long-text"));
xitdb::Writer writer = longTextCursor.writer();
for (int i = 0; i < 50; i++) writer.write("hello, world!\n");
writer.finish(); // remember to call this!
```

If you need to set a format tag for the byte array, pass it to `finish`. A writer that is never finished aborts its transaction.

To read a byte array incrementally, get a reader from a cursor:

```cpp
xitdb::Reader reader = moment.getCursor(sha1("long-text"))->reader();
char buffer[1024];
size_t lines = 0;
while (const size_t n = reader.read(buffer, sizeof buffer)) {
    lines += static_cast<size_t>(std::count(buffer, buffer + n, '\n'));
}
// lines is 50
```

A reader can also `seek`, and knows its `size`.

## Iterators

All data structures support iteration, and their iterators work in a range-for. Each step gives you a cursor.

Iterating a map gives you its entries, and `readKeyValuePair` splits one into a `keyCursor` and a `valueCursor`. There is one thing to know first: a hash map finds its entries by hash, so the key itself is only stored if you ask for it, with `putKey`. The first example didn't, so let's store the keys of each person's fields now. A key only needs storing once:

```cpp
history.appendContext(history.getSlot(-1), [](xitdb::WriteCursor &cursor) {
    const xitdb::WriteHashMap moment(cursor);
    const xitdb::WriteArrayList people(moment.putCursor(sha1("people")));
    for (int64_t i = 0; i < static_cast<int64_t>(people.count()); i++) {
        const xitdb::WriteHashMap person(people.putCursor(i));
        person.putKey(sha1("name"), "name");
        person.putKey(sha1("age"), "age");
    }
});
```

Here's an example of iterating over an `ArrayList` and printing all of the keys and values of each `HashMap` contained in it:

```cpp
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
            std::cout << key << ": " << pair.valueCursor.readBytes() << "\n";
            break;
        case xitdb::Tag::Uint:
            std::cout << key << ": " << pair.valueCursor.readUint() << "\n";
            break;
        case xitdb::Tag::Int:
            std::cout << key << ": " << pair.valueCursor.readInt() << "\n";
            break;
        case xitdb::Tag::Float:
            std::cout << key << ": " << pair.valueCursor.readFloat() << "\n";
            break;
        default:
            throw std::runtime_error("unexpected tag");
        }
    }
}
```

The above code iterates over `people`, which is an `ArrayList`, and for each person (which is a `HashMap`), it iterates over each of its key-value pairs. The `tag` of a cursor says what kind of value it points at.

The iteration of the `HashMap` looks the same with `HashSet`, `CountedHashMap`, and `CountedHashSet`. In maps, `put` sets the value and `putKey` sets the key. In sets, there is only `put` and it sets the key; the value will always have a tag of `Tag::None`.

`ArrayList` and `LinkedArrayList` also have an `iteratorFrom` method, which starts the iterator from the given index. `SortedMap` and `SortedSet` have `iteratorFrom` and `iteratorFromIndex` to start the iterator from a key or index respectively. This is especially useful for pagination: you can seek straight to the start of a page and walk forward only as far as you need. See the [Sorting and Paginating](#sorting-and-paginating) section for an example.

## Hashing

Hashing is never done by xitdb itself. The hash maps and sets take a `xitdb::Hash`, which is 20 bytes, and it's up to you how to get one. The `xitdb::sha1` function you see in the above examples is provided as a convenience:

```cpp
const xitdb::Hash hash = xitdb::sha1("foo");
```

The size of the hash is stored in the database's header, and a database made with a different hash size can't be opened. In these bindings the size is fixed at 160 bits, which is what SHA-1 produces. Any other 160-bit hash works as well. (To use a different size, change `HashInt` in [src/capi.zig](src/capi.zig) and `XITDB_HASH_SIZE` in [xitdb.h](include/xitdb.h), and rebuild.)

The hash size alone does not disambiguate hashing algorithms, though. In addition, xitdb reserves four bytes in the header that you can use to put the name of the algorithm. It is one of the options when opening a file, and defaults to `sha1`:

```cpp
xitdb::FileOptions opts;
opts.hashId = {'s', 'h', 'a', '1'};
xitdb::Database db = xitdb::Database::openFile("main.db", opts);
```

The hash id is only written to the database header when it is first initialized. When you open it later, that option is ignored. You can read the hash id and hash size of an existing database like this:

```cpp
const xitdb::Header header = db.header();
// header.hashId is {'s', 'h', 'a', '1'}, and header.hashSize is 20
```

## Compaction

Normally, an immutable database grows forever, because old data is never deleted. To reclaim disk space and clear the history, xitdb supports compaction. This involves completely rebuilding the database file to only contain the data accessible from the latest copy (i.e., "moment") of the database.

```cpp
xitdb::Database compactDb = db.compact("compact.db");

// read from the new compacted db
const xitdb::ReadArrayList compactHistory(compactDb.rootCursor());
compactHistory.count();   // 1
```

This compacted database will be in a separate file. If you want to delete the original database and replace it with this one, you'll need to do that yourself. Be careful with the path: the target is always rebuilt from scratch, so a file that is already there is overwritten. It must not be the original database's own file.

Compaction keeps a map of where each copied object went, in memory, so that shared references point at the same copy. It grows with the number of live objects.

You may be wondering if there is a way to evict certain pieces of data without losing all of your database's history. For example, imagine your moment contains a list of people:

```json
{
  "people": [
    {"name": "Alice", "age": 25},
    {"name": "Bob", "age": 42}
  ]
}
```

If Alice asks you to delete her data, you can remove her from the latest moment and compact the database. Her data will be gone, but so will all of your past moments, including every past version of Bob.

It's important to realize that the top-level history ArrayList isn't the only place you can keep history. It's the only one compaction discards, so you are free to track history of specific things within your moment. The `people` ArrayList can contain ArrayLists tracking the history of changes for each person individually.

Additionally, you can have a "global" internal history ArrayList (`versions` below), where each item is a list of integers that are indexes into each person's history. Here is what the moment looks like after Bob turns 43:

```json
{
  "people": [
    [{"name": "Alice", "age": 25}],
    [{"name": "Bob", "age": 42}, {"name": "Bob", "age": 43}]
  ],
  "versions": [
    [0, 0],
    [0, 1]
  ]
}
```

Each item in `versions` is a snapshot of the database, with one integer per person that is an index into their list. For example, the last version says that Alice is `people[0][0]` and Bob is `people[1][1]`.

Compaction can't follow an integer, so `people` is the only way to reach Alice's data. To evict her, you just clear her slot with `people.put(aliceId, xitdb::Data())`, compact the database, then delete the original. Every past version of Bob will still be there, but you'll need to handle the integers that no longer lead anywhere when reading a version.

## Replication

Since xitdb files are append-only, it is absurdly easy to replicate them: just copy the bytes that the destination doesn't have yet! Other databases like SQLite require complex external tools to replicate. In xitdb, once a transaction is committed, its bytes never change, except for a small header that points at the latest commit. That makes it easy to keep a copy of a database (a "replica") up to date, whether it's another file on the same machine or on another machine across a network.

A sync takes four steps:

```cpp
// on the replica: describe what it already has
const xitdb::ReplicaState state = replica.replicaState();

// on the source: decide which bytes to send
const uint64_t start = source.replicationStart(state);
const uint64_t end = source.committedSize();

// on the source: read those bytes
const std::string bytes = source.readCommitted(start, end);

// on the replica: apply them
replica.applyReplicated(start, bytes);
```

Over a network, the replica sends its `ReplicaState` (two integers: its committed size and a checksum of its latest commit), and the source replies with `start`, the length, and then the bytes. Both `readCommitted` and `applyReplicated` also take a function instead of a string, so the bytes can be streamed directly over the connection without buffering them in memory:

```cpp
source.readCommitted(start, end, [&](std::string_view chunk) { connection.send(chunk); });

replica.applyReplicated(start, length, [&](char *buffer, size_t capacity) {
    return connection.receive(buffer, capacity);   // how many bytes it copied
});
```

A replica can start out as any new database. Each database has a random file ID, so the first sync sees that the replica isn't a copy of the source and sends the entire source file, replacing the replica. The same happens if the replica can no longer be extended, such as when the source is replaced by a compacted copy (which is a new file) or restored from an older backup: `replicationStart` returns 0, and the replica is replaced with a full copy.

If a sync is interrupted, such as by a dropped connection, the replica stays at its last commit, and the next sync discards whatever was partially written. The exception is when `start` is 0: the replica is truncated before the copy begins, so an interrupted copy leaves it unusable until the next sync succeeds. If that matters to you, check whether `start` is 0, and if so, write the copy to a new file and only replace the old replica after `applyReplicated` succeeds.

Only change a replica with `applyReplicated`. If you write to it directly, it no longer matches the source, and the next sync will replace it.

## Thread Safety

It is possible to read a database from multiple threads without locks, even while writes are happening. This is a big benefit of immutable databases. However, each thread needs to use its own `Database` instance. A single `Database`, and the cursors and collections made from it, must not be used from two threads at once, even if both only read: it has one position in the file, and reading moves it. Also, keep in mind that writes still need to come from one thread at a time, which is why a `Database` opened for writing holds an exclusive file lock.

When a thread or process only reads, open its file in read-only mode:

```cpp
xitdb::FileOptions opts;
opts.readOnly = true;
xitdb::Database reader = xitdb::Database::openFile("main.db", opts);
```

Otherwise, opening it could write to the file: an empty file becomes a new database, and so does one whose creation was interrupted. That must not happen while another process is creating the database, or replacing it with `applyReplicated`.

An in-memory database has no file for a second `Database` to open, so it is used from one thread at a time, or shared under a mutex that covers every use. To give another thread its own copy, pass it the bytes: `xitdb::Database::openMemory(bytes)`, with `bytes` copied from `memoryBytes()` on the thread that owns the database.

## More Examples

Every example on this page is run by [test-readme.cpp](test-readme.cpp), so they stay correct.

* [main.cpp](main.cpp) is a tour of the low-level API as one program: nested collections, iteration, cloning, undo, aborting a transaction, sorted indexes with pagination and prefix search, streaming large values, compaction, and in-memory databases. `zig build run`
* [test.cpp](test.cpp) also shows cursor-scoped `freeze`, `runContext` and replication.
* [examples/ledger.cpp](examples/ledger.cpp) is a small complete program: money transfers between accounts, where a transfer that fails leaves no trace and every past balance can still be read. [examples/ledger-api.cpp](examples/ledger-api.cpp) is the same program on the high-level API.
* [snap](../snap), a separate project next to this one, is a complete program built on this API: snapshots of a directory tree, with cheap history and fast diffs.

Building and linking are covered in [README.md](README.md#building).

## Things to Know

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
  rethrown to the caller.
* **Streaming writes:** call `Writer::finish()` before returning from the transaction. An unfinished writer
  aborts the whole transaction with `UnfinishedWriter`, including bytes already flushed to storage.

## If You Know the Zig API

Skip this section if you don't; nothing else depends on it.

The C++ API mirrors the Zig one, so [xitdb's README](https://github.com/xit-vcs/xitdb#readme)
and this page describe the same things. The translation is mechanical:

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

Where it differs:

* **The hash size is fixed at 160 bits.** Zig picks it at compile time (`Database(.file, u160)`), so a C ABI has to pick one.
* **`compact` takes a path** and keeps its offsets map in memory. It overwrites the target rather than returning `error.TargetNotEmpty`.
* **A file database is buffered and locked by default.** `FileOptions` turns either off.
