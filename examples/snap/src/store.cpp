#include "store.hpp"

#include "fields.hpp"
#include "tree.hpp"

#include <array>
#include <chrono>
#include <map>
#include <stdexcept>

namespace fs = std::filesystem;

namespace snap {

namespace {

Snapshot readSnapshot(uint64_t id, const xitdb::ReadCursor &cursor) {
    const xitdb::ReadHashMap map(cursor);
    return Snapshot{id, field(map, "root").readBytes(), field(map, "taken-at").readInt(), field(map, "tree")};
}

/// The most recent of the first `before` snapshots whose root is `root`.
std::optional<Snapshot> latestForRoot(const xitdb::ReadArrayList &list, const std::string &root, uint64_t before) {
    for (uint64_t id = before; id-- > 0;) {
        Snapshot snapshot = readSnapshot(id, *list.getCursor(static_cast<int64_t>(id)));
        if (snapshot.root == root) return snapshot;
    }
    return std::nullopt;
}

int64_t currentMillis() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

} // namespace

Store::Store(const std::string &path, Mode mode) : mode_(mode) {
    xitdb::FileOptions options;
    options.readOnly = mode == Mode::ReadOnly;
    if (options.readOnly && !fs::exists(path)) return;
    db_ = xitdb::Database::openFile(path, options);

    // the header names the hash that the keys of the database were made
    // with. anything but ours means that another program wrote the file,
    // such as the Clojure version of snap ("clj1"), whose layout differs.
    const std::array<char, 4> hashId = db_->header().hashId;
    if (hashId != options.hashId) {
        db_.reset();
        throw std::runtime_error(path + " was written by another program (its hash id is \"" +
                                 std::string(hashId.data(), hashId.size()) + "\", not \"" +
                                 std::string(options.hashId.data(), options.hashId.size()) +
                                 "\"). Choose another file with --db or $SNAP_DB.");
    }
}

std::optional<xitdb::ReadArrayList> Store::list() {
    if (!db_) return std::nullopt;
    const xitdb::ReadArrayList history(db_->rootCursor());
    if (history.count() == 0) return std::nullopt;
    const xitdb::ReadHashMap moment(*history.getCursor(-1));
    return xitdb::ReadArrayList(field(moment, "snapshots"));
}

uint64_t Store::take(const fs::path &dir, std::optional<int64_t> now, const ScanOptions &options) {
    if (mode_ == Mode::ReadOnly) throw std::logic_error("The store is read-only");
    if (!fs::is_directory(dir)) throw std::invalid_argument("Not a directory: " + dir.string());
    const std::string root = fs::canonical(dir).string();

    // scanning is the slow part, as it reads every new and modified file,
    // so it's done before the transaction starts
    std::optional<xitdb::ReadCursor> previousTree;
    if (const auto all = list()) {
        if (const auto previous = latestForRoot(*all, root, all->count())) previousTree = previous->tree;
    }
    const Node tree = scan(root, previousTree, options);

    uint64_t id = 0;
    const xitdb::WriteArrayList history(db_->rootCursor());
    history.appendContext(history.getSlot(-1), [&](xitdb::WriteCursor &cursor) {
        const xitdb::WriteHashMap moment(cursor);
        const xitdb::WriteArrayList all(putCursor(moment, "snapshots"));
        id = all.count();

        const xitdb::WriteHashMap snapshot(all.appendCursor());
        put(snapshot, "root", root);
        put(snapshot, "taken-at", xitdb::Int{now.value_or(currentMillis())});
        write(putCursor(snapshot, "tree"), tree);
    });
    return id;
}

std::vector<Snapshot> Store::snapshots() {
    std::vector<Snapshot> result;
    if (const auto all = list()) {
        for (const xitdb::ReadCursor &cursor : all->iterator()) result.push_back(readSnapshot(result.size(), cursor));
    }
    return result;
}

std::optional<Snapshot> Store::snapshot(uint64_t id) {
    const auto all = list();
    if (!all || id >= all->count()) return std::nullopt;
    return readSnapshot(id, *all->getCursor(static_cast<int64_t>(id)));
}

std::optional<Snapshot> Store::latestSnapshot(const std::string &root) {
    const auto all = list();
    return all ? latestForRoot(*all, root, all->count()) : std::nullopt;
}

std::vector<Snapshot> Store::latestSnapshots() {
    std::map<std::string, Snapshot> byRoot;
    for (Snapshot &snapshot : snapshots()) {
        std::string root = snapshot.root;
        byRoot.insert_or_assign(std::move(root), std::move(snapshot));
    }
    std::vector<Snapshot> result;
    for (auto &[root, snapshot] : byRoot) result.push_back(std::move(snapshot));
    return result;
}

std::optional<Snapshot> Store::previousSnapshot(uint64_t id) {
    const auto all = list();
    if (!all || id >= all->count()) return std::nullopt;
    const Snapshot snapshot = readSnapshot(id, *all->getCursor(static_cast<int64_t>(id)));
    return latestForRoot(*all, snapshot.root, id);
}

} // namespace snap
