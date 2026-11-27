#include "cli.hpp"

#include "store.hpp"
#include "tree.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>

#if defined(__APPLE__) || defined(__unix__)
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace snap {

const char *const usage =
    "usage: snap [--db FILE] COMMAND [ARGS]\n"
    "\n"
    "  take [--full-hash | --no-hash] [--jobs N] [DIR]\n"
    "                       snapshot DIR (default: current directory) and\n"
    "                       summarize what changed since its previous snapshot.\n"
    "                       Files over 16 MiB get a sampled hash of 64 KiB from\n"
    "                       every 10 MiB, unless --full-hash. --no-hash records\n"
    "                       only sizes and mtimes. N files (default 8) are\n"
    "                       hashed at a time.\n"
    "  list                 list snapshots\n"
    "  ls                   list the directories that have snapshots, and the\n"
    "                       latest snapshot of each\n"
    "  ls PATH              list PATH, a directory or file on disk, in the\n"
    "                       latest snapshot of a directory that holds it\n"
    "  ls --at ID [PATH]    list PATH inside snapshot ID (default: its root)\n"
    "  ls --root DIR [PATH] list PATH inside the latest snapshot of DIR\n"
    "  diff ID ID           compare two snapshots\n"
    "\n"
    "The database defaults to $SNAP_DB, then ~/.snap-cpp.xdb.";

namespace {

struct Options {
    std::optional<std::string> db;
    std::optional<std::string> at;
    std::optional<std::string> root;
    bool fullHash = false;
    bool noHash = false;
    std::optional<std::string> jobs;
    std::vector<std::string> args;
};

Options parseArgs(const std::vector<std::string> &args) {
    Options options;
    for (size_t i = 0; i < args.size(); i++) {
        const bool hasValue = i + 1 < args.size();
        if (args[i] == "--db" && hasValue) {
            options.db = args[++i];
        } else if (args[i] == "--at" && hasValue) {
            options.at = args[++i];
        } else if (args[i] == "--root" && hasValue) {
            options.root = args[++i];
        } else if (args[i] == "--full-hash") {
            options.fullHash = true;
        } else if (args[i] == "--no-hash") {
            options.noHash = true;
        } else if (args[i] == "--jobs" && hasValue) {
            options.jobs = args[++i];
        } else {
            options.args.push_back(args[i]);
        }
    }
    return options;
}

// not ~/.snap.xdb, which is where the Clojure version of snap keeps its
// database. the two can't read each other's files.
std::string defaultDb() {
    if (const char *db = std::getenv("SNAP_DB")) return db;
    if (const char *home = std::getenv("HOME")) return std::string(home) + "/.snap-cpp.xdb";
    return ".snap-cpp.xdb";
}

std::optional<uint64_t> parseId(const std::string &text) {
    uint64_t id = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
    if (error != std::errc() || end != text.data() + text.size()) return std::nullopt;
    return id;
}

/// Such as 2026-09-15T16:20:37.300Z.
std::string formatTime(int64_t epochMillis) {
    using namespace std::chrono;
    const sys_time<milliseconds> time{milliseconds{epochMillis}};
    const sys_days day = floor<days>(time);
    const year_month_day date{day};
    const hh_mm_ss<milliseconds> clock{time - day};

    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ", static_cast<int>(date.year()),
                  static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()),
                  static_cast<int>(clock.hours().count()), static_cast<int>(clock.minutes().count()),
                  static_cast<int>(clock.seconds().count()), static_cast<int>(clock.subseconds().count()));
    return buffer;
}

std::string plural(uint64_t n, const char *singular, const char *plural) {
    return std::to_string(n) + " " + (n == 1 ? singular : plural);
}

/// How much work a diff did, such as "Compared 2 directories, skipped 10
/// shared subtrees."
std::string comparisonSummary(const Diff &diff) {
    return "Compared " + plural(diff.compared, "directory", "directories") + ", skipped " +
           plural(diff.skipped, "shared subtree", "shared subtrees") + ".";
}

