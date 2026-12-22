// C++17 bindings for xitdb, an embedded immutable database written in Zig.
//
// This header is a thin, header-only layer over the C ABI in xitdb.h. It
// follows the Zig API closely, so xitdb's README applies almost verbatim:
//
//   Zig                               C++
//   DB.Cursor(.read_only)             xitdb::ReadCursor
//   DB.Cursor(.read_write)            xitdb::WriteCursor
//   DB.HashMap(.read_only).init(c)    xitdb::ReadHashMap(c)
//   DB.HashMap(.read_write).init(c)   xitdb::WriteHashMap(c)
//   .{ .uint = 42 }                   xitdb::Uint{42}
//   .{ .bytes = "foo" }               "foo"
//   hashInt("foo")                    xitdb::sha1("foo")
//   try / error unions                exceptions (xitdb::Error)
//   optionals                         std::optional
//
// Cursors and collections are cheap values that refer to a Database, and
// must not outlive it. A Database is not thread safe: to read from several
// threads, open the file once per thread with FileOptions::readOnly.
#ifndef XITDB_HPP
#define XITDB_HPP

#include "xitdb.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace xitdb {

class ReadCursor;
class WriteCursor;

// errors

/// Thrown when xitdb returns an error. what() is the name of the Zig
/// error, such as "UnexpectedTag" or "WriteNotAllowed".
class Error : public std::runtime_error {
public:
    Error(int code, const std::string &name) : std::runtime_error(name), code_(code) {}
    int code() const noexcept { return code_; }

private:
    int code_;
};

namespace detail {

inline void check(xitdb_result result) {
    if (result != XITDB_OK) throw Error(result, xitdb_last_error_name());
}

[[noreturn]] inline void fail(const char *name) { throw Error(-1, name); }

inline const uint8_t *bytePtr(std::string_view view) {
    return reinterpret_cast<const uint8_t *>(view.data());
}

struct CallbackState {
    void *fn;
    void (*invoke)(void *fn, WriteCursor &cursor);
    std::exception_ptr error;
};

} // namespace detail

// values

enum class Tag : uint8_t {
    None = XITDB_TAG_NONE,
    Index = XITDB_TAG_INDEX,
    ArrayList = XITDB_TAG_ARRAY_LIST,
    LinkedArrayList = XITDB_TAG_LINKED_ARRAY_LIST,
    HashMap = XITDB_TAG_HASH_MAP,
    KvPair = XITDB_TAG_KV_PAIR,
    Bytes = XITDB_TAG_BYTES,
    ShortBytes = XITDB_TAG_SHORT_BYTES,
    Uint = XITDB_TAG_UINT,
    Int = XITDB_TAG_INT,
    Float = XITDB_TAG_FLOAT,
    HashSet = XITDB_TAG_HASH_SET,
    CountedHashMap = XITDB_TAG_COUNTED_HASH_MAP,
    CountedHashSet = XITDB_TAG_COUNTED_HASH_SET,
    SortedMap = XITDB_TAG_SORTED_MAP,
    SortedSet = XITDB_TAG_SORTED_SET,
    SortedKvPair = XITDB_TAG_SORTED_KV_PAIR,
};

/// A tagged 64-bit value: either a number stored inline, or the offset of
/// something in the database. Writing a slot makes the destination point
/// at the same data, which is how cloning and undoing work.
struct Slot {
    uint64_t value = 0;
    Tag tag = Tag::None;
    bool full = false;

    Slot() = default;
    explicit Slot(const xitdb_slot &raw) : value(raw.value), tag(static_cast<Tag>(raw.tag)), full(raw.full != 0) {}

    xitdb_slot raw() const { return {value, static_cast<uint8_t>(tag), static_cast<uint8_t>(full)}; }
    bool empty() const { return tag == Tag::None && !full; }

    friend bool operator==(const Slot &a, const Slot &b) { return a.value == b.value && a.tag == b.tag && a.full == b.full; }
    friend bool operator!=(const Slot &a, const Slot &b) { return !(a == b); }
};

/// The key of a hash map or hash set. xitdb never hashes anything itself,
/// so any 160-bit hash can be used. sha1() is provided for convenience.
struct Hash {
    std::array<uint8_t, XITDB_HASH_SIZE> bytes{};

    friend bool operator==(const Hash &a, const Hash &b) { return a.bytes == b.bytes; }
    friend bool operator!=(const Hash &a, const Hash &b) { return !(a == b); }
};

inline Hash sha1(std::string_view data) {
    xitdb_hash raw;
    xitdb_sha1(detail::bytePtr(data), data.size(), &raw);
    Hash hash;
    std::memcpy(hash.bytes.data(), raw.bytes, XITDB_HASH_SIZE);
    return hash;
}

/// Two arbitrary bytes stored with a byte array, telling readers how to
/// interpret it. xitdb itself never looks at them.
using FormatTag = std::array<char, 2>;

struct Uint {
    uint64_t value;
};

struct Int {
    int64_t value;
};

struct Float {
    double value;
};

/// A byte array to write, optionally with a format tag. Does not own the bytes.
struct Bytes {
    std::string_view value;
    std::optional<FormatTag> formatTag = std::nullopt;
};

/// A byte array that was read, along with its format tag if it has one.
struct BytesObject {
    std::string value;
    std::optional<FormatTag> formatTag;
};

/// Anything that can be written to a cursor. Implicitly constructed from
/// the types above, from strings, and from slots. Byte arrays are not
/// copied, so a Data must not outlive the string it was made from.
class Data {
public:
    /// Clears the slot.
    Data() { raw_.kind = XITDB_DATA_NONE; }
    Data(std::nullopt_t) : Data() {}
    Data(const Slot &slot) {
        raw_.kind = XITDB_DATA_SLOT;
        raw_.slot = slot.raw();
    }
    Data(const std::optional<Slot> &slot) : Data() {
        if (slot) *this = Data(*slot);
    }
    Data(Uint v) {
        raw_.kind = XITDB_DATA_UINT;
        raw_.uint_value = v.value;
    }
    Data(Int v) {
        raw_.kind = XITDB_DATA_INT;
        raw_.int_value = v.value;
    }
    Data(Float v) {
        raw_.kind = XITDB_DATA_FLOAT;
        raw_.float_value = v.value;
    }
    Data(const Bytes &bytes) {
        raw_.kind = XITDB_DATA_BYTES;
        raw_.bytes = detail::bytePtr(bytes.value);
        raw_.bytes_len = bytes.value.size();
        if (bytes.formatTag) {
            raw_.has_format_tag = 1;
            std::memcpy(raw_.format_tag, bytes.formatTag->data(), 2);
        }
    }
    Data(std::string_view bytes) : Data(Bytes{bytes}) {}
    Data(const std::string &bytes) : Data(Bytes{bytes}) {}
    Data(const char *bytes) : Data(Bytes{bytes}) {}

