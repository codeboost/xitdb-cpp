#include "tree.hpp"

#include "fields.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace snap {

namespace {

using OptionalCursor = std::optional<xitdb::ReadCursor>;

int64_t toMillis(fs::file_time_type time) {
    using namespace std::chrono;
    return floor<milliseconds>(file_clock::to_sys(time)).time_since_epoch().count();
}

Digest hashFile(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot read " + path.string());

    Sha1 sha1;
    std::vector<char> buffer(1 << 16);
    while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0) {
        sha1.update(buffer.data(), static_cast<size_t>(in.gcount()));
    }
    if (in.bad()) throw std::runtime_error("Cannot read " + path.string());
    return sha1.finish();
}

Node scanFile(const fs::directory_entry &file, const OptionalCursor &prev) {
    const uint64_t size = file.file_size();
    const int64_t mtime = toMillis(file.last_write_time());

    if (prev && isFile(*prev)) {
        const xitdb::ReadHashMap old(*prev);
        if (field(old, "size").readUint() == size && field(old, "mtime").readInt() == mtime) {
            return StoredNode{prev->slot()};
        }
    }
    return FileNode{size, mtime, hashFile(file.path())};
}

Node scanDir(const fs::path &dir, const OptionalCursor &prev) {
    std::optional<xitdb::ReadSortedMap> prevEntries;
    if (prev && isDir(*prev)) prevEntries.emplace(*prev);

    // symbolic links and special files (sockets, devices...) are skipped
    std::vector<std::pair<std::string, fs::directory_entry>> children;
    for (const fs::directory_entry &child : fs::directory_iterator(dir)) {
        if (child.is_symlink()) continue;
        if (child.is_directory() || child.is_regular_file()) children.emplace_back(child.path().filename().string(), child);
    }
    // the file system lists them in no particular order. sorting makes the
    // same tree always produce the same database.
    std::sort(children.begin(), children.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

    DirNode node;
    if (prevEntries) node.base = prevEntries->slot();

    std::vector<std::string> names;
    for (const auto &[name, child] : children) {
        const OptionalCursor prevChild = prevEntries ? prevEntries->getCursor(name) : std::nullopt;
        Node scanned = child.is_directory() ? scanDir(child.path(), prevChild) : scanFile(child, prevChild);
        // an unchanged child is already in the base
        if (!std::holds_alternative<StoredNode>(scanned)) node.puts.push_back({name, std::move(scanned)});
        names.push_back(name);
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

Node scan(const fs::path &dir, const OptionalCursor &prev) { return scanDir(dir, prev); }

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
        put(map, "hash", std::string_view(reinterpret_cast<const char *>(file->hash.data()), file->hash.size()));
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
    const std::string hash = field(map, "hash").readBytes(file.hash.size());
    if (hash.size() != file.hash.size()) throw std::runtime_error("Not a snap database: bad hash");
    std::copy(hash.begin(), hash.end(), file.hash.begin());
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
        if (readFile(a).hash != readFile(b).hash) result.changes.push_back({ChangeKind::Modified, path});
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
