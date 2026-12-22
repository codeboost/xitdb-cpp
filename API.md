# The high-level API

`xitdb-api.hpp` is an embedded database of immutable data structures for C++17. You store
maps, vectors, lists and sets, nested however you like, and read and change them with a
small set of functions. It runs inside your program, on a file or purely in memory.

Two things set it apart from a key-value store or a JSON document on disk:

- **Values are never changed in place.** A change produces a new version of the data, and
  the previous version is still there, unchanged, for as long as you want it. Every version
  the database ever held can be read.
- **A new version costs only what changed.** It shares everything else with the version
  before it. Changing one line of a 10,000-line document writes under 2 KB, not another copy
  of its 640 KB.

Data structures that work this way are called *persistent*. They are what functional
languages are built on, and the functions here take their names and behavior from the core
library of one of them, Clojure. You don't need to know Clojure to use this: every function
is explained below, and there are about thirty of them.

```cpp
#include "xitdb-api.hpp"
using namespace xitdb::core;   // get, assoc, update, ...
using xitdb::Map;

xitdb::Store db = xitdb::Store::memory();   // or Store::open("main.db")

db.reset(Map{{"alice", 100}, {"bob", 50}});

db.transact([](xitdb::Draft m) {
    update(m, "alice", [](int64_t n) { return n - 30; });
    update(m, "bob", [](int64_t n) { return n + 30; });
});

get(db.deref(), "alice").as<int64_t>();       // 70
get(db.deref_at(0), "alice").as<int64_t>();   // 100: the first version is still there
```

What that buys you:

- **Transactions.** The two updates above happen together or not at all. If the function
  throws, nothing changes.
- **History.** `db.deref_at(0)` is the data as it was after the first write. Undo, audit logs
  and "what did this look like last week" are reads, not features you have to build.
- **Snapshots that stay put.** A value you have read can't change under you, whatever is
  written afterward, so there is nothing to lock and nothing to copy defensively.