    const xitdb_data &raw() const { return raw_; }

private:
    xitdb_data raw_{};
};

// paths

/// The steps that cursors follow through the database. The collection
/// classes below are all written in terms of these; they are only needed
/// directly when calling readPath or writePath.
namespace path {

using Part = xitdb_path_part;

namespace detail {
inline Part part(xitdb_part_kind kind) {
    Part p{};
    p.kind = kind;
    return p;
}
inline Part index(xitdb_part_kind kind, int64_t index) {
    Part p = part(kind);
    p.index = index;
    return p;
}
inline Part hash(xitdb_part_kind kind, const Hash &hash, xitdb_target target) {
    Part p = part(kind);
    p.target = target;
    std::memcpy(p.hash.bytes, hash.bytes.data(), XITDB_HASH_SIZE);
    return p;
}
inline Part key(xitdb_part_kind kind, std::string_view key, xitdb_target target) {
    Part p = part(kind);
    p.target = target;
    p.key = xitdb::detail::bytePtr(key);
    p.key_len = key.size();
    return p;
}
} // namespace detail

inline Part arrayListInit() { return detail::part(XITDB_PART_ARRAY_LIST_INIT); }
inline Part arrayListGet(int64_t index) { return detail::index(XITDB_PART_ARRAY_LIST_GET, index); }
inline Part arrayListAppend() { return detail::part(XITDB_PART_ARRAY_LIST_APPEND); }
inline Part arrayListSlice(uint64_t size) {
    Part p = detail::part(XITDB_PART_ARRAY_LIST_SLICE);
    p.size = size;
    return p;
}

inline Part linkedArrayListInit() { return detail::part(XITDB_PART_LINKED_ARRAY_LIST_INIT); }
inline Part linkedArrayListGet(int64_t index) { return detail::index(XITDB_PART_LINKED_ARRAY_LIST_GET, index); }
inline Part linkedArrayListAppend() { return detail::part(XITDB_PART_LINKED_ARRAY_LIST_APPEND); }
inline Part linkedArrayListSlice(uint64_t offset, uint64_t size) {
    Part p = detail::part(XITDB_PART_LINKED_ARRAY_LIST_SLICE);
    p.offset = offset;
    p.size = size;
    return p;
}
inline Part linkedArrayListConcat(const Slot &list) {
    Part p = detail::part(XITDB_PART_LINKED_ARRAY_LIST_CONCAT);
    p.list = list.raw();
    return p;
}
inline Part linkedArrayListInsert(int64_t index) { return detail::index(XITDB_PART_LINKED_ARRAY_LIST_INSERT, index); }
inline Part linkedArrayListRemove(int64_t index) { return detail::index(XITDB_PART_LINKED_ARRAY_LIST_REMOVE, index); }

inline Part hashMapInit(bool counted = false, bool set = false) {
    Part p = detail::part(XITDB_PART_HASH_MAP_INIT);
    p.counted = counted;
    p.set = set;
    return p;
}
inline Part hashMapGetValue(const Hash &hash) { return detail::hash(XITDB_PART_HASH_MAP_GET, hash, XITDB_TARGET_VALUE); }
inline Part hashMapGetKey(const Hash &hash) { return detail::hash(XITDB_PART_HASH_MAP_GET, hash, XITDB_TARGET_KEY); }
inline Part hashMapGetKvPair(const Hash &hash) { return detail::hash(XITDB_PART_HASH_MAP_GET, hash, XITDB_TARGET_KV_PAIR); }
inline Part hashMapRemove(const Hash &hash) { return detail::hash(XITDB_PART_HASH_MAP_REMOVE, hash, XITDB_TARGET_VALUE); }

inline Part sortedMapInit(bool set = false) {
    Part p = detail::part(XITDB_PART_SORTED_MAP_INIT);
    p.set = set;
    return p;
}
inline Part sortedMapGetValue(std::string_view key) { return detail::key(XITDB_PART_SORTED_MAP_GET, key, XITDB_TARGET_VALUE); }
inline Part sortedMapGetKey(std::string_view key) { return detail::key(XITDB_PART_SORTED_MAP_GET, key, XITDB_TARGET_KEY); }
inline Part sortedMapGetKvPair(std::string_view key) { return detail::key(XITDB_PART_SORTED_MAP_GET, key, XITDB_TARGET_KV_PAIR); }
inline Part sortedMapGetIndex(int64_t index) { return detail::index(XITDB_PART_SORTED_MAP_GET_INDEX, index); }
inline Part sortedMapRemove(std::string_view key) { return detail::key(XITDB_PART_SORTED_MAP_REMOVE, key, XITDB_TARGET_VALUE); }

inline Part write(const Data &data) {
    Part p = detail::part(XITDB_PART_WRITE);
    p.data = data.raw();
    return p;
}

/// Must be the last part of a path. See ArrayList::appendContext.
inline Part ctx(xitdb_callback callback, void *userdata) {
    Part p = detail::part(XITDB_PART_CTX);
    p.callback = callback;
    p.userdata = userdata;
    return p;
}

} // namespace path

// streams and iterators

/// Reads a byte array incrementally, for values too large to hold in memory.
class Reader {
public:
    Reader(Reader &&other) noexcept : reader_(std::exchange(other.reader_, nullptr)) {}
    Reader &operator=(Reader &&other) noexcept {
        std::swap(reader_, other.reader_);
        return *this;
    }
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    ~Reader() { xitdb_reader_close(reader_); }

    /// Reads up to `len` bytes. Returns fewer only at the end of the byte array.
    size_t read(char *buffer, size_t len) {
        size_t n = 0;
        detail::check(xitdb_reader_read(reader_, reinterpret_cast<uint8_t *>(buffer), len, &n));
        return n;
    }
    void seek(uint64_t offset) { detail::check(xitdb_reader_seek(reader_, offset)); }
    uint64_t size() const { return xitdb_reader_size(reader_); }

private:
    friend class ReadCursor;
    explicit Reader(xitdb_reader *reader) : reader_(reader) {}
    xitdb_reader *reader_;
};

