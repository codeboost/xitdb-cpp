// Tests for the high-level API in xitdb-api.hpp. Like test.cpp, these check
// the C++ layer, not xitdb itself.
//
//   zig build test

#include "xitdb-api.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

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

// checks that `expr` throws an exception of type `type`
#define CHECK_THROWS(expr, type)                                                                         \
    do {                                                                                                 \
        bool caught_ = false;                                                                             \
        std::string other_;                                                                               \
        try {                                                                                            \
            (void)(expr);                                                                                \
        } catch (const type &) {                                                                         \
            caught_ = true;                                                                               \
        } catch (const std::exception &err) {                                                            \
            other_ = err.what();                                                                          \
        }                                                                                                \
        if (!caught_) {                                                                                   \
            std::cerr << __FILE__ << ":" << __LINE__ << ": expected " #type " from " #expr                \
                      << (other_.empty() ? std::string(", got nothing") : ", got another_ exception: " + other_) << "\n"; \
            failures++;                                                                                  \
        }                                                                                                \
    } while (0)

// Compile-time checks: what must and mustn't compile.

template <class T, class = void>
struct CanBegin : std::false_type {};
template <class T>
struct CanBegin<T, std::void_t<decltype(std::declval<T>().begin())>> : std::true_type {};

// finding 9: a sequence's iterator points into the sequence, so begin() needs an lvalue
static_assert(CanBegin<Seq &>::value && !CanBegin<Seq &&>::value, "Seq::begin() is lvalue-only");
static_assert(CanBegin<Entries &>::value && !CanBegin<Entries &&>::value, "Entries::begin() is lvalue-only");
// a View's iterator owns its walk, so a temporary View can be iterated
static_assert(CanBegin<View &&>::value, "View::begin() works on a temporary");

// finding 10: a const temporary's collection is returned by value
static_assert(std::is_same_v<decltype(std::declval<const Value &&>().vec()), Vec>);
static_assert(std::is_same_v<decltype(std::declval<const Value &&>().list()), List>);
static_assert(std::is_same_v<decltype(std::declval<const Value &&>().map()), Map>);
static_assert(std::is_same_v<decltype(std::declval<const Value &&>().set()), Set>);
static_assert(std::is_same_v<decltype(std::declval<const Value &&>().sorted_map()), SortedMap>);
static_assert(std::is_same_v<decltype(std::declval<const Value &&>().sorted_set()), SortedSet>);
static_assert(std::is_same_v<decltype(std::declval<const Value &>().vec()), const Vec &>);

// finding 13: integers wider than 64 bits don't convert
static_assert(!std::is_constructible_v<Key, __int128>);
static_assert(!std::is_constructible_v<Key, unsigned __int128>);
static_assert(!std::is_constructible_v<Value, __int128>);
static_assert(std::is_constructible_v<Key, int64_t> && std::is_constructible_v<Value, uint64_t>);

// finding 1: a View is copied, never moved from
static_assert(std::is_copy_constructible_v<View> && std::is_copy_assignable_v<View>);

// finding 5: index parameters take a Key, so they range-check unsigned values
static_assert(std::is_invocable_v<nth_fn, View, uint64_t>);

static void testValueKinds() {
    CHECK(Value().kind() == Kind::Nil);
    CHECK(Value(nil).kind() == Kind::Nil);
    CHECK(Value(true).kind() == Kind::Bool);
    CHECK(Value(42).kind() == Kind::Int);
    CHECK(Value(42u).kind() == Kind::Uint);
    CHECK(Value(1.5).kind() == Kind::Float);
    CHECK(Value("text").kind() == Kind::String);
    CHECK(Value(Vec{1, 2}).kind() == Kind::Vec);
    CHECK(Value(List{1}).kind() == Kind::List);
    CHECK(Value(Map{{"a", 1}}).kind() == Kind::Map);
    CHECK(Value(Set{"a"}).kind() == Kind::Set);
    CHECK(Value(SortedMap{}).kind() == Kind::SortedMap);
    CHECK(Value(SortedSet{}).kind() == Kind::SortedSet);
}

static void testValueEquality() {
    CHECK(Value() == Value(nil));
    CHECK(Value(5) == Value(5u));
    CHECK(Value(5u) == Value(int64_t{5}));
    CHECK(Value(-1) != Value(UINT64_MAX));
    CHECK(Value(UINT64_MAX) != Value(-1));
    CHECK(Value(5) != Value(5.0));
    CHECK(Value(1.5) == Value(1.5));
    CHECK(Value(std::nan("")) != Value(std::nan("")));
    CHECK(Value(true) != Value(1));
    CHECK(Value("a") == Value(std::string("a")));
    CHECK(Value("a") != Value("b"));
    CHECK(Value(nil) != Value(false));
    CHECK(Value(Vec{1, 2}) == Value(List{1, 2}));
    CHECK(Value(Vec{1, 2}) != Value(Vec{1, 2, 3}));
    CHECK(Value(Vec{1, 2}) != Value(Vec{1, "2"}));
    CHECK(Value(Map{{"a", 1}}) == Value(SortedMap{{"a", 1u}}));
    CHECK(Value(Map{{"a", 1}}) != Value(Map{{"b", 1}}));
    CHECK(Value(Set{"a", "b"}) == Value(SortedSet{"b", "a"}));
    CHECK(Value(Set{"a"}) != Value(Vec{"a"}));
    CHECK(Value(Map{}) != Value(Vec{}));
    CHECK(Value(Map{{"v", Vec{1, Map{{"x", nil}}}}}) == Value(Map{{"v", List{1u, SortedMap{{"x", nil}}}}}));
}

// "Vec{other_vec} is a vector holding one vector, not a copy"
static void testBraces() {
    const Vec inner{1, 2};
    const Vec outer{inner};
    CHECK(outer.size() == 1);
    CHECK(outer[0].kind() == Kind::Vec);
    const Vec nested = Vec{Vec{1, 2}};
    CHECK(nested.size() == 1);
    CHECK(nested[0] == Value(Vec{1, 2}));
    Vec copy = inner;
    CHECK(copy.size() == 2);
    const List listOfList{List{"a"}};
    CHECK(listOfList.size() == 1);
}

static void testValuePrinting() {
    CHECK(to_string(nil) == "nil");
    CHECK(to_string(true) == "true");
    CHECK(to_string(false) == "false");
    CHECK(to_string(42) == "42");
    CHECK(to_string(-7) == "-7");
    CHECK(to_string(UINT64_MAX) == "18446744073709551615");
    CHECK(to_string(INT64_MIN) == "-9223372036854775808");
    CHECK(to_string(1.5) == "1.5");
    CHECK(to_string(4.0) == "4.0");
    CHECK(to_string(-0.0) == "-0.0");
    CHECK(to_string(0.1) == "0.1");
    CHECK(to_string(1e300) == "1e+300");
    CHECK(to_string(1.0 / 3) == "0.3333333333333333");
    CHECK(to_string(std::nan("")) == "##NaN");
    CHECK(to_string(HUGE_VAL) == "##Inf");
    CHECK(to_string(-HUGE_VAL) == "##-Inf");
    CHECK(to_string("text") == "\"text\"");
    CHECK(to_string("a\"b\\c\nd\te\rf") == "\"a\\\"b\\\\c\\nd\\te\\rf\"");
    CHECK(to_string(std::string("\x01\0", 2)) == "\"\\u0001\\u0000\"");
    CHECK(to_string("caf\xc3\xa9") == "\"caf\xc3\xa9\"");
    CHECK(to_string(Vec{1, 2, 3}) == "[1 2 3]");
    CHECK(to_string(List{1, 2, 3}) == "(1 2 3)");
    CHECK(to_string(Vec{}) == "[]");
    CHECK(to_string(Map{}) == "{}");
    CHECK(to_string(Set{}) == "#{}");
    CHECK(to_string(Map{{"b", 2}, {"a", 1}}) == "{\"a\" 1, \"b\" 2}");
    CHECK(to_string(SortedMap{{"b", 2}, {"a", 1}}) == "{\"a\" 1, \"b\" 2}");
    CHECK(to_string(Set{"b", "a"}) == "#{\"a\" \"b\"}");
    CHECK(to_string(SortedSet{"b", "a"}) == "#{\"a\" \"b\"}");

    // the example in API.md
    const Value user = Map{
        {"name", "Alice"},
        {"age", 30},
        {"admin", true},
        {"score", 4.5},
        {"manager", nil},
        {"emails", Vec{"alice@example.com", "a@example.org"}},
        {"tags", Set{"staff", "beta"}},
        {"address", Map{{"city", "Paris"}, {"zip", "75001"}}},
    };
    std::ostringstream out;
    out << user;
    CHECK(out.str() == "{\"address\" {\"city\" \"Paris\", \"zip\" \"75001\"}, \"admin\" true, \"age\" 30, "
                       "\"emails\" [\"alice@example.com\" \"a@example.org\"], \"manager\" nil, \"name\" \"Alice\", "
                       "\"score\" 4.5, \"tags\" #{\"beta\" \"staff\"}}");
}

static void testValueConversions() {
    CHECK(Value(true).as<bool>() == true);
    CHECK(Value(-5).as<int64_t>() == -5);
    CHECK(Value(-5).as<int>() == -5);
    CHECK(Value(5u).as<int64_t>() == 5);
    CHECK(Value(5).as<uint64_t>() == 5);
    CHECK(Value(300).as<int16_t>() == 300);
    CHECK(Value(1.5).as<double>() == 1.5);
    CHECK(Value(1.5).as<float>() == 1.5f);
    CHECK(Value(3).as<double>() == 3.0);
    CHECK(Value(3u).as<float>() == 3.0f);
    CHECK(Value("hi").as<std::string>() == "hi");
    CHECK(Value(Vec{1}).as<Value>() == Value(Vec{1}));
    CHECK(Value(nil).as<std::optional<int64_t>>() == std::nullopt);
    CHECK(Value(7).as<std::optional<int64_t>>() == 7);

    // range errors are TypeErrors
    CHECK_THROWS(Value(-1).as<uint64_t>(), TypeError);
    CHECK_THROWS(Value(UINT64_MAX).as<int64_t>(), TypeError);
    CHECK_THROWS(Value(70000).as<int16_t>(), TypeError);
    CHECK_THROWS(Value(-70000).as<int16_t>(), TypeError);
    CHECK(Value(65535u).as<unsigned short>() == 65535);
    CHECK_THROWS(Value(65536u).as<unsigned short>(), TypeError);

    // no conversions between kinds
    CHECK_THROWS(Value("5").as<int64_t>(), TypeError);
    CHECK_THROWS(Value(5).as<std::string>(), TypeError);
    CHECK_THROWS(Value(1.5).as<int64_t>(), TypeError);
    CHECK_THROWS(Value(1).as<bool>(), TypeError);
    CHECK_THROWS(Value(true).as<int>(), TypeError);
    CHECK_THROWS(Value(nil).as<int64_t>(), TypeError);
    CHECK_THROWS(Value(Vec{}).as<std::string>(), TypeError);
    CHECK_THROWS(Value("x").as<std::optional<int64_t>>(), TypeError);

    // what() names the operation and both kinds
    try {
        (void)Value("text").as<int64_t>();
    } catch (const TypeError &err) {
        const std::string what = err.what();
        CHECK(what.find("as") != std::string::npos);
        CHECK(what.find("string") != std::string::npos);
        CHECK(what.find("int") != std::string::npos);
    }

    CHECK(Value(5).try_as<int64_t>() == 5);
    CHECK(Value("5").try_as<int64_t>() == std::nullopt);
    CHECK(Value(-1).try_as<uint64_t>() == std::nullopt);
    CHECK(Value(nil).try_as<std::string>() == std::nullopt);

    CHECK(Value(nil).value_or<int64_t>(3) == 3);
    CHECK(Value(4).value_or<int64_t>(3) == 4);
    CHECK(Value(nil).value_or("none") == "none");
    CHECK(Value("x").value_or("none") == "x");
    CHECK(Value(nil).value_or(std::string("s")) == "s");
    CHECK_THROWS(Value("x").value_or<int64_t>(3), TypeError);
    CHECK_THROWS(Value(1).value_or("none"), TypeError);

    CHECK(Value(Vec{1}).vec().size() == 1);
    CHECK(Value(List{1, 2}).list().size() == 2);
    CHECK(Value(Map{{"a", 1}}).map().at("a") == Value(1));
    CHECK(Value(Set{"a"}).set().count("a") == 1);
    CHECK(Value(SortedMap{{"a", 1}}).sorted_map().size() == 1);
    CHECK(Value(SortedSet{"a"}).sorted_set().size() == 1);
    CHECK_THROWS(Value(Vec{}).map(), TypeError);
    CHECK_THROWS(Value(List{}).vec(), TypeError);
    CHECK_THROWS(Value(nil).set(), TypeError);
    // on a temporary, a copy, so a range-for over it is safe
    int n = 0;
    for (const Value &x : Value(Vec{1, 2, 3}).vec()) n += x.as<int>();
    CHECK(n == 6);
    const Value v = Vec{1};
    const Vec &ref = v.vec();
    CHECK(&ref == &v.vec());

    CHECK_THROWS(Value(static_cast<const char *>(nullptr)), UsageError);
    CHECK(Value(std::string("a\0b", 3)).as<std::string>().size() == 3);
    CHECK(Value(std::string_view("a\0b", 3)).as<std::string>().size() == 3);
    CHECK(Value("a\0b").as<std::string>().size() == 1);
    CHECK(Value(1.5f).kind() == Kind::Float);
    // Value('a'), Value(int8_t{1}) and Key('a') don't compile: character types are rejected
}

static void testKeysAndPaths() {
    CHECK(Key("a").is_name());
    CHECK(Key(std::string("a")).name() == "a");
    CHECK(Key(std::string_view("a\0b", 3)).name().size() == 3);
    CHECK(Key(0).is_index());
    CHECK(Key(0).index() == 0);
    CHECK(Key(-1).index() == -1);
    CHECK(Key(size_t{3}).index() == 3);
    CHECK(Key(short{2}).index() == 2);
    CHECK(Key(INT64_MAX).index() == INT64_MAX);
    CHECK(Key(uint64_t{INT64_MAX}).index() == INT64_MAX);
    CHECK_THROWS(Key(uint64_t{INT64_MAX} + 1), std::out_of_range);
    CHECK_THROWS(Key(static_cast<const char *>(nullptr)), UsageError);
    CHECK_THROWS(Key("a").index(), TypeError);
    CHECK_THROWS(Key(1).name(), TypeError);
    CHECK(Key("a") == Key(std::string("a")));
    CHECK(Key("1") != Key(1));
    CHECK(Key(1) == Key(1u));
    // Key('a') and Key(true) don't compile: character types and bool are rejected

    std::ostringstream key;
    key << Key("a\"b") << " " << Key(-2);
    CHECK(key.str() == "\"a\\\"b\" -2");

    const Path path{"users", 0, "name"};
    CHECK(path.size() == 3);
    CHECK(!path.empty());
    CHECK(Path().empty());
    CHECK(path[1] == Key(0));
    CHECK((path == Path(std::vector<Key>{"users", 0, "name"})));
    CHECK((path != Path{"users", 0}));
    CHECK((Path{"users", 0} / "name") == path);
    size_t n = 0;
    for (const Key &k : path) n += k.is_name();
    CHECK(n == 2);
    std::ostringstream out;
    out << path;
    CHECK(out.str() == "[\"users\" 0 \"name\"]");
    std::ostringstream emptyOut;
    emptyOut << Path{};
    CHECK(emptyOut.str() == "[]");
}

static void testValueReads() {
    const Value doc = Map{
        {"users", Vec{Map{{"name", "Alice"}}, Map{{"name", "Bob"}}}},
        {"tags", Set{"a", "b"}},
        {"sorted", SortedMap{{"k", 1}}},
        {"members", SortedSet{"x"}},
        {"lines", List{"one", "two"}},
        {"none", nil},
        {"text", "hello"},
    };
    CHECK(get(doc, "text") == Value("hello"));
    CHECK(get(doc, "missing").is_nil());
    CHECK(get(get(doc, "users"), 1) == Value(Map{{"name", "Bob"}}));
    CHECK(get(get(doc, "users"), -1) == Value(Map{{"name", "Bob"}}));
    CHECK(get(get(doc, "users"), 2).is_nil());
    CHECK(get(get(doc, "users"), -3).is_nil());
    CHECK(get(get(doc, "lines"), 0) == Value("one"));
    CHECK(get(get(doc, "tags"), "a") == Value("a"));
    CHECK(get(get(doc, "tags"), "z").is_nil());
    CHECK(get(get(doc, "members"), "x") == Value("x"));
    CHECK(get(get(doc, "sorted"), "k") == Value(1));
    CHECK(get(nil, "a").is_nil());
    CHECK(get(nil, 0).is_nil());
    CHECK_THROWS(get(doc, 0), TypeError);
    CHECK_THROWS(get(get(doc, "users"), "name"), TypeError);
    CHECK_THROWS(get(get(doc, "tags"), 0), TypeError);
    CHECK_THROWS(get(get(doc, "text"), 0), TypeError);
    CHECK_THROWS(get(Value(1), "a"), TypeError);

    CHECK(get_in(doc, {"users", 0, "name"}) == Value("Alice"));
    CHECK(get_in(doc, {"users", 5, "name"}).is_nil());
    CHECK(get_in(doc, {"no", "such", "path"}).is_nil());
    CHECK(get_in(doc, {}) == doc);
    CHECK_THROWS(get_in(doc, {"text", "x"}), TypeError);

    CHECK(contains(doc, "none"));
    CHECK(!contains(doc, "missing"));
    CHECK(contains(get(doc, "users"), 1));
    CHECK(contains(get(doc, "users"), -2));
    CHECK(!contains(get(doc, "users"), 2));
    CHECK(!contains(get(doc, "users"), -3));
    CHECK(contains(get(doc, "tags"), "a"));
    CHECK(!contains(get(doc, "tags"), "c"));
    CHECK(contains(get(doc, "sorted"), "k"));
    CHECK(contains(get(doc, "members"), "x"));
    CHECK(!contains(nil, "a"));
    CHECK_THROWS(contains(doc, 0), TypeError);
    CHECK_THROWS(contains(get(doc, "lines"), "a"), TypeError);
    CHECK_THROWS(contains(Value(1), "a"), TypeError);

    CHECK(count(doc) == 7);
    CHECK(count(get(doc, "users")) == 2);
    CHECK(count(get(doc, "tags")) == 2);
    CHECK(count(get(doc, "text")) == 5);
    CHECK(count(nil) == 0);
    CHECK_THROWS(count(Value(1)), TypeError);
    CHECK_THROWS(count(Value(true)), TypeError);
    CHECK(!empty(doc));
    CHECK(empty(Map{}));
    CHECK(empty(nil));
    CHECK(empty(""));
    CHECK(!empty(List{1}));
    CHECK_THROWS(empty(Value(1.5)), TypeError);
}

