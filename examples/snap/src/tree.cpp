#include "tree.hpp"

#include "fields.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <memory>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace fs = std::filesystem;

namespace snap {

namespace {

using OptionalCursor = std::optional<xitdb::ReadCursor>;

int64_t toMillis(fs::file_time_type time) {
    using namespace std::chrono;
    return floor<milliseconds>(file_clock::to_sys(time)).time_since_epoch().count();
}

// reading a file or listing a directory can fail, for example when the
// user isn't allowed to. these functions report that through `ec` rather
// than by throwing, so that the scan can leave the path out and go on.

std::error_code lastError() {
    const int error = errno;
    return {error != 0 ? error : EIO, std::generic_category()};
}

/// A buffer that isn't zeroed first. A std::vector<char> would be, which in
/// a debug build is a loop over every byte: for a 1 MiB buffer per file,
/// that made hashing many small files about 60 times slower.
std::unique_ptr<char[]> uninitialized(size_t size) { return std::unique_ptr<char[]>(new char[size]); }

/// Reads exactly `len` bytes at `offset` into `buffer`.
bool readAt(std::ifstream &in, uint64_t offset, char *buffer, size_t len, std::error_code &ec) {
    errno = 0;
    in.seekg(static_cast<std::streamoff>(offset));
    in.read(buffer, static_cast<std::streamsize>(len));
    if (in.gcount() == static_cast<std::streamsize>(len)) return true;
    // a file that got shorter since its size was read is as good as unreadable
    ec = in.bad() ? lastError() : std::make_error_code(std::errc::io_error);
    return false;
}

/// See ScanOptions. Hashing the size too means that two files of different
/// sizes don't get the same hash just because their samples match.
std::optional<Digest> hashSamples(std::ifstream &in, uint64_t size, const ScanOptions &options, std::error_code &ec) {
    Sha1 sha1;
    char sizeBytes[8];
    for (int i = 0; i < 8; i++) sizeBytes[i] = static_cast<char>(size >> (56 - 8 * i));
    sha1.update(sizeBytes, sizeof sizeBytes);

    const std::unique_ptr<char[]> buffer = uninitialized(options.sampleSize);
    uint64_t last = 0;
    for (uint64_t offset = 0; offset < size; offset += options.sampleEvery) {
        const size_t len = static_cast<size_t>(std::min(options.sampleSize, size - offset));
        if (!readAt(in, offset, buffer.get(), len, ec)) return std::nullopt;
        sha1.update(buffer.get(), len);
        if (options.progress) options.progress->addBytes(len);
        last = offset;
    }
    // the end of a video file often holds its index, such as an mp4's
    // moov. the last full block is hashed unless the last sample was it,
    // including when that sample was cut short by the end of the file.
    if (size > options.sampleSize && last != size - options.sampleSize) {
        if (!readAt(in, size - options.sampleSize, buffer.get(), options.sampleSize, ec)) return std::nullopt;
        sha1.update(buffer.get(), options.sampleSize);
        if (options.progress) options.progress->addBytes(options.sampleSize);
    }
    return sha1.finish();
}

/// `size` is the file's size when it was listed, which only sets the size
/// of the buffer: the file is read to its end, wherever that is now.
std::optional<Digest> hashAll(std::ifstream &in, uint64_t size, const ScanOptions &options, std::error_code &ec) {
    Sha1 sha1;
    const size_t capacity = static_cast<size_t>(std::clamp<uint64_t>(size, 4096, 1 << 20));
    const std::unique_ptr<char[]> buffer = uninitialized(capacity);
    while (in.read(buffer.get(), static_cast<std::streamsize>(capacity)) || in.gcount() > 0) {
        sha1.update(buffer.get(), static_cast<size_t>(in.gcount()));
        // per chunk, so that progress moves while a large file is hashed
        if (options.progress) options.progress->addBytes(static_cast<uint64_t>(in.gcount()));
    }
    if (in.bad()) {
        ec = lastError();
        return std::nullopt;
    }
    return sha1.finish();
}

/// A file whose hash has to be computed.
struct HashJob {
    size_t child;
    fs::path path;
    FileNode file;
    std::error_code ec;