/// Walks the items of a collection. Maps and sets yield their entries,
/// which readKeyValuePair() splits into a key and a value. (A sorted set's
/// entries are its keys, so they can also be read directly.)
class Iterator {
public:
    Iterator(Iterator &&other) noexcept : iter_(std::exchange(other.iter_, nullptr)) {}
    Iterator &operator=(Iterator &&other) noexcept {
        std::swap(iter_, other.iter_);
        return *this;
    }
    Iterator(const Iterator &) = delete;
    Iterator &operator=(const Iterator &) = delete;
    ~Iterator() { xitdb_iter_close(iter_); }

    inline std::optional<ReadCursor> next();

    // range-for support: `for (xitdb::ReadCursor item : list.iterator())`
    struct Sentinel {};
    class RangeIterator;
    inline RangeIterator begin();
    Sentinel end() { return {}; }

private:
    friend class ReadCursor;
    explicit Iterator(xitdb_iter *iter) : iter_(iter) {}
    xitdb_iter *iter_;
};

// cursors

struct KeyValuePair;

/// A position in the database, and the slot that was found there.
class ReadCursor {
public:
    explicit ReadCursor(const xitdb_cursor &raw) : raw_(raw) {}

    const xitdb_cursor &raw() const { return raw_; }

    /// The slot the cursor points at. For a root cursor, this is the root
    /// of the latest commit, not of the one the cursor was made from.
    Slot slot() const {
        xitdb_slot raw;
        detail::check(xitdb_cursor_slot(&raw_, &raw));
        return Slot(raw);
    }
    Tag tag() const { return slot().tag; }

    uint64_t readUint() const { return expect(Tag::Uint).value; }

    int64_t readInt() const {
        const uint64_t bits = expect(Tag::Int).value;
        int64_t value;
        std::memcpy(&value, &bits, sizeof value);
        return value;
    }

    double readFloat() const {
        const uint64_t bits = expect(Tag::Float).value;
        double value;
        std::memcpy(&value, &bits, sizeof value);
        return value;
    }

    /// Reads a whole byte array. Throws StreamTooLong if it exceeds `maxSize`.
    std::string readBytes(std::optional<size_t> maxSize = std::nullopt) const { return readBytesObject(maxSize).value; }

    BytesObject readBytesObject(std::optional<size_t> maxSize = std::nullopt) const {
        const auto snapshot = readPath({});
        if (!snapshot) return {};
        const uint64_t size = snapshot->count();
        if (maxSize && size > *maxSize) detail::fail("StreamTooLong");

        BytesObject result;
        result.value.resize(static_cast<size_t>(size));
        size_t len = 0;
        uint8_t formatTag[2] = {0, 0};
        uint8_t hasFormatTag = 0;
        detail::check(xitdb_cursor_read_bytes(&snapshot->raw_, reinterpret_cast<uint8_t *>(result.value.data()),
                                              result.value.size(), &len, &formatTag, &hasFormatTag));
        result.value.resize(len);
        if (hasFormatTag) result.formatTag = FormatTag{static_cast<char>(formatTag[0]), static_cast<char>(formatTag[1])};
        return result;
    }

    inline KeyValuePair readKeyValuePair() const;

    /// The number of items in a collection, or of bytes in a byte array.
    uint64_t count() const {
        uint64_t n = 0;
        detail::check(xitdb_cursor_count(&raw_, &n));
        return n;
    }

    std::optional<ReadCursor> readPath(const path::Part *parts, size_t len) const {
        xitdb_cursor out;
        uint8_t found = 0;
        detail::check(xitdb_cursor_read_path(&raw_, parts, len, &out, &found));
        if (!found) return std::nullopt;
        return ReadCursor(out);
    }
    std::optional<ReadCursor> readPath(std::initializer_list<path::Part> parts) const {
        return readPath(parts.begin(), parts.size());
    }

    std::optional<Slot> readPathSlot(std::initializer_list<path::Part> parts) const {
        auto cursor = readPath(parts);
        if (!cursor || cursor->slot().empty()) return std::nullopt;
        return cursor->slot();
    }

    Reader reader() const {
        xitdb_reader *reader = nullptr;
        detail::check(xitdb_reader_open(&raw_, &reader));
        return Reader(reader);
    }

    Iterator iterator() const {
        xitdb_iter *iter = nullptr;
        detail::check(xitdb_iter_open(&raw_, &iter));
        return Iterator(iter);
    }

    /// For array lists, linked array lists, sorted maps and sorted sets.
    Iterator iteratorFromIndex(int64_t index) const {
        xitdb_iter *iter = nullptr;
        detail::check(xitdb_iter_open_from_index(&raw_, index, &iter));
        return Iterator(iter);
    }

    /// For sorted maps and sorted sets: starts at the first key >= `key`.
    Iterator iteratorFromKey(std::string_view key) const {
        xitdb_iter *iter = nullptr;
        detail::check(xitdb_iter_open_from_key(&raw_, detail::bytePtr(key), key.size(), &iter));
        return Iterator(iter);
    }

    /// For sorted maps and sorted sets: the number of keys less than `key`.
    uint64_t sortedRank(std::string_view key) const {
        uint64_t n = 0;
        detail::check(xitdb_cursor_sorted_rank(&raw_, detail::bytePtr(key), key.size(), &n));
        return n;
    }

protected:
    Slot expect(Tag expected) const {
        const Slot current = slot();
        if (current.tag != expected) detail::fail("UnexpectedTag");
        return current;
    }

    xitdb_cursor raw_;
};

struct KeyValuePair {
    ReadCursor valueCursor;
    ReadCursor keyCursor;
    Hash hash;
};

inline KeyValuePair ReadCursor::readKeyValuePair() const {
    xitdb_cursor key, value;
    xitdb_hash hash;
    detail::check(xitdb_cursor_read_key_value_pair(&raw_, &key, &value, &hash));
    KeyValuePair pair{ReadCursor(value), ReadCursor(key), Hash{}};
    std::memcpy(pair.hash.bytes.data(), hash.bytes, XITDB_HASH_SIZE);
    return pair;
}

inline std::optional<ReadCursor> Iterator::next() {
    xitdb_cursor out;
    uint8_t found = 0;
    detail::check(xitdb_iter_next(iter_, &out, &found));
    if (!found) return std::nullopt;
    return ReadCursor(out);
}

class Iterator::RangeIterator {
public:
    explicit RangeIterator(Iterator *iter) : iter_(iter), current_(iter->next()) {}
    const ReadCursor &operator*() const { return *current_; }
    RangeIterator &operator++() {
        current_ = iter_->next();
        return *this;
    }
    bool operator!=(Sentinel) const { return current_.has_value(); }

private:
    Iterator *iter_;
    std::optional<ReadCursor> current_;
};