/// Changes counted by kind, such as "1 added, 2 modified", or "no changes".
std::string changeCounts(const std::vector<Change> &changes) {
    std::string result;
    const std::pair<ChangeKind, const char *> kinds[] = {
        {ChangeKind::Added, "added"}, {ChangeKind::Modified, "modified"}, {ChangeKind::Removed, "removed"}};
    for (const auto &[kind, label] : kinds) {
        uint64_t count = 0;
        for (const Change &change : changes) count += change.kind == kind;
        if (count == 0) continue;
        if (!result.empty()) result += ", ";
        result += std::to_string(count) + " " + label;
    }
    return result.empty() ? "no changes" : result;
}

/// Snapshot `at`, or the latest one when `at` isn't given.
std::optional<Snapshot> selectSnapshot(Store &store, const std::optional<std::string> &at) {
    if (at) {
        const auto id = parseId(*at);
        return id ? store.snapshot(*id) : std::nullopt;
    }
    std::vector<Snapshot> all = store.snapshots();
    if (all.empty()) return std::nullopt;
    return std::move(all.back());
}

/// `dir` the way take() records a snapshot's root: absolute, without
/// symbolic links or a trailing slash. `dir` need not exist, as the drive
/// it was on may not be mounted.
std::string rootPath(const std::string &dir) {
    fs::path path = fs::absolute(dir).lexically_normal();
    if (!path.has_filename() && path != path.root_path()) path = path.parent_path();
    return fs::weakly_canonical(path).string();
}

/// The width of the terminal on stderr, or 80 when it can't be told.
size_t terminalWidth() {
#if defined(__APPLE__) || defined(__unix__)
    winsize size{};
    if (ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) return size.ws_col;
#endif
    return 80;
}

/// Like 999 B, 1.5 kB or 3.4 GB.
std::string formatBytes(double bytes) {
    if (bytes < 1000) return std::to_string(static_cast<uint64_t>(bytes)) + " B";
    const char *const units[] = {"kB", "MB", "GB", "TB", "PB"};
    size_t unit = 0;
    bytes /= 1000;
    while (bytes >= 1000 && unit + 1 < std::size(units)) {
        bytes /= 1000;
        unit++;
    }
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f %s", bytes, units[unit]);
    return buffer;
}

int takeCommand(Store &store, const std::vector<std::string> &params, ScanOptions options, std::optional<int64_t> now,
                std::ostream &out, std::ostream &err, std::ostream *terminal) {
    // what can't be read, such as the directories that macOS protects at
    // the top of a volume, is left out of the snapshot and listed after it
    std::vector<Skipped> skipped;
    options.skipped = &skipped;

    ScanProgress progress;
    options.progress = &progress;
    const auto started = std::chrono::steady_clock::now();
    std::optional<ProgressReporter> reporter;
    if (terminal) {
        reporter.emplace(progress, *terminal, std::function<size_t()>(terminalWidth));
        reporter->start(std::chrono::milliseconds(500), std::chrono::milliseconds(250));
    }
    const uint64_t id = store.take(params.empty() ? "." : params[0], now, options);
    // the progress line becomes the summary, before anything else is printed
    if (reporter) {
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        reporter->finish(summaryLine(progress.counts(), seconds, progress.listingSeconds()));
        reporter.reset();
    }

    const Snapshot snapshot = *store.snapshot(id);
    out << "Snapshot " << id << " of " << snapshot.root << "\n";

    if (const auto previous = store.previousSnapshot(id)) {
        const Diff result = diff(previous->tree, snapshot.tree);
        out << "Since snapshot " << previous->id << ": " << changeCounts(result.changes) << ". "
            << comparisonSummary(result) << "\n";
    }
    for (const Skipped &entry : skipped) err << "Skipped " << entry.path.string() << ": " << entry.reason << "\n";
    return 0;
}

int listCommand(Store &store, std::ostream &out) {
    for (const Snapshot &snapshot : store.snapshots()) {
        out << snapshot.id << "  " << formatTime(snapshot.takenAt) << "  " << snapshot.root << "\n";
    }
    return 0;
}