    /// Never throws, as it runs on worker threads: a failure, even to
    /// allocate the buffer, makes the file unreadable.
    void run(const ScanOptions &options) noexcept {
        try {
            errno = 0;
            std::ifstream in(path, std::ios::binary);
            std::optional<Digest> hash;
            if (!in) {
                ec = lastError();
            } else {
                hash = file.sampling ? hashSamples(in, file.size, options, ec) : hashAll(in, file.size, options, ec);
            }
            if (hash) {
                file.hash = hash;
                if (options.progress) options.progress->addHashed();
            }
        } catch (const std::bad_alloc &) {
            ec = std::make_error_code(std::errc::not_enough_memory);
        } catch (...) {
            ec = std::make_error_code(std::errc::io_error);
        }
    }
};

/// Runs every job, `jobs` at a time. They are only file reads and hashing,
/// so they share nothing.
void runAll(std::vector<HashJob> &work, const ScanOptions &options) {
    const size_t threads = std::min<size_t>(std::max(options.jobs, 1u), work.size());
    std::atomic<size_t> next{0};
    const auto worker = [&] {
        for (size_t i = next++; i < work.size(); i = next++) work[i].run(options);
    };
    std::vector<std::thread> pool;
    try {
        pool.reserve(threads);
        for (size_t i = 1; i < threads; i++) pool.emplace_back(worker);
    } catch (const std::exception &) {
        // out of threads (or memory for them): the ones that did start, and
        // this one, still get through all the jobs
    }
    worker();
    for (std::thread &thread : pool) thread.join();
}

struct Child {
    std::string name;
    fs::directory_entry entry;
    bool isDir;
};

/// The directories and regular files in `dir`, sorted by name. Symbolic
/// links and special files (sockets, devices...) are skipped.
std::vector<Child> listDir(const fs::path &dir, std::error_code &ec) {
    std::vector<Child> children;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry &child = *it;
        std::error_code typeError;
        const fs::file_status status = child.symlink_status(typeError);
        if (typeError) continue;
        if (fs::is_directory(status) || fs::is_regular_file(status)) {
            children.push_back({child.path().filename().string(), child, fs::is_directory(status)});
        }
    }
    if (ec) return {};
    // the file system lists them in no particular order. sorting makes the
    // same tree always produce the same database.
    std::sort(children.begin(), children.end(), [](const Child &a, const Child &b) { return a.name < b.name; });
    return children;
}

std::optional<std::string> sampling(const xitdb::ReadHashMap &file) {
    const auto cursor = file.getCursor(xitdb::sha1("sampling"));
    if (!cursor) return std::nullopt;
    return cursor->readBytes();
}

/// The file's previous node when it can be kept, its new node when it
/// isn't hashed, or else the job that hashes it.
std::variant<StoredNode, FileNode, HashJob> scanFile(size_t index, const fs::directory_entry &entry, const OptionalCursor &prev,
                                           const ScanOptions &options, std::error_code &ec) {
    HashJob job{index, entry.path(), {}, {}};
    job.file.size = entry.file_size(ec);
    if (ec) return job;
    const fs::file_time_type time = entry.last_write_time(ec);
    if (ec) return job;
    job.file.mtime = toMillis(time);
    if (options.hashing == Hashing::Sampled && options.sampleEvery > 0 && options.sampleSize > 0 &&
        job.file.size > options.sampleAbove) {
        job.file.sampling = std::to_string(options.sampleSize) + "/" + std::to_string(options.sampleEvery);
    }

    if (prev && isFile(*prev)) {
        const xitdb::ReadHashMap old(*prev);
        // any hash is better than none, a full one is as good as any, and
        // a sampled one is only as good as the same sampling
        const bool hashed = old.getCursor(xitdb::sha1("hash")).has_value();
        const std::optional<std::string> oldSampling = sampling(old);
        const bool goodEnough =
            options.hashing == Hashing::None || (hashed && (!oldSampling || oldSampling == job.file.sampling));
        if (field(old, "size").readUint() == job.file.size && field(old, "mtime").readInt() == job.file.mtime &&
            goodEnough) {
            return StoredNode{prev->slot()};
        }
    }
    if (options.hashing == Hashing::None) return std::move(job.file);
    return job;
}

/// `dir` is the directory's path relative to the scanned one, for progress.
Node scanDir(const std::string &dir, const std::vector<Child> &children, const OptionalCursor &prev,
             const ScanOptions &options) {
    if (options.progress) options.progress->enter(dir);
    std::optional<xitdb::ReadSortedMap> prevEntries;
    if (prev && isDir(*prev)) prevEntries.emplace(*prev);

    // subdirectories are scanned right away. the files that need hashing
    // are collected and hashed together, in parallel.
    std::vector<std::optional<Node>> scanned(children.size());
    std::vector<std::error_code> errors(children.size());
    std::vector<HashJob> work;
    for (size_t i = 0; i < children.size(); i++) {
        const Child &child = children[i];
        const OptionalCursor prevChild = prevEntries ? prevEntries->getCursor(child.name) : std::nullopt;
        if (child.isDir) {
            const std::vector<Child> grandchildren = listDir(child.entry.path(), errors[i]);
            if (!errors[i]) {
                const std::string path = dir.empty() ? child.name : dir + "/" + child.name;
                scanned[i] = scanDir(path, grandchildren, prevChild, options);
            }
        } else {
            if (options.progress) options.progress->addFile();
            auto result = scanFile(i, child.entry, prevChild, options, errors[i]);
            if (errors[i]) continue;
            if (auto *stored = std::get_if<StoredNode>(&result)) {
                scanned[i] = *stored;
            } else if (auto *file = std::get_if<FileNode>(&result)) {
                scanned[i] = std::move(*file);
            } else {
                work.push_back(std::move(std::get<HashJob>(result)));
            }
        }
    }
    if (options.progress && !work.empty()) options.progress->show(dir);
    runAll(work, options);
    for (HashJob &job : work) {
        if (job.ec) {
            errors[job.child] = job.ec;
        } else {
            scanned[job.child] = std::move(job.file);
        }
    }

    DirNode node;
    if (prevEntries) node.base = prevEntries->slot();
    std::vector<std::string> names;
    for (size_t i = 0; i < children.size(); i++) {
        if (errors[i]) {
            const fs::path &path = children[i].entry.path();
            if (!options.skipped) throw fs::filesystem_error("Cannot read", path, errors[i]);
            // left out of `names`, so a previous version is removed below
            options.skipped->push_back({path, errors[i].message()});
            continue;
        }
        // an unchanged child is already in the base
        if (!std::holds_alternative<StoredNode>(*scanned[i])) node.puts.push_back({children[i].name, std::move(*scanned[i])});
        names.push_back(children[i].name);
    }

    if (prevEntries) {
        // whatever the base has that the directory no longer does
        for (const xitdb::ReadCursor &entry : prevEntries->iterator()) {
            std::string name = entry.readKeyValuePair().keyCursor.readBytes();
            if (!std::binary_search(names.begin(), names.end(), name)) node.removes.push_back(std::move(name));
        }
        if (node.puts.empty() && node.removes.empty()) return StoredNode{*node.base};
    }
    return node;
}

} // namespace