inline Iterator::RangeIterator Iterator::begin() { return RangeIterator(this); }

class Writer;

class WriteCursor : public ReadCursor {
public:
    explicit WriteCursor(const xitdb_cursor &raw) : ReadCursor(raw) {}

    ReadCursor readOnly() const {
        xitdb_cursor raw = raw_;
        raw.writable = 0;
        raw.transaction_id = 0;
        return ReadCursor(raw);
    }

    /// Follows the path, creating whatever is missing along the way.
    WriteCursor writePath(const path::Part *parts, size_t len) const {
        xitdb_cursor out;
        detail::check(xitdb_cursor_write_path(&raw_, parts, len, &out));
        return WriteCursor(out);
    }
    WriteCursor writePath(std::initializer_list<path::Part> parts) const {
        return writePath(parts.begin(), parts.size());
    }

    void write(const Data &data) { *this = writePath({path::write(data)}); }

    void writeIfEmpty(const Data &data) {
        if (slot().empty()) write(data);
    }

    /// Writes a byte array incrementally. The cursor must outlive the
    /// writer, which updates it when finished.
    inline Writer writer();

    /// Makes writes through this cursor, and through cursors (and
    /// collections) made from it afterward, copy everything written so far
    /// in this transaction instead of changing it in place. Call it after
    /// writing a clone's slot, so that changing the clone doesn't change
    /// the original. Other cursors keep writing in place; Database::freeze
    /// affects them all.
    void freeze() { detail::check(xitdb_cursor_freeze(&raw_)); }

private:
    friend class Writer;
};

/// Call finish() before the transaction returns. An unfinished writer aborts the commit.
class Writer {
public:
    Writer(Writer &&other) noexcept : writer_(std::exchange(other.writer_, nullptr)), parent_(other.parent_) {}
    Writer &operator=(Writer &&other) noexcept {
        std::swap(writer_, other.writer_);
        std::swap(parent_, other.parent_);
        return *this;
    }
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;
    ~Writer() { xitdb_writer_close(writer_); }

    void write(std::string_view bytes) {
        detail::check(xitdb_writer_write(writer_, detail::bytePtr(bytes), bytes.size()));
    }
    void seek(uint64_t offset) { detail::check(xitdb_writer_seek(writer_, offset)); }

    void finish(std::optional<FormatTag> formatTag = std::nullopt) {
        uint8_t tag[2] = {0, 0};
        if (formatTag) std::memcpy(tag, formatTag->data(), 2);
        xitdb_cursor updated;
        detail::check(xitdb_writer_finish(writer_, formatTag ? &tag : nullptr, &updated));
        parent_->raw_ = updated;
    }

private:
    friend class WriteCursor;
    Writer(xitdb_writer *writer, WriteCursor *parent) : writer_(writer), parent_(parent) {}
    xitdb_writer *writer_;
    WriteCursor *parent_;
};

inline Writer WriteCursor::writer() {
    xitdb_writer *writer = nullptr;
    detail::check(xitdb_writer_open(&raw_, &writer));
    return Writer(writer, this);
}

// the callback runs underneath Zig code, which an exception must not
// unwind through. it is caught here and rethrown by the caller instead.
extern "C" inline int xitdbcpp_run_callback(xitdb_cursor *raw, void *userdata) noexcept {
    auto *state = static_cast<detail::CallbackState *>(userdata);
    try {
        WriteCursor cursor(*raw);
        state->invoke(state->fn, cursor);
        *raw = cursor.raw();
        return 0;
    } catch (...) {
        state->error = std::current_exception();
        return 1;
    }
}

namespace detail {

/// Carries a C++ callable, and any exception it throws, across the C ABI.
template <class Fn>
struct StreamState {
    Fn *fn;
    std::exception_ptr error;
};

} // namespace detail

// sinks and sources for replication, which also carry exceptions across Zig
template <class Fn>
int xitdbcpp_run_sink(const uint8_t *bytes, size_t len, void *userdata) noexcept {
    auto *state = static_cast<detail::StreamState<Fn> *>(userdata);
    try {
        (*state->fn)(std::string_view(reinterpret_cast<const char *>(bytes), len));
        return 0;
    } catch (...) {
        state->error = std::current_exception();
        return 1;
    }
}

template <class Fn>
int xitdbcpp_run_source(uint8_t *buffer, size_t capacity, size_t *outLen, void *userdata) noexcept {
    auto *state = static_cast<detail::StreamState<Fn> *>(userdata);
    try {
        *outLen = (*state->fn)(reinterpret_cast<char *>(buffer), capacity);
        return 0;
    } catch (...) {
        state->error = std::current_exception();
        return 1;
    }
}

// collections

namespace detail {

/// Follows `parts` and then calls `fn(WriteCursor &)` with a cursor to
/// where they lead, before the write completes. An exception thrown by
/// `fn` aborts the write and is rethrown from here.
template <class Fn>
void writePathContext(const WriteCursor &cursor, std::initializer_list<path::Part> parts, Fn &&fn) {
    using FnT = std::remove_reference_t<Fn>;
    CallbackState state{
        const_cast<void *>(static_cast<const void *>(&fn)),
        [](void *f, WriteCursor &c) { (*static_cast<FnT *>(f))(c); },
        nullptr,
    };
    std::array<path::Part, XITDB_MAX_PATH_PARTS> all{};
    if (parts.size() >= all.size()) fail("PathTooLong");
    size_t len = 0;
    for (const path::Part &part : parts) all[len++] = part;
    all[len++] = path::ctx(xitdbcpp_run_callback, &state);
    try {
        cursor.writePath(all.data(), len);
    } catch (const Error &) {
        if (state.error) std::rethrow_exception(state.error);
        throw;
    }
}

/// Writes a hash map key if its slot is empty, since the key at a given
/// hash should never change. The lookup and the write are one path, so
/// they are one transaction even when the map is the root.
inline void writeKeyIfEmpty(const WriteCursor &map, const Hash &hash, const Data &data) {
    const auto keyPath = path::hashMapGetKey(hash);
    if (xitdb_cursor_is_idle_root(&map.raw()) && map.readPath({keyPath})) return;
    writePathContext(map, {keyPath}, [&](WriteCursor &key) { key.writeIfEmpty(data); });
}

/// What every collection has in common: a cursor pointing at it.
template <class CursorT>
class Collection {
public:
    const CursorT &cursor() const { return cursor_; }
    Slot slot() const { return cursor_.slot(); }
    Iterator iterator() const { return cursor_.iterator(); }

protected:
    explicit Collection(const CursorT &cursor) : cursor_(cursor) {}