std::string entryLine(const std::string &name, const xitdb::ReadCursor &node) {
    char columns[64];
    if (isDir(node)) {
        std::snprintf(columns, sizeof columns, "%10s  %-24s  ", "-", "");
        return columns + name + "/";
    }
    const FileNode file = readFile(node);
    std::snprintf(columns, sizeof columns, "%10llu  %s  ", static_cast<unsigned long long>(file.size),
                  formatTime(file.mtime).c_str());
    return columns + name;
}

/// `path` relative to directory `root`, both absolute: "" for `root`
/// itself, or nothing when `path` isn't inside it.
std::optional<std::string> pathInside(const std::string &root, const std::string &path) {
    if (path == root) return "";
    if (root.empty() || path.compare(0, root.size(), root) != 0) return std::nullopt;
    if (root.back() == '/') return path.substr(root.size());
    if (path.size() > root.size() && path[root.size()] == '/') return path.substr(root.size() + 1);
    return std::nullopt;
}

/// The directories that have snapshots, each with its latest one.
int listRoots(Store &store, std::ostream &out, std::ostream &err) {
    const std::vector<Snapshot> latest = store.latestSnapshots();
    if (latest.empty()) {
        err << "No snapshot yet\n";
        return 1;
    }
    for (const Snapshot &snapshot : latest) {
        const bool slash = !snapshot.root.empty() && snapshot.root.back() == '/';
        out << snapshot.id << "  " << formatTime(snapshot.takenAt) << "  " << snapshot.root << (slash ? "" : "/") << "\n";
    }
    return 0;
}

int lsCommand(Store &store, const std::vector<std::string> &params, const std::optional<std::string> &at,
              const std::optional<std::string> &root, std::ostream &out, std::ostream &err) {
    // the path inside the snapshot
    std::string path = params.empty() ? "" : params[0];

    std::optional<Snapshot> snapshot;
    if (root) {
        const std::string rootDir = rootPath(*root);
        snapshot = store.latestSnapshot(rootDir);
        if (!snapshot) {
            err << "No snapshot of " << rootDir << "\n";
            return 1;
        }
    } else if (at) {
        snapshot = selectSnapshot(store, at);
        if (!snapshot) {
            err << "No snapshot " << *at << "\n";
            return 1;
        }
    } else if (params.empty()) {
        return listRoots(store, out, err);
    } else {
        // a path on disk, in the latest snapshot of the innermost directory
        // that has it
        const std::string target = rootPath(params[0]);
        for (Snapshot &candidate : store.latestSnapshots()) {
            const auto inside = pathInside(candidate.root, target);
            if (!inside || (snapshot && snapshot->root.size() >= candidate.root.size())) continue;
            path = *inside;
            snapshot = std::move(candidate);
        }
        if (!snapshot) {
            err << "No snapshot of " << target << "\n";
            return 1;
        }
    }
    // a database can hold snapshots of several directories, so say which
    out << "Snapshot " << snapshot->id << " of " << snapshot->root << "\n";

    const auto node = nodeAt(snapshot->tree, path);
    if (!node) {
        err << "No such path: " << path << "\n";
        return 1;
    }

    if (isDir(*node)) {
        for (const auto &[name, child] : readDir(*node)) out << entryLine(name, child) << "\n";
    } else {
        out << entryLine(path, *node) << "\n";
    }
    return 0;
}

int diffCommand(Store &store, const std::string &from, const std::string &to, std::ostream &out, std::ostream &err) {
    const auto a = selectSnapshot(store, from);
    const auto b = selectSnapshot(store, to);
    if (!a || !b) {
        err << "No snapshot " << (a ? to : from) << "\n";
        return 1;
    }

    const Diff result = diff(a->tree, b->tree);
    for (const Change &change : result.changes) {
        const char code = change.kind == ChangeKind::Added ? 'A' : change.kind == ChangeKind::Removed ? 'D' : 'M';
        out << code << "  " << change.path << "\n";
    }
    out << (result.changes.empty() ? "No changes" : plural(result.changes.size(), "change", "changes")) << ". "
        << comparisonSummary(result) << "\n";
    return 0;
}

} // namespace

