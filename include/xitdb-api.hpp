/*
 * A high-level API for xitdb: an embedded database of persistent, immutable
 * data structures, with a small functional API to read and change them.
 *
 * You store maps, vectors, lists and sets, nested however you like. A value
 * is never changed in place: a transaction produces a new version of the
 * data, which shares everything it didn't change with the version before,
 * and every version the database ever held stays readable.
 *
 * xitdb.hpp exposes the database as cursors and typed collection wrappers.
 * This header puts values on top of that: you work with get, assoc, update
 * and friends, and never touch a cursor or a hash. The functions take their
 * names and behavior from Clojure's core library; no knowledge of Clojure is
 * assumed.
 *
 *     #include "xitdb-api.hpp"
 *     using namespace xitdb::core;            // get, assoc, update, ...
 *
 *     xitdb::Store db = xitdb::Store::open("main.db");
 *
 *     db.reset(xitdb::Map{{"alice", 100}, {"bob", 50}});
 *     db.transact([](xitdb::Draft m) {
 *         update(m, "alice", [](int64_t n) { return n - 30; });
 *         update(m, "bob", [](int64_t n) { return n + 30; });
 *     });
 *
 *     int64_t alice = get(db.deref(), "alice").as<int64_t>();   // 70
 *     int64_t before = get(db.deref_at(0), "alice").as<int64_t>(); // 100
 *
 * Five types do the work:
 *
 *   Store  owns the database. Its value is replaced, never changed in
 *          place, and every past value ("moment") stays readable.
 *   View   a read-only handle to a value in the database. Lazy: nothing is
 *          read until you ask for it.
 *   Edit   an immutable in-memory overlay on a committed View.
 *   Draft  a writable handle to a value inside a transaction.
 *   Value  an owning in-memory value, for literals (Map{...}, Vec{...}) and
 *          for the result of materialize().
 *
 * API.md is the guide, with examples. The comments here are the reference.
 *
 * Requires C++17. Header-only; link against xitdb as for xitdb.hpp.
 *
 * The first part of this file declares the API, with its documentation.
 * The implementation follows at the end.
 */
#ifndef XITDB_API_HPP
#define XITDB_API_HPP

#include "xitdb.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iosfwd>
#include <iomanip>
#include <iterator>
#include <locale>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace xitdb {

class Value;
class View;
class Draft;
class Store;
class Key;
class Path;
class Seq;
class Entries;
class History;
struct Vec;
struct List;
struct Map;
struct Set;
struct SortedMap;
struct SortedSet;

namespace detail {
struct Access;
struct TxState;
struct Walk;
} // namespace detail

// errors

/// Thrown when a value isn't the kind an operation needs: as<int64_t>() on
/// a string, assoc on a number, a string key on a vector, a non-string set
/// member. what() names the operation and both kinds.
class TypeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// Thrown when the API is used in a way that can never work:
///
///   - using a Draft, or a View or sequence obtained from one, after its
///     transaction has ended (or a Draft that was default constructed)
///   - writing a View that belongs to another Store
///   - passing a null `const char *` as a key or a string
///   - compacting onto a file that already exists
class UsageError : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

// Errors that are not a TypeError or a UsageError:
//
//   std::out_of_range    an index that must exist doesn't (nth, deref_at,
//                        assoc on a vector beyond its end), or an unsigned
//                        index is too large to be one.
//   std::overflow_error  inc or dec would leave the range of the number.
//   xitdb::Error         anything the engine reports. The ones to expect:
//                        "NestedTopLevelWrite" when a transaction is
//                        started inside another one, and "WriteNotAllowed"
//                        when the Store was opened read-only.
//
// An exception that leaves the function passed to Store::transact (or swap)
// aborts the transaction: no moment is added.
//
// A single write function that fails part way (merge after some entries,
// assoc_in after creating some levels) leaves what it already did in the
// Draft. That only matters if you catch the exception inside the
// transaction and carry on; let it leave, and everything is undone.

// kinds

/// What a value is. Every Value, View and Draft has exactly one kind.
enum class Kind : uint8_t {
    Nil,       ///< nothing: a missing key, an empty Store, or a stored nil
    Bool,
    Int,       ///< a signed 64-bit integer
    Uint,      ///< an unsigned 64-bit integer
    Float,     ///< a double
    String,    ///< a byte string. Not required to be UTF-8.
    Vec,       ///< a vector: indexed, grows at the end
    List,      ///< a list: indexed, with cheap insert, remove, slice and concat
    Map,       ///< string keys, in no particular order
    Set,       ///< string members, in no particular order
    SortedMap, ///< string keys, kept in byte order
    SortedSet, ///< string members, kept in byte order
};

/// "nil", "bool", "int", "uint", "float", "string", "vec", "list", "map",
/// "set", "sorted-map" or "sorted-set".
const char *kind_name(Kind kind);

/// The type of `nil`.
struct Nil {};

/// The value that means "nothing". Reading a missing key gives nil rather
/// than failing, so lookups chain without checks. nil can also be stored.
inline constexpr Nil nil{};

// codecs

/// How strings and the names of map keys and set members are stored,
/// for reading and writing files whose conventions differ from this API's.
/// See Store::use_codec. Without one, a name is stored as its bytes, and
/// hashed with sha1().
///
/// A name stays a byte string in this API, whatever it is stored as. For
/// example, a codec can use "i5" for a key that is stored as the integer 5,
/// under a hash of its own. Each stored form must have exactly one name.
///
/// The names of sorted maps and sorted sets don't go through the codec:
/// their bytes decide the order, so they are stored as they are.
class Codec {
public:
    virtual ~Codec() = default;
    /// Where the entry for `name` is in a hash map or hash set.
    virtual Hash hash(std::string_view name) const = 0;
    /// Writes a name, or a Value that is a string. Throw to reject it, which
    /// aborts the transaction.
    virtual void write(WriteCursor cursor, std::string_view name) const = 0;
    /// The inverse of write. A name can be stored as any kind of value, nil
    /// included, so `cursor` may point at anything. A string Value is always
    /// read from bytes.
    virtual std::string read(const ReadCursor &cursor) const = 0;
    /// Whether new hash maps and hash sets store their count.
    virtual bool counted() const { return true; }
};

// keys and paths

/// One step into a collection: the name of a map key or set member, or an
/// index into a vector or list. Made implicitly from strings and integers,
/// so it is rarely spelled out:
///
///     get(m, "alice")      // a name
///     get(lines, 0)        // an index
///     get(lines, -1)       // negative indexes count from the end
///
/// A name is a byte string. A string literal is read up to its first NUL,
/// as usual in C++; for a name with a NUL in it, pass a std::string or a
/// std::string_view with its length.
class Key {
public:
    /// Throws UsageError if `name` is null.
    Key(const char *name);
    Key(std::string name);
    Key(std::string_view name);

    /// Any integer type of at most 64 bits except bool and the character
    /// types (which are rejected at compile time, since `Key('a')` meaning
    /// 97 is never intended; note that int8_t and uint8_t are character
    /// types).
    /// Throws std::out_of_range for an unsigned value above INT64_MAX.
    template <class I, std::enable_if_t<std::is_integral_v<I> && !std::is_same_v<I, bool> && !std::is_same_v<I, char> &&
                                            !std::is_same_v<I, signed char> && !std::is_same_v<I, unsigned char> &&
                                            !std::is_same_v<I, wchar_t> && !std::is_same_v<I, char16_t> &&
                                            !std::is_same_v<I, char32_t> && sizeof(I) <= sizeof(int64_t),
                                        int> = 0>
    Key(I index) : Key(IndexTag{}, to_index(index)) {}

    Key(std::nullptr_t) = delete;

    bool is_name() const;
    bool is_index() const;

    /// Throws TypeError if the key is an index.
    const std::string &name() const;
    /// Throws TypeError if the key is a name.
    int64_t index() const;

    friend bool operator==(const Key &a, const Key &b);
    friend bool operator!=(const Key &a, const Key &b);
    /// Names print quoted, indexes as numbers.
    friend std::ostream &operator<<(std::ostream &out, const Key &key);

private:
    struct IndexTag {};
    Key(IndexTag, int64_t index);
    template <class I>
    static int64_t to_index(I index) {
        if (std::is_unsigned_v<I> && static_cast<uint64_t>(index) > static_cast<uint64_t>(INT64_MAX))
            throw std::out_of_range("xitdb: index is too large");
        return static_cast<int64_t>(index);
    }
    std::variant<std::string, int64_t> v_;
};

/// A sequence of keys leading to a nested value. Where a function takes a
/// Path, braces are enough:
///
///     get_in(db.deref(), {"users", 0, "name"})
///
/// Spell out `Path{...}` when passing one through Store::swap or update,
/// which forward their arguments and so can't deduce a type from braces.
class Path {
public:
    Path() = default;
    Path(std::initializer_list<Key> keys);
    explicit Path(std::vector<Key> keys);

    size_t size() const;
    bool empty() const;
    const Key &operator[](size_t i) const;
    std::vector<Key>::const_iterator begin() const;
    std::vector<Key>::const_iterator end() const;

    /// This path with `key` added at the end.
    Path operator/(const Key &key) const;

    friend bool operator==(const Path &a, const Path &b);
    friend bool operator!=(const Path &a, const Path &b);
    /// Prints as `["users" 0 "name"]`.
    friend std::ostream &operator<<(std::ostream &out, const Path &path);

private:
    std::vector<Key> keys_;
};

// values

/// An in-memory value: nil, a scalar, or a collection of Values. Use it to
/// write literals into the database and to hold what materialize() reads
/// out of it. A Value owns its data and has nothing to do with any Store.
///
/// Scalars convert implicitly, and collections are written with the
/// literal types below:
///
///     Value v = Map{
///         {"name", "Alice"},
///         {"age", 30},
///         {"admin", true},
///         {"tags", Set{"a", "b"}},
///         {"visits", Vec{1, 2, 3}},
///         {"manager", nil},
///     };
///
/// Copies of a Value are cheap: collections are shared, not duplicated.
/// Making a Value from a named Map or Vec copies that container once, so
/// do it once (`Value v = std::move(map);`) rather than on every call.
///
/// Three things about braces:
///
///   - `Vec{other_vec}` is a vector holding one vector, not a copy. To copy,
///     write `Vec copy = other_vec;`.
///   - `{}` alone is ambiguous where a Value is expected. Write `nil`,
///     `Map{}` or `Vec{}`.
///   - A string literal stops at its first NUL. For bytes with a NUL in
///     them, pass a std::string or std::string_view with its length.
///
/// Equality compares contents, not containers. Int and Uint compare by
/// number (`Value(5) == Value(5u)`), but neither equals a Float. Vec and
/// List are equal when their items are, as are Map and SortedMap, and Set
/// and SortedSet.
/// Floats compare as doubles do, so a NaN doesn't equal itself.
class Value {
public:
    /// nil.
    Value();
    Value(Nil);
    /// Only from an actual bool: pointers and numbers don't convert.
    template <class B, std::enable_if_t<std::is_same_v<B, bool>, int> = 0>
    Value(B b) : Value(BoolTag{}, b) {}
    /// Signed integers become Int, unsigned ones Uint. bool, the character
    /// types and integers wider than 64 bits are excluded, as for Key.
    template <class I, std::enable_if_t<std::is_integral_v<I> && !std::is_same_v<I, bool> && !std::is_same_v<I, char> &&
                                            !std::is_same_v<I, signed char> && !std::is_same_v<I, unsigned char> &&
                                            !std::is_same_v<I, wchar_t> && !std::is_same_v<I, char16_t> &&
                                            !std::is_same_v<I, char32_t> && sizeof(I) <= sizeof(int64_t),
                                        int> = 0>
    Value(I n) : Value(std::is_signed_v<I> ? Value(IntTag{}, static_cast<int64_t>(n)) : Value(UintTag{}, static_cast<uint64_t>(n))) {}
    Value(double d);
    Value(float d);
    /// Throws UsageError if `s` is null.
    Value(const char *s);
    Value(std::string s);
    Value(std::string_view s);
    Value(Vec vec);
    Value(List list);
    Value(Map map);
    Value(Set set);
    Value(SortedMap map);
    Value(SortedSet set);

    Value(std::nullptr_t) = delete;

    Value(const Value &) = default;
    Value(Value &&) noexcept = default;
    /// Assigning a part of a Value to it (`v = v.map().at("k")`) works: the
    /// right-hand side is taken before the old value is released.
    Value &operator=(const Value &other);
    Value &operator=(Value &&other) noexcept;

    Kind kind() const;
    bool is_nil() const;

    /// Converts to a C++ type. The rules are the same for Value, View and
    /// Draft:
    ///
    ///   bool                   from Bool
    ///   any integer type       from Int or Uint. Throws TypeError if the
    ///   of at most 64 bits     number doesn't fit the type.
    ///   double, float          from Float, Int or Uint
    ///   std::string            from String
    ///   Value                  from anything (for a View or Draft, this is
    ///                          materialize)
    ///   std::optional<T>       nullopt from nil, otherwise as<T>()
    ///
    /// Anything else throws TypeError: there is no conversion between
    /// numbers and strings, or from Float to an integer. Asking for a type
    /// not in this list (such as std::string_view, which would have nothing
    /// to point at) doesn't compile.
    template <class T>
    T as() const;

    /// as<T>(), or nullopt if that would throw TypeError.
    template <class T>
    std::optional<T> try_as() const;

    /// `fallback` if this is nil, otherwise as<T>(). A value of the wrong
    /// kind still throws: the fallback covers absence, not mistakes.
    template <class T>
    T value_or(T fallback) const;
    std::string value_or(const char *fallback) const;

    /// The collection inside. Each throws TypeError for any other kind.
    /// On a temporary (const or not) they return a copy rather than a
    /// reference, so that `for (const Value &x : materialize(v).vec())` is
    /// safe.
    const Vec &vec() const &;
    const List &list() const &;
    const Map &map() const &;
    const Set &set() const &;
    const SortedMap &sorted_map() const &;
    const SortedSet &sorted_set() const &;
    Vec vec() const &&;
    List list() const &&;
    Map map() const &&;
    Set set() const &&;
    SortedMap sorted_map() const &&;
    SortedSet sorted_set() const &&;

    friend bool operator==(const Value &a, const Value &b);
    friend bool operator!=(const Value &a, const Value &b);

    /// Prints in EDN, a notation much like JSON that also tells the
    /// collection kinds apart:
    ///
    ///     nil  true  42  1.5  "text"
    ///     [1 2 3]              a Vec
    ///     (1 2 3)              a List
    ///     {"a" 1, "b" 2}       a Map or SortedMap, keys in byte order
    ///     #{"a" "b"}           a Set or SortedSet, members in byte order
    ///
    /// Strings are quoted, with `"`, `\` and control characters escaped.
    /// A Float always shows a decimal point or an exponent. Numbers print
    /// the same whatever the locale of the stream or the process.
    friend std::ostream &operator<<(std::ostream &out, const Value &value);

private:
    friend struct detail::Access;
    struct BoolTag {};
    struct IntTag {};
    struct UintTag {};
    Value(BoolTag, bool b);
    Value(IntTag, int64_t n);
    Value(UintTag, uint64_t n);

    // The representation is the implementation's business.
    std::variant<Nil, bool, int64_t, uint64_t, double, std::string, std::shared_ptr<const Vec>, std::shared_ptr<const List>,
                 std::shared_ptr<const Map>, std::shared_ptr<const Set>, std::shared_ptr<const SortedMap>,
                 std::shared_ptr<const SortedSet>>
        v_;
};

/// The EDN text that operator<< prints.
std::string to_string(const Value &value);

// Collection literals. Each is the standard container it derives from, so
// the whole std interface is there (size, iteration, at, find, ...), plus a
// kind of its own.

/// A vector literal: `Vec{1, "two", 3.0}`. Stored as an xitdb ArrayList.
struct Vec : std::vector<Value> {
    using std::vector<Value>::vector;
};

/// A list literal: `List{"line 1", "line 2"}`. Stored as an xitdb
/// LinkedArrayList, which a Vec can't match for insert_at, remove_at, slice
/// and concat. Prefer Vec unless you need those.
struct List : std::vector<Value> {
    using std::vector<Value>::vector;
};

/// A map literal: `Map{{"name", "Alice"}, {"age", 30}}`. Keys are strings.
/// Stored as an xitdb CountedHashMap. In memory the entries are kept in
/// byte order, so printing and iteration are deterministic; in the database
/// they are in hash order.
struct Map : std::map<std::string, Value, std::less<>> {
    using std::map<std::string, Value, std::less<>>::map;
};

/// A set literal: `Set{"red", "green"}`. Members are strings. Stored as an
/// xitdb CountedHashSet.
struct Set : std::set<std::string, std::less<>> {
    using std::set<std::string, std::less<>>::set;
};

/// A map whose keys are kept in byte order in the database too, so it can
/// be read in order, from a starting key, or by rank. Stored as an xitdb
/// SortedMap. `SortedMap{{"2026-01-02", "b"}, {"2026-01-01", "a"}}`.
struct SortedMap : std::map<std::string, Value, std::less<>> {
    using std::map<std::string, Value, std::less<>>::map;
};

/// A set whose members are kept in byte order in the database. Stored as an
/// xitdb SortedSet.
struct SortedSet : std::set<std::string, std::less<>> {
    using std::set<std::string, std::less<>>::set;
};

// reading

/// What View and Draft have in common: the member functions for looking at
/// one value. Everything that works on collections (get, count, contains,
/// entries, ...) is a function in xitdb::core instead.
template <class Self>
class Readable {
public:
    /// What the value is. Reads at most a few bytes, however large the
    /// value: nothing is loaded just to find its kind.
    ///
    /// Throws TypeError for a low-level cursor that points at something
    /// that isn't a value, such as a key/value pair.
    Kind kind() const;

    /// True for a missing value and for a stored nil. Use contains() to
    /// tell those apart.
    bool is_nil() const;

    /// Converts a scalar to a C++ type. See Value::as for the rules.
    /// as<Value>() reads the whole value into memory, like materialize.
    template <class T>
    T as() const;

    /// as<T>(), or nullopt if that would throw TypeError.
    template <class T>
    std::optional<T> try_as() const;

    /// `fallback` if this is nil, otherwise as<T>().
    template <class T>
    T value_or(T fallback) const;
    std::string value_or(const char *fallback) const;

    /// Looks up one key, like core::get. Chains for nested values:
    ///
    ///     db.deref()["users"][0]["name"].as<std::string>()
    ///
    /// Reading never creates anything. A missing key gives nil, and so does
    /// any lookup on nil, so a chain through missing data ends in nil.
    /// On a Draft the result is a Draft for that location, which can be
    /// written to even if nothing is there yet.
    Self operator[](const Key &key) const;

    /// Iterates the items of a Vec or List, or the members of a Set or
    /// SortedSet (as String views), each as a View. nil iterates as empty.
    /// Throws TypeError for maps (use entries or vals) and for scalars.
    ///
    ///     for (xitdb::View line : get(doc, "lines")) ...
    ///
    /// For use in a range-for: the iteration is single pass, and the
    /// iterator (which is move-only, and owns its position) has a different
    /// type from the end marker, so the C++17 <algorithm> functions that
    /// take an iterator pair don't apply.
    ///
    /// On a Draft, don't write to the collection while iterating it.
    class Iterator;
    struct Sentinel {};
    Iterator begin() const;
    Sentinel end() const;

protected:
    // Only View and Draft derive from this, and it is never used on its own.
    Readable() noexcept {}
    Readable(const Readable &) noexcept {}
    Readable &operator=(const Readable &) noexcept { return *this; }
    ~Readable() {}
};

/// A read-only handle to a value in the database: a moment, or anything
/// inside one. A View is a cursor, not a copy. Getting one finds the value
/// (which reads the few tree nodes on the way to it) but loads none of it,
/// however large it is.
///
///     xitdb::View moment = db.deref();
///     xitdb::View alice = get_in(moment, {"users", "alice"});   // alice's data isn't read
///     std::string name = get(alice, "name").as<std::string>(); // reads one string
///
/// What a View from a Store shows never changes, even as the Store moves
/// on, because committed data is immutable. Keep one for as long as you
/// like, but not longer than its Store. (One thing does invalidate every
/// View: replacing the database wholesale through the low-level API, with
/// Database::applyReplicated from byte 0.)
///
/// Writing a View back into the same Store shares the data instead of
/// copying it. That is how undo and cloning work; see Store::reset.
///
/// A View obtained from a Draft (by iterating it, with nth, first, last or
/// vals, or with Draft::view) shows data of a transaction in progress. It
/// lasts only as long as that transaction: using it afterward throws
/// UsageError.
class View : public Readable<View> {
public:
    /// A nil view.
    View() = default;

