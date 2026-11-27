#include "tree.hpp"

#include "fields.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>

#if defined(__APPLE__) || defined(__unix__)
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#endif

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

#if defined(__APPLE__) || defined(__unix__)

/// A file open for reading, with read() and pread(). An ifstream reads
/// through its own 4 KiB buffer and stdio's, which on an exFAT SSD over USB
/// hashed files of a few MiB 13% slower, and 4 KiB ones at a third of the
/// rate (measured on different parts of the same tree).
class Input {
public:
    Input(const fs::path &path, std::error_code &ec) {
        errno = 0;
        fd_ = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) ec = lastError();
    }
    ~Input() {
        if (fd_ >= 0) close(fd_);
    }
    Input(const Input &) = delete;
    Input &operator=(const Input &) = delete;

    /// Reads up to `len` of the bytes that follow the last read. Returns
    /// how many, which is 0 at the end of the file, and on failure, with
    /// `ec` set.
    size_t read(char *buffer, size_t len, std::error_code &ec) {
        while (true) {
            errno = 0;
            const ssize_t n = ::read(fd_, buffer, len);
            if (n >= 0) return static_cast<size_t>(n);
            if (errno == EINTR) continue;
            ec = lastError();
            return 0;
        }
    }

    /// Reads exactly `len` bytes at `offset` into `buffer`.
    bool readAt(uint64_t offset, char *buffer, size_t len, std::error_code &ec) {
        size_t done = 0;
        while (done < len) {
            errno = 0;
            const ssize_t n = pread(fd_, buffer + done, len - done, static_cast<off_t>(offset + done));
            if (n > 0) {
                done += static_cast<size_t>(n);
            } else if (n == 0) {
                // a file that got shorter since its size was read is as good
                // as unreadable
                ec = std::make_error_code(std::errc::io_error);
                return false;
            } else if (errno != EINTR) {
                ec = lastError();
                return false;
            }
        }
        return true;
    }

private:
    int fd_ = -1;
};

#else

/// A file open for reading.
class Input {
public:
    Input(const fs::path &path, std::error_code &ec) {
        errno = 0;
        in_.open(path, std::ios::binary);
        if (!in_) ec = lastError();
    }

    /// Reads up to `len` of the bytes that follow the last read. Returns
    /// how many, which is 0 at the end of the file, and on failure, with
    /// `ec` set.
    size_t read(char *buffer, size_t len, std::error_code &ec) {
        errno = 0;
        in_.read(buffer, static_cast<std::streamsize>(len));
        if (in_.bad()) {
            ec = lastError();
            return 0;
        }
        return static_cast<size_t>(in_.gcount());
    }

    /// Reads exactly `len` bytes at `offset` into `buffer`.
    bool readAt(uint64_t offset, char *buffer, size_t len, std::error_code &ec) {
        errno = 0;
        in_.seekg(static_cast<std::streamoff>(offset));
        in_.read(buffer, static_cast<std::streamsize>(len));
        if (in_.gcount() == static_cast<std::streamsize>(len)) return true;
        // a file that got shorter since its size was read is as good as unreadable
        ec = in_.bad() ? lastError() : std::make_error_code(std::errc::io_error);
        return false;
    }

private:
    std::ifstream in_;
};

#endif

/// See ScanOptions. Hashing the size too means that two files of different
/// sizes don't get the same hash just because their samples match.
std::optional<Digest> hashSamples(Input &in, uint64_t size, const ScanOptions &options, std::error_code &ec) {
    Sha1 sha1;
    char sizeBytes[8];
    for (int i = 0; i < 8; i++) sizeBytes[i] = static_cast<char>(size >> (56 - 8 * i));
    sha1.update(sizeBytes, sizeof sizeBytes);

    const std::unique_ptr<char[]> buffer = uninitialized(options.sampleSize);
    uint64_t last = 0;
    for (uint64_t offset = 0; offset < size; offset += options.sampleEvery) {
        const size_t len = static_cast<size_t>(std::min(options.sampleSize, size - offset));
        if (!in.readAt(offset, buffer.get(), len, ec)) return std::nullopt;
        sha1.update(buffer.get(), len);
        if (options.progress) options.progress->addBytes(len);
        last = offset;
    }
    // the end of a video file often holds its index, such as an mp4's
    // moov. the last full block is hashed unless the last sample was it,
    // including when that sample was cut short by the end of the file.
    if (size > options.sampleSize && last != size - options.sampleSize) {
        if (!in.readAt(size - options.sampleSize, buffer.get(), options.sampleSize, ec)) return std::nullopt;
        sha1.update(buffer.get(), options.sampleSize);
        if (options.progress) options.progress->addBytes(options.sampleSize);
    }
    return sha1.finish();
}