    /// Read-only collections may point at nothing, in which case they are empty.
    static const ReadCursor &expectTag(const ReadCursor &cursor, std::initializer_list<Tag> tags) {
        if (cursor.tag() == Tag::None) return cursor;
        for (Tag tag : tags) {
            if (cursor.tag() == tag) return cursor;
        }
        fail("UnexpectedTag");
    }

    CursorT cursor_;
};

} // namespace detail

namespace detail {

template <class CursorT>
class HashMapView : public Collection<CursorT> {
protected:
    using Collection<CursorT>::Collection;
    using Collection<CursorT>::cursor_;

public:
    std::optional<ReadCursor> getCursor(const Hash &hash) const { return cursor_.readPath({path::hashMapGetValue(hash)}); }
    std::optional<Slot> getSlot(const Hash &hash) const { return cursor_.readPathSlot({path::hashMapGetValue(hash)}); }
    std::optional<ReadCursor> getKeyCursor(const Hash &hash) const { return cursor_.readPath({path::hashMapGetKey(hash)}); }
    std::optional<Slot> getKeySlot(const Hash &hash) const { return cursor_.readPathSlot({path::hashMapGetKey(hash)}); }
    std::optional<KeyValuePair> getKeyValuePair(const Hash &hash) const {
        auto cursor = cursor_.readPath({path::hashMapGetKvPair(hash)});
        if (!cursor) return std::nullopt;
        return cursor->readKeyValuePair();
    }
};

} // namespace detail

class ReadHashMap : public detail::HashMapView<ReadCursor> {
public:
    explicit ReadHashMap(const ReadCursor &cursor) : HashMapView(expectTag(cursor, {Tag::HashMap, Tag::HashSet})) {}

protected:
    struct Unchecked {};
    ReadHashMap(const ReadCursor &cursor, Unchecked) : HashMapView(cursor) {}
};

class WriteHashMap : public detail::HashMapView<WriteCursor> {
public:
    explicit WriteHashMap(const WriteCursor &cursor) : WriteHashMap(cursor, path::hashMapInit(false, false)) {}

    ReadHashMap readOnly() const { return ReadHashMap(cursor_.readOnly()); }

    void put(const Hash &hash, const Data &data) const { cursor_.writePath({path::hashMapGetValue(hash), path::write(data)}); }
    WriteCursor putCursor(const Hash &hash) const { return cursor_.writePath({path::hashMapGetValue(hash)}); }

    /// Stores the key itself, so that it can be recovered when iterating.
    /// Keys are only written once, since a hash always has the same key.
    void putKey(const Hash &hash, const Data &data) const { detail::writeKeyIfEmpty(cursor_, hash, data); }
    WriteCursor putKeyCursor(const Hash &hash) const { return cursor_.writePath({path::hashMapGetKey(hash)}); }

    /// Returns false if the key wasn't there.
    bool remove(const Hash &hash) const {
        try {
            cursor_.writePath({path::hashMapRemove(hash)});
        } catch (const Error &err) {
            if (std::string_view(err.what()) == "KeyNotFound") return false;
            throw;
        }
        return true;
    }

protected:
    WriteHashMap(const WriteCursor &cursor, const path::Part &init) : HashMapView(cursor.writePath({init})) {}
};

class ReadCountedHashMap : public ReadHashMap {
public:
    explicit ReadCountedHashMap(const ReadCursor &cursor)
        : ReadHashMap(expectTag(cursor, {Tag::CountedHashMap, Tag::CountedHashSet}), Unchecked{}) {}

    uint64_t count() const { return cursor_.count(); }
};

class WriteCountedHashMap : public WriteHashMap {
public:
    explicit WriteCountedHashMap(const WriteCursor &cursor) : WriteHashMap(cursor, path::hashMapInit(true, false)) {}

    ReadCountedHashMap readOnly() const { return ReadCountedHashMap(cursor_.readOnly()); }
    uint64_t count() const { return cursor_.count(); }
};

namespace detail {

template <class CursorT>
class HashSetView : public Collection<CursorT> {
protected:
    using Collection<CursorT>::Collection;
    using Collection<CursorT>::cursor_;

public:
    std::optional<ReadCursor> getCursor(const Hash &hash) const { return cursor_.readPath({path::hashMapGetKey(hash)}); }
    std::optional<Slot> getSlot(const Hash &hash) const { return cursor_.readPathSlot({path::hashMapGetKey(hash)}); }
    bool contains(const Hash &hash) const { return getCursor(hash).has_value(); }
};

} // namespace detail

class ReadHashSet : public detail::HashSetView<ReadCursor> {
public:
    explicit ReadHashSet(const ReadCursor &cursor) : HashSetView(expectTag(cursor, {Tag::HashMap, Tag::HashSet})) {}

protected:
    struct Unchecked {};
    ReadHashSet(const ReadCursor &cursor, Unchecked) : HashSetView(cursor) {}
};

class WriteHashSet : public detail::HashSetView<WriteCursor> {
public:
    explicit WriteHashSet(const WriteCursor &cursor) : WriteHashSet(cursor, path::hashMapInit(false, true)) {}

    ReadHashSet readOnly() const { return ReadHashSet(cursor_.readOnly()); }

    void put(const Hash &hash, const Data &data) const { detail::writeKeyIfEmpty(cursor_, hash, data); }
    WriteCursor putCursor(const Hash &hash) const { return cursor_.writePath({path::hashMapGetKey(hash)}); }

    /// Returns false if the key wasn't there.
    bool remove(const Hash &hash) const {
        try {
            cursor_.writePath({path::hashMapRemove(hash)});
        } catch (const Error &err) {
            if (std::string_view(err.what()) == "KeyNotFound") return false;
            throw;
        }
        return true;
    }

protected:
    WriteHashSet(const WriteCursor &cursor, const path::Part &init) : HashSetView(cursor.writePath({init})) {}
};

class ReadCountedHashSet : public ReadHashSet {
public:
    explicit ReadCountedHashSet(const ReadCursor &cursor)
        : ReadHashSet(expectTag(cursor, {Tag::CountedHashMap, Tag::CountedHashSet}), Unchecked{}) {}

    uint64_t count() const { return cursor_.count(); }
};

class WriteCountedHashSet : public WriteHashSet {
public:
    explicit WriteCountedHashSet(const WriteCursor &cursor) : WriteHashSet(cursor, path::hashMapInit(true, true)) {}

    ReadCountedHashSet readOnly() const { return ReadCountedHashSet(cursor_.readOnly()); }
    uint64_t count() const { return cursor_.count(); }
};