    /// Moving a View copies it: a View is a cursor and a reference count,
    /// and a moved-from View must not lose its tie to its transaction.
    View(const View &) = default;
    View &operator=(const View &) = default;

    /// Reads the whole value into memory.
    Value materialize() const;

    /// The low-level cursor at this value, or nullopt for a missing value.
    /// (A stored nil has a cursor; its tag is Tag::None.) Use it for what
    /// this API doesn't cover, such as streaming a large byte string with
    /// ReadCursor::reader().
    std::optional<ReadCursor> cursor() const;

    /// A view of whatever a low-level cursor points at. The cursor may come
    /// from any xitdb database, including one never written through this
    /// API; see "Storage layout" in API.md for what is understood.
    ///
    /// The cursor must point at committed data. A root cursor is pinned to
    /// what it points at now, so the View doesn't follow later commits.
    explicit View(const ReadCursor &cursor);

private:
    friend class Readable<View>;
    friend class Draft;
    friend class Store;
    friend struct detail::Access;
    std::optional<ReadCursor> cursor_;
    // set for a view of data in a transaction, which expires with it
    std::shared_ptr<detail::TxState> tx_;
};

/// Structural equality: the same kind of thing with the same contents, by
/// the rules of Value's operator==. Views that are identical (see
/// core::identical) compare equal without being read.
bool operator==(const View &a, const View &b);
bool operator!=(const View &a, const View &b);
bool operator==(const View &a, const Value &b);
bool operator!=(const View &a, const Value &b);
bool operator==(const Value &a, const View &b);
bool operator!=(const Value &a, const View &b);

/// Prints the materialized value, as Value does.
std::ostream &operator<<(std::ostream &out, const View &view);

/// An immutable preview or branch of a committed View. At each level
/// on the edited path, recording a change takes O(log(k + 1)) time
/// for k changed keys. Keep every Store the Edit borrows from open.
/// materialize() detaches the result. Store::reset publishes it in one
/// transaction if all borrowed data belongs to that Store.
class Edit {
public:
    Edit(const View &source);
    explicit Edit(Value source) : base_(std::move(source)) {}

    Kind kind() const;
    bool is_nil() const { return kind() == Kind::Nil; }
    template <class T>
    T as() const { return materialize().as<T>(); }
    Value materialize() const;
    Edit operator[](const Key &key) const;

private:
    // Names on maps and sets, absolute indexes on sequences.
    struct Less {
        bool operator()(const Key &a, const Key &b) const {
            if (a.is_name() != b.is_name()) return a.is_name();
            return a.is_name() ? a.name() < b.name() : a.index() < b.index();
        }
    };
    struct Changes;
    std::variant<View, Value> base_;
    std::shared_ptr<const Changes> changes_;
    uint64_t size_ = 0;

    std::optional<Key> resolve(const Key &key) const;
    Edit replace(const Key &key, std::shared_ptr<const Edit> child, bool present) const;
    Edit put(const Path &path, size_t depth, Edit value) const;
    void write(const Draft &target) const;
    friend class Store;

public:
    uint64_t size() const;
    bool contains(const Key &key) const;
    [[nodiscard]] Edit assoc_in(const Path &path, const Value &value) const;
    [[nodiscard]] Edit assoc_in(const Path &path, const Edit &value) const;
    [[nodiscard]] Edit dissoc(const Key &key) const;
    [[nodiscard]] Edit conj(const Value &value) const;
    [[nodiscard]] Edit conj(const Edit &value) const;
};

/// A writable handle to a value inside a transaction: the new moment, or a
/// location within it. Store::transact passes one to your function.
///
///     db.transact([](xitdb::Draft m) {
///         assoc(m, "name", "Alice");               // m is the moment
///         xitdb::Draft tags = m["tags"];           // a location inside it
///         conj(tags, "admin");
///     });
///
/// A Draft is a location, not a snapshot: it is the moment plus a path, and
/// it always reads what is there now, including what the transaction has
/// written so far. A Draft for a location where nothing exists yet is fine;
/// it reads as nil until something is written there.
///
/// The path is followed afresh each time the Draft is used. So a negative
/// index means "from the end" as of that use, not as of when the Draft was
/// made:
///
///     xitdb::Draft tail = lines[-1];
///     conj(lines, "new");
///     tail.as<std::string>();     // "new": the last item now
///
/// A location inside a set (`tags["admin"]`) can be read but not written:
/// writing through it throws TypeError. Change a set with conj and disj.
///
/// Unlike a View, the data behind a Draft changes in place as you write.
/// The new moment is still being built, and nobody outside the transaction
/// can see it, so updating it in place is safe and much faster than making
/// another version for every write. It shows in one case: a View you
/// obtained from a Draft (by iterating it, or with view()) may change under
/// you if you keep writing. Read what you need from it first.
///
/// A Draft is only usable until its transaction ends, whether it commits
/// or aborts. Using it afterward, to read or to write, throws UsageError.
/// So does using a View or sequence that came from it.
class Draft : public Readable<Draft> {
public:
    /// A Draft that refers to nothing. Using it throws UsageError.
    Draft() = default;

    /// Where in the moment this Draft points. Empty for the moment itself.
    Path path() const;

    /// The value here as it is right now, read-only. Like the Draft, the
    /// View expires when the transaction ends.
    View view() const;

    /// Reads the whole value into memory, as it is right now.
    Value materialize() const;

    /// The low-level write cursor at this location, for what this API
    /// doesn't cover, such as streaming a large byte string with
    /// WriteCursor::writer(). Missing maps on the way here are created,
    /// as assoc_in would. The cursor is valid until the next write through
    /// this API. Throws TypeError for a location inside a set.
    WriteCursor write_cursor() const;

private:
    friend class Readable<Draft>;
    friend class Store;
    friend struct detail::Access;
    // null for a default-constructed Draft
    std::shared_ptr<detail::TxState> tx_;
    Path path_;
};

/// Compares the Draft's current value, as for View.
bool operator==(const Draft &a, const Value &b);
bool operator!=(const Draft &a, const Value &b);
bool operator==(const Value &a, const Draft &b);
bool operator!=(const Value &a, const Draft &b);

/// Prints the Draft's current value.
std::ostream &operator<<(std::ostream &out, const Draft &draft);

/// One entry of a map.
struct Entry {
    std::string key;
    View val;
};

/// A single-pass sequence of Views, returned by seq and vals. Use it in a
/// range-for, once:
///
///     for (xitdb::View v : vals(m)) ...
class Seq {
public:
    Seq(Seq &&) noexcept;
    Seq &operator=(Seq &&) noexcept;
    ~Seq();

    class Iterator;
    struct Sentinel {};
    /// The iterator points into the sequence, so the sequence must be a
    /// named object or the range of a range-for, which outlives the loop.
    Iterator begin() &;
    Iterator begin() && = delete;
    Sentinel end();

private:
    friend struct detail::Access;
    Seq();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// A single-pass sequence of map entries, returned by entries:
///
///     for (const auto &[key, val] : entries(m)) ...
class Entries {
public:
    Entries(Entries &&) noexcept;
    Entries &operator=(Entries &&) noexcept;
    ~Entries();

    class Iterator;
    struct Sentinel {};
    /// The iterator points into the sequence, so the sequence must be a
    /// named object or the range of a range-for, which outlives the loop.
    Iterator begin() &;
    Iterator begin() && = delete;
    Sentinel end();

private:
    friend struct detail::Access;
    Entries();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// the store

/// The moments of a Store, oldest first. Returned by Store::history.
///
///     for (xitdb::View moment : db.history()) ...
///     db.history()[0]      // the first moment
///     db.history()[-1]     // the latest
///
/// A History covers the moments that existed when it was made; moments
/// added afterward aren't part of it. It stays valid if the Store is moved,
/// but not after the Store is destroyed.
class History {
public:
    /// The number of moments.
    uint64_t size() const;
    bool empty() const;

    /// Negative indexes count from the end. Throws std::out_of_range.
    /// `index` is an index (a Key made from an integer: a name throws
    /// TypeError, and an unsigned value above INT64_MAX throws
    /// std::out_of_range rather than wrapping around).
    View operator[](const Key &index) const;

    /// A forward iterator of Views. begin() and end() have the same type.
    class Iterator;
    Iterator begin() const;
    Iterator end() const;

private:
    friend class Store;
    friend struct detail::Access;
    explicit History(std::optional<ReadCursor> list);
    // the history list as it was committed when this was made (nullopt for
    // a new database), so that later writes to the list don't show
    std::optional<ReadCursor> list_;
    uint64_t size_;
};

/// A database. It has one current value, which is replaced as a whole by a
/// transaction and never changed in place. Every value it ever had (a
/// "moment") is kept and stays readable.
///
///     xitdb::Store db = xitdb::Store::open("main.db");
///     db.reset(Map{{"count", 0}});              // moment 0
///     db.swap(update, "count", inc);            // moment 1
///     db.deref();                               // {"count" 1}
///     db.deref_at(0);                           // {"count" 0}
///
/// On disk, a Store is an ordinary xitdb database whose top-level value is
/// an ArrayList of moments, which is the layout xitdb recommends. A
/// database made with the low-level API in that layout can be opened as a
/// Store, and the other way around; see "Storage layout" in API.md.
///
/// Threads: reading from many threads at once is safe and needs no locks,
/// as long as each thread has its own Store. Open one per reader thread
/// with FileOptions::readOnly; it sees each new moment as it is committed.
/// One Store, and the Views, Drafts and sequences made from it, must not be
/// used from two threads at the same time, even if both only read. An
/// in-memory Store can't be opened twice, so share its data as a Value, as
/// a copy (Store::memory with its bytes), or under a mutex. See "Threads"
/// in API.md.
///
/// A Store can be moved; Views stay valid.
class Store {
public:
    /// Opens a database file, creating it if it doesn't exist. The file is
    /// locked for writing until the Store is destroyed, unless `opts` says
    /// otherwise.
    static Store open(const std::string &path, const FileOptions &opts = {});

    /// Creates an in-memory database, optionally starting with the bytes
    /// of an existing one (see Database::memoryBytes).
    /// `hash_id` names the hash algorithm in the header of a new one.
    static Store memory(std::string_view bytes = {}, const std::array<char, 4> &hash_id = {'s', 'h', 'a', '1'});

    /// Takes over a Database that is already open. Throws
    /// xitdb::Error("UnexpectedTag") if its top-level value is something
    /// other than a history list (or nothing yet).
    explicit Store(Database db);

    /// The Database underneath, for replication, compaction, the header,
    /// and anything else in xitdb.hpp. A Store keeps no state of its own
    /// besides the Database, so changes made through it (such as
    /// applyReplicated) are seen at once.
    Database &database();
    const Database &database() const;

    /// Reads and writes names and strings through `codec` from now
    /// on. Choose it right after opening, for example from the hash ID in
    /// `database().header()`. The codec must outlive the Store. It isn't
    /// recorded in the file, and a compacted copy has to be given it again.
    void use_codec(const Codec &codec);

    /// The number of moments. 0 for a new database.
    uint64_t count() const;

    /// The current value: the latest moment. nil for a new database.
    View deref() const;
    /// The same as deref().
    View operator*() const;

    /// The value at a moment. Negative indexes count from the end, so
    /// deref_at(-1) is the current value and deref_at(-2) the one before.
    /// Throws std::out_of_range if there is no such moment.
    ///
    /// `index` is an index (a Key made from an integer: a name throws
    /// TypeError, and an unsigned value above INT64_MAX throws
    /// std::out_of_range rather than wrapping around).
    View deref_at(const Key &index) const;

    /// All the moments, oldest first.
    History history() const;

    /// Runs `fn` in a transaction, and commits the result as a new moment.
    ///
    /// `fn` is called with a Draft of the new moment, which starts out as
    /// the current value. That costs nothing: the new moment shares all of
    /// its data with the old one until it is written to, and then only
    /// what changes is written.
    ///
    ///     db.transact([&](xitdb::Draft m) {
    ///         assoc_in(m, {"users", "alice", "age"}, 31);
    ///         update(m, "edits", inc);
    ///     });
    ///
    /// What `fn` returns decides the new moment:
    ///
    ///   nothing, or a Draft    the moment as `fn` left it. Which Draft is
    ///                          returned makes no difference, so `return
    ///                          assoc(m, "k", 1);` means the same as the
    ///                          statement alone.
    ///   a View, or anything    that value replaces the moment entirely.
    ///   a Value is made from   To make part of the moment the whole of it,
    ///                          return a view: `return m["child"].view();`
    ///
    /// Nothing is visible to readers until `fn` returns. If `fn` throws, no
    /// moment is added and the Store's value is unchanged, and the
    /// exception is rethrown from here.
    ///
    /// Every call adds a moment, even if `fn` changes nothing.
    ///
    /// Transactions don't nest: calling transact, swap or reset from inside
    /// `fn` throws xitdb::Error("NestedTopLevelWrite"). Reading the Store
    /// from inside `fn` is fine, and shows the last committed value.
    ///
    /// Returns the new current value.
    template <class Fn>
    View transact(Fn &&fn);

    /// A transaction that calls `f(draft, args...)`: it swaps the current
    /// value for the one `f` makes of it. (Nothing to do with std::swap.)
    /// Made for the functions in xitdb::core, which all take what they
    /// change as their first argument:
    ///
    ///     db.swap(assoc, "name", "Alice");
    ///     db.swap(assoc_in, Path{"users", "alice", "age"}, 31);
    ///     db.swap(update, "count", inc);
    ///
    /// Otherwise the same as transact, including what `f` may return.
    /// Returns the new current value.
    template <class F, class... Args>
    View swap(F &&f, Args &&...args);

    /// Replaces the current value with one you supply. Adds a moment.
    ///
    ///     db.reset(Map{{"users", Map{}}, {"version", 1}});
    ///
    /// Returns the new current value.
    View reset(const Value &value);

    /// Makes a value that is already in this Store the current one. The
    /// data is shared, not copied, so this costs a few bytes no matter how
    /// large the value is. Undo is one line:
    ///
    ///     db.reset(db.deref_at(-2));
    ///
    /// Throws UsageError if the View belongs to another Store. Materialize
    /// it first to copy it across.
    View reset(const View &view);
    /// Publish an edited snapshot from this store, sharing untouched data.
    View reset(const Edit &edit);