static void testStoreBasics() {
    Store db = Store::memory();
    CHECK(db.count() == 0);
    CHECK(db.deref().is_nil());
    CHECK((*db).kind() == Kind::Nil);

    const View after = db.reset(Map{{"alice", 100}, {"bob", 50u}, {"pi", 3.25}, {"name", "Alice"}, {"ok", true},
                                    {"no", false}, {"none", nil}});
    CHECK(db.count() == 1);
    CHECK(after.kind() == Kind::Map);
    const View m = db.deref();
    CHECK(m.kind() == Kind::Map);
    CHECK(get(m, "alice").kind() == Kind::Int);
    CHECK(get(m, "alice").as<int64_t>() == 100);
    CHECK(get(m, "bob").kind() == Kind::Uint);
    CHECK(get(m, "bob").as<uint64_t>() == 50);
    CHECK(get(m, "pi").kind() == Kind::Float);
    CHECK(get(m, "pi").as<double>() == 3.25);
    CHECK(get(m, "name").kind() == Kind::String);
    CHECK(get(m, "name").as<std::string>() == "Alice");
    CHECK(get(m, "ok").kind() == Kind::Bool);
    CHECK(get(m, "ok").as<bool>() == true);
    CHECK(get(m, "no").as<bool>() == false);
    CHECK(get(m, "none").kind() == Kind::Nil);
    CHECK(get(m, "none").is_nil());
    CHECK(get(m, "missing").is_nil());
    CHECK(m["alice"].as<int>() == 100);

    db.reset(Map{{"alice", 70}});
    CHECK(db.count() == 2);
    CHECK(get(db.deref(), "alice").as<int64_t>() == 70);
    CHECK(get(db.deref_at(0), "alice").as<int64_t>() == 100);
    CHECK(get(db.deref_at(-1), "alice").as<int64_t>() == 70);
    CHECK(get(db.deref_at(-2), "alice").as<int64_t>() == 100);
    CHECK_THROWS(db.deref_at(2), std::out_of_range);
    CHECK_THROWS(db.deref_at(-3), std::out_of_range);
    // a View doesn't follow later commits
    CHECK(get(m, "alice").as<int64_t>() == 100);

    // a moment can be a scalar, or nil
    db.reset(42);
    CHECK(db.deref().as<int64_t>() == 42);
    db.reset(nil);
    CHECK(db.count() == 4);
    CHECK(db.deref().is_nil());
}

static void testTransact() {
    Store db = Store::memory();

    // the empty database
    const View created = db.transact([](Draft m) {
        CHECK(m.is_nil());
        CHECK(m.path().empty());
        assoc(m, "name", "Alice");
        CHECK(get(m, "name").as<std::string>() == "Alice");
        assoc_in(m, {"a", "b", "c"}, 1);
        CHECK(get_in(m, {"a", "b", "c"}).as<int>() == 1);
    });
    CHECK(db.count() == 1);
    CHECK(created == Value(Map{{"name", "Alice"}, {"a", Map{{"b", Map{{"c", 1}}}}}}));
    CHECK(db.deref() == created);

    // the new moment starts as the current value, and nothing shows until it commits
    db.transact([&](Draft m) {
        CHECK(get(m, "name").as<std::string>() == "Alice");
        assoc(m, "name", "Bob");
        CHECK(get(db.deref(), "name").as<std::string>() == "Alice");
        CHECK(db.count() == 1);
    });
    CHECK(get(db.deref(), "name").as<std::string>() == "Bob");

    // an exception aborts: no moment is added, and it reaches the caller
    CHECK_THROWS(db.transact([](Draft m) {
        assoc(m, "name", "Carol");
        throw std::runtime_error("no");
    }),
                 std::runtime_error);
    CHECK(db.count() == 2);
    CHECK(get(db.deref(), "name").as<std::string>() == "Bob");

    // every call adds a moment, even one that changes nothing
    db.transact([](Draft) {});
    CHECK(db.count() == 3);
    CHECK(db.deref_at(-1) == db.deref_at(-2));

    // transactions don't nest, and the outer one survives the attempt
    db.transact([&](Draft m) {
        CHECK_ERROR(db.transact([](Draft) {}), "NestedTopLevelWrite");
        CHECK_ERROR(db.reset(1), "NestedTopLevelWrite");
        CHECK_ERROR(db.swap(assoc, "x", 1), "NestedTopLevelWrite");
        assoc(m, "after", true);
    });
    CHECK(db.count() == 4);
    CHECK(get(db.deref(), "after").as<bool>());

    // what fn returns: nothing or a Draft keeps the moment
    db.transact([](Draft m) { return assoc(m, "k", 1); });
    CHECK(get(db.deref(), "k").as<int>() == 1);
    db.transact([](Draft m) { return m["a"]; });
    CHECK(get(db.deref(), "k").as<int>() == 1);
    CHECK(get(db.deref(), "name").as<std::string>() == "Bob");

    // anything else replaces it
    db.transact([](Draft) { return Map{{"fresh", "start"}}; });
    CHECK(db.deref() == Value(Map{{"fresh", "start"}}));
    db.transact([](Draft) { return 5; });
    CHECK(db.deref().as<int>() == 5);
    db.reset(Map{{"child", Map{{"x", 1}}}, {"other", 2}});
    db.transact([](Draft m) { return m["child"].view(); });
    CHECK(db.deref() == Value(Map{{"x", 1}}));
    db.transact([&](Draft) { return db.deref_at(0); });
    CHECK(db.deref() == db.deref_at(0));
    CHECK(identical(db.deref(), db.deref_at(0)));

    // a function given to transact may be a named object, used more than once
    int calls = 0;
    auto counter = [&](Draft m) { update(m, "n", [](std::optional<int64_t> n) { return n.value_or(0) + 1; }); calls++; };
    db.reset(Map{});
    db.transact(counter);
    db.transact(counter);
    CHECK(calls == 2);
    CHECK(get(db.deref(), "n").as<int>() == 2);
}

static const Value everyKind = Map{
    {"nil", nil},
    {"bool", true},
    {"int", -3},
    {"uint", 3u},
    {"float", 2.5},
    {"string", "hello"},
    {"long", std::string(100, 'x')},
    {"vec", Vec{1, "two", 3.0}},
    {"list", List{"a", "b", "c"}},
    {"map", Map{{"x", 1}, {"y", 2}}},
    {"set", Set{"red", "green"}},
    {"sorted-map", SortedMap{{"b", 2}, {"a", 1}, {"c", 3}}},
    {"sorted-set", SortedSet{"m", "k", "l"}},
    {"empty-vec", Vec{}},
    {"empty-map", Map{}},
};

template <class R>
static std::vector<std::string> strings(R &&range) {
    std::vector<std::string> out;
    for (const View &v : range) out.push_back(v.as<std::string>());
    return out;
}

template <class R>
static std::vector<std::string> sorted(R &&range) {
    std::vector<std::string> out = strings(std::forward<R>(range));
    std::sort(out.begin(), out.end());
    return out;
}

using Strings = std::vector<std::string>;

// every read function, on a View or on a Draft
template <class S>
static void checkReads(const S &m) {
    CHECK(m.kind() == Kind::Map);
    CHECK(m["nil"].kind() == Kind::Nil);
    CHECK(m["bool"].kind() == Kind::Bool);
    CHECK(m["int"].kind() == Kind::Int);
    CHECK(m["uint"].kind() == Kind::Uint);
    CHECK(m["float"].kind() == Kind::Float);
    CHECK(m["string"].kind() == Kind::String);
    CHECK(m["long"].kind() == Kind::String);
    CHECK(m["vec"].kind() == Kind::Vec);
    CHECK(m["list"].kind() == Kind::List);
    CHECK(m["map"].kind() == Kind::Map);
    CHECK(m["set"].kind() == Kind::Set);
    CHECK(m["sorted-map"].kind() == Kind::SortedMap);
    CHECK(m["sorted-set"].kind() == Kind::SortedSet);
    CHECK(m["missing"].kind() == Kind::Nil);

    CHECK(materialize(m) == everyKind);
    CHECK(m.template as<Value>() == everyKind);
    CHECK(m.materialize() == everyKind);
    CHECK(materialize(m["list"]).kind() == Kind::List);
    CHECK(materialize(m["sorted-map"]).kind() == Kind::SortedMap);
    CHECK(materialize(m["sorted-set"]).kind() == Kind::SortedSet);
    CHECK(materialize(m["set"]).kind() == Kind::Set);
    CHECK(materialize(m["missing"]).is_nil());
    CHECK(m["long"].template as<std::string>() == std::string(100, 'x'));
    CHECK(m["float"].template as<double>() == 2.5);
    CHECK(m["int"].template as<double>() == -3.0);
    CHECK(m["missing"].template as<std::optional<std::string>>() == std::nullopt);
    CHECK(m["string"].template try_as<int64_t>() == std::nullopt);
    CHECK(m["missing"].value_or("none") == "none");
    CHECK(m["string"].value_or("none") == "hello");
    CHECK(m["missing"].template value_or<int64_t>(4) == 4);
    CHECK_THROWS(m["string"].template as<int64_t>(), TypeError);
    CHECK_THROWS(m["vec"].template as<std::string>(), TypeError);
    CHECK(m["uint"].template as<int8_t>() == 3);   // as<T> takes any integer type
    CHECK_THROWS(m["int"].template as<uint8_t>(), TypeError);
    CHECK(m["missing"].is_nil());
    CHECK(m["nil"].is_nil());
    CHECK(!m["bool"].is_nil());

    // get and get_in
    CHECK(get(m, "int").template as<int>() == -3);
    CHECK(get(m["vec"], 1).template as<std::string>() == "two");
    CHECK(get(m["vec"], -1).template as<double>() == 3.0);
    CHECK(get(m["vec"], 3).is_nil());
    CHECK(get(m["vec"], -4).is_nil());
    CHECK(get(m["list"], 2).template as<std::string>() == "c");
    CHECK(get(m["set"], "red").template as<std::string>() == "red");
    CHECK(get(m["set"], "blue").is_nil());
    CHECK(get(m["sorted-map"], "b").template as<int>() == 2);
    CHECK(get(m["sorted-map"], "z").is_nil());
    CHECK(get(m["sorted-set"], "k").template as<std::string>() == "k");
    CHECK(get(m["sorted-set"], "z").is_nil());
    CHECK(get(m["missing"], "x").is_nil());
    CHECK(get_in(m, {"map", "y"}).template as<int>() == 2);
    CHECK(get_in(m, {"vec", 0}).template as<int>() == 1);
    CHECK(get_in(m, {"no", "such", "path"}).is_nil());
    CHECK(m["no"]["such"]["path"].is_nil());
    CHECK(get_in(m, {}).kind() == Kind::Map);

    // contains
    CHECK(contains(m, "nil"));
    CHECK(!contains(m, "missing"));
    CHECK(contains(m["vec"], 2));
    CHECK(contains(m["vec"], -3));
    CHECK(!contains(m["vec"], 3));
    CHECK(contains(m["list"], 0));
    CHECK(contains(m["set"], "green"));
    CHECK(!contains(m["set"], "blue"));
    CHECK(contains(m["sorted-map"], "a"));
    CHECK(!contains(m["sorted-map"], "z"));
    CHECK(contains(m["sorted-set"], "l"));
    CHECK(!contains(m["sorted-set"], "z"));
    CHECK(!contains(m["missing"], "x"));
    CHECK(!contains(m["missing"], 0));

    // count and empty
    CHECK(count(m) == 15);
    CHECK(count(m["vec"]) == 3);
    CHECK(count(m["list"]) == 3);
    CHECK(count(m["set"]) == 2);
    CHECK(count(m["sorted-map"]) == 3);
    CHECK(count(m["sorted-set"]) == 3);
    CHECK(count(m["string"]) == 5);
    CHECK(count(m["long"]) == 100);
    CHECK(count(m["missing"]) == 0);
    CHECK(count(m["nil"]) == 0);
    CHECK_THROWS(count(m["int"]), TypeError);
    CHECK_THROWS(count(m["bool"]), TypeError);
    CHECK(!empty(m));
    CHECK(empty(m["empty-vec"]));
    CHECK(empty(m["empty-map"]));
    CHECK(empty(m["missing"]));
    CHECK(!empty(m["set"]));
    CHECK(!empty(m["string"]));
    CHECK_THROWS(empty(m["float"]), TypeError);

    // nth, first, last
    CHECK(nth(m["vec"], 0).template as<int>() == 1);
    CHECK(nth(m["vec"], -1).template as<double>() == 3.0);
    CHECK(nth(m["list"], 1).template as<std::string>() == "b");
    CHECK(nth(m["sorted-set"], 0).template as<std::string>() == "k");
    CHECK(nth(m["sorted-set"], -1).template as<std::string>() == "m");
    CHECK_THROWS(nth(m["vec"], 3), std::out_of_range);
    CHECK_THROWS(nth(m["vec"], -4), std::out_of_range);
    CHECK_THROWS(nth(m["sorted-set"], 3), std::out_of_range);
    CHECK_THROWS(nth(m["missing"], 0), std::out_of_range);
    CHECK_THROWS(nth(m["map"], 0), TypeError);
    CHECK_THROWS(nth(m["set"], 0), TypeError);
    CHECK(first(m["vec"]).template as<int>() == 1);
    CHECK(last(m["vec"]).template as<double>() == 3.0);
    CHECK(first(m["list"]).template as<std::string>() == "a");
    CHECK(last(m["list"]).template as<std::string>() == "c");
    CHECK(first(m["empty-vec"]).is_nil());
    CHECK(last(m["empty-vec"]).is_nil());
    CHECK(first(m["missing"]).is_nil());
    CHECK_THROWS(first(m["map"]), TypeError);
    CHECK_THROWS(last(m["string"]), TypeError);

    // iteration
    CHECK((strings(m["list"]) == Strings{"a", "b", "c"}));
    CHECK((sorted(m["set"]) == Strings{"green", "red"}));
    CHECK((strings(m["sorted-set"]) == Strings{"k", "l", "m"}));
    CHECK(strings(m["missing"]).empty());
    CHECK(strings(m["empty-vec"]).empty());
    int n = 0;
    for (View item : m["vec"]) n += item.kind() == Kind::Int;
    CHECK(n == 1);
    CHECK_THROWS(m["map"].begin(), TypeError);
    CHECK_THROWS(m["sorted-map"].begin(), TypeError);
    CHECK_THROWS(m["int"].begin(), TypeError);

    // seq
    CHECK((strings(seq(m["list"])) == Strings{"a", "b", "c"}));
    CHECK((strings(seq(m["list"], 1)) == Strings{"b", "c"}));
    CHECK((strings(seq(m["list"], -1)) == Strings{"c"}));
    CHECK(strings(seq(m["list"], 3)).empty());
    CHECK(strings(seq(m["list"], 100)).empty());
    CHECK((strings(seq(m["list"], -3)) == Strings{"a", "b", "c"}));
    CHECK_THROWS(seq(m["list"], -4), std::out_of_range);
    CHECK((sorted(seq(m["set"])) == Strings{"green", "red"}));
    CHECK((strings(seq(m["sorted-set"], 1)) == Strings{"l", "m"}));
    CHECK((strings(seq(m["sorted-set"], "l")) == Strings{"l", "m"}));
    CHECK((strings(seq(m["sorted-set"], "ka")) == Strings{"l", "m"}));
    CHECK(strings(seq(m["sorted-set"], "z")).empty());
    CHECK(strings(seq(m["missing"])).empty());
    CHECK(strings(seq(m["missing"], 2)).empty());
    CHECK_THROWS(seq(m["map"]), TypeError);
    CHECK_THROWS(seq(m["vec"], "a"), TypeError);
    CHECK_THROWS(seq(m["set"], 0), TypeError);
    CHECK_THROWS(seq(m["set"], "a"), TypeError);
    CHECK_THROWS(seq(m["string"]), TypeError);

    // entries, keys, vals
    std::map<std::string, Value> seen;
    for (const auto &[key, val] : entries(m["map"])) seen.emplace(key, val.materialize());
    CHECK((seen == std::map<std::string, Value>{{"x", 1}, {"y", 2}}));
    Strings order;
    for (const auto &[key, val] : entries(m["sorted-map"])) order.push_back(key + "=" + to_string(val.materialize()));
    CHECK((order == Strings{"a=1", "b=2", "c=3"}));
    order.clear();
    for (const Entry &entry : entries(m["sorted-map"], "b")) order.push_back(entry.key);
    CHECK((order == Strings{"b", "c"}));
    order.clear();
    for (const Entry &entry : entries(m["sorted-map"], "bb")) order.push_back(entry.key);
    CHECK((order == Strings{"c"}));
    order.clear();
    for (const Entry &entry : entries(m["sorted-map"], 1)) order.push_back(entry.key);
    CHECK((order == Strings{"b", "c"}));
    order.clear();
    for (const Entry &entry : entries(m["sorted-map"], 5)) order.push_back(entry.key);
    CHECK(order.empty());
    for (const Entry &entry : entries(m["missing"])) order.push_back(entry.key);
    CHECK(order.empty());
    CHECK_THROWS(entries(m["vec"]), TypeError);
    CHECK_THROWS(entries(m["set"]), TypeError);
    CHECK_THROWS(entries(m["map"], "x"), TypeError);
    CHECK((keys(m["sorted-map"]) == Strings{"a", "b", "c"}));
    Strings mapKeys = keys(m["map"]);
    std::sort(mapKeys.begin(), mapKeys.end());
    CHECK((mapKeys == Strings{"x", "y"}));
    CHECK(keys(m).size() == 15);
    CHECK(keys(m["missing"]).empty());
    CHECK_THROWS(keys(m["list"]), TypeError);
    int64_t total = 0;
    for (View v : vals(m["sorted-map"])) total = total * 10 + v.template as<int64_t>();
    CHECK(total == 123);
    total = 0;
    for (View v : vals(m["map"])) total += v.template as<int64_t>();
    CHECK(total == 3);
    CHECK(strings(vals(m["missing"])).empty());
    CHECK_THROWS(vals(m["vec"]), TypeError);

    // rank
    CHECK(rank(m["sorted-map"], "a") == 0);
    CHECK(rank(m["sorted-map"], "c") == 2);
    CHECK(rank(m["sorted-map"], "bb") == 2);
    CHECK(rank(m["sorted-map"], "z") == 3);
    CHECK(rank(m["sorted-set"], "l") == 1);
    CHECK(rank(m["missing"], "a") == 0);
    CHECK_THROWS(rank(m["map"], "a"), TypeError);
    CHECK_THROWS(rank(m["sorted-map"], 0), TypeError);

    // kinds are checked
    CHECK_THROWS(get(m, 0), TypeError);
    CHECK_THROWS(m[0], TypeError);
    CHECK_THROWS(get(m["vec"], "x"), TypeError);
    CHECK_THROWS(get(m["set"], 0), TypeError);
    CHECK_THROWS(get(m["int"], "x"), TypeError);
    CHECK_THROWS(get(m["string"], 0), TypeError);
    CHECK_THROWS(get_in(m, {"int", "x"}), TypeError);
    CHECK_THROWS(contains(m["vec"], "x"), TypeError);
    CHECK_THROWS(contains(m["string"], "x"), TypeError);

    // printing
    std::ostringstream out;
    out << m["vec"] << " " << m["missing"];
    CHECK(out.str() == "[1 \"two\" 3.0] nil");

    // comparing
    CHECK(m["vec"] == Value(Vec{1, "two", 3.0}));
    CHECK(Value(List{"a", "b", "c"}) == m["list"]);
    CHECK(m["int"] != Value(-3.0));
}