/// A map whose keys are byte arrays kept in lexicographic order.
class ReadSortedMap : public detail::Collection<ReadCursor> {
public:
    explicit ReadSortedMap(const ReadCursor &cursor) : Collection(expectTag(cursor, {Tag::SortedMap, Tag::SortedSet})) {}

    uint64_t count() const { return cursor_.count(); }

    /// Starts at the first key >= `startKey`.
    Iterator iteratorFrom(std::string_view startKey) const { return cursor_.iteratorFromKey(startKey); }
    Iterator iteratorFromIndex(int64_t startIndex) const { return cursor_.iteratorFromIndex(startIndex); }

    std::optional<ReadCursor> getCursor(std::string_view key) const { return cursor_.readPath({path::sortedMapGetValue(key)}); }
    std::optional<Slot> getSlot(std::string_view key) const { return cursor_.readPathSlot({path::sortedMapGetValue(key)}); }
    std::optional<KeyValuePair> getKeyValuePair(std::string_view key) const {
        auto cursor = cursor_.readPath({path::sortedMapGetKvPair(key)});
        if (!cursor) return std::nullopt;
        return cursor->readKeyValuePair();
    }

    /// The entry at the given rank. Negative indexes count from the end.
    std::optional<KeyValuePair> getIndexKeyValuePair(int64_t index) const {
        auto cursor = cursor_.readPath({path::sortedMapGetIndex(index)});
        if (!cursor) return std::nullopt;
        return cursor->readKeyValuePair();
    }

    /// The number of keys less than `key` (the inverse of getIndexKeyValuePair).
    uint64_t rank(std::string_view key) const { return cursor_.sortedRank(key); }
};

class WriteSortedMap : public detail::Collection<WriteCursor> {
public:
    explicit WriteSortedMap(const WriteCursor &cursor) : Collection(cursor.writePath({path::sortedMapInit(false)})) {}

    ReadSortedMap readOnly() const { return ReadSortedMap(cursor_.readOnly()); }

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(std::string_view startKey) const { return cursor_.iteratorFromKey(startKey); }
    Iterator iteratorFromIndex(int64_t startIndex) const { return cursor_.iteratorFromIndex(startIndex); }
    std::optional<ReadCursor> getCursor(std::string_view key) const { return readOnly().getCursor(key); }
    std::optional<Slot> getSlot(std::string_view key) const { return readOnly().getSlot(key); }
    std::optional<KeyValuePair> getKeyValuePair(std::string_view key) const { return readOnly().getKeyValuePair(key); }
    std::optional<KeyValuePair> getIndexKeyValuePair(int64_t index) const { return readOnly().getIndexKeyValuePair(index); }
    uint64_t rank(std::string_view key) const { return cursor_.sortedRank(key); }

    void put(std::string_view key, const Data &data) const { cursor_.writePath({path::sortedMapGetValue(key), path::write(data)}); }
    WriteCursor putCursor(std::string_view key) const { return cursor_.writePath({path::sortedMapGetValue(key)}); }

    /// Returns false if the key wasn't there.
    bool remove(std::string_view key) const {
        try {
            cursor_.writePath({path::sortedMapRemove(key)});
        } catch (const Error &err) {
            if (std::string_view(err.what()) == "KeyNotFound") return false;
            throw;
        }
        return true;
    }
};

class ReadSortedSet : public detail::Collection<ReadCursor> {
public:
    explicit ReadSortedSet(const ReadCursor &cursor) : Collection(expectTag(cursor, {Tag::SortedMap, Tag::SortedSet})) {}

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(std::string_view startKey) const { return cursor_.iteratorFromKey(startKey); }
    Iterator iteratorFromIndex(int64_t startIndex) const { return cursor_.iteratorFromIndex(startIndex); }
    bool contains(std::string_view key) const { return cursor_.readPath({path::sortedMapGetKey(key)}).has_value(); }
    std::optional<KeyValuePair> getIndexKeyValuePair(int64_t index) const {
        auto cursor = cursor_.readPath({path::sortedMapGetIndex(index)});
        if (!cursor) return std::nullopt;
        return cursor->readKeyValuePair();
    }
    uint64_t rank(std::string_view key) const { return cursor_.sortedRank(key); }
};

class WriteSortedSet : public detail::Collection<WriteCursor> {
public:
    explicit WriteSortedSet(const WriteCursor &cursor) : Collection(cursor.writePath({path::sortedMapInit(true)})) {}

    ReadSortedSet readOnly() const { return ReadSortedSet(cursor_.readOnly()); }

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(std::string_view startKey) const { return cursor_.iteratorFromKey(startKey); }
    Iterator iteratorFromIndex(int64_t startIndex) const { return cursor_.iteratorFromIndex(startIndex); }
    bool contains(std::string_view key) const { return readOnly().contains(key); }
    std::optional<KeyValuePair> getIndexKeyValuePair(int64_t index) const { return readOnly().getIndexKeyValuePair(index); }
    uint64_t rank(std::string_view key) const { return cursor_.sortedRank(key); }

    void put(std::string_view key) const {
        const auto keyPath = path::sortedMapGetKey(key);
        if (xitdb_cursor_is_idle_root(&cursor_.raw()) && cursor_.readPath({keyPath})) return;
        cursor_.writePath({keyPath});
    }

    /// Returns false if the key wasn't there.
    bool remove(std::string_view key) const {
        try {
            cursor_.writePath({path::sortedMapRemove(key)});
        } catch (const Error &err) {
            if (std::string_view(err.what()) == "KeyNotFound") return false;
            throw;
        }
        return true;
    }
};

/// A growable array. Negative indexes count from the end.
class ReadArrayList : public detail::Collection<ReadCursor> {
public:
    explicit ReadArrayList(const ReadCursor &cursor) : Collection(expectTag(cursor, {Tag::ArrayList})) {}

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(int64_t index) const { return cursor_.iteratorFromIndex(index); }
    std::optional<ReadCursor> getCursor(int64_t index) const { return cursor_.readPath({path::arrayListGet(index)}); }
    std::optional<Slot> getSlot(int64_t index) const { return cursor_.readPathSlot({path::arrayListGet(index)}); }
};

class WriteArrayList : public detail::Collection<WriteCursor> {
public:
    explicit WriteArrayList(const WriteCursor &cursor) : Collection(cursor.writePath({path::arrayListInit()})) {}

    ReadArrayList readOnly() const { return ReadArrayList(cursor_.readOnly()); }

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(int64_t index) const { return cursor_.iteratorFromIndex(index); }
    std::optional<ReadCursor> getCursor(int64_t index) const { return readOnly().getCursor(index); }
    std::optional<Slot> getSlot(int64_t index) const { return readOnly().getSlot(index); }