- **A functional style, if you want one.** With an in-memory store, this is a set of
  immutable data structures for ordinary program state. See
  [Functional programming in C++](#functional-programming-in-c).

This header sits on top of [xitdb.hpp](include/xitdb.hpp), the low-level bindings, which
stay available for anything it doesn't cover. The reference is the comments in
[xitdb-api.hpp](include/xitdb-api.hpp); this page is the guide. For a shorter tour by
example (indexes and pagination, large values, compaction, replication), see
[README.md](README.md).

- [How it works](#how-it-works)
- [The five types](#the-five-types)
- [The vocabulary](#the-vocabulary)
- [Values](#values)
- [Reading](#reading)
- [Writing](#writing)
- [History and undo](#history-and-undo)
- [Sharing data](#sharing-data)
- [Functional programming in C++](#functional-programming-in-c)
- [Lists](#lists)
- [Sets](#sets)
- [Sorted maps and sets](#sorted-maps-and-sets)
- [Threads](#threads)
- [Errors](#errors)
- [Using the low-level API alongside](#using-the-low-level-api-alongside)
- [Storage layout](#storage-layout)
- [Function reference](#function-reference)
- [If you know Clojure](#if-you-know-clojure)
- [Not covered yet](#not-covered-yet)

## How it works

A store holds **one value**. Usually that value is a map with everything else nested inside
it, the way a JSON document has one root object.

You don't modify that value. You run a **transaction**, which takes the current value and
produces the next one. The store then points at the new value, and keeps the old one. Each
value the store has held is called a **moment**, and they are numbered from 0.

```
moment 0          moment 1          moment 2
{"alice" 100,     {"alice" 70,      {"alice" 70,
 "bob"   50}       "bob"   80}       "bob"   80,
                                     "carol" 10}
```

That sounds expensive, and it would be if each moment were a full copy. It isn't. Maps,
vectors and the rest are stored as trees, and a new moment is a new root that points at the
old tree's branches wherever nothing changed. Only the path from the root to the change is
written again. This is called *structural sharing*, and it is why the numbers stay small:

| On a list of 10,000 lines (640 KB) | Bytes written |
| --- | --- |
| Change one line | about 1,600 |
| Insert a line in the middle | about 1,700 |
| Store the whole list under a second key | about 500 |
| Undo, back to the first moment | about 200 |

Because old data is never overwritten, anything you have read stays exactly as it was. And
because a new moment only becomes visible when its transaction finishes, a reader never sees
half of a change.

On disk, a store is a single file that only ever grows at its end. In memory, it is the same
structure in a buffer.

## The five types

| Type | What it is |
| --- | --- |
| `Store` | The database. It has one current value, which a transaction replaces as a whole. Every moment stays readable. |
| `View` | A read-only handle to a value in the store: a moment, or anything inside one. It is a cursor, not a copy, and what it shows never changes. |
| `Edit` | An immutable set of edits to a committed snapshot, held in memory. |
| `Draft` | A writable handle to the value being built inside a transaction. |
| `Value` | An ordinary in-memory value, for writing literals (`Map{...}`, `Vec{...}`) and for holding what `materialize` reads out. |

The split between `View` and `Draft` is checked by the compiler. The functions that write
take a `Draft`, and you can only get one inside a transaction, so there is no way to change
data by accident from code that was only meant to read it.

## The vocabulary

The functions are short verbs, most of them borrowed from Clojure. A few are abbreviations
that aren't obvious if you haven't met them:

| Name | Read it as | What it does |
| --- | --- | --- |
| `assoc` | associate | Sets a key in a map, or an item in a vector. |
| `dissoc` | dissociate | Removes a key from a map. |
| `conj` | conjoin | Adds an item: appends to a vector or list, inserts into a set. |
| `disj` | disjoin | Removes a member from a set. |
| `update` | | Changes a value by applying a function to it. |
| `assoc_in`, `get_in`, `update_in` | | The same as `assoc`, `get` and `update`, but following a path of keys into nested data. |
| `deref` | dereference | Reads the store's current value. |
| `swap` | | Replaces the store's value with the result of a function. (Not `std::swap`.) |
| `reset` | | Replaces the store's value with one you supply. |
| `nil` | | The value that means "nothing", like `null` in JSON. |
| `materialize` | | Reads a value out of the store into memory, as a `Value`. |

The [function reference](#function-reference) lists all of them.

They live in `xitdb::core`. Bring them in with `using namespace xitdb::core;`, or qualify
them as `xitdb::assoc(...)`: both work. Don't combine that using-directive with
`using namespace std;`, since `get`, `count`, `merge` and a few others are names in both.

Each one is a function object rather than a function. The difference only matters when you
pass one as an argument, which is exactly what it is for: `db.swap(assoc, "k", 1)`,
`update(m, "tags", conj, "new")`.

## Values

A `Value` is nil, a scalar, or a collection of Values. Scalars convert implicitly, and each
kind of collection has a literal type:

```cpp
using namespace xitdb;   // Map, Vec, List, Set, SortedMap, SortedSet, nil

Value user = Map{
    {"name", "Alice"},
    {"age", 30},
    {"admin", true},
    {"score", 4.5},
    {"manager", nil},
    {"emails", Vec{"alice@example.com", "a@example.org"}},
    {"tags", Set{"staff", "beta"}},
    {"address", Map{{"city", "Paris"}, {"zip", "75001"}}},
};
```

| Kind | Literal | Notes |
| --- | --- | --- |
| nil | `nil` | Nothing. What a missing key reads as; can also be stored. |
| bool | `true`, `false` | |
| int | `42`, `int64_t{-1}` | Any signed integer type, except the character types (`char`, `int8_t`). |
| uint | `42u`, `uint64_t{1}` | Any unsigned integer type, except the character types (`uint8_t`). |
| float | `1.5` | A double. |
| string | `"text"`, `std::string` | A byte string; it doesn't have to be UTF-8. |
| vec | `Vec{1, 2, 3}` | Indexed. Grows at the end. |
| list | `List{"a", "b"}` | Indexed, with cheap insert, remove, slice and concat. |
| map | `Map{{"k", v}, ...}` | String keys, in no particular order. |
| set | `Set{"a", "b"}` | String members, in no particular order. |
| sorted-map | `SortedMap{{"k", v}, ...}` | String keys, kept in byte order. |
| sorted-set | `SortedSet{"a", "b"}` | String members, kept in byte order. |

The literal types are the standard containers (`Vec` and `List` are a `std::vector<Value>`,
`Map` and `SortedMap` a `std::map<std::string, Value>`, `Set` and `SortedSet` a
`std::set<std::string>`), so you can build them in a loop and use the whole `std` interface:

```cpp
Vec lines;
for (int i = 0; i < 10000; i++) lines.push_back("line " + std::to_string(i));
db.reset(Map{{"lines", std::move(lines)}});
```

Three things about braces and literals:

- `Vec{other_vec}` is a vector holding one vector, not a copy of it. To copy, write
  `Vec copy = other_vec;`.
- `{}` on its own is ambiguous where a value is expected. Write `nil`, `Map{}` or `Vec{}`.
- A string literal stops at its first NUL, as usual. For bytes with a NUL in them, pass a
  `std::string` or a `std::string_view` with its length.

Values print in EDN, a notation much like JSON that also tells the kinds of collection
apart: a vector is `[1 2 3]`, a list is `(1 2 3)`, a set is `#{"a" "b"}`, and a map's entries
are written without colons.

```cpp
std::cout << user << "\n";
// {"address" {"city" "Paris", "zip" "75001"}, "admin" true, "age" 30,
//  "emails" ["alice@example.com" "a@example.org"], "manager" nil, "name" "Alice",
//  "score" 4.5, "tags" #{"beta" "staff"}}   (on one line)
```

Map keys and set members print in byte order.

Equality compares contents, not containers: `Value(5) == Value(5u)`, a `Vec` equals a `List`
with the same items, and a `Map` equals a `SortedMap` with the same entries. An integer never
equals a float.

## Reading

`db.deref()` is the current value, as a `View`. A View is a cursor into the store, not a
copy: getting one loads none of the value, however large it is. You then ask for the parts
you want. The examples here read the `user` from above:

```cpp
db.reset(user);

xitdb::View moment = db.deref();              // also: *db

get(moment, "name");                          // a View of the string
get_in(moment, {"address", "city"});          // follow a path
moment["emails"][0];                          // operator[] is get, and chains

std::string name = get(moment, "name").as<std::string>();
int64_t age = moment["age"].as<int64_t>();
```

### nil instead of failure

A missing key reads as nil, and so does any lookup on nil. A chain through data that isn't
there ends in nil rather than crashing:

```cpp
moment["no"]["such"]["path"].is_nil();              // true
moment["nickname"].value_or("none");                // "none"
moment["logins"].value_or<int64_t>(0);              // 0
moment["nickname"].as<std::optional<std::string>>(); // nullopt
```

`contains` tells a missing key from one whose value is nil:

```cpp
get(moment, "manager").is_nil();   // true
contains(moment, "manager");       // true: it's there, and it's nil
contains(moment, "nickname");      // false
```

### Converting scalars

`as<T>()` converts a scalar and throws `TypeError` if it is the wrong kind:

| `T` | Accepts |
| --- | --- |
| `bool` | bool |
| any integer type | int or uint, if the number fits the type |
| `double`, `float` | float, int or uint |
| `std::string` | string |
| `std::optional<T>` | nil (as `nullopt`), or whatever `T` accepts |
| `xitdb::Value` | anything; reads it all into memory |

`try_as<T>()` returns `nullopt` instead of throwing. `value_or(fallback)` gives the fallback
for nil, and still throws for a value of the wrong kind: it covers absence, not mistakes.

`kind()` says what a value is without reading it:

```cpp
if (moment["emails"].kind() == xitdb::Kind::Vec) ...
```

### Collections

```cpp
count(moment["emails"]);            // 2
empty(moment["tags"]);              // false
contains(moment["tags"], "staff");  // true
first(moment["emails"]);            // "alice@example.com"
last(moment["emails"]);
nth(moment["emails"], 1);           // like get, but throws std::out_of_range
get(moment["emails"], -1);          // negative indexes count from the end

for (xitdb::View email : moment["emails"]) std::cout << email.as<std::string>() << "\n";

for (const auto &[key, val] : entries(moment)) std::cout << key << " = " << val << "\n";

keys(moment);                       // std::vector<std::string>
for (xitdb::View v : vals(moment)) ...

for (xitdb::View email : seq(moment["emails"], 1)) ...   // start part way
```

Iteration is lazy and single pass: it reads items as it reaches them. It is made for
range-for; the `<algorithm>` functions that take an iterator pair don't apply.

`get`, `get_in`, `contains`, `count` and `empty` also work on a `Value`. The rest are for
Views and Drafts; a Value's collections are standard containers, so use those directly
(`value.vec()`, `value.map()`).

### materialize

`materialize` reads a whole value into memory, as a `Value`:

```cpp
xitdb::Value user = materialize(moment);
std::cout << moment << "\n";        // printing a View materializes it
moment["age"] == 30;                // so does comparing one with a Value
```

## Writing

All writing happens in a transaction, which makes a new moment out of the current one.

```cpp
db.transact([&](xitdb::Draft m) {
    assoc(m, "name", "Alice");
    assoc_in(m, {"address", "city"}, "Lyon");
    update(m, "age", inc);
    update(m, "tags", conj, "admin");
    dissoc(m, "manager");
});
```

`m` is a `Draft` of the new moment. It starts out as the current value, which costs nothing:
the two share all their data, and only what you change gets written. Nothing is visible to
readers until the function returns. If it throws, nothing is committed and the exception
continues to your caller:

```cpp
db.transact([&](xitdb::Draft m) {
    update(m, to, [&](uint64_t balance) { return balance + cents; });
    const uint64_t available = get(m, from).as<uint64_t>();
    if (available < cents) throw std::runtime_error("insufficient funds");   // the credit is undone too
    assoc(m, from, available - cents);
});
```

For a single change there are two shorter forms:

```cpp
db.swap(assoc_in, Path{"address", "city"}, "Lyon");   // calls assoc_in(draft, path, "Lyon")
db.swap(update, "age", inc);
db.reset(Map{{"name", "Bob"}});                       // replace the whole value
```

`swap` runs a transaction that calls the function you give it, with the Draft first and your
other arguments after it. Since it passes those arguments along, a path needs to be spelled
`Path{...}` there. Called directly, braces are enough:
`assoc_in(m, {"address", "city"}, "Lyon")`.

All three return the new current value, as a View.

The function given to `transact` or `swap` normally returns nothing, and the Draft as it left
it becomes the new moment. Returning a Draft means the same, so `return assoc(m, "k", 1);` is
fine. Returning anything else (a Value, or a View) replaces the moment with that:

```cpp
db.swap([](xitdb::Draft) { return Map{{"fresh", "start"}}; });
```

### assoc, and what nil becomes

`assoc` sets a key. Writing into something that isn't there creates it:

```cpp
db.transact([](xitdb::Draft m) {            // on a new, empty database
    assoc(m, "name", "Alice");              // nil becomes a Map
    assoc_in(m, {"a", "b", "c"}, 1);        // missing levels become Maps
    conj(m["log"], "started");              // nil becomes a Vec
});
// {"a" {"b" {"c" 1}}, "log" ["started"], "name" "Alice"}
```

For any other kind of collection, write an empty one first:

```cpp
assoc(m, "lines", List{});
assoc(m, "by-date", SortedMap{});
assoc(m, "tags", Set{});
```

On a `Vec` or `List`, `assoc` replaces the item at an index, and an index equal to the count
appends. An index never creates a collection: `assoc` with an index on nil throws `TypeError`.

Writing a collection always replaces what was there. `assoc(m, "address", Map{{"zip", "1"}})`
leaves an address with one key; to add to what's there, use `merge` or `assoc_in`.

### update

`update` changes a value by applying a function to it. What the function receives depends on
what it accepts.

A function that takes a `Draft` gets the Draft for that key and changes it in place. Every
write function here is one, so they compose, with extra arguments passed along:

```cpp
update(m, "tags", conj, "admin");
update(m, "users", dissoc, "bob");
update_in(m, {"users", "alice", "emails"}, conj, "new@example.com");
update(m, "lines", [](xitdb::Draft lines) {
    conj(lines, "one more");
    remove_at(lines, 0);
});
```

Any other function gets the current value, converted to the type of its parameter, and what
it returns is written back:

```cpp
update(m, "age", [](int64_t n) { return n + 1; });
update(m, "name", [](std::string s) { return s + "!"; });
update(m, "total", [](xitdb::View v) { return v.as<double>() * 2; });
```

This form needs a function whose parameter has one type: a lambda, a function pointer, or an
object with a single `operator()`. A generic lambda (`[](auto x)`) accepts a Draft, so it is
called the first way.

Take a `std::optional` to give a missing value a default:

```cpp
update(m, "hits", [](std::optional<int64_t> n) { return n.value_or(0) + 1; });
```

`inc` and `dec` add and subtract one, for the common case: `update(m, "age", inc)`.

### Drafts are locations

`m["tags"]` on a Draft is a Draft for that location: you can read it and write to it, even
if nothing is there yet.

```cpp
xitdb::Draft tags = m["tags"];
conj(tags, "a");
conj(tags, "b");
count(tags);          // 2: a Draft reads what the transaction has written so far
```

Every write function returns the Draft it was given, so calls nest:
`conj(conj(m["log"], "a"), "b")`.

A Draft is a path into the moment, followed afresh each time you use it. A negative index
therefore means "from the end" as of that use:

```cpp
xitdb::Draft tail = m["log"][-1];
conj(m["log"], "newest");
tail.as<std::string>();     // "newest": the last item now
```

`get`, `get_in` and `[]` on a Draft give a Draft. The other read functions (`nth`, `first`,
`last`, iteration, `vals`) give Views. A location inside a set can be read but not written;
change a set with `conj` and `disj`.

A Draft is only good inside its transaction: using one afterward throws `UsageError`, and so
does using a View that came from one.

One thing about Drafts is not immutable. While a transaction runs, the new moment is being
built, and writes to it update it in place rather than making yet another version each time.
Nobody outside the transaction can see that, so it is safe, and it is much faster. It only
shows if you hold on to a `View` obtained from a Draft and then keep writing: that View may
change. Views of committed data, which is every View you get from the Store, never change.

## History and undo

Each transaction adds a moment, and all of them stay readable.

```cpp
db.count();          // how many moments there are
db.deref_at(0);      // the first
db.deref_at(-1);     // the latest, same as db.deref()
db.deref_at(-2);     // the one before

for (xitdb::View moment : db.history()) std::cout << get(moment, "alice") << "\n";
```

"What was alice's balance after each transaction?" is a loop, not a schema with temporal
columns.

To undo, make an older moment the current one. Nothing is copied, whatever its size; the new
moment is the old data:

```cpp
db.reset(db.deref_at(-2));
identical(db.deref(), db.deref_at(-3));   // true: the very same data, not a copy
```

The history itself is never rewritten: the undo is one more moment. To drop the history and
reclaim the space, `db.compact("smaller.db")` writes the current value alone to a new file
and returns a Store for it. It refuses to overwrite a file that already exists. (That check
is made just before compacting and isn't atomic: a file another process creates at that path
in between would be overwritten.)

## Sharing data

A View of the same Store can be written anywhere, and it is shared rather than copied. A
ten-thousand-line document saved under a second key costs a few hundred bytes:

```cpp
db.transact([&](xitdb::Draft m) {
    assoc(m, "draft", get(db.deref(), "published"));   // shared with the committed value
    conj(m["draft"], "one more line");                 // changes only "draft"
});
```

The two keys now refer to the same stored data, and that is safe precisely because the data
can't change: the `conj` on the next line writes a new version for `"draft"` and leaves
`"published"` as it was.

The same works for something made earlier in the same transaction:

```cpp
db.transact([](xitdb::Draft m) {
    assoc(m, "fruits", Vec{"apple", "pear"});
    assoc(m, "food", m["fruits"]);         // shared
    conj(m["food"], "rice");               // changes only "food"
});
// {"food" ["apple" "pear" "rice"], "fruits" ["apple" "pear"]}
```

(With the low-level API that second case needs an explicit `freeze`, or the change shows up
in both. Here it is done for you whenever data made in the current transaction is written to
a second place.)

What gets written is always the source as it was when the function was called. So
`assoc(m, "backup", m)` stores the map as it was, without a `"backup"` key, and
`into(v, v)` doubles a vector.

A View from a different Store can't be shared, since it refers to another file. Writing one
throws `UsageError`; copy it across with `materialize`:

```cpp
other.reset(materialize(db.deref()));
```

## Functional programming in C++

### Pure collection functions

Use `assoc`, `assoc_in`, `update`, `update_in`, `dissoc` and `conj` without starting a transaction.
The first argument determines what you get back.

| Input | Result | What changes |
| --- | --- | --- |
| `Value` or literal | `Value` | Copies the containers on the edited path. Unchanged nested collections share memory. |
| Committed `View` or `Edit` | `Edit` | Records changed keys in memory and keeps the original snapshot for untouched data. |
| `Draft` | Same `Draft` | Writes inside the active transaction. |

```cpp
using namespace xitdb;
Value initial = Map{{"person", Map{{"age", 30}}}, {"audit", Vec{1, 2}}};
Value older = update_in(initial, {"person", "age"}, inc);

Store db = Store::memory();
View original = db.reset(initial);
auto named = assoc(original, "name", "Florin");
auto preview = update_in(named, {"person", "age"}, inc);
int age = preview["person"]["age"].as<int>();  // 31
// db.count() is still 1. Both original and named still show age 30.
View saved = db.reset(preview);                 // one new moment
bool shared = identical(original["audit"], saved["audit"]);
```

Use `swap` to change the current value. Use an `Edit` for a preview or a branch.
It keeps its original snapshot even when a newer moment exists. `reset` replaces
the current root with that branch. It does not merge concurrent changes.

An `Edit` supports `get`, `get_in`, indexing, `count`, `contains` and `materialize`.
On a committed `View` or an `Edit`, `assoc`, `assoc_in` and `conj` can share another
`Edit` or committed `View`. For sets, `conj` copies the string at once, even from
a View of another Store. Keep every Store the Edit borrows from open.
If any borrowed data belongs to another Store, `reset` throws
`UsageError`. Use `materialize(preview)` to get an independent `Value` before
closing a Store, passing data to another thread or copying to another Store.

On a committed `View` or an `Edit`, `update` and `update_in` pass the selected
`Edit` to the six functions above and to functions whose first parameter is
explicitly `Edit`. So `update(original, "audit", conj, 3)` records just the
addition. This works for sets too. Other callbacks materialize the selection.
As on a `Value`, generic lambdas get a `Value`. Typed callbacks can ask for
a scalar or `std::optional<T>`.

A pure update must return a replacement. It cannot return `void` or a `Draft`.
When editing a snapshot, returning an `Edit` or a committed `View` preserves
sharing. A returned `Value` is written in full.

At each level on the edited path, updating the table of changes takes
O(log(k + 1)) time for k changed keys. For many writes in one pass, use a
`Draft` to write directly to the Store.

### Transaction functions

Nothing above requires a file. `Store::memory()` gives you the same immutable maps, vectors,
lists and sets as plain program state, and with them a way to write C++ in a functional
style without giving up the language.

The style comes down to three habits:

- **State is a value.** All of it lives in one place, the store, as nested data.
- **Changes are functions.** Each thing that can happen is a function from the current state
  to the next one.
- **Questions are functions too.** Anything you want to know is computed from a state, and
  given the same state always gives the same answer.

Here is a to-do list written that way:

```cpp
// what can happen: each function describes one step, from a state to the next
void add_task(xitdb::Draft state, const std::string &title) {
    conj(state["tasks"], Map{{"title", title}, {"done", false}});
}

void complete(xitdb::Draft state, int64_t index) {
    assoc_in(state, {"tasks", index, "done"}, true);
}

// what you can ask: a function of a state, and of nothing else
uint64_t remaining(xitdb::View state) {
    uint64_t n = 0;
    for (xitdb::View task : state["tasks"]) n += !task["done"].as<bool>();
    return n;
}
```

```cpp
xitdb::Store app = xitdb::Store::memory();

app.swap(add_task, "write the report");
app.swap(add_task, "send it");

xitdb::View before = app.deref();   // a snapshot of the state
app.swap(complete, 0);

remaining(app.deref());   // 1
remaining(before);        // 2: the snapshot still shows the state as it was

app.reset(before);        // undo
remaining(app.deref());   // 2
```

Look at what didn't have to be written. There is no copy of the task list for undo, no
"dirty" flag, no observer to tell the rest of the program that something changed, and no
lock. Those exist in most programs to manage data that changes underneath the code using it.
Here it doesn't:

- **A snapshot is free and it is safe.** `before` is a handle, not a copy. You can keep it,
  pass it to another function, or hold a thousand of them. None of them can be changed by
  anyone, including by the code you pass them to.
- **Undo, redo and time travel are reads.** Every state the program has been in is in
  `app.history()`.
- **"Did anything change?" is one comparison.** `identical(a, b)` tells you in constant time
  whether two views are the very same data, so a user interface can skip redrawing whatever
  is still identical to what it last drew.
- **Each step is all or nothing.** If `complete` throws half way, the state is exactly what
  it was before.
- **Testing is comparing values.** Start from a state, apply a function, and compare the
  result with what you expected. There is nothing to mock, because the functions depend on
  nothing but their arguments.

The functions above still look like ordinary C++, and they are: `add_task` updates its Draft
in place while its transaction runs. What makes the program functional is the boundary. From
outside a transaction, each one is a single step from one immutable value to the next, and
that is the only way the state ever changes.

And when you want the state to survive a restart, change one line:

```cpp
xitdb::Store app = xitdb::Store::open("tasks.db");
```

The rest of the program is the same, and it now has a durable, transactional file format with
its whole history in it.

Two things to keep in mind. A store keeps every moment, so a long-running in-memory one
grows as it is written to; nothing is reclaimed until you `compact` it into a file. And a
store is used from one thread at a time: see [Threads](#threads) for how to share its data.

## Lists

A `Vec` can only grow or shrink at its end. A `List` can also insert and remove in the
middle, and be sliced and concatenated, without copying its items. Use one for things like
the lines of a document.

```cpp
db.reset(Map{{"lines", List{"one", "two", "three"}}});

db.swap(update, "lines", [](xitdb::Draft lines) {
    insert_at(lines, 1, "one and a half");
    remove_at(lines, 0);
    conj(lines, "four");
});
// "lines" is now ("one and a half" "two" "three" "four")
```

`slice` keeps a range, and `concat` appends another list by sharing it. Together they move
blocks around without touching the items:

```cpp
// move the last line to the top
xitdb::View before = get(db.deref(), "lines");
db.swap(update, "lines", [&](xitdb::Draft lines) {
    const uint64_t n = count(lines);
    slice(lines, n - 1, 1);       // keep the last line
    concat(lines, before);        // follow it with the whole previous version
    slice(lines, 0, n);           // and drop that version's last line, which is now on top
});
// "lines" is now ("four" "one and a half" "two" "three")
```

The same three calls move the last hundred lines of a ten-thousand-line document, and write
a few kilobytes doing it.

## Sets

```cpp
db.reset(Map{{"tags", Set{"staff"}}});
db.swap(update, "tags", conj, "beta");
db.swap(update, "tags", disj, "staff");

contains(get(db.deref(), "tags"), "beta");   // true
for (xitdb::View tag : get(db.deref(), "tags")) ...
```

Members are strings.

## Sorted maps and sets

A `SortedMap` keeps its keys in byte order in the database, so it can be read in order, from
a starting key, or by position. That makes it an index you can page through.

```cpp
db.reset(Map{{"by-date", SortedMap{}}});
db.transact([](xitdb::Draft m) {
    xitdb::Draft index = m["by-date"];
    assoc(index, "2026-03-01", "c");     // in any order
    assoc(index, "2026-01-15", "a");
    assoc(index, "2026-02-07", "b");
});

xitdb::View index = get(db.deref(), "by-date");

for (const auto &[date, id] : entries(index)) ...                // in key order
for (const auto &[date, id] : entries(index, "2026-02")) ...     // from the first key >= "2026-02"
for (const auto &[date, id] : entries(index, 100)) ...           // skipping the first 100: a page

rank(index, "2026-02-07");   // 1: how many keys come before it
```

`entries(index, from)` runs to the end; stop when you have a page, or when the keys leave the
prefix you're scanning. A `SortedSet` works the same way with `seq(set, from)` and `nth`.

Keys are compared byte by byte, so encode them to sort the way you want: ISO dates as above,
numbers zero-padded or big-endian.

## Threads

Reading from many threads at once is safe and needs no locks, on one condition: **each
thread uses its own `Store`.** A single `Store` must not be used from two threads at the same
time, even if both only read.

The reason is that a `Store` is one handle on the database, with one position in the file and
one buffer, and reading moves that position. A `View` reads through the Store it came from,
so handing a View to another thread is the same as sharing the Store.

### A file: one Store per thread

This is what xitdb is designed for. One `Store` writes, and every thread that reads opens
its own, read-only:

```cpp
// in each reader thread
xitdb::FileOptions opts;
opts.readOnly = true;
xitdb::Store reader = xitdb::Store::open("main.db", opts);

xitdb::View moment = reader.deref();   // the latest committed moment
```

- **Readers never wait.** They take no lock, and block neither the writer nor each other.
- **A reader only ever sees whole moments.** A transaction becomes visible when it commits,
  never half way, so anything a reader computes from one moment is consistent.
- **A reader keeps up by itself.** `deref()` and `count()` show each new moment as it is
  committed. There is nothing to reopen or refresh.
- **A reader's Views stay valid** however much is written afterward, because committed data
  is never overwritten.

Open readers with `readOnly`. Without it, opening a file can write to it (an empty file
becomes a new database), and it would wait for the writer's lock.

There is one writer at a time. A `Store` opened for writing holds an exclusive lock on the
file, so a second one, in this process or another, waits for the first to close (or throws
`xitdb::Error("WouldBlock")` if you set `lockNonblocking`). When several threads need to
write, give the writing to one thread, or share one writer `Store` under a mutex as shown
below.

### In memory: one Store, so hand out values

An in-memory store has no file for a second `Store` to open, so there is one handle and one
thread using it at a time. There are three ways to work with that.

Give other threads a `Value`. It is plain immutable data with no tie to the store, and can be
read from any number of threads:

```cpp
const xitdb::Value snapshot = materialize(db.deref());

std::thread worker([&] {
    count(get(snapshot, "tasks"));   // safe, whatever happens to db meanwhile
});
```

Or give another thread its own copy of the whole store. Take the bytes on the thread that
owns the store, since the next write there invalidates `memoryBytes()`:

```cpp
const std::string bytes(db.database().memoryBytes());

std::thread other([&] {
    xitdb::Store copy = xitdb::Store::memory(bytes);
    ...
});
```

Or share the one store under a mutex. It has to cover every use, reads included, so a
reader/writer lock is no help. Take what you need out as an ordinary C++ value before you
unlock:

```cpp
std::mutex mutex;

// in any thread
int64_t hits;
{
    const std::lock_guard<std::mutex> lock(mutex);
    db.swap(update, "hits", inc);
    hits = get(db.deref(), "hits").as<int64_t>();
}
```

### What stays on its own thread

A `View`, a `Draft`, a `History`, and the sequences from `seq` and `entries` all belong to
the thread that is using their `Store`. To pass data to another thread, pass a `Value`, or
pass the keys (and the moment's index, if it matters) and let that thread look it up through
its own Store.

Two things invalidate a reader's Views, both of which replace the file's contents rather
than add to them: the file being swapped for a compacted one, and a replica being rebuilt
from the start by `applyReplicated`.

## Errors

| Exception | When |
| --- | --- |
| `xitdb::TypeError` | A value isn't the kind the operation needs: `as<int64_t>()` on a string, `assoc` on a number, a name used on a Vec, an index used on a Map. |
| `std::out_of_range` | An index that must exist doesn't: `nth`, `deref_at`, `assoc` past the end of a Vec. Also an unsigned index too large to be one (above `INT64_MAX`), which never wraps around to a negative index: `db.deref_at(db.count() - 2)` on a Store with one moment throws rather than giving the latest. |
| `std::overflow_error` | `inc` or `dec` at the end of an integer's range. |
| `xitdb::UsageError` | Something that can never work: a Draft (or a View from one) used after its transaction, a View from another Store written here, a null `const char *`, `compact` onto an existing file. |
| `xitdb::Error` | Anything the engine reports. Its `what()` is the Zig error name: `NestedTopLevelWrite` for a transaction started inside another, `WriteNotAllowed` for a write to a read-only Store. |

Reading is forgiving about absence and strict about kinds. A key that isn't there reads as
nil. A key that can't be there, such as a name used on a Vec, throws: that is a mistake in
the program, not missing data.

The functions that take an index (`nth`, `insert_at`, `remove_at`, `deref_at`, and `history()[i]`)
take it as a `Key`, like `get`: an integer is an index, and a name throws `TypeError`.

Any exception that leaves the function given to `transact` or `swap` aborts the transaction:
no moment is added. If you catch one inside the transaction and carry on, whatever the failed
call had already written stays in the Draft.

## Using the low-level API alongside

A `Store` is a `Database` with a history list at the top, and nothing more. Everything in
`xitdb.hpp` still works on it:

```cpp
xitdb::Database &raw = db.database();
raw.committedSize();
const uint64_t start = raw.replicationStart(replica.database().replicaState());
replica.database().applyReplicated(start, raw.readCommitted(start, raw.committedSize()));
```

A View gives up its cursor, and a Draft its write cursor, for what this API doesn't do, such
as streaming a value too large to hold in memory:

```cpp
if (auto cursor = get(db.deref(), "video").cursor()) {
    xitdb::Reader reader = cursor->reader();
    ...
}

db.transact([&](xitdb::Draft m) {
    xitdb::WriteCursor cursor = m["video"].write_cursor();
    xitdb::Writer writer = cursor.writer();
    writer.write(chunk);
    writer.finish();
});
```

And a View can be made from any cursor, including one in a database that was never written
with this API: `xitdb::View view(cursor);`.

## Storage layout

This API fixes a few conventions on top of xitdb, chosen to be what the low-level examples
already do. That makes the two layers readable by each other.

| Value | Stored as |
| --- | --- |
| The Store | An `ArrayList` at the root, one item per moment. |
| map | `CountedHashMap`. The entry for key `k` is at `xitdb::sha1(k)`, and the key's bytes are stored too. |
| set | `CountedHashSet`. Member `s` is at `xitdb::sha1(s)`. |
| sorted-map, sorted-set | `SortedMap`, `SortedSet`, keyed by the bytes. |
| vec | `ArrayList` |
| list | `LinkedArrayList` |
| string | Bytes, with no format tag. |
| int, uint, float | `Int`, `Uint`, `Float` |
| bool | `#t` or `#f`, with the format tag `bl`, as in xitdb-clj. |
| nil | A slot with `Tag::None`. A stored nil is a slot that exists; a missing value has none. |

So data written with `map.put(sha1("alice"), xitdb::Uint{100})` reads as
`get(m, "alice").as<uint64_t>()`, and the other way around. Reading is lenient about what the
low-level API can produce and this one doesn't:

- An uncounted `HashMap` or `HashSet` reads as a map or set. `count` has to walk it. Writing
  to one keeps it uncounted.
- A map entry whose key was never stored (`put` without `putKey`) can be read with `get`,
  `contains`, `count` and `vals`. `entries`, `keys` and `materialize` throw `TypeError`,
  since there is no key to give. Writing such a key through this API stores it.
- Only short bytes tagged `bl` holding `#t` or `#f` are a bool, or `1` or `0`, which earlier versions of this API wrote. Bytes with any other format
  tag, or any other content, read as a string.

As in the low-level API, a map finds an entry by the SHA-1 of its key alone.

Files whose keys or strings are stored another way can be read and written through a `Codec`.
It maps names to their hashes and stored forms:

```cpp
Store db = Store::open("app.db");
db.use_codec(codec);    // codec is an instance of your subclass, and outlives db
```

Names are still byte strings in this API, so a codec needs a distinct name for each stored key.
Sorted maps and sorted sets don't use it, since their order comes from the bytes of the name.

## Function reference

Reads take a View or a Draft. The ones marked ‡ also take a Value. Given a Draft, the ones
marked † return a Draft; the rest return Views.

| | |
| --- | --- |
| `get(coll, key)` † ‡ | The value at a key or index, or nil. |
| `get_in(coll, path)` † ‡ | `get`, along a path. |
| `coll[key]` † | `get`, as an operator. |
| `contains(coll, key)` ‡ | Whether a key, member or index is present. |
| `count(coll)` ‡ | The number of items, or of bytes in a string. |
| `empty(coll)` ‡ | `count(coll) == 0`. |
| `nth(coll, index)` | An item by index, or a sorted set's member by rank. Throws if out of range. |
| `first(coll)`, `last(coll)` | The ends of a Vec or List, or nil. |
| `seq(coll)`, `seq(coll, from)` | The items, optionally starting part way. |
| `entries(map)`, `entries(sorted, from)` | The entries of a map, as `{key, val}`. |
| `keys(map)`, `vals(map)` | |
| `rank(sorted, key)` | How many keys come before `key`. |
| `materialize(v)` | Reads everything into a `Value`. |
| `identical(a, b)` | Whether two Views are the very same data. |

Writes take a Draft, change it, and return it. The first six also support
[pure edits](#pure-collection-functions) of a Value, committed View or Edit.

| | |
| --- | --- |
| `assoc(coll, key, val)` | Set a key, or replace an item. |
| `assoc_in(coll, path, val)` | The same along a path, creating Maps on the way. |
| `dissoc(map, key)` | Remove a key. |
| `update(coll, key, f, args...)` | Change a value with a function. |
| `update_in(coll, path, f, args...)` | The same along a path. |
| `conj(coll, val)` | Append to a Vec or List; add to a set. |
| `into(coll, from)` | `conj` every item of another collection. |
| `merge(map, from)` | `assoc` every entry of another map. |
| `disj(set, member)` | Remove from a set. |
| `pop(coll)` | Remove the last item of a Vec or List. |
| `insert_at(list, index, val)` | List only. |
| `remove_at(list, index)` | List only. |
| `slice(coll, offset, size)` | Keep a range. A Vec only from offset 0. |
| `concat(list, other)` | Append another List, sharing its items. |
| `inc`, `dec` | For `update`. |

On the Store: `open`, `memory`, `deref`, `deref_at`, `count`, `history`, `transact`, `swap`,
`reset`, `compact`, `database`.

## If you know Clojure

Skip this section if you don't; nothing else depends on it.

The API follows `clojure.core` and the [xitdb-clj](https://github.com/codeboost/xitdb-clj)
library closely enough that most code translates line for line:

| Clojure (xitdb-clj) | C++ |
| --- | --- |
| `(xdb/xit-db "main.db")` | `xitdb::Store::open("main.db")` |
| `(xdb/xit-db :memory)` | `xitdb::Store::memory()` |
| `@db` | `db.deref()` or `*db` |
| `(xdb/deref-at db -2)` | `db.deref_at(-2)` |
| `(count db)` | `db.count()` |
| `(reset! db {:a 1})` | `db.reset(Map{{"a", 1}})` |
| `(swap! db assoc-in [:a :b] 1)` | `db.swap(assoc_in, Path{"a", "b"}, 1)` |
| `(swap! db (fn [m] ...))` | `db.transact([](xitdb::Draft m) { ... })` |
| `(get-in @db [:users 0 :name])` | `get_in(db.deref(), {"users", 0, "name"})` |
| `(update m :n inc)` | `update(m, "n", inc)` |
| `(update m :n (fnil inc 0))` | `update(m, "n", [](std::optional<int64_t> n) { return n.value_or(0) + 1; })` |
| `(xdb/materialize v)` | `materialize(v)` |
| `(xdb/freeze! v)` | Not needed: done when a Draft is written somewhere. |
| `{}` `[]` `'()` `#{}` | `Map{}` `Vec{}` `List{}` `Set{}` |
| `(sorted-map)` `(sorted-set)` | `SortedMap{}` `SortedSet{}` |
| keywords | Strings. There is no keyword type. |

Where it differs:

- **The first argument selects the behavior.** With a Draft, `assoc` edits the
  transaction and returns the same Draft. With a committed View, it returns an
  Edit that can be inspected, branched or committed later.
- **Map keys and set members are strings.** Integers are indexes into vectors and lists.
- **A List grows at its end.** `conj` appends to a List and `pop` removes its last item,
  as for a Vec. Clojure's lists grow and shrink at the front.
- **`seq` doesn't take a map.** Use `entries`, `keys` or `vals`.
- **`empty` is the predicate**, Clojure's `empty?`.
- **Wrong kinds throw.** `get` with a name on a Vec is a `TypeError`, not nil.

The files are not interchangeable with xitdb-clj's, which encodes keys differently.

## Not covered yet

- Map keys and set members other than strings.
- Converting to and from your own types, and `as<std::vector<T>>()` and the like.
- A sequence library (`map`, `filter`, `reduce`). Collections work in a range-for, which
  covers the simple cases.
- A thread-safe handle. A Store is used from one thread at a time; see [Threads](#threads).