static void testReads() {
    Store db = Store::memory();
    db.reset(everyKind);
    checkReads(db.deref());
    db.transact([](Draft m) { checkReads(m); });
    // and on data written in the transaction
    db.transact([](Draft m) {
        assoc(m, "map", Map{{"x", 1}, {"y", 2}});
        checkReads(m);
    });

    // View == View
    CHECK(db.deref() == db.deref_at(0));
    CHECK(db.deref()["vec"] == db.deref_at(0)["vec"]);
    CHECK(db.deref()["vec"] != db.deref()["list"]);
    CHECK(db.deref()["int"] != db.deref()["uint"]);
    CHECK(View() == View());
    CHECK(db.deref()["nil"] == View());
}

// runs `fn` in a transaction on a Store holding `start`, and returns the result
template <class Fn>
static Value after(const Value &start, Fn fn) {
    Store db = Store::memory();
    db.reset(start);
    return db.transact(fn).materialize();
}

static void testAssoc() {
    // maps: add, replace
    CHECK(after(Map{{"a", 1}}, [](Draft m) { assoc(m, "b", 2); }) == Value(Map{{"a", 1}, {"b", 2}}));
    CHECK(after(Map{{"a", 1}}, [](Draft m) { assoc(m, "a", "x"); }) == Value(Map{{"a", "x"}}));
    CHECK(after(SortedMap{{"a", 1}}, [](Draft m) { assoc(m, "0", 2); }) == Value(SortedMap{{"0", 2}, {"a", 1}}));
    CHECK(after(nil, [](Draft m) { assoc(m, "a", nil); }) == Value(Map{{"a", nil}}));
    CHECK(after(SortedMap{}, [](Draft m) {
              assoc(m, "a", nil);
              CHECK(contains(m, "a"));
              CHECK(!contains(m, "b"));
              CHECK(count(m) == 1);
          }) == Value(SortedMap{{"a", nil}}));
    CHECK(after(Vec{}, [](Draft m) {
              conj(m, nil);
              CHECK(contains(m, 0));
              CHECK(count(m) == 1);
          }) == Value(Vec{nil}));
    // writing a collection replaces what was there, never merging
    CHECK(after(Map{{"address", Map{{"city", "Paris"}, {"zip", "75001"}}}},
                [](Draft m) { assoc(m, "address", Map{{"zip", "1"}}); }) == Value(Map{{"address", Map{{"zip", "1"}}}}));
    CHECK(after(Map{{"v", Vec{1, 2, 3}}}, [](Draft m) { assoc(m, "v", Vec{9}); }) == Value(Map{{"v", Vec{9}}}));
    CHECK(after(Map{{"s", Set{"a"}}}, [](Draft m) { assoc(m, "s", Set{"b"}); }) == Value(Map{{"s", Set{"b"}}}));
    CHECK(after(Map{{"s", SortedSet{"a"}}}, [](Draft m) { assoc(m, "s", SortedSet{"b"}); }) == Value(Map{{"s", SortedSet{"b"}}}));
    CHECK(after(Map{{"s", SortedMap{{"a", 1}}}}, [](Draft m) { assoc(m, "s", SortedMap{{"b", 1}}); }) ==
          Value(Map{{"s", SortedMap{{"b", 1}}}}));
    CHECK(after(Map{{"l", List{1, 2}}}, [](Draft m) { assoc(m, "l", List{3}); }) == Value(Map{{"l", List{3}}}));
    // == treats List and Vec, SortedMap and Map, SortedSet and Set as equal, so check the kinds too
    CHECK(get(after(Map{{"l", List{1, 2}}}, [](Draft m) { assoc(m, "l", List{3}); }), "l").kind() == Kind::List);
    CHECK(get(after(Map{{"l", Vec{1, 2}}}, [](Draft m) { assoc(m, "l", List{3}); }), "l").kind() == Kind::List);
    CHECK(get(after(Map{{"s", SortedMap{{"a", 1}}}}, [](Draft m) { assoc(m, "s", SortedMap{{"b", 1}}); }), "s").kind() ==
          Kind::SortedMap);
    CHECK(get(after(Map{{"s", Map{{"a", 1}}}}, [](Draft m) { assoc(m, "s", SortedMap{{"b", 1}}); }), "s").kind() ==
          Kind::SortedMap);
    CHECK(get(after(Map{{"s", SortedSet{"a"}}}, [](Draft m) { assoc(m, "s", SortedSet{"b"}); }), "s").kind() ==
          Kind::SortedSet);
    CHECK(get(after(Map{{"s", Set{"a"}}}, [](Draft m) { assoc(m, "s", SortedSet{"b"}); }), "s").kind() == Kind::SortedSet);
    CHECK(after(List{1}, [](Draft m) { assoc_in(m, {}, List{2}); }).kind() == Kind::List);
    CHECK(after(SortedMap{{"a", 1}}, [](Draft m) { merge(m, Map{{"b", 2}}); }).kind() == Kind::SortedMap);
    CHECK(after(Map{{"x", Vec{1}}}, [](Draft m) { assoc(m, "x", Map{{"k", 1}}); }) == Value(Map{{"x", Map{{"k", 1}}}}));
    // the moment itself
    CHECK(after(Map{{"a", 1}}, [](Draft m) { assoc_in(m, {}, Map{{"b", 2}}); }) == Value(Map{{"b", 2}}));

    // vectors and lists: replace, append at the count, nothing beyond
    CHECK(after(Vec{1, 2}, [](Draft v) { assoc(v, 0, "a"); }) == Value(Vec{"a", 2}));
    CHECK(after(Vec{1, 2}, [](Draft v) { assoc(v, -1, "z"); }) == Value(Vec{1, "z"}));
    CHECK(after(Vec{1, 2}, [](Draft v) { assoc(v, 2, 3); }) == Value(Vec{1, 2, 3}));
    CHECK(after(List{1, 2}, [](Draft v) { assoc(v, 2, 3); }) == Value(List{1, 2, 3}));
    CHECK(after(List{1, 2}, [](Draft v) { assoc(v, 1, 3); }) == Value(List{1, 3}));
    CHECK(after(Vec{}, [](Draft v) { assoc(v, 0, 1); }) == Value(Vec{1}));
    CHECK_THROWS(after(Vec{1, 2}, [](Draft v) { assoc(v, 3, 3); }), std::out_of_range);
    CHECK_THROWS(after(Vec{1, 2}, [](Draft v) { assoc(v, -3, 3); }), std::out_of_range);
    CHECK_THROWS(after(List{1, 2}, [](Draft v) { assoc(v, 5, 3); }), std::out_of_range);

    // kinds
    CHECK_THROWS(after(Vec{1}, [](Draft v) { assoc(v, "a", 1); }), TypeError);
    CHECK_THROWS(after(Map{}, [](Draft m) { assoc(m, 0, 1); }), TypeError);
    CHECK_THROWS(after(Set{"a"}, [](Draft m) { assoc(m, "a", 1); }), TypeError);
    CHECK_THROWS(after(SortedSet{"a"}, [](Draft m) { assoc(m, "b", 1); }), TypeError);
    CHECK_THROWS(after(5, [](Draft m) { assoc(m, "a", 1); }), TypeError);
    CHECK_THROWS(after("s", [](Draft m) { assoc(m, 0, 1); }), TypeError);
    CHECK_THROWS(after(nil, [](Draft m) { assoc(m, 0, 1); }), TypeError);

    // assoc_in: missing levels become Maps; an index can append but not create
    CHECK(after(nil, [](Draft m) { assoc_in(m, {"users", "alice", "age"}, 31); }) ==
          Value(Map{{"users", Map{{"alice", Map{{"age", 31}}}}}}));
    CHECK(after(Map{{"a", nil}}, [](Draft m) { assoc_in(m, {"a", "b"}, 1); }) == Value(Map{{"a", Map{{"b", 1}}}}));
    CHECK(after(Map{{"v", Vec{Map{}}}}, [](Draft m) { assoc_in(m, {"v", 0, "x"}, 1); }) ==
          Value(Map{{"v", Vec{Map{{"x", 1}}}}}));
    CHECK(after(Map{{"v", Vec{}}}, [](Draft m) { assoc_in(m, {"v", 0, "x"}, 1); }) == Value(Map{{"v", Vec{Map{{"x", 1}}}}}));
    CHECK_THROWS(after(Map{}, [](Draft m) { assoc_in(m, {"v", 0}, 1); }), TypeError);
    CHECK_THROWS(after(Map{{"v", Vec{}}}, [](Draft m) { assoc_in(m, {"v", 1, "x"}, 1); }), std::out_of_range);
    CHECK_THROWS(after(Map{{"n", 1}}, [](Draft m) { assoc_in(m, {"n", "x"}, 1); }), TypeError);
    // a path of any length
    Path deep;
    for (int i = 0; i < 40; i++) deep = deep / ("k" + std::to_string(i));
    Store db = Store::memory();
    db.transact([&](Draft m) { assoc_in(m, deep, "bottom"); });
    CHECK(get_in(db.deref(), deep).as<std::string>() == "bottom");
    CHECK(get_in(materialize(db.deref()), deep) == Value("bottom"));
    db.swap(assoc_in, deep, "again");
    CHECK(get_in(db.deref(), deep).as<std::string>() == "again");

    // what the example in API.md shows
    CHECK(after(nil, [](Draft m) {
              assoc(m, "name", "Alice");
              assoc_in(m, {"a", "b", "c"}, 1);
              conj(m["log"], "started");
          }) == Value(Map{{"a", Map{{"b", Map{{"c", 1}}}}}, {"log", Vec{"started"}}, {"name", "Alice"}}));
    CHECK(after(Map{}, [](Draft m) {
              assoc(m, "lines", List{});
              assoc(m, "by-date", SortedMap{});
              assoc(m, "tags", Set{});
          }) == Value(Map{{"lines", List{}}, {"by-date", SortedMap{}}, {"tags", Set{}}}));
}

static void testOtherWrites() {
    // dissoc
    CHECK(after(Map{{"a", 1}, {"b", 2}}, [](Draft m) { dissoc(m, "a"); }) == Value(Map{{"b", 2}}));
    CHECK(after(Map{{"a", 1}}, [](Draft m) { dissoc(m, "zz"); }) == Value(Map{{"a", 1}}));
    CHECK(after(SortedMap{{"a", 1}, {"b", 2}}, [](Draft m) { dissoc(m, "b"); }) == Value(SortedMap{{"a", 1}}));
    CHECK(after(Map{}, [](Draft m) { dissoc(m["nothing"], "x"); }) == Value(Map{}));
    CHECK(after(nil, [](Draft m) { dissoc(m, "x"); }).is_nil());
    CHECK_THROWS(after(Vec{1}, [](Draft m) { dissoc(m, "x"); }), TypeError);
    CHECK_THROWS(after(Set{"x"}, [](Draft m) { dissoc(m, "x"); }), TypeError);
    CHECK_THROWS(after(Map{}, [](Draft m) { dissoc(m, 0); }), TypeError);
    CHECK(after(Map{{"a", 1}, {"b", 2}}, [](Draft m) {
              dissoc(m, "a");
              CHECK(count(m) == 1);
              CHECK(!contains(m, "a"));
          }) == Value(Map{{"b", 2}}));

    // conj
    CHECK(after(Vec{1}, [](Draft v) { conj(v, 2); }) == Value(Vec{1, 2}));
    CHECK(after(List{1}, [](Draft v) { conj(v, 2); }) == Value(List{1, 2}));
    CHECK(after(nil, [](Draft v) { conj(v, 1); }) == Value(Vec{1}));
    CHECK(after(Vec{}, [](Draft v) { conj(v, Vec{1, 2}); }) == Value(Vec{Vec{1, 2}}));
    CHECK(after(Set{"a"}, [](Draft s) { conj(s, "b"); }) == Value(Set{"a", "b"}));
    CHECK(after(Set{"a"}, [](Draft s) {
              conj(s, "a");
              CHECK(count(s) == 1);
          }) == Value(Set{"a"}));
    CHECK(after(SortedSet{"b"}, [](Draft s) { conj(conj(s, "a"), "b"); }) == Value(SortedSet{"a", "b"}));
    CHECK(after(Map{{"s", Set{}}, {"name", "x"}}, [](Draft m) { conj(m["s"], m["name"]); }) ==
          Value(Map{{"s", Set{"x"}}, {"name", "x"}}));
    CHECK_THROWS(after(Set{}, [](Draft s) { conj(s, 1); }), TypeError);
    CHECK_THROWS(after(Map{}, [](Draft m) { conj(m, 1); }), TypeError);
    CHECK_THROWS(after(1, [](Draft m) { conj(m, 1); }), TypeError);

    // into
    CHECK(after(Vec{1}, [](Draft v) { into(v, Vec{2, 3}); }) == Value(Vec{1, 2, 3}));
    CHECK(after(Vec{1}, [](Draft v) { into(v, List{2}); }) == Value(Vec{1, 2}));
    CHECK(after(nil, [](Draft v) { into(v, Vec{1}); }) == Value(Vec{1}));
    CHECK(after(nil, [](Draft v) { into(v, Vec{}); }).is_nil());
    CHECK(after(nil, [](Draft v) { into(v, nil); }).is_nil());
    CHECK(after(Map{}, [](Draft m) { into(m["tags"], Set{"a", "b"}); }) == Value(Map{{"tags", Vec{"a", "b"}}}));
    CHECK(after(Set{"x"}, [](Draft s) { into(s, Vec{"a", "b"}); }) == Value(Set{"x", "a", "b"}));
    CHECK(after(SortedSet{}, [](Draft s) { into(s, SortedSet{"b", "a"}); }) == Value(SortedSet{"a", "b"}));
    CHECK(after(List{}, [](Draft s) { into(s, Set{"a"}); }) == Value(List{"a"}));
    CHECK_THROWS(after(Vec{}, [](Draft v) { into(v, Map{{"a", 1}}); }), TypeError);
    CHECK_THROWS(after(Map{}, [](Draft m) { into(m, Vec{1}); }), TypeError);
    CHECK_THROWS(after(Set{}, [](Draft s) { into(s, Vec{1}); }), TypeError);
    CHECK(after(Map{{"a", Vec{1, 2}}, {"b", Vec{}}}, [](Draft m) { into(m["b"], m["a"]); }) ==
          Value(Map{{"a", Vec{1, 2}}, {"b", Vec{1, 2}}}));

    // merge
    CHECK(after(Map{{"a", 1}, {"b", 2}}, [](Draft m) { merge(m, Map{{"b", 3}, {"c", 4}}); }) ==
          Value(Map{{"a", 1}, {"b", 3}, {"c", 4}}));
    CHECK(after(nil, [](Draft m) { merge(m, Map{{"a", 1}}); }) == Value(Map{{"a", 1}}));
    CHECK(after(nil, [](Draft m) { merge(m, Map{}); }).is_nil());
    CHECK(after(nil, [](Draft m) { merge(m, nil); }).is_nil());
    CHECK(after(SortedMap{{"b", 1}}, [](Draft m) { merge(m, SortedMap{{"a", 2}}); }) == Value(SortedMap{{"a", 2}, {"b", 1}}));
    CHECK(after(Map{}, [](Draft m) { merge(m["settings"], Map{{"theme", "dark"}, {"lang", "fr"}}); }) ==
          Value(Map{{"settings", Map{{"theme", "dark"}, {"lang", "fr"}}}}));
    CHECK_THROWS(after(Map{}, [](Draft m) { merge(m, Vec{1}); }), TypeError);
    CHECK_THROWS(after(Vec{}, [](Draft m) { merge(m, Map{{"a", 1}}); }), TypeError);
    CHECK(after(Map{{"a", Map{{"x", 1}}}, {"b", Map{{"y", 2}}}}, [](Draft m) { merge(m["b"], m["a"]); }) ==
          Value(Map{{"a", Map{{"x", 1}}}, {"b", Map{{"x", 1}, {"y", 2}}}}));

    // disj
    CHECK(after(Set{"a", "b"}, [](Draft s) { disj(s, "a"); }) == Value(Set{"b"}));
    CHECK(after(Set{"a"}, [](Draft s) { disj(s, "zz"); }) == Value(Set{"a"}));
    CHECK(after(SortedSet{"a", "b"}, [](Draft s) { disj(s, "b"); }) == Value(SortedSet{"a"}));
    CHECK(after(nil, [](Draft s) { disj(s, "a"); }).is_nil());
    CHECK_THROWS(after(Map{{"a", 1}}, [](Draft s) { disj(s, "a"); }), TypeError);
    CHECK_THROWS(after(Set{"a"}, [](Draft s) { disj(s, 0); }), TypeError);

    // pop
    CHECK(after(Vec{1, 2}, [](Draft v) { pop(v); }) == Value(Vec{1}));
    CHECK(after(List{1, 2}, [](Draft v) { pop(v); }) == Value(List{1}));
    CHECK_THROWS(after(Vec{}, [](Draft v) { pop(v); }), std::out_of_range);
    CHECK_THROWS(after(nil, [](Draft v) { pop(v); }), std::out_of_range);
    CHECK_THROWS(after(Map{}, [](Draft v) { pop(v); }), TypeError);

    // a nil location stays nil when nothing is written
    CHECK(after(Map{}, [](Draft m) {
              into(m["a"], Vec{});
              merge(m["b"], Map{});
              dissoc(m["c"], "x");
              disj(m["d"], "x");
          }) == Value(Map{}));
}