    /// Writes the current value alone to a new database file, leaving out
    /// the history and everything only it refers to. Returns the new
    /// Store, which has one moment (or none, if this Store has none). This
    /// Store is unchanged.
    ///
    /// Throws UsageError if anything already exists at `path`, rather than
    /// overwrite it. (Database::compact, underneath, truncates its target.)
    /// The check is made just before compacting and is not atomic: a file
    /// that another process creates at `path` in between is overwritten.
    Store compact(const std::string &path);

private:
    friend struct detail::Access;
    mutable Database db_;
};

// the core functions

/// The vocabulary: about thirty short functions for reading and changing
/// values. Their names and behavior come from Clojure's core library, so a
/// few are abbreviations: assoc ("associate") sets a key, dissoc removes
/// one, conj ("conjoin") adds an item, disj removes a set member, and the
/// _in variants follow a path of keys into nested data.
///
///     using namespace xitdb::core;
///
/// brings in just these names. They are also in xitdb itself, so
/// `xitdb::assoc(...)` works without the using-directive.
///
/// Each is a function object rather than a function, so that it can be
/// passed as an argument: `db.swap(assoc, "k", 1)`, `update(m, "tags",
/// conj, "new")`. (A consequence: argument-dependent lookup doesn't find
/// them, so use one of the two spellings above. And since `get`, `count`,
/// `merge` and others are also names in std, don't combine this
/// using-directive with `using namespace std`.)
///
/// The read functions take a View or a Draft. Five of them (get, get_in,
/// contains, count, empty) also take a Value. The write functions take a
/// Draft, change what it refers to, and return it.
///
/// Three rules hold throughout:
///
///   nil is empty.     Reading from nil gives nil, 0 or false. Writing to
///                     nil creates the collection the write implies: a Map
///                     for assoc and merge, a Vec for conj and into.
///   Kinds are checked. Using a key that a collection can't have (a name on
///                     a Vec, an index on a Map or a set), or a collection
///                     operation on a scalar, throws TypeError: a key that
///                     can't be there is a mistake, not missing data.
///   Indexes may be negative, counting from the end: -1 is the last item.
///
/// For readers who know clojure.core, where the names match but the
/// behavior doesn't:
///
///   conj   appends to a List (Clojure's lists grow at the front)
///   pop    removes the last item of a List (Clojure's, the first)
///   seq    doesn't take a map; use entries, keys or vals
///   empty  is the predicate, Clojure's `empty?`
///   get    throws TypeError for a key of the wrong kind, where Clojure's
///          returns nil
inline namespace core {

// reads

struct get_fn {
    /// The value at `key`, or nil if there is none.
    ///
    ///   Map, SortedMap    the value for a name
    ///   Vec, List         the item at an index. nil if out of range.
    ///   Set, SortedSet    the member itself, for a name that is one
    ///   nil               nil
    ///
    /// Given a Draft, returns a Draft for that location. It can be written
    /// to even if nothing is there yet (unless it is inside a set).
    template <class S>
    S operator()(const Readable<S> &coll, const Key &key) const;
    Value operator()(const Value &coll, const Key &key) const;
    Edit operator()(const Edit &coll, const Key &key) const;
};
inline constexpr get_fn get{};

struct get_in_fn {
    /// Follows `path` with get, one key at a time. An empty path gives
    /// `coll` itself. A path can be any length.
    ///
    ///     get_in(moment, {"users", "alice", "emails", 0})
    template <class S>
    S operator()(const Readable<S> &coll, const Path &path) const;
    Value operator()(const Value &coll, const Path &path) const;
    Edit operator()(const Edit &coll, const Path &path) const;
};
inline constexpr get_in_fn get_in{};

struct contains_fn {
    /// Whether `key` is present: a name that is a key of a map or a member
    /// of a set, or an index within a Vec or List. False for nil. A key
    /// whose value is nil is present.
    template <class S>
    bool operator()(const Readable<S> &coll, const Key &key) const;
    bool operator()(const Value &coll, const Key &key) const;
    bool operator()(const Edit &coll, const Key &key) const;
};
inline constexpr contains_fn contains{};

struct count_fn {
    /// The number of items in a collection, or of bytes in a String. 0 for
    /// nil. Throws TypeError for other scalars.
    ///
    /// Constant time once the collection is found, except for a hash map
    /// or set that was written through the low-level API without a count,
    /// which has to be walked.
    template <class S>
    uint64_t operator()(const Readable<S> &coll) const;
    uint64_t operator()(const Value &coll) const;
    uint64_t operator()(const Edit &coll) const;
};
inline constexpr count_fn count{};

struct empty_fn {
    /// count(coll) == 0, but never walks a collection to find out.
    template <class S>
    bool operator()(const Readable<S> &coll) const;
    bool operator()(const Value &coll) const;
};
inline constexpr empty_fn empty{};

struct nth_fn {
    /// The item at `index` of a Vec or List, or the member at that rank of
    /// a SortedSet. Unlike get, throws std::out_of_range if there is none
    /// (which includes any index into nil).
    ///
    /// Always a View, also for a Draft: to write to an item, use
    /// `draft[index]`.
    ///
    /// `index` is an index (a Key made from an integer: a name throws
    /// TypeError, and an unsigned value above INT64_MAX throws
    /// std::out_of_range rather than wrapping around).
    template <class S>
    View operator()(const Readable<S> &coll, const Key &index) const;
};
inline constexpr nth_fn nth{};

struct first_fn {
    /// The first item of a Vec or List, as a View. nil if it is empty or
    /// nil.
    template <class S>
    View operator()(const Readable<S> &coll) const;
};
inline constexpr first_fn first{};

struct last_fn {
    /// The last item of a Vec or List, as a View. nil if it is empty or
    /// nil.
    template <class S>
    View operator()(const Readable<S> &coll) const;
};
inline constexpr last_fn last{};

struct seq_fn {
    /// The items of a Vec or List, or the members of a Set or SortedSet,
    /// in order. Iterating a View or Draft directly does the same; this
    /// form is for starting part way.
    template <class S>
    Seq operator()(const Readable<S> &coll) const;

    /// The same, starting at `from`:
    ///
    ///   an index    for a Vec, List or SortedSet, starts at that position
    ///               (for a SortedSet, that rank). Past the end gives an
    ///               empty sequence; a negative index before the start
    ///               throws std::out_of_range.
    ///   a name      for a SortedSet, starts at the first member >= `from`
    ///
    ///     for (xitdb::View line : seq(lines, 5000)) ...
    template <class S>
    Seq operator()(const Readable<S> &coll, const Key &from) const;
};
inline constexpr seq_fn seq{};

struct entries_fn {
    /// The entries of a Map or SortedMap. A SortedMap's come in key order,
    /// a Map's in no particular order. Nothing for nil.
    ///
    ///     for (const auto &[key, val] : entries(get(m, "users"))) ...
    ///
    /// Throws TypeError (when the entry is reached) for a map entry whose
    /// key was never stored, which only the low-level API can produce.
    template <class S>
    Entries operator()(const Readable<S> &coll) const;

    /// The entries of a SortedMap starting at `from`: the first key >=
    /// a name, or the entry at a rank for an index (so 100 starts at the
    /// 101st entry). This is how to page through an index or scan a key
    /// prefix.
    template <class S>
    Entries operator()(const Readable<S> &coll, const Key &from) const;
};
inline constexpr entries_fn entries{};

struct keys_fn {
    /// The keys of a Map or SortedMap, in the order entries gives them.
    /// Reads them all; for a very large map, iterate entries instead.
    template <class S>
    std::vector<std::string> operator()(const Readable<S> &coll) const;
};
inline constexpr keys_fn keys{};

struct vals_fn {
    /// The values of a Map or SortedMap, in the order entries gives them.
    /// Unlike entries and keys, works for entries whose key was never
    /// stored.
    template <class S>
    Seq operator()(const Readable<S> &coll) const;
};
inline constexpr vals_fn vals{};

struct rank_fn {
    /// For a SortedMap or SortedSet: the number of keys less than `key`
    /// (a name), which is the position `key` has, or would have if it were
    /// added. Takes logarithmic time.
    template <class S>
    uint64_t operator()(const Readable<S> &coll, const Key &key) const;
};
inline constexpr rank_fn rank{};

struct materialize_fn {
    /// Reads a whole value into memory. The kinds are preserved: a List
    /// comes back as a List, a SortedMap as a SortedMap.
    template <class S>
    Value operator()(const Readable<S> &value) const;
    Value operator()(const Edit &coll) const;
};
inline constexpr materialize_fn materialize{};

struct identical_fn {
    /// Whether two Views are the very same data in the same database, not
    /// merely equal. Constant time. True after an undo, for instance:
    ///
    ///     db.reset(db.deref_at(-2));
    ///     identical(db.deref(), db.deref_at(-3))   // true
    ///
    /// Numbers and strings of up to 8 bytes are stored inline, so equal
    /// ones are identical too. Any two nils are identical. Views of
    /// different databases never are.
    bool operator()(const View &a, const View &b) const;
};
inline constexpr identical_fn identical{};

// writes
//
// A Draft is edited in place and returned. assoc, assoc_in, update,
// update_in, dissoc and conj also accept a Value (returning a new Value)
// or a committed View or Edit (returning an Edit). Use Store::swap to
// change the current value. Use an Edit for a preview or a branch.
//
// On a committed View or Edit, update and update_in pass the selected
// Edit to the six functions above and to callbacks with an explicit Edit
// parameter. Otherwise they materialize the selection. As on a Value,
// generic lambdas get a Value and typed callbacks can ask for a scalar
// or optional. The return value replaces the selection. An Edit or a
// committed View can be shared, just as with assoc, assoc_in and conj.
//
// On an Edit, conj can append an Edit or a committed View. For sets it
// copies the string at once, even from a View of another Store.
//
// A Draft accepts a Value (so any literal), a View, or another Draft:
//
//   a Value   is written out in full. Writing a collection always replaces
//             what was there; it is never merged into it.
//   a View    of this Store is shared, not copied: both places then refer
//             to the same data, and no part of it is written again. A View
//             of another Store throws UsageError. A nil View (a missing
//             value) writes nil.
//   a Draft   is shared the same way.
//
// What gets written is the source as it was when the function was called,
// even if the write itself changes it. So `assoc(m, "backup", m)` stores
// the map as it was, without a "backup" key, and never a map that contains
// itself.
//
// Sharing data that this transaction made (a Draft, or a View obtained from
// one) freezes the transaction at that point: what has been written so far
// becomes immutable, and later writes to either place copy what they change
// instead of showing up in the other. (The low-level API leaves this to
// you, with Database::freeze. Here it is never needed.)

struct assoc_fn {
    /// Sets the value at `key`.
    ///
    ///   Map, SortedMap    adds or replaces the entry for a name
    ///   Vec, List         replaces the item at an index. An index equal to
    ///                     the count appends. Beyond that, or before the
    ///                     start, throws std::out_of_range.
    ///   nil               becomes a Map with that entry (for a name; an
    ///                     index on nil throws TypeError, since an index
    ///                     never creates a collection)
    ///
    /// Throws TypeError for sets (use conj) and scalars.
    ///
    ///     assoc(m, "name", "Alice");
    ///     assoc(m, "address", Map{{"city", "Paris"}});
    ///     assoc(m, "backup", get(db.deref(), "address"));   // shared
    Draft operator()(const Draft &coll, const Key &key, const Value &val) const;
    Draft operator()(const Draft &coll, const Key &key, const View &val) const;
    Draft operator()(const Draft &coll, const Key &key, const Draft &val) const;
    [[nodiscard]] Value operator()(const Value &coll, const Key &key, const Value &val) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Key &key, const Value &val) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Key &key, const Edit &val) const;
};
inline constexpr assoc_fn assoc{};

struct assoc_in_fn {
    /// Sets the value at the end of `path`. Levels that are missing (or
    /// nil) on the way become Maps, so a deep value can be set in one go:
    ///
    ///     assoc_in(m, {"users", "alice", "age"}, 31);
    ///
    /// Each step follows the rules of assoc, so an index can append to a
    /// Vec or List (an index equal to its count makes a new item) but
    /// can't create one. An empty path replaces `coll` itself.
    Draft operator()(const Draft &coll, const Path &path, const Value &val) const;
    Draft operator()(const Draft &coll, const Path &path, const View &val) const;
    Draft operator()(const Draft &coll, const Path &path, const Draft &val) const;
    [[nodiscard]] Value operator()(const Value &coll, const Path &path, const Value &val) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Path &path, const Value &val) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Path &path, const Edit &val) const;
};
inline constexpr assoc_in_fn assoc_in{};

struct dissoc_fn {
    /// Removes the entry for `key` (a name) from a Map or SortedMap. Does
    /// nothing if it isn't there, or if `coll` is nil. Throws TypeError for
    /// anything else (use disj for sets, remove_at for a List).
    Draft operator()(const Draft &coll, const Key &key) const;
    [[nodiscard]] Value operator()(const Value &coll, const Key &key) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Key &key) const;
};
inline constexpr dissoc_fn dissoc{};

struct update_fn {
    /// Changes the value at `key` by applying `f` to it, with `args` after
    /// it if there are any. On a Draft, what `f` receives depends on what
    /// it accepts:
    ///
    ///   1. If `f(draft, args...)` is a valid call, `f` gets the Draft for
    ///      that location and changes it in place. Every write function
    ///      here is called this way, so they compose:
    ///
    ///        update(m, "tags", conj, "admin");
    ///        update(m, "users", dissoc, "bob");
    ///        update(m, "lines", [](xitdb::Draft lines) { ... });
    ///
    ///   2. Otherwise, `f` gets the current value converted to the type of
    ///      its first parameter, and what it returns is written back:
    ///
    ///        update(m, "count", [](int64_t n) { return n + 1; });
    ///        update(m, "name", [](std::string s) { return s + "!"; });
    ///        update(m, "hits", [](std::optional<int64_t> n) { return n.value_or(0) + 1; });
    ///        update(m, "total", [](xitdb::View v) { return v.as<double>() * 2; });
    ///
    ///      The parameter may be a View, or any type as<T>() converts to.
    ///      std::optional<T> is how to give a missing value a default.
    ///
    ///      For this, `f` must be a lambda (not a generic one), a function
    ///      pointer, or an object with a single, non-template operator():
    ///      something whose first parameter has one type. Anything else
    ///      fails to compile with a message saying so.
    ///
    /// A generic lambda, `[](auto x) { ... }`, accepts a Draft and so is
    /// called the first way; its body has to compile for a Draft.
    ///
    /// In both cases, if `f` returns something other than void or a Draft,
    /// that is written at `key`, as assoc would.
    template <class F, class... Args>
    Draft operator()(const Draft &coll, const Key &key, F &&f, Args &&...args) const;
    template <class F, class... Args>
    [[nodiscard]] Value operator()(const Value &coll, const Key &key, F &&f, Args &&...args) const;
    template <class F, class... Args>
    [[nodiscard]] Edit operator()(const Edit &coll, const Key &key, F &&f, Args &&...args) const;
};
inline constexpr update_fn update{};

struct update_in_fn {
    /// update, at the end of a path. Missing levels become Maps, as for
    /// assoc_in.
    ///
    ///     update_in(m, {"users", "alice", "age"}, inc);
    template <class F, class... Args>
    Draft operator()(const Draft &coll, const Path &path, F &&f, Args &&...args) const;
    template <class F, class... Args>
    [[nodiscard]] Value operator()(const Value &coll, const Path &path, F &&f, Args &&...args) const;
    template <class F, class... Args>
    [[nodiscard]] Edit operator()(const Edit &coll, const Path &path, F &&f, Args &&...args) const;
};
inline constexpr update_in_fn update_in{};

struct conj_fn {
    /// Adds one item to a collection.
    ///
    ///   Vec, List         appends it
    ///   Set, SortedSet    adds the member, which must be a String. Does
    ///                     nothing if it is already there. A Draft accepts
    ///                     a View or Draft of a string from the same Store
    ///                     and writes the member's bytes.
    ///   nil               becomes a Vec with that item
    ///
    /// Throws TypeError for maps (use assoc) and scalars.
    ///
    /// The item is added as one thing: conj(v, Vec{1, 2}) appends a vector.
    /// To add each item of a collection, use into.
    Draft operator()(const Draft &coll, const Value &val) const;
    Draft operator()(const Draft &coll, const View &val) const;
    Draft operator()(const Draft &coll, const Draft &val) const;
    [[nodiscard]] Value operator()(const Value &coll, const Value &val) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Value &val) const;
    [[nodiscard]] Edit operator()(const Edit &coll, const Edit &val) const;
};
inline constexpr conj_fn conj{};

struct into_fn {
    /// Adds every item of `from` to `coll`, with conj. `from` is a Vec,
    /// List, Set or SortedSet. If it is empty or nil, nothing happens (and
    /// a nil `coll` stays nil).
    ///
    ///     into(m["tags"], Set{"a", "b"});
    ///     into(m["log"], get(db.deref_at(0), "log"));
    ///
    /// `from` is read as it was when the function was called, so a
    /// collection can be added to itself: into(v, v) doubles it.
    Draft operator()(const Draft &coll, const Value &from) const;
    Draft operator()(const Draft &coll, const View &from) const;
    Draft operator()(const Draft &coll, const Draft &from) const;
};
inline constexpr into_fn into{};

struct merge_fn {
    /// Sets every entry of `from` in `coll`, with assoc. `from` is a Map or
    /// SortedMap. Entries of `coll` that `from` doesn't have are kept. If
    /// `from` is empty or nil, nothing happens (and a nil `coll` stays
    /// nil); otherwise a nil `coll` becomes a Map.
    ///
    ///     merge(m["settings"], Map{{"theme", "dark"}, {"lang", "fr"}});
    ///
    /// Like into, reads `from` as it was when the function was called.
    Draft operator()(const Draft &coll, const Value &from) const;
    Draft operator()(const Draft &coll, const View &from) const;
    Draft operator()(const Draft &coll, const Draft &from) const;
};
inline constexpr merge_fn merge{};

struct disj_fn {
    /// Removes a member (a name) from a Set or SortedSet. Does nothing if
    /// it isn't there, or if `coll` is nil.
    Draft operator()(const Draft &coll, const Key &member) const;
};
inline constexpr disj_fn disj{};

struct pop_fn {
    /// Removes the last item of a Vec or List. Throws std::out_of_range if
    /// it is empty or nil.
    Draft operator()(const Draft &coll) const;
};
inline constexpr pop_fn pop{};

// writes that only a List can do cheaply

struct insert_at_fn {
    /// Inserts an item into a List before the one at `index`, moving the
    /// rest up. An index equal to the count appends. Throws
    /// std::out_of_range beyond that.
    ///
    /// Throws TypeError for a Vec, which can only grow at its end, and for
    /// nil. Store the collection as a List if it needs this.
    ///
    /// `index` is an index (a Key made from an integer: a name throws
    /// TypeError, and an unsigned value above INT64_MAX throws
    /// std::out_of_range rather than wrapping around).
    Draft operator()(const Draft &list, const Key &index, const Value &val) const;
    Draft operator()(const Draft &list, const Key &index, const View &val) const;
    Draft operator()(const Draft &list, const Key &index, const Draft &val) const;
};
inline constexpr insert_at_fn insert_at{};

struct remove_at_fn {
    /// Removes the item at `index` from a List, moving the rest down.
    /// Throws std::out_of_range if there is no such item, and TypeError
    /// for a Vec or nil.
    ///
    /// `index` is an index (a Key made from an integer: a name throws
    /// TypeError, and an unsigned value above INT64_MAX throws
    /// std::out_of_range rather than wrapping around).
    Draft operator()(const Draft &list, const Key &index) const;
};
inline constexpr remove_at_fn remove_at{};

struct slice_fn {
    /// Keeps only `size` items starting at `offset`, dropping the rest.
    /// For a List, any range; nothing is copied. For a Vec, `offset` must
    /// be 0 (a Vec can only be cut at its end), else TypeError. Throws
    /// std::out_of_range if the range reaches past the end. nil counts as
    /// empty, so only slice(nil, 0, 0) works, and does nothing.
    Draft operator()(const Draft &coll, uint64_t offset, uint64_t size) const;
};
inline constexpr slice_fn slice{};

struct concat_fn {
    /// Appends all of another List to a List, without copying its items:
    /// the two share them. `other` is a View or Draft of a List in this
    /// Store, read as it was when the function was called. Throws TypeError
    /// if either is a Vec, or if `list` is nil; a nil `other` adds nothing.
    ///
    ///     // move the last 100 lines of a longer document to the top
    ///     xitdb::View before = get(db.deref(), "lines");
    ///     db.swap(update, "lines", [&](xitdb::Draft lines) {
    ///         const uint64_t n = count(lines);
    ///         slice(lines, n - 100, 100);
    ///         concat(lines, before);
    ///         slice(lines, 0, n);
    ///     });
    Draft operator()(const Draft &list, const View &other) const;
    Draft operator()(const Draft &list, const Draft &other) const;
};
inline constexpr concat_fn concat{};

// functions to pass to update

struct inc_fn {
    /// The number plus one: an Int or Uint stays what it is, a Float gets
    /// 1.0 added. Throws TypeError for anything else, including nil, and
    /// std::overflow_error at the top of the integer's range.
    ///
    ///     update(m, "count", inc);
    template <class S>
    Value operator()(const Readable<S> &n) const;
    Value operator()(const Value &n) const;
};
inline constexpr inc_fn inc{};

struct dec_fn {
    /// The number minus one. Throws std::overflow_error at the bottom of
    /// the integer's range, which for a Uint is 0.
    template <class S>
    Value operator()(const Readable<S> &n) const;
    Value operator()(const Value &n) const;
};
inline constexpr dec_fn dec{};

} // namespace core

} // namespace xitdb

// ---------------------------------------------------------------------------
// implementation
// ---------------------------------------------------------------------------

namespace xitdb {

inline const char *kind_name(Kind kind) {
    switch (kind) {
    case Kind::Nil: return "nil";
    case Kind::Bool: return "bool";
    case Kind::Int: return "int";
    case Kind::Uint: return "uint";
    case Kind::Float: return "float";
    case Kind::String: return "string";
    case Kind::Vec: return "vec";
    case Kind::List: return "list";
    case Kind::Map: return "map";
    case Kind::Set: return "set";
    case Kind::SortedMap: return "sorted-map";
    case Kind::SortedSet: return "sorted-set";
    }
    return "?";
}

namespace detail {

[[noreturn]] inline void typeError(const std::string &message) { throw TypeError("xitdb: " + message); }

/// "vec(): expected vec, got map"
[[noreturn]] inline void kindMismatch(const char *op, Kind expected, Kind actual) {
    typeError(std::string(op) + ": expected " + kind_name(expected) + ", got " + kind_name(actual));
}

} // namespace detail

namespace detail {

/// The implementation's way into the private parts of the API's classes.
struct Access {
    template <class T>
    static T scalarAs(const Value &v);
    /// The string inside a String Value, without copying it.
    static const std::string &stringOf(const Value &v) { return std::get<std::string>(v.v_); }

    // views and drafts
    static std::optional<ReadCursor> cursorOf(const View &view);
    static std::optional<ReadCursor> cursorOf(const Draft &draft);
    static const std::shared_ptr<TxState> &tokenOf(const View &view) { return view.tx_; }
    static const std::shared_ptr<TxState> &tokenOf(const Draft &draft) { return draft.tx_; }
    static View makeView(std::optional<ReadCursor> cursor, std::shared_ptr<TxState> tx);
    static Draft makeDraft(std::shared_ptr<TxState> tx, Path path);
    static TxState &txOf(const Draft &draft);
    static const Path &pathOf(const Draft &draft) { return draft.path_; }
    static View child(const View &view, const Key &key);
    static Draft child(const Draft &draft, const Key &key);

    // sequences
    static Seq makeSeq(Walk walk);
    static Entries makeEntries(Walk walk);