Node scan(const fs::path &dir, const OptionalCursor &prev, const ScanOptions &options) {
    std::error_code ec;
    const std::vector<Child> children = listDir(dir, ec);
    if (ec) throw fs::filesystem_error("Cannot read", dir, ec);
    return scanDir("", children, prev, options);
}

void write(xitdb::WriteCursor cursor, const Node &node) {
    if (const auto *stored = std::get_if<StoredNode>(&node)) {
        cursor.write(stored->slot);
        return;
    }

    if (const auto *file = std::get_if<FileNode>(&node)) {
        // inside a cloned directory, the cursor holds the entry's previous
        // version. it is cleared because that could be a directory, which
        // a hash map can't be initialized on top of.
        cursor.write(std::nullopt);
        const xitdb::WriteHashMap map(cursor);
        put(map, "size", xitdb::Uint{file->size});
        put(map, "mtime", xitdb::Int{file->mtime});
        if (file->hash) put(map, "hash", std::string_view(reinterpret_cast<const char *>(file->hash->data()), file->hash->size()));
        if (file->sampling) put(map, "sampling", *file->sampling);
        return;
    }

    // writing the base's slot makes this directory a clone of the base:
    // they share all of their data, and the changes made to the clone
    // below only copy the parts of the map that they touch. without a
    // base, this clears the cursor (see above).
    const DirNode &dir = std::get<DirNode>(node);
    cursor.write(dir.base);
    const xitdb::WriteSortedMap entries(cursor);
    for (const std::string &name : dir.removes) entries.remove(name);
    for (const DirNode::Entry &entry : dir.puts) write(entries.putCursor(entry.name), entry.node);
}

bool isDir(const xitdb::ReadCursor &node) { return node.tag() == xitdb::Tag::SortedMap; }

bool isFile(const xitdb::ReadCursor &node) { return node.tag() == xitdb::Tag::HashMap; }