static void testLists() {
    CHECK(after(List{"a", "c"}, [](Draft l) { insert_at(l, 1, "b"); }) == Value(List{"a", "b", "c"}));
    CHECK(after(List{"a"}, [](Draft l) { insert_at(l, 0, "z"); }) == Value(List{"z", "a"}));
    CHECK(after(List{"a"}, [](Draft l) { insert_at(l, 1, "z"); }) == Value(List{"a", "z"}));
    CHECK(after(List{"a", "b"}, [](Draft l) { insert_at(l, -1, "z"); }) == Value(List{"a", "z", "b"}));
    CHECK(after(List{}, [](Draft l) { insert_at(l, 0, Vec{1}); }) == Value(List{Vec{1}}));
    CHECK_THROWS(after(List{"a"}, [](Draft l) { insert_at(l, 2, "z"); }), std::out_of_range);
    CHECK_THROWS(after(List{"a"}, [](Draft l) { insert_at(l, -2, "z"); }), std::out_of_range);
    CHECK_THROWS(after(Vec{"a"}, [](Draft l) { insert_at(l, 0, "z"); }), TypeError);
    CHECK_THROWS(after(nil, [](Draft l) { insert_at(l, 0, "z"); }), TypeError);

    CHECK(after(List{"a", "b", "c"}, [](Draft l) { remove_at(l, 1); }) == Value(List{"a", "c"}));
    CHECK(after(List{"a", "b", "c"}, [](Draft l) { remove_at(l, -1); }) == Value(List{"a", "b"}));
    CHECK_THROWS(after(List{"a"}, [](Draft l) { remove_at(l, 1); }), std::out_of_range);
    CHECK_THROWS(after(List{}, [](Draft l) { remove_at(l, 0); }), std::out_of_range);
    CHECK_THROWS(after(Vec{"a"}, [](Draft l) { remove_at(l, 0); }), TypeError);

    CHECK(after(List{1, 2, 3, 4}, [](Draft l) { slice(l, 1, 2); }) == Value(List{2, 3}));
    CHECK(after(List{1, 2, 3, 4}, [](Draft l) { slice(l, 4, 0); }) == Value(List{}));
    CHECK(after(Vec{1, 2, 3}, [](Draft l) { slice(l, 0, 2); }) == Value(Vec{1, 2}));
    CHECK(after(Vec{1, 2, 3}, [](Draft l) { slice(l, 0, 3); }) == Value(Vec{1, 2, 3}));
    CHECK_THROWS(after(Vec{1, 2, 3}, [](Draft l) { slice(l, 1, 1); }), TypeError);
    CHECK_THROWS(after(Vec{1, 2, 3}, [](Draft l) { slice(l, 0, 4); }), std::out_of_range);
    CHECK_THROWS(after(List{1, 2, 3}, [](Draft l) { slice(l, 2, 2); }), std::out_of_range);
    CHECK_THROWS(after(List{1, 2, 3}, [](Draft l) { slice(l, UINT64_MAX, 2); }), std::out_of_range);
    CHECK_THROWS(after(Map{}, [](Draft l) { slice(l, 0, 0); }), TypeError);
    CHECK(after(Map{}, [](Draft m) { slice(m["nothing"], 0, 0); }) == Value(Map{}));
    CHECK_THROWS(after(Map{}, [](Draft m) { slice(m["nothing"], 0, 1); }), std::out_of_range);

    // concat shares the other list's items
    Store db = Store::memory();
    db.reset(Map{{"a", List{1, 2}}, {"b", List{3}}, {"v", Vec{4}}});
    db.transact([](Draft m) { concat(m["a"], m["b"]); });
    CHECK(get(db.deref(), "a") == Value(List{1, 2, 3}));
    db.transact([&](Draft m) { concat(m["a"], get(db.deref(), "b")); });
    CHECK(get(db.deref(), "a") == Value(List{1, 2, 3, 3}));
    db.transact([](Draft m) { concat(m["a"], m["a"]); });
    CHECK(get(db.deref(), "a") == Value(List{1, 2, 3, 3, 1, 2, 3, 3}));
    db.transact([](Draft m) { concat(m["a"], m["nothing"]); });
    CHECK(count(get(db.deref(), "a")) == 8);
    CHECK_THROWS(db.transact([](Draft m) { concat(m["a"], m["v"]); }), TypeError);
    CHECK_THROWS(db.transact([](Draft m) { concat(m["v"], m["b"]); }), TypeError);
    CHECK_THROWS(db.transact([](Draft m) { concat(m["nothing"], m["b"]); }), TypeError);
    Store other = Store::memory();
    other.reset(Map{{"l", List{1}}});
    CHECK_THROWS(db.transact([&](Draft m) { concat(m["a"], get(other.deref(), "l")); }), UsageError);

    // the examples in API.md
    db.reset(Map{{"lines", List{"one", "two", "three"}}});
    db.swap(update, "lines", [](Draft lines) {
        insert_at(lines, 1, "one and a half");
        remove_at(lines, 0);
        conj(lines, "four");
    });
    CHECK(get(db.deref(), "lines") == Value(List{"one and a half", "two", "three", "four"}));
    // move the last line to the top
    const View before = get(db.deref(), "lines");
    db.swap(update, "lines", [&](Draft lines) {
        const uint64_t n = count(lines);
        slice(lines, n - 1, 1);
        concat(lines, before);
        slice(lines, 0, n);
    });
    CHECK(get(db.deref(), "lines") == Value(List{"four", "one and a half", "two", "three"}));

    // the same three calls move the last hundred lines of a longer document
    List doc;
    for (int i = 0; i < 1000; i++) doc.push_back("line " + std::to_string(i));
    db.reset(Map{{"lines", doc}});
    const View longer = get(db.deref(), "lines");
    db.swap(update, "lines", [&](Draft lines) {
        const uint64_t n = count(lines);
        slice(lines, n - 100, 100);
        concat(lines, longer);
        slice(lines, 0, n);
    });
    const View moved = get(db.deref(), "lines");
    CHECK(count(moved) == 1000);
    CHECK(nth(moved, 0).as<std::string>() == "line 900");
    CHECK(nth(moved, 99).as<std::string>() == "line 999");
    CHECK(nth(moved, 100).as<std::string>() == "line 0");
    CHECK(nth(moved, 999).as<std::string>() == "line 899");
}

static void testIncDec() {
    CHECK(inc(Value(1)) == Value(2));
    CHECK(inc(Value(1u)).kind() == Kind::Uint);
    CHECK(inc(Value(1.5)) == Value(2.5));
    CHECK(dec(Value(1)) == Value(0));
    CHECK(dec(Value(0)) == Value(-1));
    CHECK(dec(Value(1u)) == Value(0u));
    CHECK(dec(Value(1.5)) == Value(0.5));
    CHECK_THROWS(inc(Value(INT64_MAX)), std::overflow_error);
    CHECK_THROWS(inc(Value(UINT64_MAX)), std::overflow_error);
    CHECK_THROWS(dec(Value(INT64_MIN)), std::overflow_error);
    CHECK_THROWS(dec(Value(0u)), std::overflow_error);
    CHECK_THROWS(inc(Value(nil)), TypeError);
    CHECK_THROWS(inc(Value("1")), TypeError);
    CHECK_THROWS(dec(Value(true)), TypeError);

    Store db = Store::memory();
    db.reset(Map{{"i", 1}, {"u", 1u}, {"f", 0.5}, {"s", "x"}});
    CHECK(inc(db.deref()["i"]) == Value(2));
    CHECK(dec(db.deref()["u"]) == Value(0u));
    CHECK_THROWS(inc(db.deref()["missing"]), TypeError);
    CHECK_THROWS(inc(db.deref()["s"]), TypeError);
    db.swap(update, "i", inc);
    db.swap(update, "u", dec);
    db.swap(update, "f", inc);
    CHECK(db.deref() == Value(Map{{"i", 2}, {"u", 0u}, {"f", 1.5}, {"s", "x"}}));
    CHECK(get(db.deref(), "u").kind() == Kind::Uint);
    CHECK_THROWS(db.swap(update, "u", dec), std::overflow_error);
    CHECK_THROWS(db.swap(update, "missing", inc), TypeError);
    CHECK(db.count() == 4);
    db.transact([](Draft m) { CHECK(inc(m["i"]) == Value(3)); });
}

static int64_t addTo(int64_t n, int64_t by) { return n + by; }

struct Doubler {
    double operator()(double x) const { return x * 2; }
};

static void testUpdate() {
    Store db = Store::memory();
    db.reset(Map{{"count", 1}, {"name", "Al"}, {"total", 2.5}, {"tags", Set{"x"}}, {"users", Map{{"bob", 1}, {"al", 2}}},
                 {"lines", List{"a", "b"}}, {"v", Vec{1}}});
    db.transact([](Draft m) {
        // functions that take a Draft
        update(m, "tags", conj, "admin");
        update(m, "users", dissoc, "bob");
        update(m, "lines", [](Draft lines) {
            conj(lines, "one more");
            remove_at(lines, 0);
        });
        update(m, "v", assoc, 1, "x");
        update(m, "v", [](auto v) { conj(v, "generic"); });
        // functions that take a value
        update(m, "count", [](int64_t n) { return n + 1; });
        update(m, "name", [](std::string s) { return s + "!"; });
        update(m, "total", [](View v) { return v.as<double>() * 2; });
        update(m, "hits", [](std::optional<int64_t> n) { return n.value_or(0) + 1; });
        update(m, "hits", [](const std::optional<int64_t> &n) { return n.value_or(0) + 1; });
        update(m, "count", addTo, 10);
        update(m, "count", &addTo, 100);
        update(m, "count", [](int64_t n, int64_t a, int64_t b) { return n + a + b; }, 1000, 10000);
        update(m, "total", Doubler{});
        update(m, "copy", [](Value v) { return v; });
        update(m, "nothing", [](View) {});
        update(m, "wrapped", [](std::optional<std::string> s) { return Vec{s.value_or("none")}; });
    });
    CHECK(db.deref() == Value(Map{{"count", 11112},
                                  {"name", "Al!"},
                                  {"total", 10.0},
                                  {"tags", Set{"x", "admin"}},
                                  {"users", Map{{"al", 2}}},
                                  {"lines", List{"b", "one more"}},
                                  {"v", Vec{1, "x", "generic"}},
                                  {"hits", 2},
                                  {"copy", nil},
                                  {"wrapped", Vec{"none"}}}));

    // returning a View shares it; returning a Draft keeps the change
    db.transact([](Draft m) {
        update(m, "alias", [&](View) { return m["users"].view(); });
        update(m, "same", [](Draft d) { return assoc(d, "k", 1); });
    });
    CHECK(get(db.deref(), "alias") == Value(Map{{"al", 2}}));
    CHECK(get(db.deref(), "same") == Value(Map{{"k", 1}}));

    // update_in
    db.transact([](Draft m) {
        update_in(m, {"users", "al"}, inc);
        update_in(m, {"deep", "er", "est"}, [](std::optional<int64_t> n) { return n.value_or(41) + 1; });
        update_in(m, {"users", "emails"}, conj, "new@example.com");
        update_in(m, {}, assoc, "top", true);
    });
    CHECK(get_in(db.deref(), {"users", "al"}).as<int>() == 3);
    CHECK(get_in(db.deref(), {"deep", "er", "est"}).as<int>() == 42);
    CHECK(get_in(db.deref(), {"users", "emails"}) == Value(Vec{"new@example.com"}));
    CHECK(get(db.deref(), "top").as<bool>());

    // a value of the wrong kind, or a missing one, fails the conversion
    CHECK_THROWS(db.swap(update, "name", [](int64_t n) { return n; }), TypeError);
    CHECK_THROWS(db.swap(update, "missing", [](int64_t n) { return n; }), TypeError);
    // a Draft parameter may be a reference of any kind
    db.transact([](Draft &m) {
        update(m, "refs", [](Draft &d) { conj(d, 1); });
        update(m, "refs", [](const Draft &d) { conj(d, 2); });
        update(m, "refs", [](Draft &&d) { conj(d, 3); });
    });
    CHECK(get(db.deref(), "refs") == Value(Vec{1, 2, 3}));
    db.transact([](const Draft &m) { assoc(m, "const-ref", true); });
    CHECK(get(db.deref(), "const-ref").as<bool>());

    // with swap, through Path{...}
    db.swap(update_in, Path{"users", "al"}, inc);
    CHECK(get_in(db.deref(), {"users", "al"}).as<int>() == 4);
}

static void testDrafts() {
    Store db = Store::memory();
    db.reset(Map{{"log", Vec{"a", "b"}}, {"tags", Set{"admin"}}, {"sorted", SortedSet{"s"}}});

    db.transact([](Draft m) {
        // a Draft is a path, followed afresh each time
        Draft tail = m["log"][-1];
        CHECK(tail.as<std::string>() == "b");
        conj(m["log"], "newest");
        CHECK(tail.as<std::string>() == "newest");
        CHECK((tail.path() == Path{"log", -1}));

        // a location where nothing is yet reads as nil, and can be written
        Draft fresh = m["fresh"]["deeper"];
        CHECK(fresh.is_nil());
        assoc(fresh, "x", 1);
        CHECK(get_in(m, {"fresh", "deeper", "x"}).as<int>() == 1);

        Draft tags = m["tags"];
        conj(tags, "a");
        conj(tags, "b");
        CHECK(count(tags) == 3);
        CHECK(conj(conj(m["log2"], "a"), "b") == Value(Vec{"a", "b"}));

        // inside a set: readable, not writable
        Draft admin = m["tags"]["admin"];
        CHECK(admin.as<std::string>() == "admin");
        CHECK(m["tags"]["nobody"].is_nil());
        CHECK_THROWS(assoc(admin, "x", 1), TypeError);
        CHECK_THROWS(conj(admin, 1), TypeError);
        CHECK_THROWS(admin.write_cursor(), TypeError);
        CHECK_THROWS(assoc_in(m, {"tags", "admin"}, 1), TypeError);
        CHECK_THROWS(assoc_in(m, {"sorted", "s"}, 1), TypeError);
        CHECK_THROWS(update(m["tags"], "admin", [](std::string s) { return s + "!"; }), TypeError);

        // view() is the value as it is now
        const View log = m["log"].view();
        CHECK(log == Value(Vec{"a", "b", "newest"}));
        CHECK(m["log"].materialize() == Value(Vec{"a", "b", "newest"}));
        std::ostringstream out;
        out << m["log"];
        CHECK(out.str() == "[\"a\" \"b\" \"newest\"]");
        CHECK(m["log"] == Value(Vec{"a", "b", "newest"}));
        CHECK(Value(Vec{"a", "b", "newest"}) == m["log"]);
        CHECK(m["log"] != Value(Vec{}));
    });

    // Drafts, and everything that came from one, expire with the transaction
    Draft kept;
    std::optional<View> keptView;
    db.transact([&](Draft m) {
        kept = m["log"];
        keptView = m["log"].view();
    });
    CHECK_THROWS(kept.as<Value>(), UsageError);
    CHECK_THROWS(kept.kind(), UsageError);
    CHECK_THROWS(kept.is_nil(), UsageError);
    CHECK_THROWS(kept.path(), UsageError);
    CHECK_THROWS(kept[0], UsageError);
    CHECK_THROWS(count(kept), UsageError);
    CHECK_THROWS(conj(kept, 1), UsageError);
    CHECK_THROWS(kept.view(), UsageError);
    CHECK_THROWS(kept.write_cursor(), UsageError);
    CHECK_THROWS(keptView->kind(), UsageError);
    CHECK_THROWS(keptView->materialize(), UsageError);
    CHECK_THROWS(keptView->cursor(), UsageError);
    CHECK_THROWS((*keptView)[0], UsageError);
    CHECK_THROWS(db.reset(*keptView), UsageError);
    CHECK(db.count() == 3);

    // after an abort too, and for sequences that were part way through
    std::optional<View> abortedView;
    std::optional<Seq> keptSeq;
    std::optional<Entries> keptEntries;
    std::optional<Readable<View>::Iterator> keptIter;
    CHECK_THROWS(db.transact([&](Draft m) {
        kept = m;
        abortedView = first(m["log"]);
        keptSeq.emplace(seq(m["log"]));
        keptEntries.emplace(entries(m));
        keptIter.emplace(m["log"].view().begin());
        throw std::runtime_error("abort");
    }),
                 std::runtime_error);
    CHECK_THROWS(kept.materialize(), UsageError);
    CHECK_THROWS(abortedView->as<std::string>(), UsageError);
    CHECK_THROWS(keptSeq->begin(), UsageError);
    CHECK_THROWS(keptEntries->begin(), UsageError);
    CHECK_THROWS(**keptIter, UsageError);
    CHECK_THROWS(++*keptIter, UsageError);

    // a View taken from a Seq or vals of a Draft expires too
    std::optional<View> fromSeq;
    db.transact([&](Draft m) {
        for (View v : m["log"]) fromSeq = v;
        CHECK(fromSeq->as<std::string>() == "newest");
    });
    CHECK_THROWS(fromSeq->as<std::string>(), UsageError);

    // a default Draft refers to nothing
    const Draft nothing;
    CHECK_THROWS(nothing.is_nil(), UsageError);
    CHECK_THROWS(assoc(nothing, "a", 1), UsageError);
    CHECK_THROWS(nothing.view(), UsageError);

    // Views of committed data never expire
    const View committed = db.deref();
    db.reset(nil);
    CHECK(get(committed, "log") == Value(Vec{"a", "b", "newest"}));
}

static void testWriteCursor() {
    Store db = Store::memory();
    const std::string chunk(10000, 'v');
    db.transact([&](Draft m) {
        WriteCursor cursor = m["media"]["video"].write_cursor();
        Writer writer = cursor.writer();
        writer.write(chunk);
        writer.write(chunk);
        writer.finish();
        CHECK(count(m["media"]["video"]) == 20000);
        assoc(m, "after", 1);
    });
    const View video = get_in(db.deref(), {"media", "video"});
    CHECK(video.kind() == Kind::String);
    CHECK(count(video) == 20000);
    CHECK(get(db.deref(), "after").as<int>() == 1);

    // and read it back in pieces
    if (auto cursor = video.cursor()) {
        Reader reader = cursor->reader();
        char buffer[4096];
        size_t total = 0;
        for (size_t n; (n = reader.read(buffer, sizeof buffer)) > 0;) total += n;
        CHECK(total == 20000);
    } else {
        CHECK(false);
    }
    CHECK(!get(db.deref(), "missing").cursor());
    db.transact([](Draft m) { assoc(m, "stored-nil", nil); });
    CHECK(get(db.deref(), "stored-nil").cursor()->tag() == Tag::None);
    CHECK(get(db.deref(), "media").cursor().has_value());

    // the moment's own cursor: writes through it and through this API mix
    db.transact([](Draft m) {
        WriteCursor cursor = m.write_cursor();
        CHECK(cursor.tag() == Tag::CountedHashMap);
        const WriteCountedHashMap map(cursor);
        map.putKey(sha1("low"), "low");
        map.put(sha1("low"), Int{1});
        assoc(m, "high", 2);
        CHECK(get(m, "low").as<int>() == 1);
    });
    CHECK(get(db.deref(), "low").as<int>() == 1);
    CHECK(get(db.deref(), "high").as<int>() == 2);

    // replacing the moment's own value through its cursor shows in the Draft at once
    db.transact([](Draft m) {
        m.write_cursor().write(Int{5});
        CHECK(m.as<int>() == 5);
        CHECK(m.kind() == Kind::Int);
    });
    CHECK(db.deref().as<int>() == 5);
    db.reset(nil);
    db.transact([](Draft m) {
        WriteCountedHashMap(m.write_cursor()).put(sha1("x"), Int{1});
        CHECK(m.kind() == Kind::Map);
        assoc(m, "y", 2);
        CHECK(get(m, "x").as<int>() == 1);
    });
    CHECK(get(db.deref(), "x").as<int>() == 1);
    CHECK(get(db.deref(), "y").as<int>() == 2);
}