    void put(int64_t index, const Data &data) const { cursor_.writePath({path::arrayListGet(index), path::write(data)}); }
    WriteCursor putCursor(int64_t index) const { return cursor_.writePath({path::arrayListGet(index)}); }
    void append(const Data &data) const { cursor_.writePath({path::arrayListAppend(), path::write(data)}); }
    WriteCursor appendCursor() const { return cursor_.writePath({path::arrayListAppend()}); }

    /// Appends `data`, then calls `fn(WriteCursor &)` with a cursor to the
    /// new item before the append completes. On the top-level list, this
    /// is a transaction: `data` is normally the slot of the last moment,
    /// and `fn` turns it into the next one. If `fn` throws, nothing is
    /// committed and the exception is rethrown from here.
    template <class Fn>
    void appendContext(const Data &data, Fn &&fn) const {
        detail::writePathContext(cursor_, {path::arrayListAppend(), path::write(data)}, std::forward<Fn>(fn));
    }

    /// Keeps only the first `size` items.
    void slice(uint64_t size) const { cursor_.writePath({path::arrayListSlice(size)}); }
};

/// Like an array list, but can also be efficiently sliced, concatenated,
/// and inserted into.
class ReadLinkedArrayList : public detail::Collection<ReadCursor> {
public:
    explicit ReadLinkedArrayList(const ReadCursor &cursor) : Collection(expectTag(cursor, {Tag::LinkedArrayList})) {}

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(int64_t index) const { return cursor_.iteratorFromIndex(index); }
    std::optional<ReadCursor> getCursor(int64_t index) const { return cursor_.readPath({path::linkedArrayListGet(index)}); }
    std::optional<Slot> getSlot(int64_t index) const { return cursor_.readPathSlot({path::linkedArrayListGet(index)}); }
};

class WriteLinkedArrayList : public detail::Collection<WriteCursor> {
public:
    explicit WriteLinkedArrayList(const WriteCursor &cursor) : Collection(cursor.writePath({path::linkedArrayListInit()})) {}

    ReadLinkedArrayList readOnly() const { return ReadLinkedArrayList(cursor_.readOnly()); }

    uint64_t count() const { return cursor_.count(); }
    Iterator iteratorFrom(int64_t index) const { return cursor_.iteratorFromIndex(index); }
    std::optional<ReadCursor> getCursor(int64_t index) const { return readOnly().getCursor(index); }
    std::optional<Slot> getSlot(int64_t index) const { return readOnly().getSlot(index); }

    void put(int64_t index, const Data &data) const { cursor_.writePath({path::linkedArrayListGet(index), path::write(data)}); }
    WriteCursor putCursor(int64_t index) const { return cursor_.writePath({path::linkedArrayListGet(index)}); }
    void append(const Data &data) const { cursor_.writePath({path::linkedArrayListAppend(), path::write(data)}); }
    WriteCursor appendCursor() const { return cursor_.writePath({path::linkedArrayListAppend()}); }

    /// Like WriteArrayList::appendContext.
    template <class Fn>
    void appendContext(const Data &data, Fn &&fn) const {
        detail::writePathContext(cursor_, {path::linkedArrayListAppend(), path::write(data)}, std::forward<Fn>(fn));
    }

    void slice(uint64_t offset, uint64_t size) const { cursor_.writePath({path::linkedArrayListSlice(offset, size)}); }
    void concat(const Slot &list) const { cursor_.writePath({path::linkedArrayListConcat(list)}); }
    void insert(int64_t index, const Data &data) const { cursor_.writePath({path::linkedArrayListInsert(index), path::write(data)}); }
    WriteCursor insertCursor(int64_t index) const { return cursor_.writePath({path::linkedArrayListInsert(index)}); }
    void remove(int64_t index) const { cursor_.writePath({path::linkedArrayListRemove(index)}); }
};

// database

enum class Lock : uint8_t {
    None = XITDB_LOCK_NONE,
    Shared = XITDB_LOCK_SHARED,
    Exclusive = XITDB_LOCK_EXCLUSIVE,
};

struct FileOptions {
    /// Open an existing database without the ability to write to it.
    bool readOnly = false;
    /// Discard the file's existing contents.
    bool truncate = false;
    /// Buffer writes in memory. Highly recommended.
    bool buffered = true;
    /// fsync when a transaction completes.
    bool fsync = true;
    /// An advisory lock held while the database is open. Writes must come
    /// from one place at a time, so the default is an exclusive lock when
    /// writing. Reads never need a lock, so the default is none when
    /// readOnly is set.
    std::optional<Lock> lock = std::nullopt;
    /// Throw WouldBlock instead of waiting for the lock.
    bool lockNonblocking = false;
    /// Names the hash algorithm in the header of a new database.
    std::array<char, 4> hashId = {'s', 'h', 'a', '1'};
    /// The write buffer is flushed when it would grow beyond this. 0 = default.
    uint64_t bufferMaxSize = 0;

    xitdb_file_options raw() const {
        xitdb_file_options raw{};
        raw.read_only = readOnly;
        raw.truncate = truncate;
        raw.buffered = buffered;
        raw.fsync = fsync;
        raw.lock = static_cast<uint8_t>(lock.value_or(readOnly ? Lock::None : Lock::Exclusive));
        raw.lock_nonblocking = lockNonblocking;
        std::memcpy(raw.hash_id, hashId.data(), 4);
        raw.buffer_max_size = bufferMaxSize;
        return raw;
    }
};

/// What a replica tells its source, so the source knows which bytes to
/// send. See Database::replicaState.
struct ReplicaState {
    uint64_t committedSize = 0;
    /// Of the commit that ends the committed bytes.
    uint64_t checksum = 0;

    friend bool operator==(const ReplicaState &a, const ReplicaState &b) {
        return a.committedSize == b.committedSize && a.checksum == b.checksum;
    }
    friend bool operator!=(const ReplicaState &a, const ReplicaState &b) { return !(a == b); }
};

/// The database header. The type of the top-level data is
/// `rootCursor().tag()`.
struct Header {
    /// Random, chosen when the database is created. Replication uses it to
    /// tell databases apart.
    uint64_t fileId;
    std::array<char, 4> hashId;
    uint16_t hashSize;
    /// The file format version.
    uint16_t version;
};

class Database {
public:
    /// Opens a database file, creating it if it doesn't exist.
    static Database openFile(const std::string &path, const FileOptions &opts = {}) {
        const xitdb_file_options raw = opts.raw();
        xitdb_db *db = nullptr;
        detail::check(xitdb_open_file(path.c_str(), &raw, &db));
        return Database(db);
    }