namespace {

/// Like 1.23 s, 12.3 s or 1 min 15.5 s.
std::string formatSeconds(double seconds) {
    char buffer[64];
    if (seconds < 10) {
        std::snprintf(buffer, sizeof buffer, "%.2f s", seconds);
    } else if (seconds < 60) {
        std::snprintf(buffer, sizeof buffer, "%.1f s", seconds);
    } else {
        const auto minutes = static_cast<uint64_t>(seconds / 60);
        std::snprintf(buffer, sizeof buffer, "%llu min %.1f s", static_cast<unsigned long long>(minutes),
                      seconds - static_cast<double>(minutes) * 60);
    }
    return buffer;
}

} // namespace

std::string summaryLine(const ProgressCounts &counts, double seconds, double listingSeconds) {
    std::string line = "Scanned " + plural(counts.files, "file", "files") + " in " +
                       plural(counts.dirs, "directory", "directories") + ", hashed " + std::to_string(counts.hashed) +
                       " (" + formatBytes(static_cast<double>(counts.bytes));
    const double scanning = seconds - listingSeconds;
    if (counts.bytes > 0 && scanning > 0) line += ", avg " + formatBytes(static_cast<double>(counts.bytes) / scanning) + "/s";
    return line + ") in " + formatSeconds(seconds) + " (listing " + formatSeconds(listingSeconds) + ")";
}

std::string progressLine(const ProgressCounts &counts, double bytesPerSecond, const std::string &dir, size_t width) {
    // the last column is left free, as writing there wraps on some terminals
    const size_t max = width > 0 ? width - 1 : 0;
    if (counts.listing) {
        const std::string line = "Listing: " + plural(counts.listedFiles, "file", "files") + " in " +
                                 plural(counts.listedDirs, "directory", "directories");
        return line.substr(0, max);
    }

    // the tree is listed before it's scanned, so the scan knows how many
    // files there are to go through. rounded down: 100% is all of them.
    std::string line;
    if (counts.listedFiles > 0) {
        const uint64_t tenths = std::min<uint64_t>(counts.files, counts.listedFiles) * 1000 / counts.listedFiles;
        line = std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "%  Scanned " +
               std::to_string(counts.files) + " of " + plural(counts.listedFiles, "file", "files");
    } else {
        line = "Scanned " + plural(counts.files, "file", "files");
    }
    line += " in " + plural(counts.dirs, "directory", "directories") + ", hashed " + std::to_string(counts.hashed) +
            " (" + formatBytes(static_cast<double>(counts.bytes));
    if (bytesPerSecond > 0) line += ", avg " + formatBytes(bytesPerSecond) + "/s";
    line += ")";

    if (line.size() >= max) return line.substr(0, max);
    const size_t room = max - line.size();
    if (dir.empty() || room < 6) return line;

    // the directory, one character at a time: UTF-8 sequences stay whole,
    // so that a cut can't split one, and control characters, which could
    // move the cursor, become '?', as do bytes that aren't valid UTF-8.
    // telling how many columns a character takes needs Unicode tables, so
    // any outside ASCII counts as 2, the most it can take: the line may
    // come out short, but never wraps.
    std::vector<std::string> chars;
    size_t columns = 0;
    for (size_t i = 0; i < dir.size();) {
        const auto byte = static_cast<unsigned char>(dir[i]);
        const size_t len = byte < 0x80 ? 1 : byte >= 0xc2 && byte <= 0xdf ? 2 : byte >= 0xe0 && byte <= 0xef ? 3
                                                                       : byte >= 0xf0 && byte <= 0xf4 ? 4
                                                                                                      : 0;
        bool valid = len > 0 && i + len <= dir.size();
        for (size_t j = 1; valid && j < len; j++) valid = (static_cast<unsigned char>(dir[i + j]) & 0xc0) == 0x80;
        if (!valid || byte < 0x20 || byte == 0x7f) {
            chars.emplace_back("?");
            i++;
        } else {
            chars.push_back(dir.substr(i, len));
            i += len;
        }
        columns += chars.back().size() == 1 ? 1 : 2;
    }
    const auto columnsOf = [](const std::string &ch) -> size_t { return ch.size() == 1 ? 1 : 2; };

    line += "  ";
    if (columns + 2 <= room) {
        for (const std::string &ch : chars) line += ch;
        return line;
    }
    // as many characters from the end as fit after "..."
    size_t first = chars.size(), used = 0;
    while (first > 0 && used + columnsOf(chars[first - 1]) <= room - 5) used += columnsOf(chars[--first]);
    line += "...";
    for (size_t i = first; i < chars.size(); i++) line += chars[i];
    return line;
}