static void testSharing() {
    Store db = Store::memory();
    Vec lines;
    for (int i = 0; i < 100; i++) lines.push_back("line " + std::to_string(i));
    db.reset(Map{{"published", lines}});

    // a committed View is shared, not copied
    const uint64_t sizeBefore = db.database().memoryBytes().size();
    db.transact([&](Draft m) { assoc(m, "draft", get(db.deref(), "published")); });
    CHECK(db.database().memoryBytes().size() - sizeBefore < 1000);
    CHECK(identical(get(db.deref(), "draft"), get(db.deref(), "published")));
    db.transact([&](Draft m) {
        assoc(m, "draft", get(db.deref(), "published"));
        conj(m["draft"], "one more line");
    });
    CHECK(count(get(db.deref(), "draft")) == 101);
    CHECK(count(get(db.deref(), "published")) == 100);
    CHECK(!identical(get(db.deref(), "draft"), get(db.deref(), "published")));

    // data made in this transaction, aliased, stays independent both ways
    db.reset(nil);
    db.transact([](Draft m) {
        assoc(m, "fruits", Vec{"apple", "pear"});
        assoc(m, "food", m["fruits"]);
        conj(m["food"], "rice");
        conj(m["fruits"], "fig");
        assoc_in(m, {"nested", "list"}, Vec{1});
        assoc(m, "alias", m["nested"].view());
        conj(m["nested"]["list"], 2);
        conj(m["alias"]["list"], 3);
    });
    CHECK(db.deref() == Value(Map{{"food", Vec{"apple", "pear", "rice"}},
                                  {"fruits", Vec{"apple", "pear", "fig"}},
                                  {"nested", Map{{"list", Vec{1, 2}}}},
                                  {"alias", Map{{"list", Vec{1, 3}}}}}));

    // the source as it was when the function was called
    db.reset(Map{{"a", 1}});
    db.transact([](Draft m) { assoc(m, "backup", m); });
    CHECK(db.deref() == Value(Map{{"a", 1}, {"backup", Map{{"a", 1}}}}));
    db.transact([](Draft m) { assoc(m, "backup2", m); });
    CHECK(get_in(db.deref(), {"backup2", "backup"}) == Value(Map{{"a", 1}}));
    CHECK(!contains(get(db.deref(), "backup2"), "backup2"));
    db.reset(Map{{"v", Vec{1, 2}}, {"l", List{"x"}}, {"s", Set{"q"}}});
    db.transact([](Draft m) {
        into(m["v"], m["v"]);
        into(m["l"], m["l"].view());
        into(m["s"], m["s"]);
        into(m["v"], m["s"]);
    });
    CHECK(db.deref() == Value(Map{{"v", Vec{1, 2, 1, 2, "q"}}, {"l", List{"x", "x"}}, {"s", Set{"q"}}}));
    db.transact([](Draft m) {
        merge(m["m"], Map{{"k", 1}});
        merge(m["m"], m["m"]);
        assoc(m, "moment", m);
        merge(m["m"], m["moment"]);
    });
    // "moment" was the moment before it had a "moment" key, but after "m" had one
    CHECK(get(db.deref(), "m") == Value(Map{{"k", 1},
                                            {"m", Map{{"k", 1}}},
                                            {"v", Vec{1, 2, 1, 2, "q"}},
                                            {"l", List{"x", "x"}},
                                            {"s", Set{"q"}}}));

    // a nil View writes nil
    db.transact([&](Draft m) { assoc(m, "n", get(db.deref(), "nothing")); });
    CHECK(contains(db.deref(), "n"));
    CHECK(get(db.deref(), "n").is_nil());
    db.transact([](Draft m) { assoc(m, "n2", m["nothing"]); });
    CHECK(contains(db.deref(), "n2"));

    // a View of another Store can't be shared
    Store other = Store::memory();
    other.reset(Map{{"x", Vec{1}}, {"n", 5}});
    CHECK_THROWS(db.transact([&](Draft m) { assoc(m, "x", get(other.deref(), "x")); }), UsageError);
    CHECK_THROWS(db.transact([&](Draft m) { conj(m["v"], get(other.deref(), "x")); }), UsageError);
    CHECK_THROWS(db.transact([&](Draft m) { into(m["v"], get(other.deref(), "x")); }), UsageError);
    CHECK_THROWS(db.reset(other.deref()), UsageError);
    CHECK_THROWS(other.transact([&](Draft) { return db.deref(); }), UsageError);
    // even a scalar, since what matters is where the View is from
    CHECK_THROWS(db.transact([&](Draft m) { assoc(m, "n", get(other.deref(), "n")); }), UsageError);
    // copying across works
    other.reset(materialize(db.deref()));
    CHECK(other.deref() == db.deref());
    CHECK(!identical(other.deref(), db.deref()));
}

static void testHistory() {
    Store db = Store::memory();
    CHECK(db.history().empty());
    CHECK(db.history().size() == 0);
    CHECK(db.history().begin() == db.history().end());
    for (int i = 0; i < 3; i++) db.reset(Map{{"alice", 100 - i}});
    const History history = db.history();
    CHECK(history.size() == 3);
    CHECK(!history.empty());
    CHECK(get(history[0], "alice").as<int>() == 100);
    CHECK(get(history[-1], "alice").as<int>() == 98);
    CHECK(get(history[-3], "alice").as<int>() == 100);
    CHECK_THROWS(history[3], std::out_of_range);
    CHECK_THROWS(history[-4], std::out_of_range);
    std::vector<int> seen;
    for (View moment : history) seen.push_back(get(moment, "alice").as<int>());
    CHECK((seen == std::vector<int>{100, 99, 98}));
    History::Iterator it = history.begin();
    History::Iterator copy = it;
    ++it;
    CHECK(it != copy);
    CHECK(get(*copy, "alice").as<int>() == 100);
    CHECK(get(*it++, "alice").as<int>() == 99);
    CHECK(get(*it, "alice").as<int>() == 98);
    // moments added afterward aren't part of it
    db.reset(nil);
    CHECK(history.size() == 3);
    CHECK(db.history().size() == 4);

    // undo
    db.reset(Map{{"v", 1}});
    db.reset(Map{{"v", 2}});
    db.reset(db.deref_at(-2));
    CHECK(get(db.deref(), "v").as<int>() == 1);
    CHECK(identical(db.deref(), db.deref_at(-3)));
    CHECK(!identical(db.deref(), db.deref_at(-2)));
    CHECK(identical(get(db.deref(), "v"), get(db.deref_at(-2), "v")) == false);
    CHECK(identical(View(), get(db.deref(), "nothing")));
    // a reset with a View costs a few bytes
    Map big;
    for (int i = 0; i < 1000; i++) big.emplace("k" + std::to_string(i), "value " + std::to_string(i));
    db.reset(big);
    db.reset(nil);
    const size_t before = db.database().memoryBytes().size();
    db.reset(db.deref_at(-2));
    CHECK(db.database().memoryBytes().size() - before < 1000);
    CHECK(count(db.deref()) == 1000);
    // identical: equal small values are inline, so identical too
    db.reset(Map{{"a", "short"}, {"b", "short"}, {"c", 7}, {"d", 7}, {"e", std::string(50, 'x')}, {"f", std::string(50, 'x')}});
    CHECK(identical(db.deref()["a"], db.deref()["b"]));
    CHECK(identical(db.deref()["c"], db.deref()["d"]));
    CHECK(!identical(db.deref()["e"], db.deref()["f"]));
    CHECK(db.deref()["e"] == db.deref()["f"]);
    Store other = Store::memory();
    other.reset(Map{{"c", 7}});
    CHECK(!identical(db.deref()["c"], other.deref()["c"]));
}

static void testStoreMove() {
    Store db = Store::memory();
    db.reset(Map{{"a", Vec{1, 2}}});
    db.reset(Map{{"a", Vec{3}}});
    const View view = db.deref();
    const History history = db.history();
    Store moved = std::move(db);
    CHECK(get(view, "a") == Value(Vec{3}));
    CHECK(history.size() == 2);
    CHECK(get(history[0], "a") == Value(Vec{1, 2}));
    moved.reset(1);
    CHECK(moved.count() == 3);
    Store assigned = Store::memory();
    assigned = std::move(moved);
    CHECK(assigned.count() == 3);
    CHECK(get(history[1], "a") == Value(Vec{3}));
    CHECK(assigned.reset(view) == view);
}

static std::filesystem::path makeTempDir() {
    std::random_device random;
    for (;;) {
        const auto name = "xitdb-api-test-" + std::to_string(random()) + "-" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / name;
        if (std::filesystem::create_directory(dir)) return dir;
    }
}

static void testFiles() {
    // a directory of our own, so that no file of anyone else's is touched,
    // and runs at the same time don't collide
    const std::filesystem::path dir = makeTempDir();
    const std::string path = (dir / "test.db").string();
    const std::string compacted = (dir / "compacted.db").string();
    {
        Store db = Store::open(path);
        CHECK(db.count() == 0);
        db.reset(Map{{"users", Map{{"alice", Map{{"age", 30}}}}}, {"log", List{"a"}}});
        db.swap(assoc_in, Path{"users", "alice", "age"}, 31);
        db.swap(update, "log", conj, "b");
    }
    {
        // reopened: every moment is still there
        Store db = Store::open(path);
        CHECK(db.count() == 3);
        CHECK(get_in(db.deref(), {"users", "alice", "age"}).as<int>() == 31);
        CHECK(get_in(db.deref_at(0), {"users", "alice", "age"}).as<int>() == 30);
        CHECK(get(db.deref(), "log") == Value(List{"a", "b"}));

        // compact writes the current value alone, and refuses to overwrite a file
        Store small = db.compact(compacted);
        CHECK(small.count() == 1);
        CHECK(small.deref() == db.deref());
        CHECK(db.count() == 3);
        CHECK_THROWS(db.compact(compacted), UsageError);
        CHECK_THROWS(db.compact(path), UsageError);
        small.reset(1);
        CHECK(small.count() == 2);
    }
    {
        // read-only: reads work, writes don't
        FileOptions opts;
        opts.readOnly = true;
        Store db = Store::open(path, opts);
        CHECK(db.count() == 3);
        CHECK(get(db.deref(), "log") == Value(List{"a", "b"}));
        CHECK(db.history().size() == 3);
        CHECK(get(db.deref_at(1), "log") == Value(List{"a"}));
        CHECK(materialize(db.deref()).kind() == Kind::Map);
        CHECK_ERROR(db.reset(1), "WriteNotAllowed");
        CHECK(db.count() == 3);
    }
    {
        Store db = Store::open(compacted);
        CHECK(db.count() == 2);
        CHECK(db.deref().as<int>() == 1);
    }

    // compacting an empty Store gives an empty one
    const std::string emptyPath = (dir / "empty.db").string();
    {
        Store db = Store::memory();
        Store copy = db.compact(emptyPath);
        CHECK(copy.count() == 0);
        CHECK(copy.deref().is_nil());
    }
    std::filesystem::remove_all(dir);

    // a Store from the bytes of another
    Store db = Store::memory();
    db.reset(Map{{"a", 1}});
    Store copy = Store::memory(db.database().memoryBytes());
    CHECK(copy.deref() == Value(Map{{"a", 1}}));

    // a Database whose top level isn't a history list
    Database raw = Database::openMemory();
    WriteHashMap(raw.rootCursor()).put(sha1("a"), "b");
    CHECK_ERROR(Store(std::move(raw)), "UnexpectedTag");
}

static void testInterop() {
    // data written with the low-level API, in the history-list layout
    Database raw = Database::openMemory();
    {
        const WriteArrayList history(raw.rootCursor());
        history.appendContext(history.getSlot(-1), [](WriteCursor &cursor) {
            const WriteHashMap moment(cursor);
            moment.put(sha1("alice"), Uint{100});    // no putKey
            moment.put(sha1("bob"), Uint{50});
            const WriteHashSet tags(moment.putCursor(sha1("tags")));
            tags.put(sha1("x"), "x");
            const WriteHashMap named(moment.putCursor(sha1("named")));
            named.putKey(sha1("k"), "k");
            named.put(sha1("k"), Int{-1});
            moment.put(sha1("tagged"), Bytes{"hi", FormatTag{'a', 'b'}});
            moment.put(sha1("long-tagged"), Bytes{std::string(50, 'z'), FormatTag{'b', 'l'}});
            moment.put(sha1("not-bool"), Bytes{"2", FormatTag{'b', 'l'}});
            moment.put(sha1("old-true"), Bytes{"1", FormatTag{'b', 'l'}});
            moment.put(sha1("old-false"), Bytes{"0", FormatTag{'b', 'l'}});
            moment.put(sha1("bool"), Bytes{"#t", FormatTag{'b', 'l'}});
            moment.put(sha1("bool-false"), Bytes{"#f", FormatTag{'b', 'l'}});
        });
    }
    Store db(std::move(raw));
    CHECK(db.count() == 1);
    const View m = db.deref();
    CHECK(m.kind() == Kind::Map);
    CHECK(get(m, "alice").as<uint64_t>() == 100);
    CHECK(contains(m, "bob"));
    CHECK(!contains(m, "carol"));
    CHECK(count(m) == 11);
    CHECK(get(m, "bool").as<bool>() && !get(m, "bool-false").as<bool>());
    CHECK(get(m, "old-true").as<bool>() && !get(m, "old-false").as<bool>());
    CHECK(!empty(m));
    uint64_t total = 0;
    for (View v : vals(m)) {
        if (v.kind() == Kind::Uint) total += v.as<uint64_t>();
    }
    CHECK(total == 150);
    CHECK_THROWS(keys(m), TypeError);
    CHECK_THROWS(materialize(m), TypeError);
    CHECK_THROWS([&] {
        for (const Entry &e : entries(m)) (void)e;
    }(),
                 TypeError);
    CHECK(get(m, "tags").kind() == Kind::Set);
    CHECK(count(get(m, "tags")) == 1);
    CHECK(contains(get(m, "tags"), "x"));
    CHECK(materialize(get(m, "tags")) == Value(Set{"x"}));
    CHECK(materialize(get(m, "named")) == Value(Map{{"k", -1}}));
    CHECK(get(m, "tagged").kind() == Kind::String);
    CHECK(get(m, "tagged").as<std::string>() == "hi");
    CHECK(get(m, "long-tagged").kind() == Kind::String);
    CHECK(get(m, "not-bool").kind() == Kind::String);
    CHECK(get(m, "bool").kind() == Kind::Bool);
    CHECK(empty(get(m, "tags")) == false);
    {
        Database emptySet = Database::openMemory();
        WriteHashSet(emptySet.rootCursor());
        CHECK(empty(View(emptySet.rootCursor())));
        CHECK(count(View(emptySet.rootCursor())) == 0);
    }

    // a cursor that isn't at a value
    const ReadCursor root = db.database().rootCursor();
    const ReadCursor moment = *ReadArrayList(root).getCursor(-1);
    const auto pair = moment.readPath({path::hashMapGetKvPair(sha1("alice"))});
    CHECK_THROWS(View(*pair).kind(), TypeError);
    CHECK(View(moment) == m);
    // a View of a root cursor is pinned to the commit it was made at
    const View pinned(root);
    CHECK(pinned.kind() == Kind::Vec);
    CHECK(count(pinned) == 1);

    // writing into a map made by the low-level API keeps it uncounted, and stores keys
    db.transact([](Draft d) {
        assoc(d, "carol", 7);
        assoc(d, "alice", Uint{1}.value);
        conj(d["tags"], "y");
        assoc(d["named"], "j", 2);
        dissoc(d, "bob");
        disj(d["tags"], "x");
    });
    CHECK(db.database().rootCursor().tag() == Tag::ArrayList);
    const ReadCursor latest = *ReadArrayList(db.database().rootCursor()).getCursor(-1);
    CHECK(latest.tag() == Tag::HashMap);
    CHECK(get(db.deref(), "carol").as<int>() == 7);
    CHECK(get(db.deref(), "alice").as<uint64_t>() == 1);
    CHECK(!contains(db.deref(), "bob"));
    CHECK(count(db.deref()) == 11);
    CHECK(get(db.deref(), "tags").cursor()->tag() == Tag::HashSet);
    CHECK(materialize(get(db.deref(), "tags")) == Value(Set{"y"}));
    CHECK(get(db.deref(), "named").cursor()->tag() == Tag::HashMap);
    CHECK(materialize(get(db.deref(), "named")) == Value(Map{{"k", -1}, {"j", 2}}));
    // "alice" was written through this API, so now it has its key
    const ReadHashMap latestMap(latest);
    CHECK(latestMap.getKeyCursor(sha1("alice"))->readBytes() == "alice");
    CHECK(latestMap.getKeyCursor(sha1("carol"))->readBytes() == "carol");

    // data written through this API, read with the low-level API
    Store api = Store::memory();
    api.reset(Map{{"n", 1u},
                  {"i", -1},
                  {"f", 1.5},
                  {"s", "str"},
                  {"b", true},
                  {"nil", nil},
                  {"v", Vec{"a"}},
                  {"l", List{"b"}},
                  {"set", Set{"c"}},
                  {"sm", SortedMap{{"d", 1}}},
                  {"ss", SortedSet{"e"}}});
    const ReadCountedHashMap map(*ReadArrayList(api.database().rootCursor()).getCursor(-1));
    CHECK(map.count() == 11);
    CHECK(map.getCursor(sha1("n"))->readUint() == 1);
    CHECK(map.getCursor(sha1("i"))->readInt() == -1);
    CHECK(map.getCursor(sha1("f"))->readFloat() == 1.5);
    CHECK(map.getCursor(sha1("s"))->readBytes() == "str");
    CHECK(!map.getCursor(sha1("s"))->readBytesObject().formatTag);
    const BytesObject b = map.getCursor(sha1("b"))->readBytesObject();
    CHECK(b.value == "#t");
    CHECK((b.formatTag == FormatTag{'b', 'l'}));
    CHECK(map.getCursor(sha1("nil"))->tag() == Tag::None);
    CHECK(map.getKeyCursor(sha1("n"))->readBytes() == "n");
    CHECK(ReadArrayList(*map.getCursor(sha1("v"))).getCursor(0)->readBytes() == "a");
    CHECK(ReadLinkedArrayList(*map.getCursor(sha1("l"))).getCursor(0)->readBytes() == "b");
    CHECK(ReadCountedHashSet(*map.getCursor(sha1("set"))).contains(sha1("c")));
    CHECK(ReadCountedHashSet(*map.getCursor(sha1("set"))).count() == 1);
    CHECK(ReadSortedMap(*map.getCursor(sha1("sm"))).getCursor("d")->readInt() == 1);
    CHECK(ReadSortedSet(*map.getCursor(sha1("ss"))).contains("e"));

    // and written into with it, then read back here
    {
        const WriteArrayList history(api.database().rootCursor());
        history.appendContext(history.getSlot(-1), [](WriteCursor &cursor) {
            const WriteCountedHashMap moment(cursor);
            moment.putKey(sha1("added"), "added");
            moment.put(sha1("added"), Int{5});
        });
    }
    CHECK(get(api.deref(), "added").as<int>() == 5);
    CHECK(count(api.deref()) == 12);
}

static void testLarge() {
    // 10k items, written and read through the API: catches per-item costs
    // that grow with the size of the collection
    Store db = Store::memory();
    const int n = 10000;
    db.transact([&](Draft m) {
        for (int i = 0; i < n; i++) {
            conj(m["vec"], i);
            assoc(m["map"], "k" + std::to_string(i), i);
            conj(m["set"], "s" + std::to_string(i));
        }
        assoc(m, "sorted", SortedMap{});
        for (int i = 0; i < n; i++) assoc(m["sorted"], "k" + std::to_string(100000 + i), i);
        assoc(m, "list", List{});
        into(m["list"], m["vec"]);
    });
    const View m = db.deref();
    CHECK(count(m["vec"]) == static_cast<uint64_t>(n));
    CHECK(count(m["map"]) == static_cast<uint64_t>(n));
    CHECK(count(m["set"]) == static_cast<uint64_t>(n));
    CHECK(count(m["sorted"]) == static_cast<uint64_t>(n));
    CHECK(count(m["list"]) == static_cast<uint64_t>(n));
    int64_t sum = 0;
    for (View v : m["vec"]) sum += v.as<int64_t>();
    CHECK(sum == int64_t{n} * (n - 1) / 2);
    sum = 0;
    size_t keyBytes = 0;
    for (const auto &[key, val] : entries(m["map"])) {
        sum += val.as<int64_t>();
        keyBytes += key.size();
    }
    CHECK(sum == int64_t{n} * (n - 1) / 2);
    CHECK(keyBytes == 10 * 2 + 90 * 3 + 900 * 4 + 9000 * 5);
    CHECK(get(m["map"], "k9999").as<int>() == 9999);
    CHECK(nth(m["list"], 5000).as<int>() == 5000);
    int pages = 0;
    for (const auto &[key, val] : entries(m["sorted"], 9990)) pages += val.as<int>() >= 9990;
    CHECK(pages == 10);
    CHECK(rank(m["sorted"], "k105000") == 5000);
    CHECK(materialize(m["vec"]).vec().size() == static_cast<size_t>(n));

    Vec big;
    for (int i = 0; i < n; i++) big.push_back("line " + std::to_string(i));
    db.reset(Map{{"lines", std::move(big)}});
    CHECK(count(get(db.deref(), "lines")) == static_cast<uint64_t>(n));
    CHECK(last(get(db.deref(), "lines")).as<std::string>() == "line 9999");
    db.transact([&](Draft m) {
        for (int i = 0; i < n; i++) update(m["lines"], i, [](std::string s) { return s + "!"; });
    });
    CHECK(nth(get(db.deref(), "lines"), 1234).as<std::string>() == "line 1234!");
}

