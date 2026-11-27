// Directory trees: scanning them, storing them, and comparing stored ones.
//
// In the database, a tree node is one of two collections, told apart by
// the tag of its slot:
//
//   directory   SortedMap   name -> node
//   file        HashMap     "size"     -> uint
//                           "mtime"    -> int, milliseconds since the epoch
//                           "hash"     -> the 20 bytes of the content's sha1,
//                                         unless the file was scanned without
//                           "sampling" -> only for a sampled hash (see
//                                         ScanOptions), such as "65536/10485760"
#ifndef SNAP_TREE_HPP
#define SNAP_TREE_HPP

#include "sha1.hpp"
#include "xitdb.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace snap {

// A scan produces a tree in memory that describes only what has to be
// written. Whatever is unchanged since the previous snapshot is
// represented by the slot where the previous snapshot stored it.

/// A subtree that the previous snapshot already has.
struct StoredNode {
    xitdb::Slot slot;
};

/// A file that is new, or whose size or mtime changed.
struct FileNode {
    uint64_t size;
    int64_t mtime;
    /// None when the scan was asked not to hash (Hashing::None).
    std::optional<Digest> hash;
    /// For a sampled hash, how it was sampled: "SIZE/EVERY", in bytes.
    /// Hashes are only comparable when this is the same.
    std::optional<std::string> sampling;
};

/// A directory that is new, or that has changes somewhere inside it.
struct DirNode {
    struct Entry;

    /// The previous snapshot's version of this directory, if it had one.
    /// `puts` and `removes` are then the difference from it. Otherwise
    /// `puts` has every entry.
    std::optional<xitdb::Slot> base;
    std::vector<Entry> puts;
    std::vector<std::string> removes;
};

using Node = std::variant<StoredNode, FileNode, DirNode>;

struct DirNode::Entry {
    std::string name;
    Node node;
};

/// A file or directory inside a scanned tree that couldn't be read, such
/// as the .Spotlight-V100 directory that macOS keeps at the top of a volume.
struct Skipped {
    std::filesystem::path path;
    /// Why, such as "Operation not permitted".
    std::string reason;
};

struct ProgressCounts {
    /// Files and directories scanned so far. A file counts once it's done
    /// with: kept from the previous snapshot, hashed, or skipped.
    uint64_t files = 0;
    uint64_t dirs = 0;
    /// Files hashed so far, and the bytes read to hash them.
    uint64_t hashed = 0;
    uint64_t bytes = 0;
    /// Files and directories listed so far. A scan lists the whole tree
    /// first, while `listing` is true, and then goes through the listing.
    uint64_t listedFiles = 0;
    uint64_t listedDirs = 0;
    bool listing = false;
};

/// What a scan has done so far. The scan updates it as it goes, from
/// several threads, and it can be read from another one meanwhile, such
/// as to show progress.
class ScanProgress {
public:
    ProgressCounts counts() const {
        return {files_, dirs_, hashed_, bytes_, listedFiles_, listedDirs_, listing_};
    }

    /// The directory being scanned, relative to the scanned one.
    std::string dir() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return dir_;
    }

    /// Counts `dir`, and shows it as the one being scanned.
    void enter(std::string dir) {
        dirs_++;
        show(std::move(dir));
    }
    /// Shows `dir` as the one being scanned again, such as when the scan
    /// comes back from its subdirectories to hash its files.
    void show(std::string dir) {
        const std::lock_guard<std::mutex> lock(mutex_);
        dir_ = std::move(dir);
    }
    void addFile() { files_++; }
    /// Marks the start and the end of the listing, which is timed.
    void setListing(bool listing) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (listing) {
            listingStart_ = std::chrono::steady_clock::now();
        } else {
            scanStart_ = std::chrono::steady_clock::now();
            listingTime_ = scanStart_ - listingStart_;
            scanning_ = true;
        }
        listing_ = listing;
    }
    /// How long the scan has been going on since the listing, or 0 before.
    double scanSeconds() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!scanning_) return 0;
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - scanStart_).count();
    }
    double listingSeconds() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::chrono::duration<double>(listingTime_).count();
    }
    void addListed(uint64_t dirs, uint64_t files) {
        listedDirs_ += dirs;
        listedFiles_ += files;
    }
    void addHashed() { hashed_++; }
    void addBytes(uint64_t n) { bytes_ += n; }

private:
    std::atomic<uint64_t> files_{0}, dirs_{0}, hashed_{0}, bytes_{0}, listedFiles_{0}, listedDirs_{0};
    std::atomic<bool> listing_{false};
    mutable std::mutex mutex_;
    std::string dir_;
    std::chrono::steady_clock::time_point listingStart_, scanStart_;
    bool scanning_ = false;
    std::chrono::steady_clock::duration listingTime_{};
};