    // the store
    template <class Fn>
    static void transact(Database &db, Fn &fn);
    static ReadCursor root(xitdb_db *db);
};

} // namespace detail

// values

inline Value::Value() : v_(Nil{}) {}
inline Value::Value(Nil) : v_(Nil{}) {}
inline Value::Value(BoolTag, bool b) : v_(b) {}
inline Value::Value(IntTag, int64_t n) : v_(n) {}
inline Value::Value(UintTag, uint64_t n) : v_(n) {}
inline Value::Value(double d) : v_(d) {}
inline Value::Value(float d) : v_(static_cast<double>(d)) {}
inline Value::Value(const char *s) {
    if (!s) throw UsageError("xitdb: null const char * used as a string");
    v_ = std::string(s);
}
inline Value::Value(std::string s) : v_(std::move(s)) {}
inline Value::Value(std::string_view s) : v_(std::string(s)) {}
inline Value::Value(Vec vec) : v_(std::make_shared<const Vec>(std::move(vec))) {}
inline Value::Value(List list) : v_(std::make_shared<const List>(std::move(list))) {}
inline Value::Value(Map map) : v_(std::make_shared<const Map>(std::move(map))) {}
inline Value::Value(Set set) : v_(std::make_shared<const Set>(std::move(set))) {}
inline Value::Value(SortedMap map) : v_(std::make_shared<const SortedMap>(std::move(map))) {}
inline Value::Value(SortedSet set) : v_(std::make_shared<const SortedSet>(std::move(set))) {}

inline Value &Value::operator=(const Value &other) {
    Value copy(other);
    v_.swap(copy.v_);
    return *this;
}

inline Value &Value::operator=(Value &&other) noexcept {
    Value taken(std::move(other));
    v_.swap(taken.v_);
    return *this;
}

inline Kind Value::kind() const {
    // the alternatives of v_ are in the order of Kind
    return static_cast<Kind>(v_.index());
}

inline bool Value::is_nil() const { return kind() == Kind::Nil; }

namespace detail {

template <class A, class B>
bool equalSequences(const A &a, const B &b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

template <class A, class B>
bool equalMaps(const A &a, const B &b) {
    if (a.size() != b.size()) return false;
    auto i = a.begin();
    auto j = b.begin();
    for (; i != a.end(); ++i, ++j) {
        if (i->first != j->first || i->second != j->second) return false;
    }
    return true;
}

template <class A, class B>
bool equalSets(const A &a, const B &b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

} // namespace detail

inline bool operator==(const Value &a, const Value &b) {
    const Kind ka = a.kind();
    const Kind kb = b.kind();
    auto isInteger = [](Kind k) { return k == Kind::Int || k == Kind::Uint; };
    if (isInteger(ka) && isInteger(kb)) {
        if (ka == kb) return a.v_ == b.v_;
        const int64_t i = ka == Kind::Int ? std::get<int64_t>(a.v_) : std::get<int64_t>(b.v_);
        const uint64_t u = ka == Kind::Uint ? std::get<uint64_t>(a.v_) : std::get<uint64_t>(b.v_);
        return i >= 0 && static_cast<uint64_t>(i) == u;
    }
    auto family = [](Kind k) {
        switch (k) {
        case Kind::List: return Kind::Vec;
        case Kind::SortedMap: return Kind::Map;
        case Kind::SortedSet: return Kind::Set;
        default: return k;
        }
    };
    if (family(ka) != family(kb)) return false;
    switch (family(ka)) {
    case Kind::Nil: return true;
    case Kind::Bool: return std::get<bool>(a.v_) == std::get<bool>(b.v_);
    case Kind::Float: return std::get<double>(a.v_) == std::get<double>(b.v_);
    case Kind::String: return std::get<std::string>(a.v_) == std::get<std::string>(b.v_);
    case Kind::Vec: {
        const std::vector<Value> &x = ka == Kind::Vec ? static_cast<const std::vector<Value> &>(a.vec()) : a.list();
        const std::vector<Value> &y = kb == Kind::Vec ? static_cast<const std::vector<Value> &>(b.vec()) : b.list();
        return detail::equalSequences(x, y);
    }
    case Kind::Map: {
        using M = std::map<std::string, Value, std::less<>>;
        const M &x = ka == Kind::Map ? static_cast<const M &>(a.map()) : a.sorted_map();
        const M &y = kb == Kind::Map ? static_cast<const M &>(b.map()) : b.sorted_map();
        return detail::equalMaps(x, y);
    }
    case Kind::Set: {
        using S = std::set<std::string, std::less<>>;
        const S &x = ka == Kind::Set ? static_cast<const S &>(a.set()) : a.sorted_set();
        const S &y = kb == Kind::Set ? static_cast<const S &>(b.set()) : b.sorted_set();
        return detail::equalSets(x, y);
    }
    default: return false;
    }
}

inline bool operator!=(const Value &a, const Value &b) { return !(a == b); }

// printing

namespace detail {

inline void printString(std::ostream &out, std::string_view s) {
    static const char hex[] = "0123456789abcdef";
    out << '"';
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\n': out << "\\n"; break;
        case '\t': out << "\\t"; break;
        case '\r': out << "\\r"; break;
        default:
            if (c < 0x20 || c == 0x7f) {
                out << "\\u00" << hex[c >> 4] << hex[c & 0xf];
            } else {
                out << ch;
            }
        }
    }
    out << '"';
}

/// The shortest text that reads back as the same double, with a decimal
/// point or an exponent so that it never looks like an integer.
inline std::string formatFloat(double d) {
    if (std::isnan(d)) return "##NaN";
    if (std::isinf(d)) return d > 0 ? "##Inf" : "##-Inf";
    // streams with the classic locale, so that the point is always a point
    std::string text;
    for (int precision = 1; precision <= 17; precision++) {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::setprecision(precision) << d;
        text = out.str();
        std::istringstream in(text);
        in.imbue(std::locale::classic());
        double back = 0;
        if (in >> back && back == d) break;
    }
    if (text.find_first_of(".eE") == std::string::npos) text += ".0";
    return text;
}

} // namespace detail

inline std::ostream &operator<<(std::ostream &out, const Value &value) {
    switch (value.kind()) {
    case Kind::Nil: return out << "nil";
    case Kind::Bool: return out << (std::get<bool>(value.v_) ? "true" : "false");
    // std::to_string, not the stream, so that the stream's locale adds no separators
    case Kind::Int: return out << std::to_string(std::get<int64_t>(value.v_));
    case Kind::Uint: return out << std::to_string(std::get<uint64_t>(value.v_));
    case Kind::Float: return out << detail::formatFloat(std::get<double>(value.v_));
    case Kind::String: detail::printString(out, std::get<std::string>(value.v_)); return out;
    case Kind::Vec:
    case Kind::List: {
        const bool isVec = value.kind() == Kind::Vec;
        const std::vector<Value> &items = isVec ? static_cast<const std::vector<Value> &>(value.vec()) : value.list();
        out << (isVec ? '[' : '(');
        const char *sep = "";
        for (const Value &item : items) {
            out << sep << item;
            sep = " ";
        }
        return out << (isVec ? ']' : ')');
    }
    case Kind::Map:
    case Kind::SortedMap: {
        using M = std::map<std::string, Value, std::less<>>;
        const M &items = value.kind() == Kind::Map ? static_cast<const M &>(value.map()) : value.sorted_map();
        out << '{';
        const char *sep = "";
        for (const auto &entry : items) {
            out << sep;
            detail::printString(out, entry.first);
            out << ' ' << entry.second;
            sep = ", ";
        }
        return out << '}';
    }
    case Kind::Set:
    case Kind::SortedSet: {
        using S = std::set<std::string, std::less<>>;
        const S &members = value.kind() == Kind::Set ? static_cast<const S &>(value.set()) : value.sorted_set();
        out << "#{";
        const char *sep = "";
        for (const std::string &member : members) {
            out << sep;
            detail::printString(out, member);
            sep = " ";
        }
        return out << '}';
    }
    }
    return out;
}

inline std::string to_string(const Value &value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

// conversions

namespace detail {

template <class T>
struct IsOptional : std::false_type {};
template <class T>
struct IsOptional<std::optional<T>> : std::true_type {
    using type = T;
};

/// as<T> takes int8_t and uint8_t, but not char and the wide character types
template <class T>
inline constexpr bool isAsInteger = std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_same_v<T, char> &&
                                    !std::is_same_v<T, wchar_t> && !std::is_same_v<T, char16_t> &&
                                    !std::is_same_v<T, char32_t> && sizeof(T) <= sizeof(int64_t);

template <class T>
inline constexpr bool isScalarTarget = std::is_same_v<T, bool> || isAsInteger<T> || std::is_same_v<T, double> ||
                                       std::is_same_v<T, float> || std::is_same_v<T, std::string>;

template <class T>
constexpr bool isConvertTarget() {
    if constexpr (IsOptional<T>::value) {
        return isConvertTarget<typename IsOptional<T>::type>();
    } else {
        return isScalarTarget<T> || std::is_same_v<T, Value>;
    }
}

template <class T>
const char *targetName() {
    if constexpr (std::is_same_v<T, bool>) return "bool";
    else if constexpr (std::is_same_v<T, double>) return "double";
    else if constexpr (std::is_same_v<T, float>) return "float";
    else if constexpr (std::is_same_v<T, std::string>) return "std::string";
    else if constexpr (std::is_signed_v<T>) return "a signed integer type";
    else return "an unsigned integer type";
}

template <class T>
const char *acceptedKinds() {
    if constexpr (std::is_same_v<T, bool>) return "bool";
    else if constexpr (std::is_floating_point_v<T>) return "float, int or uint";
    else if constexpr (std::is_same_v<T, std::string>) return "string";
    else return "int or uint";
}

template <class T>
[[noreturn]] void conversionError(Kind actual) {
    typeError(std::string("as<") + targetName<T>() + ">: expected " + acceptedKinds<T>() + ", got " + kind_name(actual));
}

/// Whether a value of kind `kind` can become a T. Says nothing about range.
template <class T>
bool accepts(Kind kind) {
    if constexpr (std::is_same_v<T, bool>) return kind == Kind::Bool;
    else if constexpr (std::is_floating_point_v<T>) return kind == Kind::Float || kind == Kind::Int || kind == Kind::Uint;
    else if constexpr (std::is_same_v<T, std::string>) return kind == Kind::String;
    else return kind == Kind::Int || kind == Kind::Uint;
}

template <class T, class N>
T checkedInteger(N n) {
    bool fits;
    if constexpr (std::is_signed_v<N>) {
        if constexpr (std::is_signed_v<T>) {
            fits = n >= static_cast<int64_t>(std::numeric_limits<T>::min()) && n <= static_cast<int64_t>(std::numeric_limits<T>::max());
        } else {
            fits = n >= 0 && static_cast<uint64_t>(n) <= static_cast<uint64_t>(std::numeric_limits<T>::max());
        }
    } else {
        fits = n <= static_cast<uint64_t>(std::numeric_limits<T>::max());
    }
    if (!fits) typeError(std::string("as<") + targetName<T>() + ">: " + std::to_string(n) + " is out of range");
    return static_cast<T>(n);
}

} // namespace detail

/// A scalar Value (or nil) as a T, for T in detail::isScalarTarget.
template <class T>
T detail::Access::scalarAs(const Value &v) {
    const Kind kind = v.kind();
    if (!accepts<T>(kind)) conversionError<T>(kind);
    if constexpr (std::is_same_v<T, bool>) {
        return std::get<bool>(v.v_);
    } else if constexpr (std::is_same_v<T, std::string>) {
        return std::get<std::string>(v.v_);
    } else if constexpr (std::is_floating_point_v<T>) {
        if (kind == Kind::Float) return static_cast<T>(std::get<double>(v.v_));
        if (kind == Kind::Int) return static_cast<T>(std::get<int64_t>(v.v_));
        return static_cast<T>(std::get<uint64_t>(v.v_));
    } else {
        if (kind == Kind::Int) return checkedInteger<T>(std::get<int64_t>(v.v_));
        return checkedInteger<T>(std::get<uint64_t>(v.v_));
    }
}

template <class T>
T Value::as() const {
    static_assert(detail::isConvertTarget<T>(),
                  "xitdb: as<T>() converts to bool, an integer type, double, float, std::string, xitdb::Value, "
                  "or std::optional of one of those");
    if constexpr (detail::IsOptional<T>::value) {
        if (is_nil()) return std::nullopt;
        return as<typename detail::IsOptional<T>::type>();
    } else if constexpr (std::is_same_v<T, Value>) {
        return *this;
    } else {
        return detail::Access::scalarAs<T>(*this);
    }
}

template <class T>
std::optional<T> Value::try_as() const {
    try {
        return as<T>();
    } catch (const TypeError &) {
        return std::nullopt;
    }
}

template <class T>
T Value::value_or(T fallback) const {
    if (is_nil()) return fallback;
    return as<T>();
}

inline std::string Value::value_or(const char *fallback) const {
    if (is_nil()) {
        if (!fallback) throw UsageError("xitdb: null const char * used as a string");
        return fallback;
    }
    return as<std::string>();
}

// keys and paths

inline Key::Key(const char *name) {
    if (!name) throw UsageError("xitdb: null const char * used as a key");
    v_ = std::string(name);
}
inline Key::Key(std::string name) : v_(std::move(name)) {}
inline Key::Key(std::string_view name) : v_(std::string(name)) {}
inline Key::Key(IndexTag, int64_t index) : v_(index) {}

inline bool Key::is_name() const { return v_.index() == 0; }
inline bool Key::is_index() const { return v_.index() == 1; }

inline const std::string &Key::name() const {
    if (!is_name()) detail::typeError("Key::name(): the key is the index " + std::to_string(std::get<int64_t>(v_)));
    return std::get<std::string>(v_);
}

inline int64_t Key::index() const {
    if (!is_index()) detail::typeError("Key::index(): the key is a name, not an index");
    return std::get<int64_t>(v_);
}

inline bool operator==(const Key &a, const Key &b) { return a.v_ == b.v_; }
inline bool operator!=(const Key &a, const Key &b) { return !(a == b); }

inline std::ostream &operator<<(std::ostream &out, const Key &key) {
    if (key.is_name()) {
        detail::printString(out, key.name());
    } else {
        out << std::to_string(key.index());
    }
    return out;
}

inline Path::Path(std::initializer_list<Key> list) : keys_(list) {}
inline Path::Path(std::vector<Key> list) : keys_(std::move(list)) {}
inline size_t Path::size() const { return keys_.size(); }
inline bool Path::empty() const { return keys_.empty(); }
inline const Key &Path::operator[](size_t i) const { return keys_[i]; }
inline std::vector<Key>::const_iterator Path::begin() const { return keys_.begin(); }
inline std::vector<Key>::const_iterator Path::end() const { return keys_.end(); }

inline Path Path::operator/(const Key &key) const {
    Path next = *this;
    next.keys_.push_back(key);
    return next;
}

inline bool operator==(const Path &a, const Path &b) { return a.keys_ == b.keys_; }
inline bool operator!=(const Path &a, const Path &b) { return !(a == b); }

inline std::ostream &operator<<(std::ostream &out, const Path &path) {
    out << '[';
    const char *sep = "";
    for (const Key &key : path) {
        out << sep << key;
        sep = " ";
    }
    return out << ']';
}

// collection accessors

namespace detail {
[[noreturn]] inline void kindMismatch(const char *op, Kind expected, Kind actual);
} // namespace detail

#define XITDB_API_ACCESSOR(Type, name, kindValue)                                                    \
    inline const Type &Value::name() const & {                                                       \
        if (kind() != Kind::kindValue) detail::kindMismatch(#name "()", Kind::kindValue, kind());    \
        return *std::get<std::shared_ptr<const Type>>(v_);                                           \
    }                                                                                                \
    inline Type Value::name() const && { return static_cast<const Value &>(*this).name(); }
XITDB_API_ACCESSOR(Vec, vec, Vec)
XITDB_API_ACCESSOR(List, list, List)
XITDB_API_ACCESSOR(Map, map, Map)
XITDB_API_ACCESSOR(Set, set, Set)
XITDB_API_ACCESSOR(SortedMap, sorted_map, SortedMap)
XITDB_API_ACCESSOR(SortedSet, sorted_set, SortedSet)
#undef XITDB_API_ACCESSOR

// reading a Value

namespace detail {

[[noreturn]] inline void badKey(const char *op, const Key &key, Kind kind) {
    typeError(std::string(op) + ": " + (key.is_name() ? "a name" : "an index") + " can't be used on a " +
              kind_name(kind));
}

/// A key that must be an index.
inline int64_t indexOf(const char *op, const Key &key) {
    if (!key.is_index()) typeError(std::string(op) + ": needs an index, got the name \"" + key.name() + "\"");
    return key.index();
}

[[noreturn]] inline void badKind(const char *op, Kind kind) {
    typeError(std::string(op) + " doesn't work on a " + kind_name(kind));
}

/// Resolves a possibly negative index against `size`. nullopt if out of range.
inline std::optional<uint64_t> resolveIndex(int64_t index, uint64_t size) {
    if (index < 0) {
        const uint64_t back = static_cast<uint64_t>(-(index + 1)) + 1;
        if (back > size) return std::nullopt;
        return size - back;
    }
    if (static_cast<uint64_t>(index) >= size) return std::nullopt;
    return static_cast<uint64_t>(index);
}

/// The entry for `key` in a Value, or null if there is none.
inline const Value *lookup(const char *op, const Value &coll, const Key &key) {
    const Kind kind = coll.kind();
    switch (kind) {
    case Kind::Nil: return nullptr;
    case Kind::Vec:
    case Kind::List: {
        if (!key.is_index()) badKey(op, key, kind);
        const std::vector<Value> &items = kind == Kind::Vec ? static_cast<const std::vector<Value> &>(coll.vec()) : coll.list();
        const auto i = resolveIndex(key.index(), items.size());
        return i ? &items[*i] : nullptr;
    }
    case Kind::Map:
    case Kind::SortedMap: {
        if (!key.is_name()) badKey(op, key, kind);
        using M = std::map<std::string, Value, std::less<>>;
        const M &entries = kind == Kind::Map ? static_cast<const M &>(coll.map()) : coll.sorted_map();
        const auto found = entries.find(key.name());
        return found == entries.end() ? nullptr : &found->second;
    }
    default: badKind(op, kind);
    }
}

/// For a Set or SortedSet: whether `key` is a member.
inline bool isMember(const char *op, const Value &coll, const Key &key) {
    if (!key.is_name()) badKey(op, key, coll.kind());
    using S = std::set<std::string, std::less<>>;
    const S &members = coll.kind() == Kind::Set ? static_cast<const S &>(coll.set()) : coll.sorted_set();
    return members.count(key.name()) > 0;
}

inline bool isSetKind(Kind kind) { return kind == Kind::Set || kind == Kind::SortedSet; }

} // namespace detail

inline namespace core {

inline Value get_fn::operator()(const Value &coll, const Key &key) const {
    if (detail::isSetKind(coll.kind())) return detail::isMember("get", coll, key) ? Value(key.name()) : Value();
    const Value *found = detail::lookup("get", coll, key);
    return found ? *found : Value();
}

inline Value get_in_fn::operator()(const Value &coll, const Path &path) const {
    Value current = coll;
    for (const Key &key : path) current = get(current, key);
    return current;
}

inline bool contains_fn::operator()(const Value &coll, const Key &key) const {
    if (detail::isSetKind(coll.kind())) return detail::isMember("contains", coll, key);
    return detail::lookup("contains", coll, key) != nullptr;
}

inline uint64_t count_fn::operator()(const Value &coll) const {
    switch (coll.kind()) {
    case Kind::Nil: return 0;
    case Kind::String: return detail::Access::stringOf(coll).size();
    case Kind::Vec: return coll.vec().size();
    case Kind::List: return coll.list().size();
    case Kind::Map: return coll.map().size();
    case Kind::Set: return coll.set().size();
    case Kind::SortedMap: return coll.sorted_map().size();
    case Kind::SortedSet: return coll.sorted_set().size();
    default: detail::badKind("count", coll.kind());
    }
}

inline bool empty_fn::operator()(const Value &coll) const { return count(coll) == 0; }

} // namespace core

// cursors

namespace detail {

/// The state of a transaction, shared by its Drafts and by the Views made
/// from them, which all expire when it ends.
struct TxState {
    xitdb_db *db;
    /// The cursor the transaction was given, at the moment. Its copy of the
    /// moment's slot goes stale as soon as anything replaces the moment's
    /// value, so use current() rather than this.
    WriteCursor moment;
    bool active = true;

    TxState(xitdb_db *db, const WriteCursor &moment) : db(db), moment(moment) {}

    /// The cursor at the moment, with the slot the moment has now. (A write
    /// path re-reads a cursor's slot from its position before following it;
    /// an empty one does nothing else.)
    WriteCursor current() const { return moment.writePath({}); }
};

/// Whether `f(draft, args...)` is a valid call, with the Draft as an rvalue
/// (for a parameter of type Draft or Draft&&) or as an lvalue (Draft&).
template <class F, class... Args>
struct TakesDraft {
    static constexpr bool byValue = std::is_invocable_v<F &, Draft, Args...>;
    static constexpr bool value = byValue || std::is_invocable_v<F &, Draft &, Args...>;

    template <class... A>
    static decltype(auto) call(F &f, Draft &draft, A &&...args) {
        if constexpr (byValue) {
            return f(std::move(draft), std::forward<A>(args)...);
        } else {
            return f(draft, std::forward<A>(args)...);
        }
    }
};

inline void checkActive(const std::shared_ptr<TxState> &tx) {
    if (tx && !tx->active) {
        throw UsageError("xitdb: a Draft, or a View or sequence from one, was used after its transaction ended");
    }
}

inline const char *tagName(Tag tag) {
    switch (tag) {
    case Tag::None: return "none";
    case Tag::Index: return "index";
    case Tag::ArrayList: return "array list";
    case Tag::LinkedArrayList: return "linked array list";
    case Tag::HashMap: return "hash map";
    case Tag::KvPair: return "key/value pair";
    case Tag::Bytes: return "bytes";
    case Tag::ShortBytes: return "short bytes";
    case Tag::Uint: return "uint";
    case Tag::Int: return "int";
    case Tag::Float: return "float";
    case Tag::HashSet: return "hash set";
    case Tag::CountedHashMap: return "counted hash map";
    case Tag::CountedHashSet: return "counted hash set";
    case Tag::SortedMap: return "sorted map";
    case Tag::SortedSet: return "sorted set";
    case Tag::SortedKvPair: return "sorted key/value pair";
    }
    return "unknown tag";
}

inline constexpr FormatTag boolFormatTag{'b', 'l'};

/// The codec of the database `cursor` is in, or null for the plain format.
inline const Codec *codecOf(const ReadCursor &cursor) {
    return static_cast<const Codec *>(xitdb_userdata(cursor.raw().db));
}

/// Whether a new hash map or hash set at `cursor` stores its count.
inline bool countedAt(const ReadCursor &cursor) {
    const Codec *codec = codecOf(cursor);
    return !codec || codec->counted();
}

/// Where `name` is in the hash map or hash set at `coll`.
inline Hash hashName(const ReadCursor &coll, std::string_view name) {
    const Codec *codec = codecOf(coll);
    return codec ? codec->hash(name) : sha1(name);
}

inline void writeName(const WriteCursor &cursor, std::string_view name) {
    if (const Codec *codec = codecOf(cursor)) {
        codec->write(cursor, name);
    } else {
        WriteCursor(cursor).write(Bytes{name});
    }
}

inline std::string readName(const ReadCursor &cursor) {
    const Codec *codec = codecOf(cursor);
    return codec ? codec->read(cursor) : cursor.readBytes();
}

/// Whether the bytes of a bool mean true. They are `#t` and `#f`, as in
/// xitdb-clj. Files written before that was so have `1` and `0`.
inline bool isTrueText(std::string_view text) { return text == "1" || text == "#t"; }

/// The kind of the value a cursor points at, whose slot is `slot`.
inline Kind kindOf(const ReadCursor &cursor, const Slot &slot) {
    switch (slot.tag) {
    case Tag::None: return Kind::Nil;
    case Tag::Uint: return Kind::Uint;
    case Tag::Int: return Kind::Int;
    case Tag::Float: return Kind::Float;
    case Tag::Bytes: return Kind::String;
    case Tag::ShortBytes: {
        // a bool is short, so only short bytes need to be read to tell
        const BytesObject bytes = cursor.readBytesObject();
        const bool isBool = bytes.formatTag == boolFormatTag && (isTrueText(bytes.value) || bytes.value == "0" || bytes.value == "#f");
        return isBool ? Kind::Bool : Kind::String;
    }
    case Tag::ArrayList: return Kind::Vec;
    case Tag::LinkedArrayList: return Kind::List;
    case Tag::HashMap:
    case Tag::CountedHashMap: return Kind::Map;
    case Tag::HashSet:
    case Tag::CountedHashSet: return Kind::Set;
    case Tag::SortedMap: return Kind::SortedMap;
    case Tag::SortedSet: return Kind::SortedSet;
    default: typeError(std::string("the cursor points at a ") + tagName(slot.tag) + ", which isn't a value");
    }
}

inline Kind kindOf(const ReadCursor &cursor) { return kindOf(cursor, cursor.slot()); }
inline Kind kindOf(const std::optional<ReadCursor> &cursor) { return cursor ? kindOf(*cursor) : Kind::Nil; }

/// A scalar (or nil) read into a Value. `kind` is kindOf(cursor).
inline Value readScalar(const ReadCursor &cursor, Kind kind) {
    switch (kind) {
    case Kind::Nil: return Value();
    case Kind::Bool: return Value(isTrueText(cursor.readBytes()));
    case Kind::Int: return Value(cursor.readInt());
    case Kind::Uint: return Value(cursor.readUint());
    case Kind::Float: return Value(cursor.readFloat());
    case Kind::String: return Value(readName(cursor));
    default: typeError(std::string("expected a scalar, got a ") + kind_name(kind));
    }
}

/// The name a map entry was stored under. Throws TypeError for an entry
/// written by the low-level API without its key, unless a codec can name it.
inline std::string entryKey(const char *op, const ReadCursor &entry, const KeyValuePair &pair) {
    const Codec *codec = entry.tag() == Tag::SortedKvPair ? nullptr : codecOf(entry);
    if (codec) return codec->read(pair.keyCursor);
    if (pair.keyCursor.tag() == Tag::None) {
        typeError(std::string(op) + ": a map entry has no stored key (it was written with put but not putKey)");
    }
    return pair.keyCursor.readBytes();
}

/// One step of a read: the value at `key` in what `cursor` points at.
inline std::optional<ReadCursor> readStep(const char *op, const std::optional<ReadCursor> &cursor, const Key &key) {
    if (!cursor) return std::nullopt;
    const Slot slot = cursor->slot();
    switch (slot.tag) {
    case Tag::None: return std::nullopt;
    case Tag::HashMap:
    case Tag::CountedHashMap:
        if (!key.is_name()) badKey(op, key, Kind::Map);
        return cursor->readPath({path::hashMapGetValue(hashName(*cursor, key.name()))});
    case Tag::HashSet:
    case Tag::CountedHashSet:
        if (!key.is_name()) badKey(op, key, Kind::Set);
        return cursor->readPath({path::hashMapGetKey(hashName(*cursor, key.name()))});
    case Tag::SortedMap:
        if (!key.is_name()) badKey(op, key, Kind::SortedMap);
        return cursor->readPath({path::sortedMapGetValue(key.name())});
    case Tag::SortedSet:
        if (!key.is_name()) badKey(op, key, Kind::SortedSet);
        return cursor->readPath({path::sortedMapGetKey(key.name())});
    case Tag::ArrayList:
        if (!key.is_index()) badKey(op, key, Kind::Vec);
        return cursor->readPath({path::arrayListGet(key.index())});
    case Tag::LinkedArrayList:
        if (!key.is_index()) badKey(op, key, Kind::List);
        return cursor->readPath({path::linkedArrayListGet(key.index())});
    default: badKind(op, kindOf(*cursor, slot));
    }
}

/// Where a Draft's path leads now, for reading.
inline std::optional<ReadCursor> readDraft(const TxState &tx, const Path &path) {
    std::optional<ReadCursor> cursor = tx.current().readOnly();
    for (const Key &key : path) {
        cursor = readStep("get", cursor, key);
        if (!cursor) break;
    }
    return cursor;
}

inline Value materializeCursor(const std::optional<ReadCursor> &cursor) {
    if (!cursor) return Value();
    const Kind kind = kindOf(*cursor);
    switch (kind) {
    case Kind::Vec:
    case Kind::List: {
        std::vector<Value> items;
        items.reserve(static_cast<size_t>(cursor->count()));
        for (const ReadCursor &item : cursor->iterator()) items.push_back(materializeCursor(item));
        if (kind == Kind::Vec) {
            Vec vec;
            vec.swap(items);
            return Value(std::move(vec));
        }
        List list;
        list.swap(items);
        return Value(std::move(list));
    }
    case Kind::Map:
    case Kind::SortedMap: {
        std::map<std::string, Value, std::less<>> entries;
        for (const ReadCursor &entry : cursor->iterator()) {
            const KeyValuePair pair = entry.readKeyValuePair();
            entries.emplace(entryKey("materialize", entry, pair), materializeCursor(pair.valueCursor));
        }
        if (kind == Kind::Map) {
            Map map;
            map.swap(entries);
            return Value(std::move(map));
        }
        SortedMap map;
        map.swap(entries);
        return Value(std::move(map));
    }
    case Kind::Set:
    case Kind::SortedSet: {
        std::set<std::string, std::less<>> members;
        for (const ReadCursor &entry : cursor->iterator()) {
            const ReadCursor member = entry.readKeyValuePair().keyCursor;
            members.insert(kind == Kind::Set ? readName(member) : member.readBytes());
        }
        if (kind == Kind::Set) {
            Set set;
            set.swap(members);
            return Value(std::move(set));
        }
        SortedSet set;
        set.swap(members);
        return Value(std::move(set));
    }
    default: return readScalar(*cursor, kind);
    }
}

// writing

/// Writes a Value at `cursor`, replacing what is there.
inline void writeValue(WriteCursor cursor, const Value &value) {
    switch (value.kind()) {
    case Kind::Nil: cursor.write(Data()); return;
    case Kind::Bool: cursor.write(Bytes{value.as<bool>() ? "#t" : "#f", boolFormatTag}); return;
    case Kind::Int: cursor.write(Int{value.as<int64_t>()}); return;
    case Kind::Uint: cursor.write(Uint{value.as<uint64_t>()}); return;
    case Kind::Float: cursor.write(Float{value.as<double>()}); return;
    case Kind::String: writeName(cursor, Access::stringOf(value)); return;
    default: break;
    }

    // a collection replaces what was there, so start from nothing: making a
    // collection on a slot that holds one of the same kind would reopen it
    if (!cursor.slot().empty()) cursor.write(Data());
    switch (value.kind()) {
    case Kind::Vec: {
        const WriteArrayList list(cursor);
        for (const Value &item : value.vec()) writeValue(list.appendCursor(), item);
        return;
    }
    case Kind::List: {
        const WriteLinkedArrayList list(cursor);
        for (const Value &item : value.list()) writeValue(list.appendCursor(), item);
        return;
    }
    case Kind::Map: {
        const WriteHashMap map = countedAt(cursor) ? WriteHashMap(WriteCountedHashMap(cursor)) : WriteHashMap(cursor);
        for (const auto &[key, val] : value.map()) {
            const Hash hash = hashName(cursor, key);
            writeName(map.putKeyCursor(hash), key);
            writeValue(map.putCursor(hash), val);
        }
        return;
    }
    case Kind::Set: {
        const WriteHashSet set = countedAt(cursor) ? WriteHashSet(WriteCountedHashSet(cursor)) : WriteHashSet(cursor);
        for (const std::string &member : value.set()) writeName(set.putCursor(hashName(cursor, member)), member);
        return;
    }
    case Kind::SortedMap: {
        const WriteSortedMap map(cursor);
        for (const auto &[key, val] : value.sorted_map()) writeValue(map.putCursor(key), val);
        return;
    }
    case Kind::SortedSet: {
        const WriteSortedSet set(cursor);
        for (const std::string &member : value.sorted_set()) set.put(member);
        return;
    }
    default: return;
    }
}

/// Opens the collection at `cursor` for writing, keeping its exact type
/// (an uncounted map stays uncounted). `key` is the step about to be taken
/// into it; nil becomes a Map if it is a name.
inline WriteCursor openForStep(const char *op, const WriteCursor &cursor, const Key &key) {
    const Slot slot = cursor.slot();
    switch (slot.tag) {
    case Tag::None:
        if (!key.is_name()) typeError(std::string(op) + ": an index can't be used on nil (only a name creates a map)");
        return cursor.writePath({path::hashMapInit(countedAt(cursor), false)});
    case Tag::CountedHashMap:
    case Tag::HashMap:
        if (!key.is_name()) badKey(op, key, Kind::Map);
        return cursor.writePath({path::hashMapInit(slot.tag == Tag::CountedHashMap, false)});
    case Tag::SortedMap:
        if (!key.is_name()) badKey(op, key, Kind::SortedMap);
        return cursor.writePath({path::sortedMapInit(false)});
    case Tag::ArrayList:
        if (!key.is_index()) badKey(op, key, Kind::Vec);
        return cursor.writePath({path::arrayListInit()});
    case Tag::LinkedArrayList:
        if (!key.is_index()) badKey(op, key, Kind::List);
        return cursor.writePath({path::linkedArrayListInit()});
    case Tag::HashSet:
    case Tag::CountedHashSet:
    case Tag::SortedSet:
        typeError(std::string(op) + ": a location inside a set can't be written; change a set with conj and disj");
    default: badKind(op, kindOf(cursor, slot));
    }
}

/// An index for writing into a list of `size` items: within it, or equal to
/// `size` to append (returned as nullopt).
inline std::optional<uint64_t> writeIndex(const char *op, int64_t index, uint64_t size) {
    if (index >= 0 && static_cast<uint64_t>(index) == size) return std::nullopt;
    const auto resolved = resolveIndex(index, size);
    if (!resolved) {
        throw std::out_of_range(std::string("xitdb: ") + op + ": index " + std::to_string(index) +
                                " is out of range for a collection of " + std::to_string(size));
    }
    return resolved;
}

/// One step of a write, from an opened collection to the slot for `key`.
inline WriteCursor writeStep(const char *op, const WriteCursor &coll, const Key &key) {
    switch (coll.slot().tag) {
    case Tag::CountedHashMap:
    case Tag::HashMap: {
        const Hash hash = hashName(coll, key.name());
        WriteCursor keyCursor = coll.writePath({path::hashMapGetKey(hash)});
        if (keyCursor.slot().empty()) writeName(keyCursor, key.name());
        return coll.writePath({path::hashMapGetValue(hash)});
    }
    case Tag::SortedMap: return coll.writePath({path::sortedMapGetValue(key.name())});
    case Tag::ArrayList: {
        const auto index = writeIndex(op, key.index(), coll.count());
        if (!index) return coll.writePath({path::arrayListAppend()});
        return coll.writePath({path::arrayListGet(static_cast<int64_t>(*index))});
    }
    case Tag::LinkedArrayList: {
        const auto index = writeIndex(op, key.index(), coll.count());
        if (!index) return coll.writePath({path::linkedArrayListAppend()});
        return coll.writePath({path::linkedArrayListGet(static_cast<int64_t>(*index))});
    }
    default: badKind(op, kindOf(coll));
    }
}

/// Where a Draft's path leads now, for writing: missing levels on the way
/// become Maps, and an index equal to a list's count appends a slot.
inline WriteCursor resolveWrite(const char *op, const TxState &tx, const Path &path) {
    WriteCursor cursor = tx.current();
    for (const Key &key : path) cursor = writeStep(op, openForStep(op, cursor, key), key);
    return cursor;
}

/// What a write function writes: a Value, or the slot of a View or Draft.
struct Source {
    const Value *value = nullptr;
    Slot slot;
};

/// Whether a slot points at data, as opposed to holding all of it inline.
inline bool refersToData(const Slot &slot) {
    switch (slot.tag) {
    case Tag::None:
    case Tag::Uint:
    case Tag::Int:
    case Tag::Float:
    case Tag::ShortBytes: return false;
    default: return true;
    }
}

inline void freeze(TxState &tx) { check(xitdb_freeze(tx.db)); }

inline Source captureSource(TxState &, const Value &value) {
    Source source;
    source.value = &value;
    return source;
}

/// Where a View or Draft that is to be written is, checked: it must belong
/// to this Store, and be a value (not, say, a low-level key/value pair).
template <class S>
std::optional<ReadCursor> sourceCursor(const TxState &tx, const S &source) {
    std::optional<ReadCursor> cursor = Access::cursorOf(source);
    if (!cursor) return cursor;
    if (cursor->raw().db != tx.db) {
        throw UsageError("xitdb: a View of another Store can't be written here; materialize it to copy it");
    }
    kindOf(*cursor); // throws TypeError for what isn't a value
    return cursor;
}

/// The slot to write for a View or Draft, captured before the destination
/// is resolved, so that what is written is the source as it was.
template <class S>
Source captureSource(TxState &tx, const S &source) {
    static_assert(std::is_same_v<S, View> || std::is_same_v<S, Draft>);
    Source captured;
    const std::optional<ReadCursor> cursor = sourceCursor(tx, source);
    if (!cursor) return captured;
    captured.slot = cursor->slot();
    // data of this transaction is shared by making all of it immutable
    const bool inTransaction = std::is_same_v<S, Draft> || Access::tokenOf(source) != nullptr;
    if (inTransaction && refersToData(captured.slot)) freeze(tx);
    return captured;
}

inline void writeSource(WriteCursor cursor, const Source &source) {
    if (source.value) {
        writeValue(cursor, *source.value);
    } else {
        cursor.write(Data(source.slot));
    }
}

/// Writes `source` at the end of `path`, as assoc_in does.
inline void writeAt(const char *op, const TxState &tx, const Path &path, const Source &source) {
    writeSource(resolveWrite(op, tx, path), source);
}

} // namespace detail

// Access

inline std::optional<ReadCursor> detail::Access::cursorOf(const View &view) {
    checkActive(view.tx_);
    return view.cursor_;
}

inline detail::TxState &detail::Access::txOf(const Draft &draft) {
    if (!draft.tx_) throw UsageError("xitdb: a default-constructed Draft refers to nothing");
    checkActive(draft.tx_);
    return *draft.tx_;
}

inline std::optional<ReadCursor> detail::Access::cursorOf(const Draft &draft) {
    return readDraft(txOf(draft), draft.path_);
}

inline View detail::Access::makeView(std::optional<ReadCursor> cursor, std::shared_ptr<TxState> tx) {
    View view;
    view.cursor_ = std::move(cursor);
    view.tx_ = std::move(tx);
    return view;
}

inline Draft detail::Access::makeDraft(std::shared_ptr<TxState> tx, Path path) {
    Draft draft;
    draft.tx_ = std::move(tx);
    draft.path_ = std::move(path);
    return draft;
}

inline View detail::Access::child(const View &view, const Key &key) {
    return makeView(readStep("get", cursorOf(view), key), view.tx_);
}

inline Draft detail::Access::child(const Draft &draft, const Key &key) {
    // checks the step now, so that a wrong kind fails where it is taken
    readStep("get", cursorOf(draft), key);
    return makeDraft(draft.tx_, draft.path_ / key);
}

inline ReadCursor detail::Access::root(xitdb_db *db) {
    xitdb_cursor raw;
    xitdb_root_cursor(db, &raw);
    return ReadCursor(raw);
}

template <class Fn>
void detail::Access::transact(Database &db, Fn &fn) {
    const WriteArrayList history(db.rootCursor());
    history.appendContext(history.getSlot(-1), [&](WriteCursor &cursor) {
        const auto tx = std::make_shared<TxState>(db.raw(), cursor);
        // the Drafts and Views of this transaction expire with it, however it ends
        struct Expire {
            TxState &tx;
            ~Expire() { tx.active = false; }
        } expire{*tx};

        Draft moment = makeDraft(tx, Path{});
        using Call = TakesDraft<Fn>;
        static_assert(Call::value, "xitdb::Store::transact: the function must take a xitdb::Draft");
        using Result = decltype(Call::call(fn, moment));
        if constexpr (std::is_void_v<Result>) {
            Call::call(fn, moment);
        } else {
            decltype(auto) result = Call::call(fn, moment);
            using R = std::decay_t<Result>;
            if constexpr (std::is_same_v<R, View>) {
                writeAt("transact", *tx, Path{}, captureSource(*tx, static_cast<const View &>(result)));
            } else if constexpr (!std::is_same_v<R, Draft>) {
                const Value value(std::forward<decltype(result)>(result));
                writeAt("transact", *tx, Path{}, captureSource(*tx, value));
            }
        }
        cursor = tx->current();
    });
}

// Readable

template <class Self>
Kind Readable<Self>::kind() const {
    return detail::kindOf(detail::Access::cursorOf(static_cast<const Self &>(*this)));
}

template <class Self>
bool Readable<Self>::is_nil() const {
    const auto cursor = detail::Access::cursorOf(static_cast<const Self &>(*this));
    return !cursor || cursor->tag() == Tag::None;
}

template <class Self>
template <class T>
T Readable<Self>::as() const {
    static_assert(detail::isConvertTarget<T>(),
                  "xitdb: as<T>() converts to bool, an integer type, double, float, std::string, xitdb::Value, "
                  "or std::optional of one of those");
    if constexpr (detail::IsOptional<T>::value) {
        if (is_nil()) return std::nullopt;
        return as<typename detail::IsOptional<T>::type>();
    } else if constexpr (std::is_same_v<T, Value>) {
        return detail::materializeCursor(detail::Access::cursorOf(static_cast<const Self &>(*this)));
    } else {
        const auto cursor = detail::Access::cursorOf(static_cast<const Self &>(*this));
        const Kind kind = detail::kindOf(cursor);
        if (!detail::accepts<T>(kind)) detail::conversionError<T>(kind);
        return detail::Access::scalarAs<T>(detail::readScalar(*cursor, kind));
    }
}

template <class Self>
template <class T>
std::optional<T> Readable<Self>::try_as() const {
    try {
        return as<T>();
    } catch (const TypeError &) {
        return std::nullopt;
    }
}

template <class Self>
template <class T>
T Readable<Self>::value_or(T fallback) const {
    if (is_nil()) return fallback;
    return as<T>();
}

template <class Self>
std::string Readable<Self>::value_or(const char *fallback) const {
    if (is_nil()) {
        if (!fallback) throw UsageError("xitdb: null const char * used as a string");
        return fallback;
    }
    return as<std::string>();
}

template <class Self>
Self Readable<Self>::operator[](const Key &key) const {
    return detail::Access::child(static_cast<const Self &>(*this), key);
}

// View

inline View::View(const ReadCursor &cursor) {
    // a root cursor reads the latest commit, so pin the one it is at now
    const ReadCursor root = detail::Access::root(cursor.raw().db);
    const bool isRoot = cursor.raw().has_position == root.raw().has_position && cursor.raw().position == root.raw().position;
    if (isRoot) {
        cursor_ = cursor.readPath({});
    } else {
        cursor_ = cursor;
    }
}

inline Value View::materialize() const { return detail::materializeCursor(detail::Access::cursorOf(*this)); }

inline std::optional<ReadCursor> View::cursor() const { return detail::Access::cursorOf(*this); }

// Draft

inline Path Draft::path() const {
    detail::Access::txOf(*this);
    return path_;
}

inline View Draft::view() const { return detail::Access::makeView(detail::Access::cursorOf(*this), tx_); }

inline Value Draft::materialize() const { return detail::materializeCursor(detail::Access::cursorOf(*this)); }

inline WriteCursor Draft::write_cursor() const {
    detail::TxState &tx = detail::Access::txOf(*this);
    return detail::resolveWrite("write_cursor", tx, path_);
}

// Store

inline Store::Store(Database db) : db_(std::move(db)) {
    const Tag tag = db_.rootCursor().tag();
    if (tag != Tag::None && tag != Tag::ArrayList) throw Error(-1, "UnexpectedTag");
}

inline Store Store::open(const std::string &path, const FileOptions &opts) { return Store(Database::openFile(path, opts)); }

inline Store Store::memory(std::string_view bytes, const std::array<char, 4> &hash_id) {
    return Store(Database::openMemory(bytes, hash_id));
}

inline Database &Store::database() { return db_; }
inline const Database &Store::database() const { return db_; }

inline void Store::use_codec(const Codec &codec) {
    xitdb_set_userdata(db_.rootCursor().raw().db, const_cast<Codec *>(&codec));
}

inline uint64_t Store::count() const { return ReadArrayList(db_.rootCursor()).count(); }

inline View Store::deref() const {
    return detail::Access::makeView(ReadArrayList(db_.rootCursor()).getCursor(-1), nullptr);
}

inline View Store::operator*() const { return deref(); }

inline View Store::deref_at(const Key &key) const {
    const int64_t index = detail::indexOf("deref_at", key);
    const ReadArrayList history(db_.rootCursor());
    const auto resolved = detail::resolveIndex(index, history.count());
    if (!resolved) {
        throw std::out_of_range("xitdb: deref_at: there is no moment " + std::to_string(index) + " in a Store of " +
                                std::to_string(history.count()));
    }
    return detail::Access::makeView(history.getCursor(static_cast<int64_t>(*resolved)), nullptr);
}

template <class Fn>
View Store::transact(Fn &&fn) {
    detail::Access::transact(db_, fn);
    return deref();
}

template <class F, class... Args>
View Store::swap(F &&f, Args &&...args) {
    using Call = detail::TakesDraft<std::remove_reference_t<F>, Args...>;
    static_assert(Call::value, "xitdb::Store::swap: f(draft, args...) must be a valid call");
    // transact calls this once, so the arguments can be forwarded
    auto call = [&](Draft &moment) -> decltype(auto) { return Call::call(f, moment, std::forward<Args>(args)...); };
    return transact(call);
}

inline View Store::reset(const Value &value) {
    return transact([&](Draft moment) {
        detail::TxState &tx = detail::Access::txOf(moment);
        detail::writeAt("reset", tx, Path{}, detail::captureSource(tx, value));
    });
}

inline View Store::reset(const View &view) {
    return transact([&](Draft moment) {
        detail::TxState &tx = detail::Access::txOf(moment);
        detail::writeAt("reset", tx, Path{}, detail::captureSource(tx, view));
    });
}

inline namespace core {

template <class S>
S get_fn::operator()(const Readable<S> &coll, const Key &key) const {
    return coll[key];
}

} // namespace core


// comparing and printing views

inline namespace core {

inline bool identical_fn::operator()(const View &a, const View &b) const {
    const auto x = detail::Access::cursorOf(a);
    const auto y = detail::Access::cursorOf(b);
    const bool xNil = !x || x->tag() == Tag::None;
    const bool yNil = !y || y->tag() == Tag::None;
    if (xNil || yNil) return xNil && yNil;
    if (x->raw().db != y->raw().db) return false;
    const Slot sx = x->slot();
    const Slot sy = y->slot();
    return sx.tag == sy.tag && sx.value == sy.value && sx.full == sy.full;
}

} // namespace core

inline bool operator==(const View &a, const View &b) { return identical(a, b) || a.materialize() == b.materialize(); }
inline bool operator!=(const View &a, const View &b) { return !(a == b); }
inline bool operator==(const View &a, const Value &b) { return a.materialize() == b; }
inline bool operator!=(const View &a, const Value &b) { return !(a == b); }
inline bool operator==(const Value &a, const View &b) { return b == a; }
inline bool operator!=(const Value &a, const View &b) { return !(b == a); }
inline bool operator==(const Draft &a, const Value &b) { return a.materialize() == b; }
inline bool operator!=(const Draft &a, const Value &b) { return !(a == b); }
inline bool operator==(const Value &a, const Draft &b) { return b == a; }
inline bool operator!=(const Value &a, const Draft &b) { return !(b == a); }

inline std::ostream &operator<<(std::ostream &out, const View &view) { return out << view.materialize(); }
inline std::ostream &operator<<(std::ostream &out, const Draft &draft) { return out << draft.materialize(); }

// writes

namespace detail {

/// Writes `val` at `path` under `coll`, as assoc_in does.
template <class V>
Draft assocIn(const char *op, const Draft &coll, const Path &path, const V &val) {
    TxState &tx = Access::txOf(coll);
    // the source first: what is written is the source as it was
    const Source source = captureSource(tx, val);
    Path full = Access::pathOf(coll);
    for (const Key &key : path) full = full / key;
    writeAt(op, tx, full, source);
    return coll;
}

/// Writes what an update function returned at `loc`.
template <class R>
void writeResult(const Draft &loc, R &&result) {
    using T = std::decay_t<R>;
    if constexpr (std::is_same_v<T, Draft>) {
        // the function changed the Draft in place
    } else if constexpr (std::is_same_v<T, View>) {
        assocIn("update", loc, Path{}, static_cast<const View &>(result));
    } else {
        const Value value(std::forward<R>(result));
        assocIn("update", loc, Path{}, value);
    }
}

// the type of the first parameter of a function, for update

template <class F, class = void>
struct FirstParam {};

template <class R, class A, class... Rest>
struct FirstParam<R (*)(A, Rest...)> {
    using type = A;
};
template <class R, class A, class... Rest>
struct FirstParam<R (*)(A, Rest...) noexcept> {
    using type = A;
};

#define XITDB_API_MEMBER_FIRST_PARAM(qualifiers)          \
    template <class R, class C, class A, class... Rest>   \
    struct FirstParam<R (C::*)(A, Rest...) qualifiers> { \
        using type = A;                                   \
    };
XITDB_API_MEMBER_FIRST_PARAM()
XITDB_API_MEMBER_FIRST_PARAM(const)
XITDB_API_MEMBER_FIRST_PARAM(noexcept)
XITDB_API_MEMBER_FIRST_PARAM(const noexcept)
XITDB_API_MEMBER_FIRST_PARAM(&)
XITDB_API_MEMBER_FIRST_PARAM(const &)
XITDB_API_MEMBER_FIRST_PARAM(& noexcept)
XITDB_API_MEMBER_FIRST_PARAM(const & noexcept)
XITDB_API_MEMBER_FIRST_PARAM(&&)
XITDB_API_MEMBER_FIRST_PARAM(const &&)
XITDB_API_MEMBER_FIRST_PARAM(&& noexcept)
XITDB_API_MEMBER_FIRST_PARAM(const && noexcept)
#undef XITDB_API_MEMBER_FIRST_PARAM

template <class F>
struct FirstParam<F, std::void_t<decltype(&F::operator())>> : FirstParam<decltype(&F::operator())> {};

template <class F, class = void>
struct HasFirstParam : std::false_type {};
template <class F>
struct HasFirstParam<F, std::void_t<typename FirstParam<F>::type>> : std::true_type {};

template <class F>
using Callable = std::conditional_t<std::is_function_v<std::remove_reference_t<F>>, std::add_pointer_t<std::remove_reference_t<F>>,
                                    std::remove_cv_t<std::remove_reference_t<F>>>;

template <class T>
struct AlwaysFalse : std::false_type {};


/// update at `loc`: `f` gets the Draft, or the value converted to its
/// parameter's type.
template <class F, class... Args>
void applyUpdate(const Draft &loc, F &f, Args &&...args) {
    if constexpr (TakesDraft<F, Args...>::value) {
        Draft draft = loc;
        using R = decltype(TakesDraft<F, Args...>::call(f, draft, std::forward<Args>(args)...));
        if constexpr (std::is_void_v<R>) {
            TakesDraft<F, Args...>::call(f, draft, std::forward<Args>(args)...);
        } else {
            writeResult(loc, TakesDraft<F, Args...>::call(f, draft, std::forward<Args>(args)...));
        }
    } else if constexpr (HasFirstParam<Callable<F>>::value) {
        using P = std::remove_cv_t<std::remove_reference_t<typename FirstParam<Callable<F>>::type>>;
        static_assert(std::is_same_v<P, View> || isConvertTarget<P>(),
                      "xitdb::update: the function's first parameter must be a Draft, a View, or a type that as<T>() "
                      "converts to");
        auto convert = [&]() -> P {
            if constexpr (std::is_same_v<P, View>) {
                return loc.view();
            } else {
                return loc.template as<P>();
            }
        };
        using R = decltype(f(convert(), std::forward<Args>(args)...));
        if constexpr (std::is_void_v<R>) {
            f(convert(), std::forward<Args>(args)...);
        } else {
            writeResult(loc, f(convert(), std::forward<Args>(args)...));
        }
    } else {
        static_assert(AlwaysFalse<F>::value,
                      "xitdb::update: can't call the function with a Draft, and can't tell the type of its first "
                      "parameter. Pass a function that takes a Draft, or a lambda (not a generic one), a function "
                      "pointer or an object with a single, non-template operator()");
    }
}

} // namespace detail

inline namespace core {

inline Draft assoc_fn::operator()(const Draft &coll, const Key &key, const Value &val) const {
    return detail::assocIn("assoc", coll, Path{key}, val);
}
inline Draft assoc_fn::operator()(const Draft &coll, const Key &key, const View &val) const {
    return detail::assocIn("assoc", coll, Path{key}, val);
}
inline Draft assoc_fn::operator()(const Draft &coll, const Key &key, const Draft &val) const {
    return detail::assocIn("assoc", coll, Path{key}, val);
}

inline Draft assoc_in_fn::operator()(const Draft &coll, const Path &path, const Value &val) const {
    return detail::assocIn("assoc_in", coll, path, val);
}
inline Draft assoc_in_fn::operator()(const Draft &coll, const Path &path, const View &val) const {
    return detail::assocIn("assoc_in", coll, path, val);
}
inline Draft assoc_in_fn::operator()(const Draft &coll, const Path &path, const Draft &val) const {
    return detail::assocIn("assoc_in", coll, path, val);
}

template <class F, class... Args>
Draft update_fn::operator()(const Draft &coll, const Key &key, F &&f, Args &&...args) const {
    detail::Access::txOf(coll);
    detail::applyUpdate(coll[key], f, std::forward<Args>(args)...);
    return coll;
}

template <class F, class... Args>
Draft update_in_fn::operator()(const Draft &coll, const Path &path, F &&f, Args &&...args) const {
    detail::Access::txOf(coll);
    detail::applyUpdate(get_in(coll, path), f, std::forward<Args>(args)...);
    return coll;
}

template <class S>
S get_in_fn::operator()(const Readable<S> &coll, const Path &path) const {
    S current = static_cast<const S &>(coll);
    for (const Key &key : path) current = current[key];
    return current;
}

} // namespace core

// sequences

namespace detail {

/// What a walk over a collection yields for each of its entries.
enum class Yield {
    Item,   ///< the entry itself: an item of a Vec or List
    Member, ///< the key of a map entry: a member of a set
    Val,    ///< the value of a map entry
    Pair,   ///< both, as an Entry
};

/// A single pass over a collection, which expires with its transaction.
struct Walk {
    std::optional<Iterator> iter; // none for an empty walk
    Yield yield = Yield::Item;
    std::shared_ptr<TxState> tx;
    std::optional<ReadCursor> current;

    void advance() {
        checkActive(tx);
        current = iter ? iter->next() : std::nullopt;
    }
    bool done() const {
        checkActive(tx);
        return !current;
    }
    View view() const {
        checkActive(tx);
        switch (yield) {
        case Yield::Member: return Access::makeView(current->readKeyValuePair().keyCursor, tx);
        case Yield::Val: return Access::makeView(current->readKeyValuePair().valueCursor, tx);
        default: return Access::makeView(current, tx);
        }
    }
    Entry entry() const {
        checkActive(tx);
        const KeyValuePair pair = current->readKeyValuePair();
        return Entry{entryKey("entries", *current, pair), Access::makeView(pair.valueCursor, tx)};
    }
};

/// Where a walk that starts at `index` starts, or nullopt if past the end.
inline std::optional<int64_t> startIndex(const char *op, int64_t index, uint64_t size) {
    if (index >= 0 && static_cast<uint64_t>(index) >= size) return std::nullopt;
    const auto resolved = resolveIndex(index, size);
    if (!resolved) {
        throw std::out_of_range(std::string("xitdb: ") + op + ": index " + std::to_string(index) +
                                " is before the start of a collection of " + std::to_string(size));
    }
    return static_cast<int64_t>(*resolved);
}

/// Opens the iterator of `cursor`, starting at `from` if given.
inline void startWalk(const char *op, Walk &walk, const ReadCursor &cursor, Kind kind, const Key *from, bool sorted) {
    if (!from) {
        walk.iter.emplace(cursor.iterator());
    } else if (from->is_index()) {
        if (const auto start = startIndex(op, from->index(), cursor.count())) walk.iter.emplace(cursor.iteratorFromIndex(*start));
    } else {
        if (!sorted) badKey(op, *from, kind);
        walk.iter.emplace(cursor.iteratorFromKey(from->name()));
    }
}

/// The items of a Vec or List, or the members of a set.
inline Walk walkItems(const char *op, const std::optional<ReadCursor> &cursor, std::shared_ptr<TxState> tx, const Key *from) {
    Walk walk;
    walk.tx = std::move(tx);
    const Kind kind = kindOf(cursor);
    switch (kind) {
    case Kind::Nil: break;
    case Kind::Vec:
    case Kind::List:
        if (from && !from->is_index()) badKey(op, *from, kind);
        startWalk(op, walk, *cursor, kind, from, false);
        break;
    case Kind::Set:
        if (from) badKey(op, *from, kind);
        walk.yield = Yield::Member;
        startWalk(op, walk, *cursor, kind, nullptr, false);
        break;
    case Kind::SortedSet:
        walk.yield = Yield::Member;
        startWalk(op, walk, *cursor, kind, from, true);
        break;
    default: badKind(op, kind);
    }
    return walk;
}

/// The entries (or the values) of a Map or SortedMap.
inline Walk walkEntries(const char *op, const std::optional<ReadCursor> &cursor, std::shared_ptr<TxState> tx, const Key *from,
                        Yield yield) {
    Walk walk;
    walk.tx = std::move(tx);
    walk.yield = yield;
    const Kind kind = kindOf(cursor);
    switch (kind) {
    case Kind::Nil: break;
    case Kind::Map:
        if (from) badKey(op, *from, kind);
        startWalk(op, walk, *cursor, kind, nullptr, false);
        break;
    case Kind::SortedMap: startWalk(op, walk, *cursor, kind, from, true); break;
    default: badKind(op, kind);
    }
    return walk;
}

} // namespace detail

template <class Self>
class Readable<Self>::Iterator {
public:
    explicit Iterator(detail::Walk walk) : walk_(std::make_unique<detail::Walk>(std::move(walk))) { walk_->advance(); }
    Iterator(Iterator &&) noexcept = default;
    Iterator &operator=(Iterator &&) noexcept = default;

    View operator*() const { return walk_->view(); }
    Iterator &operator++() {
        walk_->advance();
        return *this;
    }
    bool operator!=(Sentinel) const { return !walk_->done(); }
    bool operator==(Sentinel) const { return walk_->done(); }

private:
    std::unique_ptr<detail::Walk> walk_;
};

template <class Self>
typename Readable<Self>::Iterator Readable<Self>::begin() const {
    const Self &self = static_cast<const Self &>(*this);
    return Iterator(detail::walkItems("iteration", detail::Access::cursorOf(self), detail::Access::tokenOf(self), nullptr));
}

template <class Self>
typename Readable<Self>::Sentinel Readable<Self>::end() const {
    return {};
}

struct Seq::Impl {
    detail::Walk walk;
    bool started = false;
};

class Seq::Iterator {
public:
    explicit Iterator(Impl *impl) : impl_(impl) {}
    View operator*() const { return impl_->walk.view(); }
    Iterator &operator++() {
        impl_->walk.advance();
        return *this;
    }
    bool operator!=(Sentinel) const { return !impl_->walk.done(); }
    bool operator==(Sentinel) const { return impl_->walk.done(); }

private:
    Impl *impl_;
};

inline Seq::Seq() : impl_(std::make_unique<Impl>()) {}
inline Seq::Seq(Seq &&) noexcept = default;
inline Seq &Seq::operator=(Seq &&) noexcept = default;
inline Seq::~Seq() = default;

inline Seq::Iterator Seq::begin() & {
    if (!impl_) impl_ = std::make_unique<Impl>(); // moved from: empty
    detail::checkActive(impl_->walk.tx);
    if (!impl_->started) {
        impl_->started = true;
        impl_->walk.advance();
    }
    return Iterator(impl_.get());
}

inline Seq::Sentinel Seq::end() { return {}; }

struct Entries::Impl {
    detail::Walk walk;
    bool started = false;
};

class Entries::Iterator {
public:
    explicit Iterator(Impl *impl) : impl_(impl) {}
    Entry operator*() const { return impl_->walk.entry(); }
    Iterator &operator++() {
        impl_->walk.advance();
        return *this;
    }
    bool operator!=(Sentinel) const { return !impl_->walk.done(); }
    bool operator==(Sentinel) const { return impl_->walk.done(); }

private:
    Impl *impl_;
};

inline Entries::Entries() : impl_(std::make_unique<Impl>()) {}
inline Entries::Entries(Entries &&) noexcept = default;
inline Entries &Entries::operator=(Entries &&) noexcept = default;
inline Entries::~Entries() = default;

inline Entries::Iterator Entries::begin() & {
    if (!impl_) impl_ = std::make_unique<Impl>(); // moved from: empty
    detail::checkActive(impl_->walk.tx);
    if (!impl_->started) {
        impl_->started = true;
        impl_->walk.advance();
    }
    return Iterator(impl_.get());
}

inline Entries::Sentinel Entries::end() { return {}; }

inline Seq detail::Access::makeSeq(Walk walk) {
    Seq result;
    result.impl_->walk = std::move(walk);
    return result;
}

inline Entries detail::Access::makeEntries(Walk walk) {
    Entries result;
    result.impl_->walk = std::move(walk);
    return result;
}

// the read functions

namespace detail {

/// The number of entries of a hash map or set that was written without a count.
inline uint64_t walkCount(const ReadCursor &cursor) {
    uint64_t n = 0;
    for (const ReadCursor &entry : cursor.iterator()) {
        (void)entry;
        n++;
    }
    return n;
}

template <class S>
std::optional<ReadCursor> readCursor(const Readable<S> &coll) {
    return Access::cursorOf(static_cast<const S &>(coll));
}

template <class S>
const std::shared_ptr<TxState> &tokenOf(const Readable<S> &coll) {
    return Access::tokenOf(static_cast<const S &>(coll));
}

[[noreturn]] inline void noSuchIndex(const char *op, int64_t index) {
    throw std::out_of_range(std::string("xitdb: ") + op + ": there is no item at index " + std::to_string(index));
}

} // namespace detail

inline namespace core {

template <class S>
bool contains_fn::operator()(const Readable<S> &coll, const Key &key) const {
    const auto cursor = detail::readCursor(coll);
    if (!cursor) return false;
    const Slot slot = cursor->slot();
    const Kind kind = detail::kindOf(*cursor, slot);
    switch (slot.tag) {
    case Tag::None: return false;
    case Tag::HashMap:
    case Tag::CountedHashMap:
        if (!key.is_name()) detail::badKey("contains", key, kind);
        return cursor->readPath({path::hashMapGetKvPair(detail::hashName(*cursor, key.name()))}).has_value();
    case Tag::HashSet:
    case Tag::CountedHashSet:
        if (!key.is_name()) detail::badKey("contains", key, kind);
        return cursor->readPath({path::hashMapGetKey(detail::hashName(*cursor, key.name()))}).has_value();
    case Tag::SortedMap:
        if (!key.is_name()) detail::badKey("contains", key, kind);
        return cursor->readPath({path::sortedMapGetKvPair(key.name())}).has_value();
    case Tag::SortedSet:
        if (!key.is_name()) detail::badKey("contains", key, kind);
        return cursor->readPath({path::sortedMapGetKey(key.name())}).has_value();
    case Tag::ArrayList:
    case Tag::LinkedArrayList:
        if (!key.is_index()) detail::badKey("contains", key, kind);
        return detail::resolveIndex(key.index(), cursor->count()).has_value();
    default: detail::badKind("contains", kind);
    }
}

template <class S>
uint64_t count_fn::operator()(const Readable<S> &coll) const {
    const auto cursor = detail::readCursor(coll);
    if (!cursor) return 0;
    const Slot slot = cursor->slot();
    switch (slot.tag) {
    case Tag::None: return 0;
    case Tag::HashMap:
    case Tag::HashSet: return detail::walkCount(*cursor);
    case Tag::Bytes:
    case Tag::ShortBytes:
        if (detail::kindOf(*cursor, slot) != Kind::String) detail::badKind("count", Kind::Bool);
        return cursor->count();
    case Tag::CountedHashMap:
    case Tag::CountedHashSet:
    case Tag::ArrayList:
    case Tag::LinkedArrayList:
    case Tag::SortedMap:
    case Tag::SortedSet: return cursor->count();
    default: detail::badKind("count", detail::kindOf(*cursor, slot));
    }
}

template <class S>
bool empty_fn::operator()(const Readable<S> &coll) const {
    const auto cursor = detail::readCursor(coll);
    if (cursor) {
        const Tag tag = cursor->tag();
        // probe one entry rather than walk them all
        if (tag == Tag::HashMap || tag == Tag::HashSet) return !cursor->iterator().next().has_value();
    }
    return count(coll) == 0;
}

template <class S>
View nth_fn::operator()(const Readable<S> &coll, const Key &key) const {
    const int64_t index = detail::indexOf("nth", key);
    const auto cursor = detail::readCursor(coll);
    const Kind kind = detail::kindOf(cursor);
    std::optional<ReadCursor> found;
    switch (kind) {
    case Kind::Nil: break;
    case Kind::Vec:
    case Kind::List: found = detail::readStep("nth", cursor, Key(index)); break;
    case Kind::SortedSet:
        if (auto entry = cursor->readPath({path::sortedMapGetIndex(index)})) found = entry->readKeyValuePair().keyCursor;
        break;
    default: detail::badKind("nth", kind);
    }
    if (!found) detail::noSuchIndex("nth", index);
    return detail::Access::makeView(found, detail::tokenOf(coll));
}

template <class S>
View first_fn::operator()(const Readable<S> &coll) const {
    const auto cursor = detail::readCursor(coll);
    const Kind kind = detail::kindOf(cursor);
    if (kind != Kind::Nil && kind != Kind::Vec && kind != Kind::List) detail::badKind("first", kind);
    return detail::Access::makeView(detail::readStep("first", cursor, Key(0)), detail::tokenOf(coll));
}

template <class S>
View last_fn::operator()(const Readable<S> &coll) const {
    const auto cursor = detail::readCursor(coll);
    const Kind kind = detail::kindOf(cursor);
    if (kind != Kind::Nil && kind != Kind::Vec && kind != Kind::List) detail::badKind("last", kind);
    return detail::Access::makeView(detail::readStep("last", cursor, Key(-1)), detail::tokenOf(coll));
}

template <class S>
Seq seq_fn::operator()(const Readable<S> &coll) const {
    return detail::Access::makeSeq(detail::walkItems("seq", detail::readCursor(coll), detail::tokenOf(coll), nullptr));
}

template <class S>
Seq seq_fn::operator()(const Readable<S> &coll, const Key &from) const {
    return detail::Access::makeSeq(detail::walkItems("seq", detail::readCursor(coll), detail::tokenOf(coll), &from));
}

template <class S>
Entries entries_fn::operator()(const Readable<S> &coll) const {
    return detail::Access::makeEntries(
        detail::walkEntries("entries", detail::readCursor(coll), detail::tokenOf(coll), nullptr, detail::Yield::Pair));
}

template <class S>
Entries entries_fn::operator()(const Readable<S> &coll, const Key &from) const {
    return detail::Access::makeEntries(
        detail::walkEntries("entries", detail::readCursor(coll), detail::tokenOf(coll), &from, detail::Yield::Pair));
}

template <class S>
std::vector<std::string> keys_fn::operator()(const Readable<S> &coll) const {
    std::vector<std::string> out;
    detail::Walk walk = detail::walkEntries("keys", detail::readCursor(coll), detail::tokenOf(coll), nullptr, detail::Yield::Pair);
    for (walk.advance(); !walk.done(); walk.advance()) out.push_back(detail::entryKey("keys", *walk.current, walk.current->readKeyValuePair()));
    return out;
}

template <class S>
Seq vals_fn::operator()(const Readable<S> &coll) const {
    return detail::Access::makeSeq(
        detail::walkEntries("vals", detail::readCursor(coll), detail::tokenOf(coll), nullptr, detail::Yield::Val));
}

template <class S>
uint64_t rank_fn::operator()(const Readable<S> &coll, const Key &key) const {
    const auto cursor = detail::readCursor(coll);
    const Kind kind = detail::kindOf(cursor);
    if (kind != Kind::Nil && kind != Kind::SortedMap && kind != Kind::SortedSet) detail::badKind("rank", kind);
    if (!key.is_name()) detail::badKey("rank", key, kind);
    if (kind == Kind::Nil) return 0;
    return cursor->sortedRank(key.name());
}

template <class S>
Value materialize_fn::operator()(const Readable<S> &value) const {
    return detail::materializeCursor(detail::readCursor(value));
}

} // namespace core

// writes to collections

namespace detail {

/// The kind at a Draft's location now.
inline Kind kindAt(const Draft &draft) { return kindOf(Access::cursorOf(draft)); }

/// Opens the collection at a Draft's location for writing. If nothing is
/// there, makes a collection with the tag `ifNil` (Tag::None: don't).
inline WriteCursor openAt(const char *op, const Draft &draft, Tag ifNil) {
    TxState &tx = Access::txOf(draft);
    const Path &path = Access::pathOf(draft);
    const WriteCursor loc = resolveWrite(op, tx, path);
    Tag tag = loc.slot().tag;
    if (tag == Tag::None) tag = ifNil;
    WriteCursor opened = loc;
    switch (tag) {
    case Tag::ArrayList: opened = loc.writePath({path::arrayListInit()}); break;
    case Tag::LinkedArrayList: opened = loc.writePath({path::linkedArrayListInit()}); break;
    case Tag::HashMap:
    case Tag::CountedHashMap: opened = loc.writePath({path::hashMapInit(tag == Tag::CountedHashMap, false)}); break;
    case Tag::HashSet:
    case Tag::CountedHashSet: opened = loc.writePath({path::hashMapInit(tag == Tag::CountedHashSet, true)}); break;
    case Tag::SortedMap: opened = loc.writePath({path::sortedMapInit(false)}); break;
    case Tag::SortedSet: opened = loc.writePath({path::sortedMapInit(true)}); break;
    default: badKind(op, kindOf(loc));
    }
    return opened;
}

/// Appends to an opened Vec or List.
inline WriteCursor appendSlot(const WriteCursor &list) {
    if (list.slot().tag == Tag::ArrayList) return list.writePath({path::arrayListAppend()});
    return list.writePath({path::linkedArrayListAppend()});
}

/// Adds a member to an opened set, unless it is there already.
inline void addMember(const WriteCursor &set, std::string_view member) {
    if (set.slot().tag == Tag::SortedSet) {
        set.writePath({path::sortedMapGetKey(member)});
        return;
    }
    WriteCursor key = set.writePath({path::hashMapGetKey(hashName(set, member))});
    if (key.slot().empty()) writeName(key, member);
}

/// The slot for `key` in an opened map, with the key stored.
inline WriteCursor putSlot(const WriteCursor &map, const std::string &key) {
    if (map.slot().tag == Tag::SortedMap) return map.writePath({path::sortedMapGetValue(key)});
    return writeStep("put", map, Key(key));
}

[[noreturn]] inline void memberNotString(const char *op, Kind kind) {
    typeError(std::string(op) + ": a set member must be a string, got " + kind_name(kind));
}

template <class S>
std::string memberString(const char *op, const TxState &tx, const S &source) {
    // a member's bytes are written, not shared, but the source is checked as for any write
    sourceCursor(tx, source);
    const Kind kind = source.kind();
    if (kind != Kind::String) memberNotString(op, kind);
    return source.template as<std::string>();
}

inline std::string memberString(const char *op, const TxState &, const Value &source) {
    if (source.kind() != Kind::String) memberNotString(op, source.kind());
    return source.as<std::string>();
}

inline bool isSequenceKind(Kind kind) {
    return kind == Kind::Vec || kind == Kind::List || kind == Kind::Set || kind == Kind::SortedSet;
}

inline bool isMapKind(Kind kind) { return kind == Kind::Map || kind == Kind::SortedMap; }

template <class V>
Draft conj(const Draft &coll, const V &val) {
    TxState &tx = Access::txOf(coll);
    const Kind kind = kindAt(coll);
    if (isSetKind(kind)) {
        const std::string member = memberString("conj", tx, val);
        addMember(openAt("conj", coll, Tag::None), member);
        return coll;
    }
    if (kind != Kind::Nil && kind != Kind::Vec && kind != Kind::List) badKind("conj", kind);
    const Source source = captureSource(tx, val);
    writeSource(appendSlot(openAt("conj", coll, Tag::ArrayList)), source);
    return coll;
}

/// What into and merge read from: a Value, or a cursor captured before
/// anything is written.
struct From {
    const Value *value = nullptr;
    std::optional<ReadCursor> cursor;
    Kind kind = Kind::Nil;
};

inline From captureFrom(TxState &, const Value &value) { return From{&value, std::nullopt, value.kind()}; }

template <class S>
From captureFrom(TxState &tx, const S &source) {
    From from;
    from.cursor = sourceCursor(tx, source);
    from.kind = kindOf(from.cursor);
    return from;
}

/// Whether a collection that was captured has no items. Probes one rather
/// than counting, which an uncounted map or set would have to walk.
inline bool isEmpty(const From &from) {
    if (from.value) return count(*from.value) == 0;
    return !from.cursor || !from.cursor->iterator().next().has_value();
}

/// Whether what was captured is data of this transaction, which must be
/// frozen before it is shared.
inline bool inTransaction(const Value &) { return false; }
inline bool inTransaction(const View &view) { return Access::tokenOf(view) != nullptr; }
inline bool inTransaction(const Draft &) { return true; }

template <class V>
Draft into(const Draft &coll, const V &source) {
    TxState &tx = Access::txOf(coll);
    const From from = captureFrom(tx, source);
    if (from.kind == Kind::Nil) return coll;
    if (!isSequenceKind(from.kind)) typeError(std::string("into: can't add the items of a ") + kind_name(from.kind));
    if (isEmpty(from)) return coll;

    const Kind target = kindAt(coll);
    const bool toSet = isSetKind(target);
    if (target != Kind::Nil && !toSet && target != Kind::Vec && target != Kind::List) badKind("into", target);

    if (from.value) {
        const Value &v = *from.value;
        if (count(v) == 0) return coll;
        if (toSet) {
            // check every member before writing any
            std::vector<std::string> members;
            auto addAll = [&](const auto &items) {
                for (const auto &item : items) members.push_back(memberString("into", tx, Value(item)));
            };
            switch (v.kind()) {
            case Kind::Vec: addAll(v.vec()); break;
            case Kind::List: addAll(v.list()); break;
            case Kind::Set: addAll(v.set()); break;
            default: addAll(v.sorted_set()); break;
            }
            const WriteCursor set = openAt("into", coll, Tag::None);
            for (const std::string &member : members) addMember(set, member);
        } else {
            const WriteCursor list = openAt("into", coll, Tag::ArrayList);
            auto appendAll = [&](const auto &items) {
                for (const auto &item : items) writeValue(appendSlot(list), Value(item));
            };
            switch (v.kind()) {
            case Kind::Vec: appendAll(v.vec()); break;
            case Kind::List: appendAll(v.list()); break;
            case Kind::Set: appendAll(v.set()); break;
            default: appendAll(v.sorted_set()); break;
            }
        }
        return coll;
    }

    const bool fromSet = isSetKind(from.kind);
    Iterator items = from.cursor->iterator();
    std::optional<ReadCursor> item = items.next();
    if (!item) return coll;
    if (toSet) {
        std::vector<std::string> members;
        for (; item; item = items.next()) {
            const ReadCursor member = fromSet ? item->readKeyValuePair().keyCursor : *item;
            if (from.kind == Kind::Set && codecOf(member)) {
                members.push_back(readName(member));
                continue;
            }
            const Kind kind = kindOf(member);
            if (kind != Kind::String) memberNotString("into", kind);
            members.push_back(from.kind == Kind::SortedSet ? member.readBytes() : readName(member));
        }
        const WriteCursor set = openAt("into", coll, Tag::None);
        for (const std::string &member : members) addMember(set, member);
    } else {
        // the items are shared, so data of this transaction is frozen first
        if (inTransaction(source)) freeze(tx);
        const WriteCursor list = openAt("into", coll, Tag::ArrayList);
        for (; item; item = items.next()) {
            const Slot slot = fromSet ? item->readKeyValuePair().keyCursor.slot() : item->slot();
            appendSlot(list).write(Data(slot));
        }
    }
    return coll;
}

template <class V>
Draft merge(const Draft &coll, const V &source) {
    TxState &tx = Access::txOf(coll);
    const From from = captureFrom(tx, source);
    if (from.kind == Kind::Nil) return coll;
    if (!isMapKind(from.kind)) typeError(std::string("merge: can't merge the entries of a ") + kind_name(from.kind));
    if (isEmpty(from)) return coll;
    const Kind target = kindAt(coll);
    if (target != Kind::Nil && !isMapKind(target)) badKind("merge", target);

    if (from.value) {
        using M = std::map<std::string, Value, std::less<>>;
        const M &entries = from.kind == Kind::Map ? static_cast<const M &>(from.value->map()) : from.value->sorted_map();
        if (entries.empty()) return coll;
        const WriteCursor map = openAt("merge", coll, countedAt(tx.current()) ? Tag::CountedHashMap : Tag::HashMap);
        for (const auto &[key, val] : entries) writeValue(putSlot(map, key), val);
        return coll;
    }

    std::vector<std::pair<std::string, Slot>> entries;
    for (const ReadCursor &entry : from.cursor->iterator()) {
        const KeyValuePair pair = entry.readKeyValuePair();
        entries.emplace_back(entryKey("merge", entry, pair), pair.valueCursor.slot());
    }
    if (entries.empty()) return coll;
    if (inTransaction(source)) freeze(tx);
    const WriteCursor map = openAt("merge", coll, countedAt(tx.current()) ? Tag::CountedHashMap : Tag::HashMap);
    for (const auto &[key, slot] : entries) putSlot(map, key).write(Data(slot));
    return coll;
}

} // namespace detail

inline namespace core {

inline Draft dissoc_fn::operator()(const Draft &coll, const Key &key) const {
    const Kind kind = detail::kindAt(coll);
    if (kind != Kind::Nil && !detail::isMapKind(kind)) detail::badKind("dissoc", kind);
    if (!key.is_name()) detail::badKey("dissoc", key, kind);
    if (!contains(coll, key)) return coll;
    const WriteCursor map = detail::openAt("dissoc", coll, Tag::None);
    if (kind == Kind::SortedMap) {
        map.writePath({path::sortedMapRemove(key.name())});
    } else {
        map.writePath({path::hashMapRemove(detail::hashName(map, key.name()))});
    }
    return coll;
}

inline Draft disj_fn::operator()(const Draft &coll, const Key &member) const {
    const Kind kind = detail::kindAt(coll);
    if (kind != Kind::Nil && !detail::isSetKind(kind)) detail::badKind("disj", kind);
    if (!member.is_name()) detail::badKey("disj", member, kind);
    if (!contains(coll, member)) return coll;
    const WriteCursor set = detail::openAt("disj", coll, Tag::None);
    if (kind == Kind::SortedSet) {
        set.writePath({path::sortedMapRemove(member.name())});
    } else {
        set.writePath({path::hashMapRemove(detail::hashName(set, member.name()))});
    }
    return coll;
}

inline Draft pop_fn::operator()(const Draft &coll) const {
    const Kind kind = detail::kindAt(coll);
    if (kind != Kind::Nil && kind != Kind::Vec && kind != Kind::List) detail::badKind("pop", kind);
    const uint64_t n = count(coll);
    if (n == 0) throw std::out_of_range("xitdb: pop: the collection is empty");
    const WriteCursor list = detail::openAt("pop", coll, Tag::None);
    if (kind == Kind::Vec) {
        list.writePath({path::arrayListSlice(n - 1)});
    } else {
        list.writePath({path::linkedArrayListSlice(0, n - 1)});
    }
    return coll;
}

inline Draft conj_fn::operator()(const Draft &coll, const Value &val) const { return detail::conj(coll, val); }
inline Draft conj_fn::operator()(const Draft &coll, const View &val) const { return detail::conj(coll, val); }
inline Draft conj_fn::operator()(const Draft &coll, const Draft &val) const { return detail::conj(coll, val); }

inline Draft into_fn::operator()(const Draft &coll, const Value &from) const { return detail::into(coll, from); }
inline Draft into_fn::operator()(const Draft &coll, const View &from) const { return detail::into(coll, from); }
inline Draft into_fn::operator()(const Draft &coll, const Draft &from) const { return detail::into(coll, from); }

inline Draft merge_fn::operator()(const Draft &coll, const Value &from) const { return detail::merge(coll, from); }
inline Draft merge_fn::operator()(const Draft &coll, const View &from) const { return detail::merge(coll, from); }
inline Draft merge_fn::operator()(const Draft &coll, const Draft &from) const { return detail::merge(coll, from); }

} // namespace core

// writes that only a List can do cheaply

namespace detail {

inline void requireList(const char *op, Kind kind) {
    if (kind == Kind::Vec) {
        typeError(std::string(op) + " needs a list: a vec can only change at its end. Store the collection as a List");
    }
    if (kind != Kind::List) badKind(op, kind);
}

template <class V>
Draft insertAt(const Draft &list, const Key &key, const V &val) {
    const int64_t index = indexOf("insert_at", key);
    TxState &tx = Access::txOf(list);
    requireList("insert_at", kindAt(list));
    const auto at = writeIndex("insert_at", index, count(list));
    const Source source = captureSource(tx, val);
    const WriteCursor opened = openAt("insert_at", list, Tag::None);
    if (at) {
        writeSource(opened.writePath({path::linkedArrayListInsert(static_cast<int64_t>(*at))}), source);
    } else {
        writeSource(appendSlot(opened), source);
    }
    return list;
}

template <class V>
Draft concat(const Draft &list, const V &other) {
    TxState &tx = Access::txOf(list);
    requireList("concat", kindAt(list));
    const From from = captureFrom(tx, other);
    if (from.kind == Kind::Nil) return list;
    requireList("concat", from.kind);
    const Slot slot = from.cursor->slot();
    if (inTransaction(other)) freeze(tx);
    openAt("concat", list, Tag::None).writePath({path::linkedArrayListConcat(slot)});
    return list;
}

/// The number plus `delta` (1 or -1), keeping its kind.
inline Value addOne(const char *op, const Value &n, int delta) {
    switch (n.kind()) {
    case Kind::Int: {
        const int64_t i = n.as<int64_t>();
        if (delta > 0 ? i == std::numeric_limits<int64_t>::max() : i == std::numeric_limits<int64_t>::min()) {
            throw std::overflow_error(std::string("xitdb: ") + op + ": " + std::to_string(i) + " is the end of the int range");
        }
        return Value(i + delta);
    }
    case Kind::Uint: {
        const uint64_t u = n.as<uint64_t>();
        if (delta > 0 ? u == std::numeric_limits<uint64_t>::max() : u == 0) {
            throw std::overflow_error(std::string("xitdb: ") + op + ": " + std::to_string(u) + " is the end of the uint range");
        }
        return Value(delta > 0 ? u + 1 : u - 1);
    }
    case Kind::Float: return Value(n.as<double>() + delta);
    default: badKind(op, n.kind());
    }
}

} // namespace detail

inline namespace core {

inline Draft insert_at_fn::operator()(const Draft &list, const Key &index, const Value &val) const {
    return detail::insertAt(list, index, val);
}
inline Draft insert_at_fn::operator()(const Draft &list, const Key &index, const View &val) const {
    return detail::insertAt(list, index, val);
}
inline Draft insert_at_fn::operator()(const Draft &list, const Key &index, const Draft &val) const {
    return detail::insertAt(list, index, val);
}

inline Draft remove_at_fn::operator()(const Draft &list, const Key &key) const {
    const int64_t index = detail::indexOf("remove_at", key);
    detail::requireList("remove_at", detail::kindAt(list));
    const auto at = detail::resolveIndex(index, count(list));
    if (!at) detail::noSuchIndex("remove_at", index);
    detail::openAt("remove_at", list, Tag::None).writePath({path::linkedArrayListRemove(static_cast<int64_t>(*at))});
    return list;
}

inline Draft slice_fn::operator()(const Draft &coll, uint64_t offset, uint64_t size) const {
    const Kind kind = detail::kindAt(coll);
    if (kind != Kind::Nil && kind != Kind::Vec && kind != Kind::List) detail::badKind("slice", kind);
    if (kind == Kind::Vec && offset != 0) {
        detail::typeError("slice: a vec can only be cut at its end, so the offset must be 0. Store the collection as a List");
    }
    const uint64_t n = count(coll);
    if (offset > n || size > n - offset) {
        throw std::out_of_range("xitdb: slice: " + std::to_string(size) + " items from " + std::to_string(offset) +
                                " reach past the end of a collection of " + std::to_string(n));
    }
    if (kind == Kind::Nil) return coll;
    const WriteCursor list = detail::openAt("slice", coll, Tag::None);
    if (kind == Kind::Vec) {
        list.writePath({path::arrayListSlice(size)});
    } else {
        list.writePath({path::linkedArrayListSlice(offset, size)});
    }
    return coll;
}

inline Draft concat_fn::operator()(const Draft &list, const View &other) const { return detail::concat(list, other); }
inline Draft concat_fn::operator()(const Draft &list, const Draft &other) const { return detail::concat(list, other); }

inline Value inc_fn::operator()(const Value &n) const { return detail::addOne("inc", n, 1); }
inline Value dec_fn::operator()(const Value &n) const { return detail::addOne("dec", n, -1); }

template <class S>
Value inc_fn::operator()(const Readable<S> &n) const {
    const Kind kind = n.kind();
    if (kind != Kind::Int && kind != Kind::Uint && kind != Kind::Float) detail::badKind("inc", kind);
    return detail::addOne("inc", n.template as<Value>(), 1);
}

template <class S>
Value dec_fn::operator()(const Readable<S> &n) const {
    const Kind kind = n.kind();
    if (kind != Kind::Int && kind != Kind::Uint && kind != Kind::Float) detail::badKind("dec", kind);
    return detail::addOne("dec", n.template as<Value>(), -1);
}

} // namespace core

// history

namespace detail {

/// Moment `index` of a pinned history list. It must exist.
inline View momentAt(const std::optional<ReadCursor> &list, uint64_t index) {
    return Access::makeView(ReadArrayList(*list).getCursor(static_cast<int64_t>(index)), nullptr);
}

} // namespace detail

class History::Iterator {
public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = View;
    using difference_type = std::ptrdiff_t;
    using pointer = void;
    using reference = View;

    Iterator() = default;

    View operator*() const { return detail::momentAt(list_, index_); }
    Iterator &operator++() {
        index_++;
        return *this;
    }
    Iterator operator++(int) {
        Iterator old = *this;
        index_++;
        return old;
    }
    friend bool operator==(const Iterator &a, const Iterator &b) {
        return a.index_ == b.index_ && a.list_.has_value() == b.list_.has_value() &&
               (!a.list_ || (a.list_->raw().db == b.list_->raw().db && a.list_->raw().slot.value == b.list_->raw().slot.value));
    }
    friend bool operator!=(const Iterator &a, const Iterator &b) { return !(a == b); }

private:
    friend class History;
    Iterator(std::optional<ReadCursor> list, uint64_t index) : list_(std::move(list)), index_(index) {}
    std::optional<ReadCursor> list_;
    uint64_t index_ = 0;
};

inline History::History(std::optional<ReadCursor> list)
    : list_(std::move(list)), size_(list_ ? ReadArrayList(*list_).count() : 0) {}
inline uint64_t History::size() const { return size_; }
inline bool History::empty() const { return size_ == 0; }

inline View History::operator[](const Key &key) const {
    const int64_t index = detail::indexOf("history", key);
    const auto resolved = detail::resolveIndex(index, size_);
    if (!resolved) {
        throw std::out_of_range("xitdb: history: there is no moment " + std::to_string(index) + " in a history of " +
                                std::to_string(size_));
    }
    return detail::momentAt(list_, *resolved);
}

inline History::Iterator History::begin() const { return Iterator(list_, 0); }
inline History::Iterator History::end() const { return Iterator(list_, size_); }

// a root cursor follows new commits, so pin the one there is now
inline History Store::history() const { return History(db_.rootCursor().readPath({})); }

inline Store Store::compact(const std::string &path) {
    std::error_code error;
    if (std::filesystem::symlink_status(path, error).type() != std::filesystem::file_type::not_found) {
        throw UsageError("xitdb: compact: something already exists at " + path);
    }
    return Store(db_.compact(path));
}

// Pure edits. A branch borrows a View or owns a Value.

// A persistent AVL tree. Share the entries too, so copying a path never
// copies the strings in its keys. A null child removes a map entry. A
// stored nil has a real child.
struct Edit::Changes {
    using Tree = std::shared_ptr<const Changes>;
    using Entry = std::pair<Key, std::shared_ptr<const Edit>>;
    using Item = std::shared_ptr<const Entry>;

    Item item;
    Tree left, right;
    int height;

    static int heightOf(const Tree &tree) { return tree ? tree->height : 0; }

    Changes(const Item &item, const Tree &left, const Tree &right)
        : item(item), left(left), right(right), height(1 + std::max(heightOf(left), heightOf(right))) {}

    static Tree node(const Item &item, const Tree &left, const Tree &right) {
        return std::make_shared<const Changes>(item, left, right);
    }

    // Rotate as we rebuild the search path, leaving older roots intact.
    static Tree balance(const Item &item, const Tree &left, const Tree &right) {
        if (heightOf(left) > heightOf(right) + 1) {
            if (heightOf(left->left) >= heightOf(left->right))
                return node(left->item, left->left, node(item, left->right, right));
            const auto &mid = left->right;
            return node(mid->item, node(left->item, left->left, mid->left), node(item, mid->right, right));
        }
        if (heightOf(right) > heightOf(left) + 1) {
            if (heightOf(right->right) >= heightOf(right->left))
                return node(right->item, node(item, left, right->left), right->right);
            const auto &mid = right->left;
            return node(mid->item, node(item, left, mid->left), node(right->item, mid->right, right->right));
        }
        return node(item, left, right);
    }

    static Tree insert(const Tree &tree, const Item &item) {
        if (!tree) return node(item, nullptr, nullptr);
        Less less;
        const auto &key = tree->item->first;
        if (less(item->first, key))
            return balance(tree->item, insert(tree->left, item), tree->right);
        if (less(key, item->first))
            return balance(tree->item, tree->left, insert(tree->right, item));
        return node(item, tree->left, tree->right);
    }

    const Entry *find(const Key &key) const {
        Less less;
        auto tree = this;
        while (tree) {
            if (less(key, tree->item->first)) tree = tree->left.get();
            else if (less(tree->item->first, key)) tree = tree->right.get();
            else return tree->item.get();
        }
        return nullptr;
    }

    // Replay appends in ascending index order.
    template <class F>
    void each(const F &f) const {
        if (left) left->each(f);
        f(item->first, item->second);
        if (right) right->each(f);
    }
};

inline Edit::Edit(const View &source) : base_(source) {
    if (detail::inTransaction(source))
        throw UsageError("xitdb: pure edits require a committed view");
}

inline Kind Edit::kind() const {
    return std::visit([](const auto &v) { return v.kind(); }, base_);
}

inline uint64_t Edit::size() const {
    return changes_ ? size_ : std::visit([](const auto &v) { return count(v); }, base_);
}

inline std::optional<Key> Edit::resolve(const Key &key) const {
    const auto k = kind();
    if (k != Kind::Vec && k != Kind::List) return key;
    auto i = detail::resolveIndex(key.index(), size());
    if (!i) return std::nullopt;
    return Key(*i);
}

inline bool Edit::contains(const Key &key) const {
    const Kind k = kind();
    if (k == Kind::Vec || k == Kind::List) return detail::resolveIndex(key.index(), size()).has_value();
    if (changes_) {
        if (auto entry = changes_->find(key)) return bool(entry->second);
    }
    return std::visit([&](const auto &v) { return core::contains(v, key); }, base_);
}

inline Edit Edit::operator[](const Key &key) const {
    auto at = resolve(key);
    if (!at) return Edit(Value{});
    if (changes_) {
        if (auto entry = changes_->find(*at)) return entry->second ? *entry->second : Edit(Value{});
    }
    return std::visit([&](const auto &v) { return Edit(get(v, *at)); }, base_);
}

inline Edit Edit::replace(const Key &key, std::shared_ptr<const Edit> child, bool present) const {
    Edit result = *this;
    result.size_ = size() - present + bool(child);
    auto item = std::make_shared<const Changes::Entry>(key, std::move(child));
    result.changes_ = Changes::insert(changes_, item);
    return result;
}

inline Edit Edit::put(const Path &path, size_t depth, Edit value) const {
    if (depth == path.size()) return value;
    const auto &key = path[depth];
    if (is_nil()) return Edit(Value(Map{})).put(path, depth, std::move(value));
    Key at = key;
    bool present = false;
    switch (kind()) {
    case Kind::Map:
    case Kind::SortedMap:
        if (!key.is_name()) detail::badKey("assoc", key, kind());
        present = contains(key);
        break;
    case Kind::Vec:
    case Kind::List:
        if (key.index() < 0 || static_cast<uint64_t>(key.index()) != size()) {
            auto index = resolve(key);
            if (!index) throw std::out_of_range("xitdb: assoc: index out of range");
            at = *index;
            present = true;
        }
        break;
    default: detail::badKind("assoc", kind());
    }
    if (depth + 1 < path.size()) value = (*this)[at].put(path, depth + 1, std::move(value));
    return replace(at, std::make_shared<Edit>(std::move(value)), present);
}

inline Edit Edit::assoc_in(const Path &path, const Value &value) const {
    return put(path, 0, Edit(value));
}

inline Edit Edit::assoc_in(const Path &path, const Edit &value) const {
    return put(path, 0, value);
}

inline Edit Edit::dissoc(const Key &key) const {
    const Kind k = kind();
    if (k != Kind::Nil && !detail::isMapKind(k)) detail::badKind("dissoc", k);
    if (!key.is_name()) detail::badKey("dissoc", key, k);
    return contains(key) ? replace(key, nullptr, true) : *this;
}

inline Edit Edit::conj(const Value &value) const {
    return conj(Edit(value));
}

inline Edit Edit::conj(const Edit &value) const {
    const Kind k = kind();
    if (k == Kind::Nil) return Edit(Value(Vec{})).assoc_in({0}, value);
    if (k == Kind::Vec || k == Kind::List) return assoc_in({size()}, value);
    if (detail::isSetKind(k)) {
        const Kind memberKind = value.kind();
        if (memberKind != Kind::String) detail::conversionError<std::string>(memberKind);
        Key member(std::visit([](const auto &v) { return v.template as<std::string>(); }, value.base_));
        if (contains(member)) return *this;
        return replace(member, std::make_shared<Edit>(Value(member.name())), false);
    }
    detail::badKind("conj", k);
}

inline Value Edit::materialize() const {
    if (!changes_) return std::visit([](const auto &v) { return v.template as<Value>(); }, base_);
    // Skip replaced branches of a View. Owned collections already share
    // their children, so copying their immediate entries is enough.
    const auto *view = std::get_if<View>(&base_);
    const auto *owned = std::get_if<Value>(&base_);
    auto map = [&](auto entries) {
        if (view) {
            for (const auto &[name, value] : core::entries(*view))
                if (!changes_->find(name)) entries.emplace(name, value.materialize());
        }
        changes_->each([&](const Key &key, const auto &child) {
            if (child) entries.insert_or_assign(key.name(), child->materialize());
            else entries.erase(key.name());
        });
        return Value(std::move(entries));
    };
    auto sequence = [&](auto items) {
        items.resize(size_);
        if (view) {
            size_t i = 0;
            for (const auto &value : core::seq(*view)) {
                if (!changes_->find(i)) items[i] = value.materialize();
                ++i;
            }
        }
        changes_->each([&](const Key &key, const auto &child) { items[key.index()] = child->materialize(); });
        return Value(std::move(items));
    };
    auto set = [&](auto members) {
        changes_->each([&](const Key &key, const auto &) { members.insert(key.name()); });
        return Value(std::move(members));
    };
    switch (kind()) {
    case Kind::Map: return map(owned ? owned->map() : Map{});
    case Kind::SortedMap: return map(owned ? owned->sorted_map() : SortedMap{});
    case Kind::Vec: return sequence(owned ? owned->vec() : Vec{});
    case Kind::List: return sequence(owned ? owned->list() : List{});
    case Kind::Set: return set(owned ? owned->set() : view->materialize().set());
    case Kind::SortedSet: return set(owned ? owned->sorted_set() : view->materialize().sorted_set());
    default: detail::badKind("materialize", kind());
    }
}

inline void Edit::write(const Draft &target) const {
    std::visit([&](const auto &v) { core::assoc_in(target, {}, v); }, base_);
    if (!changes_) return;
    const bool set = detail::isSetKind(kind());
    changes_->each([&](const Key &key, const auto &child) {
        if (set) core::conj(target, key.name());
        else if (child) child->write(target[key]);
        else core::dissoc(target, key);
    });
}

inline View Store::reset(const Edit &edit) {
    return transact([&](Draft root) { edit.write(root); });
}

namespace detail {

// Don't probe a generic lambda with an Edit. Its body may only work for Value.
template <class F>
inline constexpr bool isEditFunction = std::is_same_v<F, assoc_fn> || std::is_same_v<F, assoc_in_fn> ||
                                       std::is_same_v<F, dissoc_fn> || std::is_same_v<F, conj_fn> ||
                                       std::is_same_v<F, update_fn> || std::is_same_v<F, update_in_fn>;

template <class T, class F, class... Args>
T pureUpdate(T old, F &f, Args &&...args) {
    auto call = [&](auto &&arg) -> T {
        if constexpr (!std::is_invocable_v<F &, decltype(arg), Args &&...>) {
            static_assert(AlwaysFalse<decltype(arg)>::value,
                          "xitdb::update: can't call the function with the selected value and arguments");
        } else {
            using R = std::invoke_result_t<F &, decltype(arg), Args &&...>;
            if constexpr (std::is_void_v<R> || std::is_same_v<std::decay_t<R>, Draft>) {
                static_assert(AlwaysFalse<R>::value, "xitdb: a pure update must return a replacement, not void or a Draft");
            } else if constexpr (!std::is_constructible_v<T, R>) {
                static_assert(AlwaysFalse<R>::value, "xitdb::update: can't use the function's result as the replacement");
            } else {
                // Direct construction keeps an Edit or borrows a View on the Edit path.
                return T(f(std::forward<decltype(arg)>(arg), std::forward<Args>(args)...));
            }
        }
    };
    auto value = [&]() -> Value {
        if constexpr (std::is_same_v<T, Edit>) return old.materialize();
        else return std::move(old);
    };
    using Fn = Callable<F>;
    if constexpr (std::is_same_v<T, Edit> && isEditFunction<Fn>) {
        return call(std::move(old));
    } else if constexpr (HasFirstParam<Fn>::value) {
        using A = typename FirstParam<Fn>::type;
        using P = std::remove_cv_t<std::remove_reference_t<A>>;
        if constexpr (std::is_same_v<T, Edit> && std::is_same_v<P, Edit>) {
            return call(std::forward<A>(old));
        } else if constexpr (isConvertTarget<P>() && !std::is_same_v<P, Value>) {
            return call(old.template as<P>());
        } else {
            return call(value());
        }
    } else {
        return call(value());
    }
}

} // namespace detail

inline namespace core {

inline Edit get_fn::operator()(const Edit &coll, const Key &key) const { return coll[key]; }
inline Edit get_in_fn::operator()(const Edit &coll, const Path &path) const {
    Edit current = coll;
    for (const auto &key : path) current = current[key];
    return current;
}
inline bool contains_fn::operator()(const Edit &coll, const Key &key) const { return coll.contains(key); }
inline uint64_t count_fn::operator()(const Edit &coll) const { return coll.size(); }
inline Value materialize_fn::operator()(const Edit &edit) const { return edit.materialize(); }

inline Value assoc_fn::operator()(const Value &coll, const Key &key, const Value &val) const {
    return Edit(coll).assoc_in({key}, val).materialize();
}
inline Edit assoc_fn::operator()(const Edit &coll, const Key &key, const Value &val) const {
    return coll.assoc_in({key}, val);
}
inline Edit assoc_fn::operator()(const Edit &coll, const Key &key, const Edit &val) const {
    return coll.assoc_in({key}, val);
}
inline Value assoc_in_fn::operator()(const Value &coll, const Path &path, const Value &val) const {
    return Edit(coll).assoc_in(path, val).materialize();
}
inline Edit assoc_in_fn::operator()(const Edit &coll, const Path &path, const Value &val) const {
    return coll.assoc_in(path, val);
}
inline Edit assoc_in_fn::operator()(const Edit &coll, const Path &path, const Edit &val) const {
    return coll.assoc_in(path, val);
}
inline Value dissoc_fn::operator()(const Value &coll, const Key &key) const {
    return Edit(coll).dissoc(key).materialize();
}
inline Edit dissoc_fn::operator()(const Edit &coll, const Key &key) const {
    return coll.dissoc(key);
}
inline Value conj_fn::operator()(const Value &coll, const Value &val) const {
    return Edit(coll).conj(val).materialize();
}
inline Edit conj_fn::operator()(const Edit &coll, const Value &val) const {
    return coll.conj(val);
}
inline Edit conj_fn::operator()(const Edit &coll, const Edit &val) const {
    return coll.conj(val);
}
template <class F, class... Args>
inline Value update_fn::operator()(const Value &coll, const Key &key, F &&f, Args &&...args) const {
    return assoc(coll, key, detail::pureUpdate(get(coll, key), f, std::forward<Args>(args)...));
}
template <class F, class... Args>
inline Edit update_fn::operator()(const Edit &coll, const Key &key, F &&f, Args &&...args) const {
    return assoc(coll, key, detail::pureUpdate(coll[key], f, std::forward<Args>(args)...));
}
template <class F, class... Args>
inline Value update_in_fn::operator()(const Value &coll, const Path &path, F &&f, Args &&...args) const {
    return assoc_in(coll, path, detail::pureUpdate(get_in(coll, path), f, std::forward<Args>(args)...));
}
template <class F, class... Args>
inline Edit update_in_fn::operator()(const Edit &coll, const Path &path, F &&f, Args &&...args) const {
    return assoc_in(coll, path, detail::pureUpdate(get_in(coll, path), f, std::forward<Args>(args)...));
}

} // namespace core

} // namespace xitdb

#endif // XITDB_API_HPP