/// `size` is the file's size when it was listed, which only sets the size
/// of the buffer: the file is read to its end, wherever that is now.
std::optional<Digest> hashAll(Input &in, uint64_t size, const ScanOptions &options, std::error_code &ec) {
    Sha1 sha1;
    const size_t capacity = static_cast<size_t>(std::clamp<uint64_t>(size, 4096, 1 << 20));
    const std::unique_ptr<char[]> buffer = uninitialized(capacity);
    while (const size_t n = in.read(buffer.get(), capacity, ec)) {
        sha1.update(buffer.get(), n);
        // per chunk, so that progress moves while a large file is hashed
        if (options.progress) options.progress->addBytes(n);
    }
    if (ec) return std::nullopt;
    return sha1.finish();
}

struct DirScan;

/// A file whose hash has to be computed.
struct HashJob {
    /// Where the file is: entry `child` of `dir`.
    DirScan *dir;
    size_t child;
    fs::path path;
    FileNode file;
    std::error_code ec;

    /// Never throws, as it runs on worker threads: a failure, even to
    /// allocate the buffer, makes the file unreadable.
    void run(const ScanOptions &options) noexcept {
        try {
            Input in(path, ec);
            std::optional<Digest> hash;
            if (!ec) hash = file.sampling ? hashSamples(in, file.size, options, ec) : hashAll(in, file.size, options, ec);
            if (hash) {
                file.hash = hash;
                if (options.progress) options.progress->addHashed();
            }
        } catch (const std::bad_alloc &) {
            ec = std::make_error_code(std::errc::not_enough_memory);
        } catch (...) {
            ec = std::make_error_code(std::errc::io_error);
        }
        // done with, hashed or not
        if (options.progress) options.progress->addFile();
    }
};

// listing. a scan first lists the whole tree, several directories at a
// time, and then goes through the listing. on a drive where each listing
// costs a round trip, such as exFAT on macOS, which runs as a user-space
// file system extension, that is where most of a scan's time goes.

/// A directory's directories and regular files, sorted by name, with what
/// the scan needs to know about each. Symbolic links and special files
/// (sockets, devices...) are left out.
struct Listing {
    struct Entry {
        std::string name;
        bool isDir = false;
        // files only
        uint64_t size = 0;
        int64_t mtime = 0;
        /// A file whose size or mtime couldn't be read, or a directory
        /// that couldn't be listed.
        std::error_code ec;
        /// A directory's own listing.
        std::unique_ptr<Listing> listing;
    };
    std::vector<Entry> entries;
};

/// Lists `dir` with std::filesystem.
std::error_code listPortably(const fs::path &dir, std::vector<Listing::Entry> &entries) {
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry &child = *it;
        std::error_code typeError;
        const fs::file_status status = child.symlink_status(typeError);
        if (typeError) continue;
        Listing::Entry entry;
        entry.name = child.path().filename().string();
        if (fs::is_directory(status)) {
            entry.isDir = true;
        } else if (fs::is_regular_file(status)) {
            entry.size = child.file_size(entry.ec);
            if (!entry.ec) {
                const fs::file_time_type time = child.last_write_time(entry.ec);
                if (!entry.ec) entry.mtime = toMillis(time);
            }
        } else {
            continue;
        }
        entries.push_back(std::move(entry));
    }
    return ec;
}

#if defined(__APPLE__)