/// How a scan hashes the files it has to read.
enum class Hashing {
    /// Files over ScanOptions::sampleAbove get a sampled hash, and the
    /// others a full one.
    Sampled,
    /// Every byte of every file.
    Full,
    /// Not at all: only sizes and mtimes are recorded, and nothing is read.
    None,
};

struct ScanOptions {
    /// When set, files and directories inside the scanned directory that
    /// can't be read are left out of the tree and added to it. Otherwise
    /// they throw a std::filesystem::filesystem_error.
    std::vector<Skipped> *skipped = nullptr;

    /// Files over `sampleAbove` bytes get a sampled hash, which reads
    /// `sampleSize` bytes from every `sampleEvery`, and the last
    /// `sampleSize`. A large video then costs a fraction of a percent of
    /// its size to hash, but a change that falls between the samples and
    /// keeps the size goes unnoticed, as does corruption there.
    uint64_t sampleAbove = 16 << 20;
    uint64_t sampleEvery = 10 << 20;
    uint64_t sampleSize = 64 << 10;
    Hashing hashing = Hashing::Sampled;

    /// How many files to hash at the same time, from anywhere in the tree.
    /// On an exFAT SSD over USB, 8 got through small files 2 to 6 times as
    /// fast as 1, and 16 no faster. Files of a few MiB were read as fast
    /// with 2.
    unsigned jobs = 8;
    /// Files up to this size are hashed while larger ones are being read,
    /// rather than in their turn: opening them is what takes time, and
    /// that fits in between the reads. A quarter of the jobs read the
    /// larger files meanwhile.
    uint64_t smallUpTo = 64 << 10;

    /// How many directories to list at the same time. On an exFAT drive
    /// over USB, 2 listed twice as fast as 1, and more about the same.
    unsigned listJobs = 4;
    /// On macOS, directories are listed with getattrlistbulk, which gets
    /// the names, types, sizes and mtimes of a whole directory per call.
    /// This lists them with std::filesystem instead, as elsewhere.
    bool portableListing = false;

    /// When set, kept up to date as the scan goes.
    ScanProgress *progress = nullptr;
};

/// Describes directory `dir`. With `prev`, the node of `dir` in an earlier
/// snapshot, files whose size and mtime are unchanged are not read again
/// (like git's index), and every subtree without changes comes back as a
/// StoredNode. A file keeps a hash that way only if it is as good as the
/// one the scan would make: a full hash always is, a sampled one if it is
/// sampled the same way, and no hash only for Hashing::None.
///
/// `dir` itself being unreadable throws a std::filesystem::filesystem_error.
Node scan(const std::filesystem::path &dir, const std::optional<xitdb::ReadCursor> &prev = std::nullopt,
          const ScanOptions &options = {});

/// Stores `node` at `cursor`, within the database that it was scanned
/// against. A StoredNode is written as a pointer to the subtree it refers
/// to, and a DirNode with a base as a clone of the base, with its changes
/// applied. Neither copies anything, so a snapshot costs about as much
/// space as what changed.
void write(xitdb::WriteCursor cursor, const Node &node);

// reading stored trees

bool isDir(const xitdb::ReadCursor &node);
bool isFile(const xitdb::ReadCursor &node);

FileNode readFile(const xitdb::ReadCursor &node);

/// The entries of a directory, in name order.
std::vector<std::pair<std::string, xitdb::ReadCursor>> readDir(const xitdb::ReadCursor &node);

/// The node at slash-separated `path` ("" is `tree` itself), if there is
/// one. Reads only the nodes along the path.
std::optional<xitdb::ReadCursor> nodeAt(const xitdb::ReadCursor &tree, std::string_view path);

enum class ChangeKind { Added, Removed, Modified };

struct Change {
    ChangeKind kind;
    std::string path;

    friend bool operator==(const Change &a, const Change &b) { return a.kind == b.kind && a.path == b.path; }
};

struct Diff {
    /// Sorted by path. An added or removed directory is reported once,
    /// with a trailing slash, rather than once per file inside it.
    std::vector<Change> changes;
    /// Directories whose entries were compared.
    uint64_t compared = 0;
    /// Subtrees skipped because both trees store them in the same place.
    uint64_t skipped = 0;
};

/// Compares two trees from the same database. Before descending into a
/// pair of nodes it compares their slots. Equal slots mean that the trees
/// share that subtree, which therefore can't contain a difference, and is
/// skipped without being read. This makes the cost of a diff follow the
/// size of the change, rather than the size of the trees.
Diff diff(const xitdb::ReadCursor &before, const xitdb::ReadCursor &after);

} // namespace snap

#endif // SNAP_TREE_HPP