FileNode readFile(const xitdb::ReadCursor &node) {
    const xitdb::ReadHashMap map(node);
    FileNode file{field(map, "size").readUint(), field(map, "mtime").readInt(), {}};
    if (const auto cursor = map.getCursor(xitdb::sha1("hash"))) {
        const std::string hash = cursor->readBytes(Digest{}.size());
        if (hash.size() != Digest{}.size()) throw std::runtime_error("Not a snap database: bad hash");
        file.hash.emplace();
        std::copy(hash.begin(), hash.end(), file.hash->begin());
    }
    file.sampling = sampling(map);
    return file;
}

namespace {

/// Steps through the entries of a directory, in name order.
class EntryIterator {
public:
    explicit EntryIterator(const xitdb::ReadCursor &dir) : iter_(dir.iterator()) { next(); }

    explicit operator bool() const { return node_.has_value(); }
    const std::string &name() const { return name_; }
    const xitdb::ReadCursor &node() const { return *node_; }

    void next() {
        const auto entry = iter_.next();
        if (!entry) {
            node_.reset();
            return;
        }
        const xitdb::KeyValuePair pair = entry->readKeyValuePair();
        name_ = pair.keyCursor.readBytes();
        node_ = pair.valueCursor;
    }

private:
    xitdb::Iterator iter_;
    std::string name_;
    OptionalCursor node_;
};

} // namespace

std::vector<std::pair<std::string, xitdb::ReadCursor>> readDir(const xitdb::ReadCursor &node) {
    std::vector<std::pair<std::string, xitdb::ReadCursor>> entries;
    for (EntryIterator entry(node); entry; entry.next()) entries.emplace_back(entry.name(), entry.node());
    return entries;
}

std::optional<xitdb::ReadCursor> nodeAt(const xitdb::ReadCursor &tree, std::string_view path) {
    xitdb::ReadCursor node = tree;
    while (!path.empty()) {
        const size_t slash = std::min(path.find('/'), path.size());
        const std::string_view name = path.substr(0, slash);
        path.remove_prefix(std::min(slash + 1, path.size()));
        if (name.empty()) continue;

        if (!isDir(node)) return std::nullopt;
        const auto child = xitdb::ReadSortedMap(node).getCursor(name);
        if (!child) return std::nullopt;
        node = *child;
    }
    return node;
}

namespace {

std::string childPath(const std::string &path, const std::string &name) { return path.empty() ? name : path + "/" + name; }

std::string displayPath(const std::string &path, const xitdb::ReadCursor &node) { return isDir(node) ? path + "/" : path; }

void walk(const xitdb::ReadCursor &a, const xitdb::ReadCursor &b, const std::string &path, Diff &result) {
    if (a.slot() == b.slot()) {
        result.skipped++;
    } else if (isDir(a) && isDir(b)) {
        result.compared++;
        // both sides are in name order, so they pair up in a single pass
        EntryIterator ea(a), eb(b);
        while (ea || eb) {
            if (!eb || (ea && ea.name() < eb.name())) {
                result.changes.push_back({ChangeKind::Removed, displayPath(childPath(path, ea.name()), ea.node())});
                ea.next();
            } else if (!ea || eb.name() < ea.name()) {
                result.changes.push_back({ChangeKind::Added, displayPath(childPath(path, eb.name()), eb.node())});
                eb.next();
            } else {
                walk(ea.node(), eb.node(), childPath(path, ea.name()), result);
                ea.next();
                eb.next();
            }
        }
    } else if (isFile(a) && isFile(b)) {
        const FileNode fa = readFile(a), fb = readFile(b);
        // hashes made differently can't be compared, nor can a missing
        // one, which leaves size and mtime, as when a scan decides whether
        // to read a file again
        const bool comparable = fa.hash && fb.hash && fa.sampling == fb.sampling;
        const bool same = comparable ? fa.hash == fb.hash : fa.size == fb.size && fa.mtime == fb.mtime;
        if (!same) result.changes.push_back({ChangeKind::Modified, path});
    } else {
        result.changes.push_back({ChangeKind::Modified, path});
    }
}

} // namespace

Diff diff(const xitdb::ReadCursor &before, const xitdb::ReadCursor &after) {
    Diff result;
    walk(before, after, "", result);
    std::sort(result.changes.begin(), result.changes.end(), [](const Change &a, const Change &b) { return a.path < b.path; });
    return result;
}

} // namespace snap