/// Lists `dir` with getattrlistbulk, which returns the attributes of many
/// entries per call, instead of a call per entry.
std::error_code listInBulk(const fs::path &dir, std::vector<Listing::Entry> &entries) {
    errno = 0;
    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return lastError();
    struct Closer {
        int fd;
        ~Closer() { close(fd); }
    } closer{fd};

    attrlist attributes{};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_MODTIME;
    attributes.fileattr = ATTR_FILE_DATALENGTH;

    constexpr size_t bufferSize = 256 << 10;
    const std::unique_ptr<char[]> buffer = uninitialized(bufferSize);
    while (true) {
        errno = 0;
        // FSOPT_PACK_INVAL_ATTRS keeps every requested attribute in its
        // place, so that each entry has the same layout. which of them
        // are valid is in the returned attribute_set_t.
        const int count = getattrlistbulk(fd, &attributes, buffer.get(), bufferSize, FSOPT_PACK_INVAL_ATTRS);
        if (count < 0) return lastError();
        if (count == 0) return {};

        const char *next = buffer.get();
        for (int i = 0; i < count; i++) {
            // the layout of each entry, in the order of the attributes' bits
            const char *p = next;
            uint32_t length;
            std::memcpy(&length, p, sizeof length);
            next += length;
            p += sizeof length;
            attribute_set_t returned;
            std::memcpy(&returned, p, sizeof returned);
            p += sizeof returned;
            attrreference_t nameRef;
            std::memcpy(&nameRef, p, sizeof nameRef);
            const char *name = p + nameRef.attr_dataoffset;
            p += sizeof nameRef;
            fsobj_type_t type;
            std::memcpy(&type, p, sizeof type);
            p += sizeof type;
            timespec mtime;
            std::memcpy(&mtime, p, sizeof mtime);
            p += sizeof mtime;
            off_t size = 0;
            if (p + sizeof size <= next) std::memcpy(&size, p, sizeof size);

            if (!(returned.commonattr & ATTR_CMN_NAME) || !(returned.commonattr & ATTR_CMN_OBJTYPE)) continue;
            Listing::Entry entry;
            entry.name = name;
            if (type == VDIR) {
                entry.isDir = true;
            } else if (type == VREG) {
                if ((returned.commonattr & ATTR_CMN_MODTIME) && (returned.fileattr & ATTR_FILE_DATALENGTH)) {
                    entry.size = static_cast<uint64_t>(size);
                    // as std::filesystem's file_clock: rounded down to the
                    // millisecond, which tv_nsec, never negative, allows
                    entry.mtime = static_cast<int64_t>(mtime.tv_sec) * 1000 + mtime.tv_nsec / 1000000;
                } else {
                    // the file system couldn't say: ask for this one alone
                    struct stat st;
                    if (lstat((dir / entry.name).c_str(), &st) == 0) {
                        entry.size = static_cast<uint64_t>(st.st_size);
                        entry.mtime = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000 +
                                      st.st_mtimespec.tv_nsec / 1000000;
                    } else {
                        entry.ec = lastError();
                    }
                }
            } else {
                continue;
            }
            entries.push_back(std::move(entry));
        }
    }
}

#endif

std::error_code listDir(const fs::path &dir, Listing &listing, const ScanOptions &options) {
    std::error_code ec;
    try {
#if defined(__APPLE__)
        ec = options.portableListing ? listPortably(dir, listing.entries) : listInBulk(dir, listing.entries);
#else
        (void)options;
        ec = listPortably(dir, listing.entries);
#endif
    } catch (const std::bad_alloc &) {
        ec = std::make_error_code(std::errc::not_enough_memory);
    }
    if (ec) {
        listing.entries.clear();
        return ec;
    }
    // the file system lists them in no particular order. sorting makes the
    // same tree always produce the same database.
    std::sort(listing.entries.begin(), listing.entries.end(),
              [](const Listing::Entry &a, const Listing::Entry &b) { return a.name < b.name; });
    return {};
}

/// Lists the tree at `root`, `options.listJobs` directories at a time.
/// The listing of a directory that can't be listed is empty, and the error
/// is in its entry in its parent, or else in the returned error code.
std::error_code listTree(const fs::path &root, Listing &listing, const ScanOptions &options) {
    struct Work {
        fs::path dir;
        Listing *listing;
        std::error_code *ec;
    };
    std::error_code rootError;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Work> queue{{root, &listing, &rootError}};
    size_t busy = 0;

    const auto worker = [&] {
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            changed.wait(lock, [&] { return !queue.empty() || busy == 0; });
            // nothing queued, and nothing being listed that could queue more
            if (queue.empty()) return;
            Work work = std::move(queue.front());
            queue.pop_front();
            busy++;
            lock.unlock();

            *work.ec = listDir(work.dir, *work.listing, options);
            // the entries are sorted and won't move again, so their
            // listings can be filled in by other threads
            std::vector<Work> subdirs;
            uint64_t files = 0;
            try {
                for (Listing::Entry &entry : work.listing->entries) {
                    if (!entry.isDir) {
                        files++;
                        continue;
                    }
                    entry.listing = std::make_unique<Listing>();
                    subdirs.push_back({work.dir / entry.name, entry.listing.get(), &entry.ec});
                }
            } catch (const std::bad_alloc &) {
                *work.ec = std::make_error_code(std::errc::not_enough_memory);
                subdirs.clear();
            }
            if (options.progress) options.progress->addListed(1, files);

            lock.lock();
            busy--;
            for (Work &subdir : subdirs) {
                try {
                    queue.push_back(std::move(subdir));
                } catch (const std::bad_alloc &) {
                    // never listed, so skipped as unreadable
                    *subdir.ec = std::make_error_code(std::errc::not_enough_memory);
                }
            }
            changed.notify_all();
        }
    };

    std::vector<std::thread> pool;
    try {
        const unsigned threads = std::max(options.listJobs, 1u);
        pool.reserve(threads);
        for (unsigned i = 1; i < threads; i++) pool.emplace_back(worker);
    } catch (const std::exception &) {
        // out of threads: the ones that did start, and this one, list it all
    }
    worker();
    for (std::thread &thread : pool) thread.join();
    return rootError;
}