// The examples in API.md, in order, with the results its comments give.
static void testGuide() {
    // the opening example
    {
        Store db = Store::memory();
        db.reset(Map{{"alice", 100}, {"bob", 50}});
        db.transact([](Draft m) {
            update(m, "alice", [](int64_t n) { return n - 30; });
            update(m, "bob", [](int64_t n) { return n + 30; });
        });
        CHECK(get(db.deref(), "alice").as<int64_t>() == 70);
        CHECK(get(db.deref_at(0), "alice").as<int64_t>() == 100);
        CHECK(get(db.deref(), "bob").as<int64_t>() == 80);
    }

    // Values
    Store db = Store::memory();
    {
        Vec lines;
        for (int i = 0; i < 10000; i++) lines.push_back("line " + std::to_string(i));
        db.reset(Map{{"lines", std::move(lines)}});
        CHECK(count(get(db.deref(), "lines")) == 10000);
    }
    const Value user = Map{
        {"name", "Alice"},
        {"age", 30},
        {"admin", true},
        {"score", 4.5},
        {"manager", nil},
        {"emails", Vec{"alice@example.com", "a@example.org"}},
        {"tags", Set{"staff", "beta"}},
        {"address", Map{{"city", "Paris"}, {"zip", "75001"}}},
    };
    CHECK(to_string(List{1, 2, 3}) == "(1 2 3)");
    CHECK(Value(5) == Value(5u));
    CHECK(Value(Vec{1, 2}) == Value(List{1, 2}));
    CHECK(Value(Map{{"a", 1}}) == Value(SortedMap{{"a", 1}}));
    CHECK(Value(1) != Value(1.0));

    // Reading
    db.reset(user);
    const View moment = db.deref();
    CHECK(*db == moment);
    CHECK(get(moment, "name") == Value("Alice"));
    CHECK(get_in(moment, {"address", "city"}) == Value("Paris"));
    CHECK(moment["emails"][0] == Value("alice@example.com"));
    const std::string name = get(moment, "name").as<std::string>();
    const int64_t age = moment["age"].as<int64_t>();
    CHECK(name == "Alice");
    CHECK(age == 30);

    // nil instead of failure
    CHECK(moment["no"]["such"]["path"].is_nil());
    CHECK(moment["nickname"].value_or("none") == "none");
    CHECK(moment["logins"].value_or<int64_t>(0) == 0);
    CHECK(moment["nickname"].as<std::optional<std::string>>() == std::nullopt);
    CHECK(get(moment, "manager").is_nil());
    CHECK(contains(moment, "manager"));
    CHECK(!contains(moment, "nickname"));

    // Converting scalars
    CHECK(moment["emails"].kind() == Kind::Vec);
    CHECK(moment["age"].try_as<std::string>() == std::nullopt);
    CHECK_THROWS(moment["name"].value_or<int64_t>(0), TypeError);

    // Collections
    CHECK(count(moment["emails"]) == 2);
    CHECK(empty(moment["tags"]) == false);
    CHECK(contains(moment["tags"], "staff"));
    CHECK(first(moment["emails"]) == Value("alice@example.com"));
    CHECK(last(moment["emails"]) == Value("a@example.org"));
    CHECK(nth(moment["emails"], 1) == Value("a@example.org"));
    CHECK_THROWS(nth(moment["emails"], 2), std::out_of_range);
    CHECK(get(moment["emails"], -1) == Value("a@example.org"));
    std::ostringstream out;
    for (View email : moment["emails"]) out << email.as<std::string>() << "\n";
    CHECK(out.str() == "alice@example.com\na@example.org\n");
    size_t n = 0;
    for (const auto &[key, val] : entries(moment)) {
        std::ostringstream line;
        line << key << " = " << val << "\n";
        n += key == "age" ? line.str() == "age = 30\n" : 1;
    }
    CHECK(n == 8);
    CHECK(keys(moment).size() == 8);
    n = 0;
    for (View v : vals(moment)) n += v.kind() == Kind::Vec;
    CHECK(n == 1);
    CHECK((strings(seq(moment["emails"], 1)) == Strings{"a@example.org"}));
    CHECK(get(user, "age") == Value(30));
    CHECK(count(user) == 8);
    CHECK(user.map().at("name") == Value("Alice"));

    // materialize
    const Value copy = materialize(moment);
    CHECK(copy == user);
    std::ostringstream printed;
    printed << moment;
    CHECK(printed.str() == to_string(user));
    CHECK(moment["age"] == 30);

    // Writing
    db.transact([&](Draft m) {
        assoc(m, "name", "Alice");
        assoc_in(m, {"address", "city"}, "Lyon");
        update(m, "age", inc);
        update(m, "tags", conj, "admin");
        dissoc(m, "manager");
    });
    CHECK(get_in(db.deref(), {"address", "city"}) == Value("Lyon"));
    CHECK(get_in(db.deref(), {"address", "zip"}) == Value("75001"));
    CHECK(get(db.deref(), "age") == Value(31));
    CHECK(get(db.deref(), "tags") == Value(Set{"admin", "beta", "staff"}));
    CHECK(!contains(db.deref(), "manager"));

    // the transfer that fails part way
    {
        Store bank = Store::memory();
        bank.reset(Map{{"alice", 100u}, {"bob", 0u}});
        auto transfer = [&](const std::string &from, const std::string &to, uint64_t cents) {
            bank.transact([&](Draft m) {
                update(m, to, [&](uint64_t balance) { return balance + cents; });
                const uint64_t available = get(m, from).as<uint64_t>();
                if (available < cents) throw std::runtime_error("insufficient funds");
                assoc(m, from, available - cents);
            });
        };
        transfer("alice", "bob", 30);
        CHECK_THROWS(transfer("bob", "alice", 1000), std::runtime_error);
        CHECK(bank.count() == 2);
        CHECK(bank.deref() == Value(Map{{"alice", 70u}, {"bob", 30u}}));
    }

    // the shorter forms, which return the new value
    const View swapped = db.swap(assoc_in, Path{"address", "city"}, "Lyon");
    CHECK(get_in(swapped, {"address", "city"}) == Value("Lyon"));
    CHECK(get(db.swap(update, "age", inc), "age") == Value(32));
    CHECK(db.reset(Map{{"name", "Bob"}}) == Value(Map{{"name", "Bob"}}));
    db.swap([](Draft) { return Map{{"fresh", "start"}}; });
    CHECK(db.deref() == Value(Map{{"fresh", "start"}}));

    // update
    db.reset(Map{{"tags", Set{}},
                 {"users", Map{{"bob", 1}, {"alice", Map{{"emails", Vec{}}}}}},
                 {"lines", List{"first"}},
                 {"age", 30},
                 {"name", "Al"},
                 {"total", 1.5}});
    db.transact([](Draft m) {
        update(m, "tags", conj, "admin");
        update(m, "users", dissoc, "bob");
        update_in(m, {"users", "alice", "emails"}, conj, "new@example.com");
        update(m, "lines", [](Draft lines) {
            conj(lines, "one more");
            remove_at(lines, 0);
        });
        update(m, "age", [](int64_t n) { return n + 1; });
        update(m, "name", [](std::string s) { return s + "!"; });
        update(m, "total", [](View v) { return v.as<double>() * 2; });
        update(m, "hits", [](std::optional<int64_t> n) { return n.value_or(0) + 1; });
        update(m, "age", inc);
    });
    CHECK(db.deref() == Value(Map{{"tags", Set{"admin"}},
                                  {"users", Map{{"alice", Map{{"emails", Vec{"new@example.com"}}}}}},
                                  {"lines", List{"one more"}},
                                  {"age", 32},
                                  {"name", "Al!"},
                                  {"total", 3.0},
                                  {"hits", 1}}));

    // Drafts are locations
    db.reset(Map{});
    db.transact([](Draft m) {
        Draft tags = m["tags"];
        conj(tags, "a");
        conj(tags, "b");
        CHECK(count(tags) == 2);
        conj(conj(m["log"], "a"), "b");
        Draft tail = m["log"][-1];
        conj(m["log"], "newest");
        CHECK(tail.as<std::string>() == "newest");
    });
    CHECK(get(db.deref(), "log") == Value(Vec{"a", "b", "newest"}));

    // History and undo
    Store ledger = Store::memory();
    for (int balance : {100, 70, 75}) ledger.reset(Map{{"alice", balance}});
    CHECK(ledger.count() == 3);
    CHECK(ledger.deref_at(0)["alice"] == 100);
    CHECK(ledger.deref_at(-1) == ledger.deref());
    CHECK(ledger.deref_at(-2)["alice"] == 70);
    std::ostringstream balances;
    for (View m : ledger.history()) balances << get(m, "alice") << "\n";
    CHECK(balances.str() == "100\n70\n75\n");
    ledger.reset(ledger.deref_at(-2));
    CHECK(identical(ledger.deref(), ledger.deref_at(-3)));

    // Sharing data
    db.reset(Map{{"published", Vec{"line"}}});
    db.transact([&](Draft m) {
        assoc(m, "draft", get(db.deref(), "published"));
        conj(m["draft"], "one more line");
    });
    CHECK(db.deref() == Value(Map{{"published", Vec{"line"}}, {"draft", Vec{"line", "one more line"}}}));
    db.reset(nil);
    db.transact([](Draft m) {
        assoc(m, "fruits", Vec{"apple", "pear"});
        assoc(m, "food", m["fruits"]);
        conj(m["food"], "rice");
    });
    CHECK(to_string(materialize(db.deref())) == "{\"food\" [\"apple\" \"pear\" \"rice\"], \"fruits\" [\"apple\" \"pear\"]}");
    Store other = Store::memory();
    other.reset(materialize(db.deref()));
    CHECK(other.deref() == db.deref());

    // Sets
    db.reset(Map{{"tags", Set{"staff"}}});
    db.swap(update, "tags", conj, "beta");
    db.swap(update, "tags", disj, "staff");
    CHECK(contains(get(db.deref(), "tags"), "beta"));
    CHECK((strings(get(db.deref(), "tags")) == Strings{"beta"}));

    // Sorted maps and sets
    db.reset(Map{{"by-date", SortedMap{}}});
    db.transact([](Draft m) {
        Draft index = m["by-date"];
        assoc(index, "2026-03-01", "c");
        assoc(index, "2026-01-15", "a");
        assoc(index, "2026-02-07", "b");
    });
    const View index = get(db.deref(), "by-date");
    Strings dates;
    for (const auto &[date, id] : entries(index)) dates.push_back(date + " " + id.as<std::string>());
    CHECK((dates == Strings{"2026-01-15 a", "2026-02-07 b", "2026-03-01 c"}));
    dates.clear();
    for (const auto &[date, id] : entries(index, "2026-02")) dates.push_back(date);
    CHECK((dates == Strings{"2026-02-07", "2026-03-01"}));
    dates.clear();
    for (const auto &[date, id] : entries(index, 100)) dates.push_back(date);
    CHECK(dates.empty());
    for (const auto &[date, id] : entries(index, 2)) dates.push_back(date);
    CHECK((dates == Strings{"2026-03-01"}));
    CHECK(rank(index, "2026-02-07") == 1);
    db.reset(SortedSet{"b", "a", "c"});
    CHECK((strings(seq(db.deref(), "b")) == Strings{"b", "c"}));
    CHECK(nth(db.deref(), 1) == Value("b"));

    // Using the low-level API alongside
    Database &raw = db.database();
    CHECK(raw.committedSize() > 0);
    Store replica = Store::memory();
    const uint64_t start = raw.replicationStart(replica.database().replicaState());
    replica.database().applyReplicated(start, raw.readCommitted(start, raw.committedSize()));
    CHECK(replica.deref() == db.deref());
    CHECK(replica.count() == db.count());

    // View(cursor)
    const ReadCursor cursor = *ReadArrayList(db.database().rootCursor()).getCursor(-1);
    const View view(cursor);
    CHECK(view == Value(SortedSet{"a", "b", "c"}));
}

// "Functional programming in C++" in API.md: the to-do list.
static void add_task(Draft state, const std::string &title) {
    conj(state["tasks"], Map{{"title", title}, {"done", false}});
}

static void complete(Draft state, int64_t index) { assoc_in(state, {"tasks", index, "done"}, true); }

static uint64_t remaining(View state) {
    uint64_t n = 0;
    for (View task : state["tasks"]) n += !task["done"].as<bool>();
    return n;
}

// The parts of API.md that aren't about one function: "How it works" and
// "Functional programming in C++".
static void testGuideConcepts() {
    // the to-do list
    {
        Store app = Store::memory();
        app.swap(add_task, "write the report");
        app.swap(add_task, "send it");

        const View before = app.deref();
        app.swap(complete, 0);

        CHECK(remaining(app.deref()) == 1);
        CHECK(remaining(before) == 2);

        // a step that fails part way leaves the state as it was
        const uint64_t moments = app.count();
        CHECK_THROWS(app.swap(complete, 7), std::out_of_range);
        CHECK(app.count() == moments);
        CHECK(remaining(app.deref()) == 1);

        // what didn't change is identical, which is how to tell what did
        CHECK(!identical(app.deref(), before));
        CHECK(!identical(app.deref()["tasks"][0], before["tasks"][0]));
        CHECK(identical(app.deref()["tasks"][1], before["tasks"][1]));

        // every state the program has been in
        std::vector<uint64_t> past;
        for (View state : app.history()) past.push_back(remaining(state));
        CHECK((past == std::vector<uint64_t>{1, 2, 1}));

        app.reset(before); // undo
        CHECK(remaining(app.deref()) == 2);
        CHECK(identical(app.deref(), before));

        // an in-memory store can be compacted into a file, and opened from it
        const std::filesystem::path dir = makeTempDir();
        const std::string path = (dir / "tasks.db").string();
        {
            Store saved = app.compact(path);
            CHECK(saved.count() == 1);
        }
        {
            Store reopened = Store::open(path);
            CHECK(remaining(reopened.deref()) == 2);
            reopened.swap(complete, 1);
            CHECK(remaining(reopened.deref()) == 1);
        }
        std::filesystem::remove_all(dir);
    }

    // the table in "How it works": what a change to a 10,000-line list writes.
    // the guide quotes round numbers; these are loose bounds around them.
    {
        Store db = Store::memory();
        List lines;
        for (int i = 0; i < 10000; i++) lines.push_back("this is line " + std::to_string(i) + " of the original");
        db.reset(Map{{"lines", std::move(lines)}});

        uint64_t size = db.database().committedSize();
        CHECK(size > 600000 && size < 700000);
        const auto written = [&] {
            const uint64_t now = db.database().committedSize();
            const uint64_t delta = now - size;
            size = now;
            return delta;
        };

        db.swap(assoc_in, Path{"lines", 42}, "changed");
        CHECK(written() < 2048);
        db.swap(update, "lines", [](Draft l) { insert_at(l, 5000, "a brand new line"); });
        CHECK(written() < 2048);
        db.swap(assoc, "copy", get(db.deref(), "lines"));
        CHECK(written() < 1024);
        db.reset(db.deref_at(0));
        CHECK(written() < 512);
        CHECK(count(db.deref()["lines"]) == 10000);
    }
}

// "Threads" in API.md. Threads other than the main one only count what
// they see; the CHECKs are made afterward, on the main thread.
static void testThreads() {
    // a file: one writer, and readers that each open their own read-only Store
    const std::filesystem::path dir = makeTempDir();
    const std::string path = (dir / "threads.db").string();
    {
        Store db = Store::open(path);
        db.reset(Map{{"alice", 10000}, {"bob", 5000}, {"carol", 0}});

        const int commits = 200;
        const int readerCount = 4;
        std::atomic<bool> done{false};
        std::atomic<int> started{0};
        std::atomic<uint64_t> reads{0}, inconsistent{0}, wentBack{0}, errors{0}, sawEverything{0};

        std::vector<std::thread> readers;
        for (int r = 0; r < readerCount; r++) {
            readers.emplace_back([&] {
                bool counted = false;
                try {
                    FileOptions opts;
                    opts.readOnly = true;
                    Store reader = Store::open(path, opts);

                    const auto total = [](const View &moment) {
                        return get(moment, "alice").as<int64_t>() + get(moment, "bob").as<int64_t>() +
                               get(moment, "carol").as<int64_t>();
                    };

                    // a View held for the whole run, while the file grows
                    const View first = reader.deref_at(0);
                    uint64_t lastCount = 0;
                    while (!done.load()) {
                        const uint64_t n = reader.count();
                        if (n < lastCount) wentBack++;
                        lastCount = n;

                        // money is only ever moved, so any whole moment adds up
                        if (total(reader.deref()) != 15000) inconsistent++;
                        if (total(reader.deref_at(n / 2)) != 15000) inconsistent++;
                        if (get(first, "alice").as<int64_t>() != 10000) inconsistent++;
                        reads++;
                        if (!counted) {
                            counted = true;
                            started++;
                        }
                    }
                    // a reader sees every commit without being reopened
                    if (reader.count() == static_cast<uint64_t>(commits) + 1) sawEverything++;
                } catch (const std::exception &) {
                    errors++;
                }
                if (!counted) started++;
            });
        }
        // write only once every reader is reading, so they overlap
        while (started.load() < readerCount) std::this_thread::yield();

        const char *names[] = {"alice", "bob", "carol"};
        for (int i = 0; i < commits; i++) {
            const char *from = names[i % 3];
            const char *to = names[(i + 1) % 3];
            db.transact([&](Draft m) {
                const int64_t available = get(m, from).as<int64_t>();
                const int64_t amount = available / 3;
                assoc(m, from, available - amount);
                update(m, to, [&](int64_t balance) { return balance + amount; });
            });
        }
        done = true;
        for (std::thread &reader : readers) reader.join();

        CHECK(db.count() == static_cast<uint64_t>(commits) + 1);
        CHECK(errors == 0);
        CHECK(inconsistent == 0);
        CHECK(wentBack == 0);
        CHECK(reads >= static_cast<uint64_t>(readerCount));
        CHECK(sawEverything == static_cast<uint64_t>(readerCount));
    }
    std::filesystem::remove_all(dir);

    // in memory there is one handle, so other threads are given a Value or a
    // copy, or every use is serialized with a mutex
    {
        Store db = Store::memory();
        db.reset(Map{{"tasks", Vec{"a", "b", "c"}}, {"hits", 0}});

        // a Value has no tie to the Store, and can be read from any thread
        const Value snapshot = materialize(db.deref());
        std::atomic<uint64_t> counted{0};
        {
            std::vector<std::thread> workers;
            for (int w = 0; w < 4; w++) {
                workers.emplace_back([&] {
                    for (int i = 0; i < 1000; i++) counted += count(get(snapshot, "tasks"));
                });
            }
            // meanwhile the Store moves on
            for (int i = 0; i < 100; i++) db.swap(update, "tasks", conj, "more");
            for (std::thread &worker : workers) worker.join();
        }
        CHECK(counted == 4 * 1000 * 3);
        CHECK(count(db.deref()["tasks"]) == 103);

        // a copy of the bytes, taken on the thread that owns the Store,
        // becomes another thread's own Store
        const std::string bytes(db.database().memoryBytes());
        std::atomic<uint64_t> copied{0};
        std::thread other([&] {
            Store copy = Store::memory(bytes);
            copied = count(copy.deref()["tasks"]);
        });
        db.swap(update, "tasks", conj, "after the copy");
        other.join();
        CHECK(copied == 103);
        CHECK(count(db.deref()["tasks"]) == 104);

        // one Store shared under a mutex: every use, reads included
        std::mutex mutex;
        std::atomic<int64_t> largestSeen{0};
        {
            std::vector<std::thread> workers;
            for (int w = 0; w < 4; w++) {
                workers.emplace_back([&] {
                    for (int i = 0; i < 50; i++) {
                        const std::lock_guard<std::mutex> lock(mutex);
                        db.swap(update, "hits", inc);
                        // take what you need out as a plain C++ value before unlocking
                        const int64_t hits = get(db.deref(), "hits").as<int64_t>();
                        if (hits > largestSeen) largestSeen = hits;
                    }
                });
            }
            for (std::thread &worker : workers) worker.join();
        }
        CHECK(get(db.deref(), "hits") == 200);
        CHECK(largestSeen == 200);
    }
}