ProgressReporter::ProgressReporter(const ScanProgress &progress, std::ostream &terminal, std::function<size_t()> width)
    : progress_(progress), terminal_(terminal), width_(std::move(width)) {}

ProgressReporter::~ProgressReporter() {
    stop();
    if (drawn_) terminal_ << "\r\x1b[K" << std::flush;
}

void ProgressReporter::stop() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    stopping_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void ProgressReporter::finish(const std::string &summary) {
    stop();
    if (drawn_) terminal_ << "\r\x1b[K";
    terminal_ << summary << "\n" << std::flush;
    // nothing left for the destructor to clear
    drawn_ = false;
}

void ProgressReporter::start(std::chrono::milliseconds delay, std::chrono::milliseconds interval) {
    thread_ = std::thread([this, delay, interval] {
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopping_.wait_for(lock, delay, [this] { return stopped_; })) return;
        while (true) {
            lock.unlock();
            draw();
            lock.lock();
            if (stopping_.wait_for(lock, interval, [this] { return stopped_; })) return;
        }
    });
}

void ProgressReporter::draw() {
    const ProgressCounts counts = progress_.counts();
    const std::string dir = progress_.dir();
    // the average since the scan started, which settles, rather than the
    // speed since the last draw, which swings between files. over less
    // than a second, even the average swings, so it waits.
    const double seconds = progress_.scanSeconds();
    const double speed = seconds >= 1 ? static_cast<double>(counts.bytes) / seconds : 0;
    const std::lock_guard<std::mutex> lock(mutex_);
    // back to the start of the line, and erase it
    terminal_ << "\r\x1b[K" << progressLine(counts, speed, dir, width_()) << std::flush;
    drawn_ = true;
}

int run(const std::vector<std::string> &args, std::ostream &out, std::ostream &err, std::optional<int64_t> now,
        std::ostream *progress) {
    const Options options = parseArgs(args);
    std::string command;
    std::vector<std::string> params = options.args;
    if (!params.empty()) {
        command = params.front();
        params.erase(params.begin());
    }

    const bool known = command == "take" || command == "list" || command == "ls" || command == "diff";
    ScanOptions scanOptions;
    if (options.fullHash) scanOptions.hashing = Hashing::Full;
    if (options.noHash) scanOptions.hashing = Hashing::None;
    std::optional<uint64_t> jobs;
    if (options.jobs) jobs = parseId(*options.jobs);
    if (jobs) scanOptions.jobs = static_cast<unsigned>(std::min<uint64_t>(*jobs, 256));
    const bool badJobs = options.jobs && (!jobs || *jobs == 0);
    if (!known || (command == "diff" && params.size() != 2) || badJobs || (options.fullHash && options.noHash) ||
        (options.at && options.root)) {
        err << usage << "\n";
        return 2;
    }

    const std::string db = options.db.value_or(defaultDb());
    try {
        // only `take` writes. the other commands don't even lock the file,
        // so they work while a `take` is running elsewhere.
        Store store(db, command == "take" ? Store::Mode::ReadWrite : Store::Mode::ReadOnly);
        if (command == "take") return takeCommand(store, params, scanOptions, now, out, err, progress);
        if (command == "list") return listCommand(store, out);
        if (command == "ls") return lsCommand(store, params, options.at, options.root, out, err);
        return diffCommand(store, params[0], params[1], out, err);
    } catch (const xitdb::Error &error) {
        err << "xitdb error: " << error.what() << " (database: " << db << ")\n";
        return 1;
    } catch (const std::exception &error) {
        err << error.what() << "\n";
        return 1;
    }
}

} // namespace snap