std::optional<std::string> sampling(const xitdb::ReadHashMap &file) {
    const auto cursor = file.getCursor(xitdb::sha1("sampling"));
    if (!cursor) return std::nullopt;
    return cursor->readBytes();
}

// scanning. the scan goes through the listing three times. first it plans:
// with the previous snapshot, it tells which files are kept, and collects
// the others, from all over the tree, as jobs. then it hashes those, several
// at a time. last, it builds each directory's node from what came out.
//
// hashing isn't done a directory at a time because most directories hold
// few files, which leaves little to do at once. on an exFAT SSD over USB,
// where opening a file takes a round trip to the drive, small files in
// directories of 17 or more went at 2,100 a second one at a time, and at
// 11,700 a second 8 at a time. in directories of up to 4, at 1,100 and 2,600.

/// A directory being scanned.
struct DirScan {
    fs::path path;
    /// Its path relative to the scanned directory, for progress.
    std::string dir;
    const Listing *listing = nullptr;
    std::optional<xitdb::ReadSortedMap> prevEntries;
    // by entry of the listing
    std::vector<std::optional<Node>> scanned;
    std::vector<std::error_code> errors;
    /// Null for files.
    std::vector<std::unique_ptr<DirScan>> dirs;
};

/// The file's previous node when it can be kept, its new node when it
/// isn't hashed, or else the job that hashes it.
std::variant<StoredNode, FileNode, HashJob> scanFile(DirScan &dir, size_t index, const Listing::Entry &entry,
                                                     const OptionalCursor &prev, const ScanOptions &options) {
    HashJob job{&dir, index, dir.path / entry.name, {}, {}};
    job.file.size = entry.size;
    job.file.mtime = entry.mtime;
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

/// Goes through the listing of the directory at `path` and of those inside
/// it, and adds the files that have to be hashed to `work`: a directory's
/// own after those of its subdirectories.
std::unique_ptr<DirScan> planDir(const fs::path &path, std::string dir, const Listing &listing,
                                 const OptionalCursor &prev, const ScanOptions &options, std::vector<HashJob> &work) {
    if (options.progress) options.progress->enter(dir);
    auto scan = std::make_unique<DirScan>();
    scan->path = path;
    scan->dir = std::move(dir);
    scan->listing = &listing;
    if (prev && isDir(*prev)) scan->prevEntries.emplace(*prev);

    const std::vector<Listing::Entry> &entries = listing.entries;
    scan->scanned.resize(entries.size());
    scan->errors.resize(entries.size());
    scan->dirs.resize(entries.size());
    std::vector<HashJob> own;
    for (size_t i = 0; i < entries.size(); i++) {
        const Listing::Entry &entry = entries[i];
        scan->errors[i] = entry.ec;
        if (entry.ec) {
            // without somewhere to report it, the scan fails: before it
            // hashes anything, rather than after
            if (!options.skipped) throw fs::filesystem_error("Cannot read", path / entry.name, entry.ec);
            // a file that couldn't be listed whole is done with too
            if (!entry.isDir && options.progress) options.progress->addFile();
            continue;
        }
        const OptionalCursor prevChild = scan->prevEntries ? scan->prevEntries->getCursor(entry.name) : std::nullopt;
        if (entry.isDir) {
            std::string childDir = scan->dir.empty() ? entry.name : scan->dir + "/" + entry.name;
            scan->dirs[i] = planDir(path / entry.name, std::move(childDir), *entry.listing, prevChild, options, work);
        } else {
            // a file counts once it's done with, so that the share of the
            // listed files that are done is how far the scan has got. one
            // that has to be hashed is done once it is.
            auto result = scanFile(*scan, i, entry, prevChild, options);
            if (auto *stored = std::get_if<StoredNode>(&result)) {
                scan->scanned[i] = *stored;
                if (options.progress) options.progress->addFile();
            } else if (auto *file = std::get_if<FileNode>(&result)) {
                scan->scanned[i] = std::move(*file);
                if (options.progress) options.progress->addFile();
            } else {
                own.push_back(std::move(std::get<HashJob>(result)));
            }
        }
    }
    for (HashJob &job : own) work.push_back(std::move(job));
    return scan;
}

/// Runs every job, `options.jobs` at a time. They are only file reads and
/// hashing, so they share nothing.
///
/// Small files and the others are taken from two queues, each in the order
/// of the tree, by workers that prefer the small ones, except for a quarter
/// of them. What a small file costs is a round trip to the drive to open
/// it, which fits in between the reads of larger files: on an exFAT SSD
/// over USB, 4,000 small files and 1 GB of files of a few MiB took 0.30 and
/// 3.22 s apart, and 3.28 s at the same time.
void runAll(std::vector<HashJob> &work, const ScanOptions &options) {
    std::vector<HashJob *> small, large;
    for (HashJob &job : work) (job.file.size <= options.smallUpTo ? small : large).push_back(&job);

    const unsigned jobs = std::max(options.jobs, 1u);
    // how many workers read large files while there are small ones left.
    // more of them didn't read from that drive any faster.
    const unsigned readers = std::max(jobs / 4, 1u);
    std::mutex mutex;
    size_t nextSmall = 0, nextLarge = 0;
    unsigned reading = 0;
    const DirScan *shown = nullptr;

    const auto worker = [&] {
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            const bool moreSmall = nextSmall < small.size(), moreLarge = nextLarge < large.size();
            const bool takeLarge = moreLarge && (reading < readers || !moreSmall);
            if (!takeLarge && !moreSmall) return;
            HashJob &job = takeLarge ? *large[nextLarge++] : *small[nextSmall++];
            if (takeLarge) reading++;
            // the directory of the large file being read, where most of the
            // time goes, or of the small one once those are done with
            if (options.progress && job.dir != shown && (takeLarge || nextLarge == large.size())) {
                shown = job.dir;
                options.progress->show(job.dir->dir);
            }

            lock.unlock();
            job.run(options);
            lock.lock();
            if (takeLarge) reading--;
        }
    };
    std::vector<std::thread> pool;
    try {
        const size_t threads = std::min<size_t>(jobs, work.size());
        pool.reserve(threads);
        for (size_t i = 1; i < threads; i++) pool.emplace_back(worker);
    } catch (const std::exception &) {
        // out of threads (or memory for them): the ones that did start, and
        // this one, still get through all the jobs
    }
    worker();
    for (std::thread &thread : pool) thread.join();
}

