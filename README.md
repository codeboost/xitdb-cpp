<p align="center">
  xitdb is an immutable database. This is xitdb for C++.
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
* No query engine of any kind. You just write data structures (maps, vectors, lists and sets) that can be nested arbitrarily.
* C++17, header-only on top of one object file. No dependencies besides libc.

xitdb was originally made for the [xit version control system](https://github.com/xit-vcs/xit), but it has a lot of potential for other projects. The combination of being immutable and having an API similar to in-memory data structures is pretty powerful. Consider using it instead of SQLite for your C++ projects: it's simpler, and it creates no impedance mismatch with your program the way SQL databases do. Check out [xitdb.net](https://xitdb.net) and the video [My SQLite killer was a happy accident](https://www.youtube.com/watch?v=YRUF-EaTFFM).

The database itself is written in [Zig](https://github.com/xit-vcs/xitdb). These bindings compile it into an object file with a C interface and put a C++17 layer on top. You need Zig installed to build that object, and nothing else: you don't write or read any Zig to use it. See [Building](#building).

In C++ you work with values: maps, vectors, lists and sets, nested as you like, and about thirty functions to read and change them, such as `get`, `assoc` and `update`. All of it is in one header, [xitdb-api.hpp](include/xitdb-api.hpp). The function names and their behavior come from the core library of Clojure, a functional language, but you don't need to know it: each one is explained where it first appears, and [API.md](API.md) is the full guide.

Underneath is a lower-level API, [xitdb.hpp](include/xitdb.hpp), where you work with cursors and typed collections and decide exactly what gets stored where. It mirrors xitdb's own Zig API. [README-LOWLEVEL.md](README-LOWLEVEL.md) is this same page written with it, section for section. The two read and write the same files, so you can compare them side by side, and mix them in one program.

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
* [Building](#building)
* [How It's Put Together](#how-its-put-together)

## Example

In this example, we create a new database, write some data in a transaction, and read the data afterwards.

```cpp
#include "xitdb-api.hpp"
using namespace xitdb::core;   // get, assoc, update, ...
using xitdb::Map;
using xitdb::Vec;

// open the file, creating it if it doesn't exist. this also acquires an
// exclusive lock on it (only needed when writing), which is held until
// `db` is destroyed
xitdb::Store db = xitdb::Store::open("main.db");

// this is how a transaction is executed. we call db.transact with a
// function, which is given the most recent copy of the db to change.
// the function runs before the transaction has completed. if it throws,
// the transaction will not complete, the data added to the file will be
// discarded, and the db will be unaffected.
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
db.transact([](xitdb::Draft moment) {
    assoc(moment, "foo", "foo");
    assoc(moment, "bar", "bar");
    assoc(moment, "fruits", Vec{"apple", "pear", "grape"});
    assoc(moment, "people", Vec{
        Map{{"name", "Alice"}, {"age", 25}},
        Map{{"name", "Bob"}, {"age", 42}},
    });
});

// get the most recent copy of the database, like a moment in time
const xitdb::View moment = db.deref();

// we can read the value of "foo" from the map with get,
// and convert it to a C++ type with as
const std::string foo = get(moment, "foo").as<std::string>();   // "foo"

// to reach into nested data, give get_in a path, or chain []
const std::string apple = get_in(moment, {"fruits", 0}).as<std::string>();   // "apple"
const int64_t age = moment["people"][1]["age"].as<int64_t>();                // 42
```

A few things in there are worth a sentence each:

* A **`Store`** is the database. It holds one value, and every transaction replaces that value with a new one while keeping the old. Each value it has held is called a "moment".
* A **`Draft`** is the new moment while a transaction is building it. The functions that write take a Draft, and you only get one inside a transaction.
* A **`View`** is a read-only handle to a value in the store: a moment, or anything inside one. It is a cursor, not a copy, so nothing is loaded until you ask for it with `as`.
* An **`Edit`** is a [pure change](API.md#pure-collection-functions) to a committed snapshot. For example, `auto next = assoc(moment, "name", "Florin");` leaves the store alone until `db.reset(next);`.
* **`assoc`** ("associate") sets a key. **`get`** reads one, and **`deref`** ("dereference") reads the store's current value.
* `Map{...}` and `Vec{...}` are ordinary in-memory literals. They are a `std::map` and a `std::vector` of values, so you can also build them in a loop.
* A key that isn't there reads as `nil` rather than failing: `get(moment, "baz").is_nil()` is true, and `moment["people"][7]["name"].value_or("nobody")` is `"nobody"`.

Printing a View shows the whole value. The notation is like JSON, without the colons:

```cpp
std::cout << moment << "\n";
// {"bar" "bar", "foo" "foo", "fruits" ["apple" "pear" "grape"],
//  "people" [{"age" 25, "name" "Alice"} {"age" 42, "name" "Bob"}]}   (on one line)
```

## Initializing a Database

There are three kinds of database you can open:

* A **buffered file**, like in the example above, writes to a file while using an in-memory buffer to dramatically improve performance. This is what `Store::open` gives you by default, and is highly recommended for a file-based database.
* An **unbuffered file** uses no buffering when reading and writing data. This is almost never necessary, but it's useful as a benchmark comparison.
* A **memory** database works completely in memory.

```cpp
xitdb::FileOptions opts;
opts.buffered = false;
xitdb::Store unbuffered = xitdb::Store::open("unbuffered.db", opts);

xitdb::Store memory = xitdb::Store::memory();
```

`FileOptions` also controls opening read-only, truncating, whether to `fsync` when a transaction completes, and the file lock.

Since xitdb is an append-only database, the data you are writing is invisible to any reader until the very last step, when a small header at the start of the file is updated to point at it. This is how it supports transactions, despite not having any rollback journal or write-ahead log: if a transaction fails, the data it appended is simply discarded.

A `Store` keeps a reference to each copy of the database (each "moment") in a list at the top of the file, so past copies stay readable and can be reverted to. That is the layout xitdb recommends. If you want something else at the top, such as a single map with no history, use the [low-level API](README-LOWLEVEL.md#initializing-a-database).

To replace the whole value at once instead of changing the current one, use `reset`:

```cpp
memory.reset(Map{{"width", 640}, {"height", 480}});
```

Since xitdb supports in-memory databases, you could use it as an over-the-wire serialization format. Much like "Cap'n Proto", xitdb has no encoding/decoding step: you just give the buffer to xitdb and it can immediately read from it. You can send it over a network and read it with xitdb on the other end.

```cpp
const std::string_view bytes = memory.database().memoryBytes();   // send these...

xitdb::Store received = xitdb::Store::memory(bytes);               // ...and open them
get(received.deref(), "height").as<int>();   // 480
```

## Types

In xitdb there are a variety of immutable data structures that you can nest arbitrarily. Each has a literal type for writing it, and is stored as one of xitdb's own structures:

| Kind | Literal | What it is | Stored as |
| --- | --- | --- | --- |
| map | `Map{{"k", v}, ...}` | Key-value pairs, with string keys | `CountedHashMap` |
| set | `Set{"a", "b"}` | Strings; useful when only checking for membership | `CountedHashSet` |
| vec | `Vec{1, 2, 3}` | A growable array | `ArrayList` |
| list | `List{"a", "b"}` | Like a vec that can also be efficiently sliced, concatenated and inserted into | `LinkedArrayList` |
| sorted-map | `SortedMap{{"k", v}, ...}` | Like a map whose keys are kept in lexicographic order | `SortedMap` |
| sorted-set | `SortedSet{"a", "b"}` | Like a set whose members are kept in lexicographic order | `SortedSet` |

The hash-based data structures and the vec use the hash array mapped trie, invented by Phil Bagwell (originally made immutable and widely available by Rich Hickey in Clojure). The list, sorted-map and sorted-set are based on a B-tree.

"Immutable" here means that changing one of them never overwrites what was there. It writes the part that changed and shares the rest with the previous version, which is what makes keeping every past copy affordable.

There are also scalar types you can store in the above-mentioned data structures. They convert from the C++ types you'd expect:

* a string is a byte array: a string literal, a `std::string` or a `std::string_view`
* a uint is an unsigned 64-bit int: `42u`, or any unsigned integer type
* an int is a signed 64-bit int: `42`, or any signed integer type
* a float is a 64-bit float: `1.5`
* a bool: `true` or `false`
* `nil`, which means "nothing"

You may also want to define custom types. For example, you may want to store a big integer that can't fit in 64 bits. You could just store this as a string, but when reading it there wouldn't be any indication that it should be interpreted as a big integer.

In xitdb, you can optionally store a format tag with a byte array. A format tag is a 2 byte tag that is stored alongside the byte array. Readers can use it to decide how to interpret the byte array. The high-level API doesn't have a type for tagged bytes, but it hands you the low-level cursor for anything it doesn't cover. Here's an example of storing a random 256-bit number with `bi` as the format tag:

```cpp
std::string randomNumber(32, '\0');
std::mt19937_64 prng(12345);
for (char &byte : randomNumber) byte = static_cast<char>(prng());

db.transact([&](xitdb::Draft moment) {
    xitdb::WriteCursor cursor = moment["random-number"].write_cursor();
    cursor.write(xitdb::Bytes{randomNumber, xitdb::FormatTag{'b', 'i'}});
});
```

Then, you can read it like this:

```cpp
const xitdb::View moment = db.deref();
const xitdb::BytesObject number = get(moment, "random-number").cursor()->readBytesObject();
// number.value is the 32 bytes, and number.formatTag is FormatTag{'b', 'i'}
```

Read without looking at the tag, it is a string: `get(moment, "random-number").as<std::string>()`.

There are many types you may want to store this way. Maybe an ISO-8601 date like `2026-01-01T18:55:48Z` could be stored with `dt` as the format tag. It's also great for storing custom structs. Just define the struct, serialize it as a byte array using whatever mechanism you wish, and store it with a format tag. Keep in mind that format tags can be *any* 2 bytes, so there are 65536 possible format tags.

## Cloning and Undoing

A powerful feature of immutable data is fast cloning. Any data structure can be instantly cloned and changed without affecting the original. Starting with the example code above, we can make a new transaction that creates a "food" list based on the existing "fruits" list:

```cpp
db.transact([](xitdb::Draft moment) {
    // create a new key called "food" whose initial value is
    // the "fruits" list
    assoc(moment, "food", moment["fruits"]);

    into(moment["food"], Vec{"eggs", "rice", "fish"});
});

const xitdb::View moment = db.deref();

// the food list includes the fruits
count(moment["food"]);   // 6

// ...but the fruits list hasn't been changed
count(moment["fruits"]);   // 3
```

Writing something that is already in the store to a second place doesn't copy it. Both keys refer to the same stored data, and that is safe because the data can't change: adding to "food" writes the part of it that is new, and leaves "fruits" as it was. (`into` adds every item of one collection to another. `conj` adds one.)

Before we continue, let's save the latest history index, so we can revert back to this moment of the database later:

```cpp
const uint64_t historyIndex = db.count() - 1;
```

With the low-level API there's one catch you'll run into when cloning: data that was created in the same transaction is still mutable, so a clone of it shares its changes unless you "freeze" it first. Here that is done for you, so cloning something you just made works like cloning anything else:

```cpp
db.transact([](xitdb::Draft moment) {
    assoc(moment, "big-cities", Vec{"New York, NY", "Los Angeles, CA"});

    // create a new key called "cities" whose initial value is
    // the "big-cities" list, which was made in this same transaction
    assoc(moment, "cities", moment["big-cities"]);

    conj(moment["cities"], "Charleston, SC");
    conj(moment["cities"], "Louisville, KY");
});

const xitdb::View moment = db.deref();

// the cities list contains all four
count(moment["cities"]);   // 4

// and big-cities only contains the original two
count(moment["big-cities"]);   // 2
```

To undo, make an older moment the current one. Here we use the `historyIndex` we saved before to revert back to the older database moment:

```cpp
const xitdb::View withCities = db.deref();   // keep a handle to where we are now

db.reset(db.deref_at(historyIndex));
contains(db.deref(), "cities");   // false
```

Nothing is copied by that, however large the database is: the new moment *is* the old one. And since no moment is ever lost, undoing can itself be undone:

```cpp
db.reset(withCities);
count(db.deref()["cities"]);   // 4
```

## Sorting and Paginating

The hash-based structures are great for looking data up by key, but they store their contents in hash order, which is meaningless to a human. Real apps need to show data in a sensible order (such as users listed alphabetically) one page at a time. Relational databases like SQLite have this built-in: you declare a `CREATE INDEX`, write `ORDER BY username LIMIT 20 OFFSET 40`, and the query planner maintains the index for you.

In xitdb there are no built-in indexes, so you build and maintain them yourself. That's a little more code, but the index is just another data structure: a `SortedMap` whose keys sort the way you want. You keep it in sync by writing to it in the same transaction that writes the primary data.

Why a `SortedMap` and not a `Vec`? A `Vec` keeps things in insertion order, which is only useful when the order you want *is* the order you wrote them in. The moment you want a different order (alphabetical, by score, by anything that isn't "when it arrived") you need a structure that stays sorted by a key. A `SortedMap` does, and it can seek straight to the first key greater than or equal to a given value, which is what makes type-ahead search possible.

Let's model a user directory: a collection of users we look up by id, plus a secondary index that lists them alphabetically by username. The primary store is a `Map` from user id to the user's fields (like a row keyed by its primary key). The secondary index is a `SortedMap` keyed by username, whose value is the user id to look up.

A `SortedMap` orders its keys lexicographically by their raw bytes. For ASCII usernames that's just alphabetical order, and since usernames are unique, every key is already distinct, so the key is simply the username itself. For a sort key that *isn't* unique, like a score, you'd append the id to keep keys distinct. See the note at the end.

Now we write some users. Note they're inserted in arbitrary order; the index sorts them, so insertion order doesn't matter. On each insert we write the user into the primary map and add an entry to the secondary index (keeping both in sync is your job, not the database's):

```cpp
using xitdb::SortedMap;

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

db.transact([&](xitdb::Draft moment) {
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
```

`assoc_in` is `assoc` along a path of keys. Levels that don't exist yet are created as maps, which is how `"id->user"` came to be. The index had to be created explicitly, because it is a different kind of collection.

To display a page, we walk the `SortedMap` instead of the `Map`. A web app would take a `pageSize` and an `after` offset from the request (something like `/users?after=20`), so this is the xitdb equivalent of `ORDER BY username LIMIT pageSize OFFSET after`:

```cpp
const xitdb::View moment = db.deref();
const xitdb::View idToUser = moment["id->user"];
const xitdb::View usernameToId = moment["username->id"];

// a web request would supply these; here we just grab the first page
const uint64_t pageSize = 2;
const uint64_t after = 0;

// seek straight to the start of the page, then walk forward one entry at a
// time. because SortedMap is a count-augmented B+tree, entries finds rank
// `after` in O(log n) without scanning the entries it skips, so jumping to
// page 500 is just as cheap as page 1.
uint64_t i = 0;
for (const auto &[username, id] : entries(usernameToId, after)) {
    if (i++ == pageSize) break;

    // the index entry's value is the user id; use it to read the
    // full user out of the primary map
    const std::string name = get_in(idToUser, {id.as<std::string>(), "name"}).as<std::string>();

    // a real app would render this into the page's HTML
    std::cout << name << "\n";   // "Alice Jones", then "Bob Lee"
}
```

Pagination by index is only half of what the ordering buys us. Because the index is sorted by username, we can also seek straight to a *key* (the first username greater than or equal to a prefix) and walk forward only as far as the prefix matches. That's a type-ahead search (think @-mention autocomplete), and it's the thing a `Vec` can't do: with no sorted index, there's nothing to seek into. We give `entries` a key to start from instead of a rank:

```cpp
// the user typed "da" into an @-mention box; find everyone whose username
// starts with it. entries seeks to the first key >= "da" in O(log n),
// then we walk forward until a username no longer starts with the prefix.
const std::string prefix = "da";
for (const auto &[username, id] : entries(usernameToId, prefix)) {
    // stop once we've walked past the prefix
    if (username.compare(0, prefix.size(), prefix) != 0) break;

    // a real app would offer this as a suggestion (here: "dan", then "dave")
    std::cout << username << "\n";
}
```

This works for any ordering you need: sort by a username with a string key like we did here, by score with a big-endian integer key (encode numbers big-endian so their byte order matches numeric order), or build several `SortedMap` indexes over the same primary `Map` to offer the data in different orders. When a sort key isn't unique (many users could share a score), append the id to keep every key distinct:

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

When reading and writing large byte arrays, you probably don't want to have all of their contents in memory at once. A string in the high-level API is read and written whole, so for this you take the low-level cursor at the place you want, and get a writer from it:

```cpp
db.transact([](xitdb::Draft moment) {
    xitdb::WriteCursor longTextCursor = moment["long-text"].write_cursor();
    xitdb::Writer writer = longTextCursor.writer();
    for (int i = 0; i < 50; i++) writer.write("hello, world!\n");
    writer.finish(); // remember to call this!
});
```

If you need to set a format tag for the byte array, pass it to `finish`. A writer that is never finished aborts its transaction.

To read a byte array incrementally, get a reader from a View's cursor:

```cpp
const xitdb::View moment = db.deref();

xitdb::Reader reader = get(moment, "long-text").cursor()->reader();
char buffer[1024];
size_t lines = 0;
while (const size_t n = reader.read(buffer, sizeof buffer)) {
    lines += static_cast<size_t>(std::count(buffer, buffer + n, '\n'));
}
// lines is 50
```

What was written this way is an ordinary string to everything else: `count(moment["long-text"])` is its length in bytes, 700.

## Iterators

All data structures support iteration, with a range-for. Here's an example of iterating over a `Vec` and printing all of the keys and values of each `Map` contained in it:

```cpp
for (xitdb::View person : db.deref()["people"]) {
    for (const auto &[key, val] : entries(person)) {
        switch (val.kind()) {
        case xitdb::Kind::String:
            std::cout << key << ": " << val.as<std::string>() << "\n";
            break;
        case xitdb::Kind::Int:
            std::cout << key << ": " << val.as<int64_t>() << "\n";
            break;
        case xitdb::Kind::Float:
            std::cout << key << ": " << val.as<double>() << "\n";
            break;
        default:
            std::cout << key << ": " << val << "\n";   // printing works for any value
        }
    }
}
```

The above code iterates over `people`, which is a `Vec`, and for each person (which is a `Map`), it iterates over each of its key-value pairs. `kind` says what a value is.

Iterating a `Vec`, `List`, `Set` or `SortedSet` gives its items. For a `Map` or `SortedMap`, `entries` gives its key-value pairs, and `keys` and `vals` give one side each. A `SortedMap` and a `SortedSet` iterate in key order; a `Map` and a `Set` in no particular order.

`seq` starts part way: `seq(vec, 1)` begins at index 1, and on a `SortedSet` it takes either a rank or a key. `entries(sortedMap, from)` does the same for a `SortedMap`. This is especially useful for pagination: you can seek straight to the start of a page and walk forward only as far as you need. See the [Sorting and Paginating](#sorting-and-paginating) section for an example.

## Hashing

Hashing is never done by xitdb itself: its hash maps and sets are keyed by a hash that the caller supplies. The high-level API is that caller, so you never see one. Map keys and set members are strings, and it hashes them with SHA-1.

That choice is recorded in the database's header: the size of the hash, and four bytes for the name of the algorithm. You can read both:

```cpp
const xitdb::Header header = db.database().header();
// header.hashId is {'s', 'h', 'a', '1'}, and header.hashSize is 20
```

It is also what makes the two APIs agree. A map's entry for the key `"foo"` is stored under `xitdb::sha1("foo")`, which is where code written with the low-level API would put it and look for it. If you want a different hash function, or keys that aren't strings, use the [low-level API](README-LOWLEVEL.md#hashing).

## Compaction

Normally, an immutable database grows forever, because old data is never deleted. To reclaim disk space and clear the history, xitdb supports compaction. This involves completely rebuilding the database file to only contain the data accessible from the latest copy (i.e., "moment") of the database.

```cpp
xitdb::Store compactDb = db.compact("compact.db");

// read from the new compacted db
compactDb.count();   // 1
```

This compacted database will be in a separate file. If you want to delete the original database and replace it with this one, you'll need to do that yourself. `compact` refuses to write over a file that already exists. (It checks just before it starts, so don't rely on that if another process might be creating the same file at that moment.)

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

It's important to realize that the store's history isn't the only place you can keep history. It's the only one compaction discards, so you are free to track history of specific things within your moment. The `people` vec can contain vecs tracking the history of changes for each person individually.

Additionally, you can have a "global" internal history vec (`versions` below), where each item is a list of integers that are indexes into each person's history. Here is what the moment looks like after Bob turns 43:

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

Compaction can't follow an integer, so `people` is the only way to reach Alice's data. To evict her, you just clear her slot with `assoc(moment["people"], aliceId, nil)`, compact the database, then delete the original. Every past version of Bob will still be there, but you'll need to handle the integers that no longer lead anywhere when reading a version.

## Replication

Since xitdb files are append-only, it is absurdly easy to replicate them: just copy the bytes that the destination doesn't have yet! Other databases like SQLite require complex external tools to replicate. In xitdb, once a transaction is committed, its bytes never change, except for a small header that points at the latest commit. That makes it easy to keep a copy of a database (a "replica") up to date, whether it's another file on the same machine or on another machine across a network.

Replication works on bytes, not values, so it belongs to the `Database` underneath a `Store`, which `database()` gives you. A sync takes four steps:

```cpp
xitdb::Database &source = db.database();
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

// the replica now has every moment the source has
replicaStore.count() == db.count();   // true
```

Over a network, the replica sends its `ReplicaState` (two integers: its committed size and a checksum of its latest commit), and the source replies with `start`, the length, and then the bytes. Both `readCommitted` and `applyReplicated` also take a function instead of a string, so the bytes can be streamed directly over the connection without buffering them in memory. [README-LOWLEVEL.md](README-LOWLEVEL.md#replication) shows that form.

A replica can start out as any new database. Each database has a random file ID, so the first sync sees that the replica isn't a copy of the source and sends the entire source file, replacing the replica. The same happens if the replica can no longer be extended, such as when the source is replaced by a compacted copy (which is a new file) or restored from an older backup: `replicationStart` returns 0, and the replica is replaced with a full copy.

If a sync is interrupted, such as by a dropped connection, the replica stays at its last commit, and the next sync discards whatever was partially written. The exception is when `start` is 0: the replica is truncated before the copy begins, so an interrupted copy leaves it unusable until the next sync succeeds. If that matters to you, check whether `start` is 0, and if so, write the copy to a new file and only replace the old replica after `applyReplicated` succeeds.

Only change a replica with `applyReplicated`. If you write to it directly, it no longer matches the source, and the next sync will replace it. A full replacement (a `start` of 0) also invalidates any Views you were holding of the replica.

## Thread Safety

It is possible to read a database from multiple threads without locks, even while writes are happening. This is a big benefit of immutable databases. However, each thread needs to use its own `Store` instance, and the Views it gets from it. A single `Store` must not be used from two threads at once, even if both only read. Also, keep in mind that writes still need to come from one thread at a time, which is why a `Store` opened for writing holds an exclusive file lock.

When a thread or process only reads, open its file in read-only mode:

```cpp
xitdb::FileOptions opts;
opts.readOnly = true;
xitdb::Store reader = xitdb::Store::open("main.db", opts);
```

Otherwise, opening it could write to the file: an empty file becomes a new database, and so does one whose creation was interrupted. That must not happen while another process is creating the database, or replacing it with `applyReplicated`.

An in-memory database has no file for a second `Store` to open, so it is used from one thread at a time. To share its data, give other threads a `Value` (from `materialize`), a copy of the store, or the store itself under a mutex. [API.md](API.md#threads) shows each of these.

## More Examples

Every example on this page is run by [test-readme.cpp](test-readme.cpp), so they stay correct.

* [API.md](API.md) is the guide to this API: every function, how nil and errors behave, lists and sets, and how to use an in-memory store to write C++ in a functional style.
* [xitdb-api.hpp](include/xitdb-api.hpp) is the reference. Each declaration is documented where it is declared.
* [README-LOWLEVEL.md](README-LOWLEVEL.md) is this page with the low-level API.

Small programs in [examples](examples). Each one runs on its own and prints what it does.

| | |
| --- | --- |
| [ledger-api](examples/ledger-api.cpp) | Money transfers between accounts. A transfer that fails leaves no trace, and every past balance can still be read: the history is the audit log. `zig build ledger-api` |
| [ledger](examples/ledger.cpp) | The same program on the low-level API, printing the same thing (both are checked against [ledger.expected.txt](examples/ledger.expected.txt)). `zig build ledger` |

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
zig build test   # run the tests in test.cpp, test-api.cpp and test-readme.cpp, and the examples
```

That compiles the C++ with the clang that is bundled with Zig. To use your own toolchain
instead, there's a CMake build that only uses Zig for the Zig part:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build && (cd build && ctest)
```

To use xitdb from your own CMake project, `add_subdirectory()` this directory and link
against the `xitdb` target.

For any other build system, `zig build install-obj -Doptimize=ReleaseFast` writes
`zig-out/lib/xitdb.o`. Add that object and the `include` directory to your build; it has no
dependencies besides libc. (There's also a `zig-out/lib/libxitdb.a`, but Apple's linker
rejects the archives Zig creates, so prefer the object unless you link with Zig.)

## How It's Put Together

| File | |
| --- | --- |
| [src/capi.zig](src/capi.zig) | The only Zig code. Exports xitdb's low level API (cursors and paths) with a C ABI. |
| [include/xitdb.h](include/xitdb.h) | The C declarations for it. Usable from plain C. |
| [include/xitdb.hpp](include/xitdb.hpp) | Header-only C++ layer: RAII, exceptions, `std::optional`, and the collection types. See [README-LOWLEVEL.md](README-LOWLEVEL.md). |
| [include/xitdb-api.hpp](include/xitdb-api.hpp) | Header-only high-level API on top of xitdb.hpp, which this page uses. See also [API.md](API.md). |

In xitdb, `HashMap`, `ArrayList` and friends are thin wrappers over two functions, `readPath`
and `writePath`, which follow a list of steps ("get this key", "append", "write this
value") from a cursor. The C ABI exposes exactly that, and `xitdb.hpp` rebuilds the
collections on top the same way xitdb itself does. The result is a small ABI (about 40
functions) that still covers the whole library.
