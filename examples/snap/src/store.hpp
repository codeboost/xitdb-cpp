// Snapshots persisted in an xitdb database.
//
// The top level of the database is xitdb's usual history: an ArrayList
// with one "moment" per transaction. A moment is
//
//   HashMap  "snapshots" -> ArrayList of
//                HashMap  "root"     -> the directory's absolute path
//                         "taken-at" -> int, milliseconds since the epoch
//                         "tree"     -> node (see tree.hpp)
//
// and a snapshot's id is its index in that list. Each take() is one
// transaction, and the new tree points at every subtree that didn't
// change since the previous snapshot of the same root, so unchanged data
// costs nothing extra on disk.
#ifndef SNAP_STORE_HPP
#define SNAP_STORE_HPP

#include "tree.hpp"
#include "xitdb.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace snap {

struct Snapshot {
    uint64_t id;
    std::string root;
    int64_t takenAt;
    /// Nothing of the tree is read until it is asked for.
    xitdb::ReadCursor tree;
};

class Store {
public:
    enum class Mode { ReadOnly, ReadWrite };

    /// Opens the database at `path`. ReadWrite creates it if needed, and
    /// holds an exclusive lock on it. ReadOnly takes no lock, as readers
    /// are never in the way of a writer, and treats a missing file as a
    /// database without snapshots.
    explicit Store(const std::string &path, Mode mode = Mode::ReadWrite);

    /// Scans directory `dir` and appends a snapshot of it. Returns the new
    /// snapshot's id. Throws std::invalid_argument when `dir` is not a
    /// directory. `now` is the time to record, which defaults to the
    /// current time. `options` says how to scan `dir` (see scan()).
    uint64_t take(const std::filesystem::path &dir, std::optional<int64_t> now = std::nullopt,
                  const ScanOptions &options = {});

    /// All snapshots, oldest first.
    std::vector<Snapshot> snapshots();

    std::optional<Snapshot> snapshot(uint64_t id);

    /// The most recent snapshot whose root is `root`, an absolute path as
    /// take() records it.
    std::optional<Snapshot> latestSnapshot(const std::string &root);

    /// The latest snapshot of each directory that has any, ordered by the
    /// directory's path.
    std::vector<Snapshot> latestSnapshots();

    /// The most recent snapshot before `id` that has the same root as
    /// snapshot `id`.
    std::optional<Snapshot> previousSnapshot(uint64_t id);

private:
    /// The list of snapshots in the latest moment.
    std::optional<xitdb::ReadArrayList> list();

    Mode mode_;
    /// Empty when a read-only store's file doesn't exist.
    std::optional<xitdb::Database> db_;
};

} // namespace snap

#endif // SNAP_STORE_HPP