// The examples in the comments of xitdb-api.hpp.
static void testHeaderExamples() {
    Store db = Store::memory();
    db.reset(Map{{"alice", 100}, {"bob", 50}});
    db.transact([](Draft m) {
        update(m, "alice", [](int64_t n) { return n - 30; });
        update(m, "bob", [](int64_t n) { return n + 30; });
    });
    CHECK(get(db.deref(), "alice").as<int64_t>() == 70);
    CHECK(get(db.deref_at(0), "alice").as<int64_t>() == 100);

    // Store
    db.reset(Map{{"count", 0}});
    db.swap(update, "count", inc);
    CHECK(db.deref() == Value(Map{{"count", 1}}));
    CHECK(db.deref_at(-2) == Value(Map{{"count", 0}}));

    // View
    db.reset(Map{{"users", Map{{"alice", Map{{"name", "Alice"}}}}}});
    const View moment = db.deref();
    const View alice = get_in(moment, {"users", "alice"});
    CHECK(get(alice, "name").as<std::string>() == "Alice");
    CHECK(db.deref()["users"]["alice"]["name"].as<std::string>() == "Alice");

    // Draft
    db.transact([](Draft m) {
        assoc(m, "name", "Alice");
        Draft tags = m["tags"];
        conj(tags, "admin");
    });
    CHECK(get(db.deref(), "tags") == Value(Vec{"admin"}));

    // Store::transact and swap
    db.reset(Map{{"edits", 0}});
    db.transact([&](Draft m) {
        assoc_in(m, {"users", "alice", "age"}, 31);
        update(m, "edits", inc);
    });
    db.swap(assoc, "name", "Alice");
    db.swap(assoc_in, Path{"users", "alice", "age"}, 32);
    db.swap(update, "edits", inc);
    CHECK(db.deref() == Value(Map{{"edits", 2}, {"name", "Alice"}, {"users", Map{{"alice", Map{{"age", 32}}}}}}));
    db.reset(Map{{"users", Map{}}, {"version", 1}});
    db.reset(db.deref_at(-2));
    CHECK(get(db.deref(), "edits") == Value(2));

    // get_in with an index, from the Path docs
    db.reset(Map{{"users", Vec{Map{{"name", "Alice"}}}}});
    CHECK(get_in(db.deref(), {"users", 0, "name"}) == Value("Alice"));
    CHECK(get(db.deref()["users"], 0)["name"] == Value("Alice"));

    // into, merge
    db = Store::memory();
    db.reset(Map{{"log", Vec{"a"}}});
    db.reset(Map{{"log", Vec{"b"}}});
    db.transact([&](Draft m) {
        into(m["tags"], Set{"a", "b"});
        into(m["log"], get(db.deref_at(0), "log"));
        merge(m["settings"], Map{{"theme", "dark"}, {"lang", "fr"}});
    });
    CHECK(get(db.deref(), "log") == Value(Vec{"b", "a"}));
    CHECK(get(db.deref(), "settings") == Value(Map{{"theme", "dark"}, {"lang", "fr"}}));
    // assoc's comment
    db.reset(Map{{"address", Map{{"city", "Paris"}}}});
    db.transact([&](Draft m) {
        assoc(m, "name", "Alice");
        assoc(m, "address", Map{{"city", "Paris"}});
        assoc(m, "backup", get(db.deref(), "address"));
    });
    CHECK(identical(get(db.deref(), "backup"), get(db.deref_at(-2), "address")));
}

// finding 1: a moved-from View is never a token-less View of transaction data
static void testMovedFromView() {
    // nil, or still bound to its transaction: either is fine after it ends
    auto safeAfterTransaction = [](const View &v) {
        try {
            return v.kind() == Kind::Nil;
        } catch (const UsageError &) {
            return true;
        }
    };
    Store db = Store::memory();
    db.reset(Map{{"v", Vec{1}}});
    std::optional<View> movedFrom;
    std::optional<View> assignedFrom;
    db.transact([&](Draft m) {
        View a = m["v"].view();
        View b = std::move(a);
        CHECK(b == Value(Vec{1}));
        movedFrom.emplace(a);
        View c = m["v"].view();
        View d;
        d = std::move(c);
        CHECK(d == Value(Vec{1}));
        assignedFrom.emplace(c);
        // if `a` still shows the data, writing it must still freeze (share safely)
        if (!a.is_nil()) {
            assoc(m, "copy", a);
            conj(m["copy"], 2);
            CHECK(get(m, "v") == Value(Vec{1}));
        }
    });
    CHECK(safeAfterTransaction(*movedFrom));
    CHECK(safeAfterTransaction(*assignedFrom));

    // a moved-from Draft refers to nothing
    db.transact([](Draft m) {
        Draft a = m["v"];
        Draft b = std::move(a);
        CHECK(b == Value(Vec{1}));
        CHECK_THROWS(a.kind(), UsageError);
    });

    // a moved-from Seq or Entries is empty
    const View v = db.deref();
    Seq s = seq(v["v"]);
    Seq s2 = std::move(s);
    CHECK(strings(s).empty());
    CHECK(count(v["v"]) == 1);
    int n = 0;
    for (View x : s2) n += x.as<int>();
    CHECK(n == 1);
    Entries e = entries(v);
    Entries e2 = std::move(e);
    n = 0;
    for (const Entry &x : e) n += static_cast<int>(x.key.size());
    CHECK(n == 0);
    for (const Entry &x : e2) n += static_cast<int>(x.key.size());
    CHECK(n > 0);
}

// finding 2: assigning a Value from a part of itself
static void testValueSelfAssignment() {
    Value v = Map{{"n", 42}};
    v = v.map().at("n");
    CHECK(v == Value(42));
    Value w = Vec{Vec{1, 2}, 3};
    w = w.vec()[0];
    CHECK(w == Value(Vec{1, 2}));
    w = std::move(w.vec()[1]);
    CHECK(w == Value(2));
    Value x = Map{{"inner", Map{{"k", "v"}}}};
    x = std::move(x).map().at("inner");
    CHECK(x == Value(Map{{"k", "v"}}));
    Value y = Vec{Vec{9}};
    y = std::move(const_cast<Value &>(y.vec()[0]));
    CHECK(y == Value(Vec{9}));
    Value z = 5;
    const Value &sameZ = z;
    z = sameZ;
    CHECK(z == Value(5));
    Value q = Vec{1};
    Value &sameQ = q;
    q = std::move(sameQ);
    CHECK(q.kind() == Kind::Vec || q.kind() == Kind::Nil);
}

// finding 5: an index parameter is a Key, so an unsigned value too large to be an index throws
static void testIndexParameters() {
    Store db = Store::memory();
    db.reset(Map{{"l", List{"a", "b"}}, {"s", SortedSet{"x"}}});
    const uint64_t huge = UINT64_MAX;
    CHECK_THROWS(nth(get(db.deref(), "l"), huge), std::out_of_range);
    CHECK_THROWS(nth(get(db.deref(), "l"), "a"), TypeError);
    CHECK(nth(get(db.deref(), "l"), uint64_t{1}) == Value("b"));
    CHECK_THROWS(db.transact([&](Draft m) { remove_at(m["l"], huge); }), std::out_of_range);
    CHECK_THROWS(db.transact([&](Draft m) { remove_at(m["l"], "a"); }), TypeError);
    CHECK_THROWS(db.transact([&](Draft m) { insert_at(m["l"], huge, "z"); }), std::out_of_range);
    CHECK_THROWS(db.transact([&](Draft m) { insert_at(m["l"], huge, db.deref()); }), std::out_of_range);
    CHECK_THROWS(db.transact([&](Draft m) { insert_at(m["l"], huge, m["l"]); }), std::out_of_range);
    CHECK_THROWS(db.transact([&](Draft m) { insert_at(m["l"], "x", "z"); }), TypeError);
    CHECK(get(db.deref(), "l") == Value(List{"a", "b"}));
    // one moment: count() - 2 wraps around, and must not mean "the latest"
    CHECK(db.count() == 1);
    CHECK_THROWS(db.deref_at(db.count() - 2), std::out_of_range);
    CHECK_THROWS(db.deref_at("x"), TypeError);
    CHECK_THROWS(db.history()[huge], std::out_of_range);
    CHECK_THROWS(db.history()["x"], TypeError);
    CHECK(db.history()[uint64_t{0}] == db.deref());
}

// finding 6 and 7: what a View source must be
static void testSourceChecks() {
    Store db = Store::memory();
    db.reset(Map{{"tags", Set{"a"}}, {"sorted", SortedSet{"a"}}});
    Store other = Store::memory();
    other.reset(Map{{"name", "b"}, {"names", Vec{"c"}}});
    CHECK_THROWS(db.transact([&](Draft m) { conj(m["tags"], get(other.deref(), "name")); }), UsageError);
    CHECK_THROWS(db.transact([&](Draft m) { conj(m["sorted"], get(other.deref(), "name")); }), UsageError);
    CHECK_THROWS(db.transact([&](Draft m) { into(m["tags"], get(other.deref(), "names")); }), UsageError);
    CHECK_THROWS(db.transact([&](Draft m) { into(m["sorted"], get(other.deref(), "names")); }), UsageError);
    CHECK(db.count() == 1);
    // a member from a View of this Store is fine
    db.transact([&](Draft m) { conj(m["tags"], nth(get(db.deref(), "sorted"), 0)); });
    CHECK(count(get(db.deref(), "tags")) == 1);

    // a View of something that isn't a value can't be written
    const ReadCursor moment = *ReadArrayList(db.database().rootCursor()).getCursor(-1);
    const View pair(*moment.readPath({path::hashMapGetKvPair(sha1("tags"))}));
    CHECK_THROWS(pair.kind(), TypeError);
    const uint64_t before = db.count();
    CHECK_THROWS(db.reset(pair), TypeError);
    CHECK_THROWS(db.transact([&](Draft m) { assoc(m, "pair", pair); }), TypeError);
    CHECK_THROWS(db.transact([&](Draft m) { conj(m["list"], pair); }), TypeError);
    CHECK_THROWS(db.transact([&](Draft m) { insert_at(m["l"], 0, pair); }), TypeError);
    CHECK_THROWS(db.transact([&](Draft) { return pair; }), TypeError);
    CHECK(db.count() == before);
    CHECK(materialize(db.deref()).kind() == Kind::Map);
}

// finding 8: expiry is checked everywhere
static void testExpiryEverywhere() {
    Store db = Store::memory();
    db.reset(Map{{"log", Vec{"a", "b", "c"}}, {"m", Map{{"x", 1}, {"y", 2}}}});
    Draft kept;
    db.transact([&](Draft m) { kept = m; });
    bool ran = false;
    CHECK_THROWS(update_in(kept, {}, [&](Draft) { ran = true; }), UsageError);
    CHECK_THROWS(update_in(kept, {}, [&](View) { ran = true; return 1; }), UsageError);
    CHECK_THROWS(update(kept, "log", [&](Draft) { ran = true; }), UsageError);
    CHECK(!ran);

    // sequences that were part way through when the transaction ended
    std::optional<Seq> s;
    std::optional<Seq::Iterator> si;
    std::optional<Entries> e;
    std::optional<Entries::Iterator> ei;
    std::optional<Readable<Draft>::Iterator> ri;
    db.transact([&](Draft m) {
        s.emplace(seq(m["log"]));
        si.emplace(s->begin());
        CHECK((**si).as<std::string>() == "a");
        ++*si;
        e.emplace(entries(m["m"]));
        ei.emplace(e->begin());
        (void)(**ei).key;
        ri.emplace(m["log"].begin());
        ++*ri;
    });
    CHECK_THROWS(**si, UsageError);
    CHECK_THROWS(++*si, UsageError);
    CHECK_THROWS((void)(*si != s->end()), UsageError);
    CHECK_THROWS((void)(*si == s->end()), UsageError);
    CHECK_THROWS(s->begin(), UsageError);
    CHECK_THROWS(**ei, UsageError);
    CHECK_THROWS(++*ei, UsageError);
    CHECK_THROWS((void)(*ei != e->end()), UsageError);
    CHECK_THROWS(e->begin(), UsageError);
    CHECK_THROWS(**ri, UsageError);
    CHECK_THROWS(++*ri, UsageError);
    CHECK_THROWS((void)(*ri != Readable<Draft>::Sentinel{}), UsageError);
}

// finding 9: a View's iterator owns what it walks, so a temporary View can be iterated later
static void testIteratorOwnership() {
    Store db = Store::memory();
    db.reset(Map{{"v", Vec{1, 2, 3}}});
    auto it = get(db.deref(), "v").begin();
    int sum = 0;
    for (; it != View::Sentinel{}; ++it) sum += (*it).as<int>();
    CHECK(sum == 6);
    // range-for over temporary sequences still works
    sum = 0;
    for (View x : seq(get(db.deref(), "v"), 1)) sum += x.as<int>();
    CHECK(sum == 5);
}

// finding 11: a History is the moments as they were when it was made
static void testHistoryPinned() {
    Store db = Store::memory();
    db.reset(1);
    db.reset(3);
    const History history = db.history();
    WriteArrayList(db.database().rootCursor()).put(0, Int{2});
    CHECK(db.deref_at(0).as<int>() == 2);
    CHECK(history[0].as<int>() == 1);
    CHECK((*history.begin()).as<int>() == 1);
    Store moved = std::move(db);
    CHECK(history[0].as<int>() == 1);
    CHECK(history[1].as<int>() == 3);
    int n = 0;
    for (View v : history) n = n * 10 + v.as<int>();
    CHECK(n == 13);
}

struct RefQualified {
    int operator()(int n) const & noexcept { return n + 1; }
};

struct LvalueOnly {
    int operator()(int n) & noexcept { return n * 2; }
};

// finding 12: swap dispatches like transact, and forwards its arguments
static void testCallableDispatch() {
    Store db = Store::memory();
    db.reset(Map{{"n", 1}});
    db.swap([](Draft &&m) { assoc(m, "rvalue", true); });
    db.swap([](Draft &m, int k) { assoc(m, "lvalue", k); }, 2);
    db.swap([](Draft m, std::unique_ptr<int> p) { assoc(m, "owned", *p); }, std::make_unique<int>(3));
    db.swap(update, "n", RefQualified{});
    db.swap(update, "n", LvalueOnly{});
    CHECK(db.deref() == Value(Map{{"n", 4}, {"rvalue", true}, {"lvalue", 2}, {"owned", 3}}));
    db.transact([](Draft m) {
        update(m, "n", RefQualified{});
        update(m, "moved", [](std::optional<int64_t>, std::unique_ptr<int> p) { return *p; }, std::make_unique<int>(7));
    });
    CHECK(get(db.deref(), "n") == Value(5));
    CHECK(get(db.deref(), "moved") == Value(7));
}

// finding 15: an empty or nil source does nothing, whatever the destination
static void testEmptySources() {
    Store db = Store::memory();
    db.reset(Map{{"n", 1}, {"empty-vec", Vec{}}, {"empty-map", Map{}}});
    db.transact([&](Draft m) {
        into(m["n"], Vec{});
        into(m["n"], nil);
        into(m["n"], m["empty-vec"]);
        into(m["n"], get(db.deref(), "empty-vec"));
        merge(m["n"], Map{});
        merge(m["n"], nil);
        merge(m["n"], m["empty-map"]);
        merge(m["n"], get(db.deref(), "missing"));
    });
    CHECK(get(db.deref(), "n") == Value(1));
    // but the source's own kind is still checked
    CHECK_THROWS(db.transact([](Draft m) { into(m["n"], Map{}); }), TypeError);
    CHECK_THROWS(db.transact([](Draft m) { merge(m["n"], Vec{}); }), TypeError);
    CHECK_THROWS(db.transact([](Draft m) { into(m["n"], m["n"]); }), TypeError);
    CHECK_THROWS(db.transact([](Draft m) { into(m["n"], Vec{1}); }), TypeError);
}

// finding 18
static void testWriteOrder() {
    Store db = Store::memory();
    db.reset(Map{{"p", Map{{"c", 1}, {"gone", 2}}}});
    db.transact([](Draft m) {
        update_in(m, {"p", "c"}, [&](View v) {
            const int64_t old = v.as<int64_t>();
            assoc(m, "p", Map{{"other", 1}});
            return old + 10;
        });
    });
    CHECK(get(db.deref(), "p") == Value(Map{{"other", 1}, {"c", 11}}));

    db.reset(Map{{"l", List{"a", "b"}}});
    db.transact([](Draft m) { insert_at(m["l"], 0, m["l"][1]); });
    CHECK(get(db.deref(), "l") == Value(List{"b", "a", "b"}));
    CHECK(get(db.deref(), "l").kind() == Kind::List);
}

// finding 19: printing doesn't follow the locale
static void testLocaleIndependence() {
    const char *names[] = {"de_DE.UTF-8", "de_DE", "fr_FR.UTF-8", "de_DE.ISO8859-1"};
    std::optional<std::locale> comma;
    for (const char *name : names) {
        try {
            comma.emplace(name);
            break;
        } catch (const std::runtime_error &) {
        }
    }
    if (!comma) {
        std::cerr << "note: no locale with a comma decimal separator; skipping the locale test\n";
        return;
    }
    const std::locale previous = std::locale::global(*comma);
    const char *cPrevious = std::setlocale(LC_ALL, nullptr);
    const std::string savedC = cPrevious ? cPrevious : "C";
    std::setlocale(LC_ALL, comma->name().c_str());
    char probe[16];
    std::snprintf(probe, sizeof probe, "%.1f", 1.5);
    const bool reproduces = std::string(probe) == "1,5";
    const std::string printed = to_string(Vec{1.5, 0.1, 1234567, 1e300, -2.0, 1234567.5});
    std::ostringstream out;
    out.imbue(*comma);
    out << Value(Vec{2.5, 7654321});
    std::setlocale(LC_ALL, savedC.c_str());
    std::locale::global(previous);
    if (!reproduces) std::cerr << "note: snprintf ignores the locale here\n";
    CHECK(printed == "[1.5 0.1 1234567 1e+300 -2.0 1234567.5]");
    CHECK(out.str() == "[2.5 7654321]");
}