/// The node of a directory whose files are all hashed.
Node finishDir(DirScan &scan, const ScanOptions &options) {
    const std::vector<Listing::Entry> &entries = scan.listing->entries;
    // subdirectories first, so that what was skipped inside them is
    // reported before what was skipped here
    for (size_t i = 0; i < entries.size(); i++) {
        if (scan.dirs[i]) scan.scanned[i] = finishDir(*scan.dirs[i], options);
    }

    DirNode node;
    if (scan.prevEntries) node.base = scan.prevEntries->slot();
    std::vector<std::string> names;
    for (size_t i = 0; i < entries.size(); i++) {
        if (scan.errors[i]) {
            const fs::path childPath = scan.path / entries[i].name;
            if (!options.skipped) throw fs::filesystem_error("Cannot read", childPath, scan.errors[i]);
            // left out of `names`, so a previous version is removed below
            options.skipped->push_back({childPath, scan.errors[i].message()});
            continue;
        }
        // an unchanged child is already in the base
        if (!std::holds_alternative<StoredNode>(*scan.scanned[i])) {
            node.puts.push_back({entries[i].name, std::move(*scan.scanned[i])});
        }
        names.push_back(entries[i].name);
    }

    if (scan.prevEntries) {
        // whatever the base has that the directory no longer does
        for (const xitdb::ReadCursor &entry : scan.prevEntries->iterator()) {
            std::string name = entry.readKeyValuePair().keyCursor.readBytes();
            if (!std::binary_search(names.begin(), names.end(), name)) node.removes.push_back(std::move(name));
        }
        if (node.puts.empty() && node.removes.empty()) return StoredNode{*node.base};
    }
    return node;
}

} // namespace

Node scan(const fs::path &dir, const OptionalCursor &prev, const ScanOptions &options) {
    Listing listing;
    if (options.progress) options.progress->setListing(true);
    const std::error_code ec = listTree(dir, listing, options);
    if (options.progress) options.progress->setListing(false);
    if (ec) throw fs::filesystem_error("Cannot read", dir, ec);

    std::vector<HashJob> work;
    const std::unique_ptr<DirScan> root = planDir(dir, "", listing, prev, options, work);
    runAll(work, options);
    for (HashJob &job : work) {
        if (job.ec) {
            job.dir->errors[job.child] = job.ec;
        } else {
            job.dir->scanned[job.child] = std::move(job.file);
        }
    }
    return finishDir(*root, options);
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