    /// Creates an in-memory database, optionally starting with the
    /// contents of an existing one (see memoryBytes). The bytes are copied.
    /// `hashId` names the hash algorithm in the header of a new one.
    static Database openMemory(std::string_view bytes = {}, const std::array<char, 4> &hashId = {'s', 'h', 'a', '1'}) {
        char id[4];
        std::memcpy(id, hashId.data(), 4);
        xitdb_db *db = nullptr;
        detail::check(xitdb_open_memory(detail::bytePtr(bytes), bytes.size(), &id, &db));
        return Database(db);
    }

    Database(Database &&other) noexcept : db_(std::exchange(other.db_, nullptr)) {}
    Database &operator=(Database &&other) noexcept {
        std::swap(db_, other.db_);
        return *this;
    }
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;
    ~Database() { xitdb_close(db_); }

    /// To get the benefits of immutability, make the top-level data an
    /// array list, and store each copy of the database as an item in it.
    WriteCursor rootCursor() {
        xitdb_cursor raw;
        xitdb_root_cursor(db_, &raw);
        return WriteCursor(raw);
    }

    /// Calls `fn(WriteCursor &)` with a cursor to the root, in a single
    /// transaction. Use it to group writes to a root that isn't a history
    /// list, such as a hash map, where each write would otherwise be a
    /// transaction of its own. If `fn` throws, nothing is committed and the
    /// exception is rethrown from here. (For a history list, use
    /// WriteArrayList::appendContext.)
    template <class Fn>
    void runContext(Fn &&fn) {
        detail::writePathContext(rootCursor(), {}, std::forward<Fn>(fn));
    }

    /// Makes everything written so far in this transaction immutable, so
    /// that it can be cloned without the clone's changes affecting it.
    /// Finish writers first, and make collections and nested write cursors
    /// again from the moment's cursor before writing through them. See also
    /// WriteCursor::freeze, which only affects one cursor.
    void freeze() { detail::check(xitdb_freeze(db_)); }

    /// Rebuilds the database into a new file holding only the data that is
    /// reachable from the latest moment. `path` must be a different file.
    Database compact(const std::string &path) {
        xitdb_db *db = nullptr;
        detail::check(xitdb_compact(db_, path.c_str(), nullptr, &db));
        return Database(db);
    }

    Header header() const {
        xitdb_header_info raw;
        xitdb_header(db_, &raw);
        Header header{raw.file_id, {}, raw.hash_size, raw.version};
        std::memcpy(header.hashId.data(), raw.hash_id, 4);
        return header;
    }

    // Replication. Committed bytes never change except for a small header,
    // so a copy of a database (a "replica") is kept up to date by sending
    // it the bytes it doesn't have yet:
    //
    //   ReplicaState state = replica.replicaState();
    //   uint64_t start = source.replicationStart(state);
    //   uint64_t end = source.committedSize();
    //   replica.applyReplicated(start, source.readCommitted(start, end));
    //
    // Over a network, the replica sends its state, and the source replies
    // with `start`, the length, and the bytes, which the overloads taking
    // callbacks can stream. Only change a replica this way, or the next
    // sync replaces it.

    ReplicaState replicaState() const {
        xitdb_replica_state_info raw;
        detail::check(xitdb_replica_state(db_, &raw));
        return {raw.committed_size, raw.checksum};
    }

    /// Where to start sending bytes to a replica in `state`: its committed
    /// size, or 0 if it must be replaced by a full copy (because it is a
    /// copy of another database, or has diverged from this one).
    uint64_t replicationStart(const ReplicaState &state) const {
        const xitdb_replica_state_info raw{state.committedSize, state.checksum};
        uint64_t start = 0;
        detail::check(xitdb_replication_start(db_, &raw, &start));
        return start;
    }

    /// The number of bytes that belong to committed transactions.
    uint64_t committedSize() const {
        uint64_t size = 0;
        detail::check(xitdb_committed_size(db_, &size));
        return size;
    }

    /// Calls `sink(std::string_view)` with the committed bytes from `start`
    /// up to `end`, in order, in chunks of any size.
    template <class Sink>
    void readCommitted(uint64_t start, uint64_t end, Sink &&sink) const {
        using SinkT = std::remove_reference_t<Sink>;
        detail::StreamState<SinkT> state{&sink, nullptr};
        try {
            detail::check(xitdb_read_committed(db_, start, end, xitdbcpp_run_sink<SinkT>, &state));
        } catch (const Error &) {
            if (state.error) std::rethrow_exception(state.error);
            throw;
        }
    }

    std::string readCommitted(uint64_t start, uint64_t end) const {
        std::string bytes;
        readCommitted(start, end, [&](std::string_view chunk) { bytes.append(chunk); });
        return bytes;
    }

    /// Commits `len` bytes that came from readCommitted, starting at
    /// `start`. `source(char *buffer, size_t capacity)` copies up to
    /// `capacity` of them into `buffer` and returns how many, or 0 if they
    /// ran out; it is never asked for more than `len` in total. If this
    /// fails part way, the replica stays at its last commit (unless `start`
    /// is 0: then it stays empty until a sync succeeds).
    template <class Source>
    void applyReplicated(uint64_t start, uint64_t len, Source &&source) {
        using SourceT = std::remove_reference_t<Source>;
        detail::StreamState<SourceT> state{&source, nullptr};
        try {
            detail::check(xitdb_apply_replicated(db_, start, len, xitdbcpp_run_source<SourceT>, &state));
        } catch (const Error &) {
            if (state.error) std::rethrow_exception(state.error);
            throw;
        }
    }

    void applyReplicated(uint64_t start, std::string_view bytes) {
        size_t offset = 0;
        applyReplicated(start, bytes.size(), [&](char *buffer, size_t capacity) {
            const size_t n = std::min(capacity, bytes.size() - offset);
            std::memcpy(buffer, bytes.data() + offset, n);
            offset += n;
            return n;
        });
    }

    /// The contents of an in-memory database. Invalidated by the next write.
    std::string_view memoryBytes() const {
        const uint8_t *ptr = nullptr;
        size_t len = 0;
        detail::check(xitdb_memory_bytes(db_, &ptr, &len));
        return {reinterpret_cast<const char *>(ptr), len};
    }

    xitdb_db *raw() const { return db_; }

private:
    explicit Database(xitdb_db *db) : db_(db) {}
    xitdb_db *db_;
};

} // namespace xitdb

#endif // XITDB_HPP