static void testPureEdits() {
    Value initial = Map{{"people", Vec{Map{{"age", 30}}}}, {"extra", List{1, 2}}};
    Value next = update_in(initial, {"people", 0, "age"}, inc);
    CHECK(get_in(initial, {"people", 0, "age"}) == 30);
    CHECK(get_in(next, {"people", 0, "age"}) == 31);
    CHECK(&initial.map().at("extra").list() == &next.map().at("extra").list());
    CHECK(assoc(Value(nil), "k", 7) == Value(Map{{"k", 7}}));
    CHECK(assoc(List{1, 2}, -1, 3) == Value(List{1, 3}));
    CHECK(assoc(SortedMap{}, "a", 1).kind() == Kind::SortedMap);
    CHECK(conj(Vec{1}, 2) == Value(Vec{1, 2}));
    CHECK(conj(Set{"a"}, "a") == Value(Set{"a"}));
    CHECK(dissoc(assoc(initial, "temp", nil), "temp") == initial);
    CHECK_THROWS(assoc(initial, 0, 1), TypeError);
    CHECK_THROWS(assoc(Vec{1}, 2, 1), std::out_of_range);
    CHECK_THROWS(assoc(Vec{1}, -2, 1), std::out_of_range);
    CHECK_THROWS(assoc_in(initial, {"new", 0}, 42), TypeError);
    CHECK_THROWS(dissoc(Value(nil), 0), TypeError);
    CHECK_THROWS(dissoc(Edit(Value(nil)), 0), TypeError);
    CHECK(assoc_in(initial, {}, 7) == 7);

    Store db = Store::memory();
    View old = db.reset(initial);
    auto named = assoc(old, "name", "Florin");
    auto older = update_in(named, {"people", 0, "age"}, [](Value v, int n) { return v.as<int>() + n; }, 3);
    auto edited = assoc_in(dissoc(older, "name"), {"nested", "present"}, nil);
    CHECK(get(named, "name").as<std::string>() == "Florin");
    CHECK(get_in(named, {"people", 0, "age"}).as<int>() == 30);
    CHECK(get_in(edited, {"people", 0, "age"}).as<int>() == 33);
    CHECK(!contains(edited, "name"));
    CHECK(contains(get(edited, "nested"), "present"));
    CHECK(count(edited) == 3);
    CHECK(db.count() == 1);
    CHECK(!contains(old, "name"));
    CHECK_THROWS(assoc_in(edited, {"people", 4}, 1), std::out_of_range);
    CHECK_THROWS(update(named, "name", inc), TypeError);
    CHECK(db.count() == 1);
    Store other = Store::memory();
    CHECK_THROWS(other.reset(edited), UsageError);
    CHECK(other.count() == 0);
    db.reset(42);
    View saved = db.reset(edited);
    CHECK(db.count() == 3);
    CHECK(identical(old["extra"], saved["extra"]));
    CHECK(saved == materialize(edited));
    CHECK(old == initial);
    CHECK(other.reset(materialize(edited)) == saved);
    auto appended = conj(saved["extra"], 3);
    CHECK(get(appended, -1).as<int>() == 3);
    CHECK(count(appended) == 3);
    CHECK(db.reset(assoc(appended, -2, 9)) == Value(List{1, 9, 3}));
    CHECK(db.reset(assoc_in(old, {}, "fresh")) == Value("fresh"));
    CHECK(update(Vec{7}, 0, [](int n) { return n * 2; }) == Value(Vec{14}));
    auto missing = update(old, "count", [](std::optional<int> n) { return n.value_or(0) + 1; });
    CHECK(missing["count"].as<int>() == 1);
    auto readded = assoc(dissoc(old, "extra"), "extra", nil);
    CHECK(count(readded) == 2);
    CHECK(contains(readded, "extra"));
    CHECK(readded["extra"].is_nil());
    CHECK(db.reset(readded) == materialize(readded));
    auto people = conj(conj(old["people"], 2), 3);
    CHECK(count(people) == 3);
    CHECK(db.reset(people) == materialize(people));
    CHECK(db.reset(assoc_in(old, {"people", 1, "age"}, 5))["people"][1]["age"] == Value(5));
    db.transact([](Draft root) {
        CHECK_THROWS(assoc(root.view(), "x", 1), UsageError);
    });
}

static void testEditUpdates() {
    Store db = Store::memory();
    View old = db.reset(Map{{"events", Vec{Map{{"n", 1}}, Vec{2}}},
                            {"lines", List{Map{{"n", 3}}, Vec{4}}}});
    auto events = update(old, "events", conj, 5);
    auto both = update(events, "lines", conj, 6);
    View saved = db.reset(both);
    CHECK(saved["events"][2] == Value(5));
    CHECK(saved["lines"][2] == Value(6));
    CHECK(saved["lines"].kind() == Kind::List);
    for (int i = 0; i < 2; ++i) {
        CHECK(identical(old["events"][i], saved["events"][i]));
        CHECK(identical(old["lines"][i], saved["lines"][i]));
    }

    auto more = update_in(both, {"events"}, [](Edit e, int n) { return conj(e, n); }, 7);
    CHECK(count(more["events"]) == 4);
    CHECK(identical(db.reset(more)["events"][0], old["events"][0]));
    auto generic = update(more, "lines", [](auto lines) {
        static_assert(std::is_same_v<decltype(lines), Value>);
        return lines.list().size();
    });
    CHECK(generic["lines"].as<int>() == 3);
    auto copy = update(generic, "copy", [&](Value) { return old["lines"]; });
    CHECK(identical(db.reset(copy)["copy"], old["lines"]));

    auto missing = [](std::optional<Value> v) { return !v; };
    CHECK(update(old, "x", missing)["x"].as<bool>());
    CHECK(update_in(old, {"x"}, missing)["x"].as<bool>());
    CHECK(get(update(Map{}, "x", missing), "x") == true);
    CHECK(get(update_in(Map{}, {"x"}, missing), "x") == true);

    auto nested = update(old, "events", update_in, Path{0}, assoc, "x", 1);
    auto changed = update_in(nested, {"events"}, update, 0, dissoc, "n");
    auto added = update(changed, "events", assoc_in, Path{0, "y"}, 2);
    CHECK(materialize(added["events"][0]) == Value(Map{{"x", 1}, {"y", 2}}));
    CHECK(identical(db.reset(added)["events"][1], old["events"][1]));
}

static void testEditGrafts() {
    Store db = Store::memory();
    View old = db.reset(Map{{"child", Map{{"items", Vec{1, 2}}}}});
    auto child = assoc(old["child"], "extra", nil);
    auto parent = assoc_in(old, {"child"}, child);
    auto branch = assoc(parent, "copy", old["child"]);
    CHECK(count(branch) == 2);
    CHECK(count(branch["child"]) == 2);
    CHECK(count(assoc_in(old, {}, child)) == 2);
    View saved = db.reset(branch);
    CHECK(contains(saved["child"], "extra"));
    CHECK(identical(saved["child"]["items"], old["child"]["items"]));
    CHECK(identical(saved["copy"], old["child"]));

    Store other = Store::memory();
    auto foreign = assoc(branch, "foreign", other.reset(Vec{3}));
    CHECK_THROWS(db.reset(foreign), UsageError);
    CHECK(db.count() == 2);
    CHECK(identical(db.deref(), saved));

    View source = old["child"];
    for (Value initial : {Value(Vec{}), Value(List{}), Value(nil)}) {
        Edit empty(initial);
        auto fromView = conj(empty, source);
        auto fromEdit = conj(empty, Edit(source));
        for (auto appended : {fromView, fromEdit}) {
            View result = db.reset(appended);
            CHECK(result.kind() == (initial.is_nil() ? Kind::Vec : initial.kind()));
            CHECK(identical(result[0], source));
        }
        View changed = db.reset(conj(empty, child));
        CHECK(contains(changed[0], "extra"));
        CHECK(identical(changed[0]["items"], source["items"]));
    }

    View log = db.reset(Map{{"events", Vec{1}}});
    View updated = db.reset(update(log, "events", conj, source));
    CHECK(identical(updated["events"][1], source));
    auto invalid = conj(updated["events"], other.deref());
    const auto moments = db.count();
    CHECK_THROWS(db.reset(invalid), UsageError);
    CHECK(db.count() == moments);
    CHECK(identical(db.deref(), updated));
}

static void testEditSets() {
    Store db = Store::memory();
    for (Value initial : {Value(Set{"a"}), Value(SortedSet{"a"})}) {
        View old = db.reset(initial);
        auto added = conj(conj(old, "a"), "b");
        auto edited = conj(conj(added, "c"), "b");
        CHECK(count(added) == 2);
        CHECK(!contains(added, "c"));
        CHECK(count(edited) == 3);
        CHECK(!contains(edited, "missing"));
        CHECK(get(edited, "missing").is_nil());
        CHECK_THROWS(conj(edited, 1), TypeError);
        CHECK_THROWS(assoc_in(edited, {"b"}, "x"), TypeError);
        Value value = materialize(edited);
        CHECK(value.kind() == initial.kind());
        CHECK(value == Value(Set{"a", "b", "c"}));
        CHECK(conj(initial, "b") == materialize(added));
        View saved = db.reset(edited);
        CHECK(saved.kind() == initial.kind());
        CHECK(saved == value);
        CHECK(count(saved) == count(edited));
        for (auto member : {"a", "b", "c"}) {
            CHECK(contains(edited, member));
            CHECK(get(edited, member).as<std::string>() == member);
            CHECK(get(saved, member) == Value(member));
        }

        Store other = Store::memory();
        auto local = conj(edited, db.reset("local"));
        auto copied = conj(local, other.reset("foreign"));
        CHECK_THROWS(conj(copied, old), TypeError);
        CHECK_THROWS(conj(copied, edited), TypeError);
        CHECK(db.reset(copied) == Value(Set{"a", "b", "c", "local", "foreign"}));
        // Indexing must also give an owned string, with no link to other.
        CHECK(db.reset(copied["foreign"]) == Value("foreign"));
    }
}

static void testEditChanges() {
    Store db = Store::memory();
    auto check = [&](const Edit &edit, const Value &expected) {
        CHECK(count(edit) == count(expected));
        CHECK(materialize(edit) == expected);
        CHECK(db.reset(edit) == expected);
    };

    Vec items{0};
    Edit vec = db.reset(items);
    for (int i = 1; i <= 2048; ++i) {
        vec = conj(vec, i);
        items.emplace_back(i);
    }
    for (int i = 0; i <= 2048; i += 17) {
        vec = assoc(vec, i, -i - 1);
        items[i] = -i - 1;
    }
    check(vec, items);

    Map entries{{"keep", 1}, {"remove", 2}, {"replace", 3}};
    Edit map = dissoc(db.reset(entries), "remove");
    entries.erase("remove");
    map = assoc(map, "replace", nil);
    entries["replace"] = nil;
    const Edit branch = map;
    const Map original = entries;
    Set members{"base"};
    Edit set = db.reset(members);
    for (int i = 0; i < 1024; ++i) {
        // Mix left and right insertions. The keys are longer than a short string.
        auto key = "a long shared key prefix " + std::to_string((i * 317) % 1024);
        map = assoc(map, key, i);
        entries[key] = i;
        set = conj(set, key);
        members.insert(key);
        if (i % 5 == 0) {
            map = assoc(map, key, -i);
            entries[key] = -i;
            set = conj(set, key);
        }
        if (i % 7 == 0) {
            map = dissoc(map, key);
            entries.erase(key);
            CHECK(!contains(map, key));
            CHECK(map[key].is_nil());
        }
        if (i % 14 == 0) {
            map = assoc(map, key, nil);
            entries[key] = nil;
            CHECK(contains(map, key));
            CHECK(map[key].is_nil());
        }
    }
    map = assoc(map, "replace", 4);
    entries["replace"] = 4;
    CHECK(!contains(branch, "remove"));
    CHECK(contains(branch, "replace"));
    CHECK(branch["replace"].is_nil());
    check(branch, original);
    check(map, entries);
    check(set, members);
}

static void testEditAppendSize() {
    Vec events;
    Set tags;
    for (int i = 0; i < 10000; ++i) {
        events.emplace_back(i);
        tags.insert(std::to_string(i));
    }
    Store db = Store::memory();
    View old = db.reset(Map{{"events", std::move(events)}, {"tags", std::move(tags)}});
    auto bytes = [&] { return db.database().memoryBytes().size(); };
    auto check = [&](const Key &key, const Value &item) {
        db.reset(old);
        size_t before = bytes();
        db.swap(update, key, conj, item);
        const size_t draftBytes = bytes() - before;
        db.reset(old);
        auto branch = update(old, key, conj, item);
        before = bytes();
        View saved = db.reset(branch);
        const size_t editBytes = bytes() - before;
        CHECK(count(saved[key]) == 10001);
        CHECK(editBytes <= 4 * draftBytes);
        CHECK(editBytes < 16384);
    };
    check("events", 10000);
    check("tags", "new");
}

/// Names "i5" are stored as integers, "n" as nil and "s..." as strings, each
/// kind with its own hash.
struct TypedNames : Codec {
    Hash hash(std::string_view name) const override { return sha1("typed:" + std::string(name)); }
    void write(WriteCursor cursor, std::string_view name) const override {
        if (name == "n") {
            cursor.write(Data());
        } else if (name[0] == 'i') {
            cursor.write(Int{std::stoll(std::string(name.substr(1)))});
        } else if (name[0] == 's') {
            cursor.write(Bytes{name.substr(1)});
        } else {
            throw std::invalid_argument("unsupported name");
        }
    }
    std::string read(const ReadCursor &cursor) const override {
        if (cursor.tag() == Tag::None) return "n";
        if (cursor.tag() == Tag::Int) return "i" + std::to_string(cursor.readInt());
        return "s" + cursor.readBytes();
    }
};

static void testCodec() {
    static const TypedNames codec;
    const std::array<char, 4> id{'t', 'y', 'p', '1'};
    Store db = Store::memory({}, id);
    db.use_codec(codec);
    CHECK(db.database().header().hashId == id);

    const Value typed = Map{{"i5", "sfive"},
                            {"s5", true},
                            {"n", false},
                            {"sset", Set{"i1", "s1", "n"}},
                            {"ssorted", SortedMap{{"raw", 1}}},
                            {"smembers", SortedSet{"raw"}},
                            {"slist", List{"sx", 2}}};
    db.reset(typed);
    View m = db.deref();
    CHECK(m.materialize() == typed);
    CHECK(count(m) == 7);
    CHECK(keys(m).size() == 7);
    CHECK(get(m, "i5").as<std::string>() == "sfive");
    CHECK(get(m, "s5").as<bool>());
    CHECK(contains(m, "n") && contains(get(m, "sset"), "n") && contains(get(m, "sset"), "i1"));
    CHECK(!contains(m, "i6") && !contains(get(m, "sset"), "i2"));
    CHECK(get(get(m, "ssorted"), "raw").as<int64_t>() == 1);
    CHECK(contains(get(m, "smembers"), "raw"));

    // what is stored
    const auto low = m.cursor();
    CHECK(low->readPath({path::hashMapGetKey(codec.hash("i5"))})->readInt() == 5);
    CHECK(low->readPath({path::hashMapGetValue(codec.hash("i5"))})->readBytes() == "five");
    CHECK(low->readPath({path::hashMapGetValue(codec.hash("s5"))})->readBytes() == "#t");
    CHECK(!low->readPath({path::hashMapGetKey(sha1("i5"))}));

    db.transact([](Draft d) {
        dissoc(d, "n");
        assoc_in(d, {"snew", "i7"}, "sx");
        conj(d["sset"], "i9");
        disj(d["sset"], "i1");
        into(d["scopy"], Set{});
        conj(d["sset"], "i9");
        merge(d["snew"], d["snew"].view());
    });
    CHECK(get_in(db.deref(), {"snew", "i7"}) == Value("sx"));
    CHECK(get(db.deref(), "sset").materialize() == Value(Set{"i9", "s1", "n"}));
    CHECK(!contains(db.deref(), "n"));

    CHECK(Edit(get(db.deref(), "sset")).conj("i4").materialize() == Value(Set{"i4", "i9", "s1", "n"}));
    CHECK(Edit(db.deref()).assoc_in({"i5"}, "s!").materialize().map().at("i5") == Value("s!"));
    const Edit edit = Edit(db.deref()).assoc_in({"sset2"}, Set{"i3"}).assoc_in({"i8"}, false).dissoc("i5");
    db.reset(edit);
    CHECK(contains(get(db.deref(), "sset2"), "i3") && !get(db.deref(), "i8").as<bool>());
    CHECK(!contains(db.deref(), "i5"));

    // a rejected name aborts the transaction, and other databases are unaffected
    const uint64_t before = db.count();
    CHECK_THROWS(db.transact([](Draft d) {
        assoc(d, "sa", 1);
        assoc(d, "?", 1);
    }),
                 std::invalid_argument);
    CHECK(db.count() == before && !contains(db.deref(), "sa"));
    Store plain = Store::memory({}, id);
    plain.reset(Map{{"i5", true}});
    CHECK(plain.deref().cursor()->readPath({path::hashMapGetKey(sha1("i5"))})->readBytes() == "i5");

    // the codec stays with a moved Store and its Views
    m = db.deref();
    Store moved = std::move(db);
    CHECK(contains(m, "s5") && contains(moved.deref(), "s5"));

    // uncounted collections, wherever they are created
    struct Uncounted : TypedNames {
        bool counted() const override { return false; }
    };
    static const Uncounted uncounted;
    Store loose = Store::memory();
    loose.use_codec(uncounted);
    loose.transact([](Draft d) {
        assoc_in(d, {"sa", "sb"}, Map{{"sc", Set{"i1"}}, {"sd", Map{}}});
        merge(d["se"], Map{{"i1", 1}});
        merge(d["sf"], d["se"].view());
    });
    const View l = loose.deref();
    CHECK(l.cursor()->tag() == Tag::HashMap && count(l) == 3);
    for (const Path &path : {Path{"sa"}, Path{"sa", "sb"}, Path{"sa", "sb", "sd"}, Path{"se"}, Path{"sf"}})
        CHECK(get_in(l, path).cursor()->tag() == Tag::HashMap);
    CHECK(get_in(l, {"sa", "sb", "sc"}).cursor()->tag() == Tag::HashSet);
    CHECK(get(l, "sf").materialize() == Value(Map{{"i1", 1}}));
}

int main() {
    testPureEdits();
    testEditUpdates();
    testEditGrafts();
    testEditSets();
    testEditChanges();
    testEditAppendSize();
    testValueKinds();
    testValueEquality();
    testBraces();
    testValuePrinting();
    testValueConversions();
    testKeysAndPaths();
    testValueReads();
    testStoreBasics();
    testTransact();
    testReads();
    testAssoc();
    testOtherWrites();
    testLists();
    testIncDec();
    testUpdate();
    testDrafts();
    testWriteCursor();
    testSharing();
    testHistory();
    testStoreMove();
    testFiles();
    testInterop();
    testCodec();
    testLarge();
    testGuide();
    testGuideConcepts();
    testHeaderExamples();
    testMovedFromView();
    testValueSelfAssignment();
    testIndexParameters();
    testSourceChecks();
    testExpiryEverywhere();
    testIteratorOwnership();
    testHistoryPinned();
    testCallableDispatch();
    testEmptySources();
    testWriteOrder();
    testLocaleIndependence();
    testThreads();
    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all api tests passed\n";
    return 0;
}
