#include "cli.hpp"

#include "store.hpp"
#include "tree.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>

namespace snap {

const char *const usage =
    "usage: snap [--db FILE] COMMAND [ARGS]\n"
    "\n"
    "  take [--full-hash] [--jobs N] [DIR]\n"
    "                       snapshot DIR (default: current directory) and\n"
    "                       summarize what changed since its previous snapshot.\n"
    "                       Files over 64 MiB get a sampled hash of 64 KiB from\n"
    "                       every 10 MiB, unless --full-hash. N files (default 4)\n"
    "                       are hashed at a time.\n"
    "  list                 list snapshots\n"
    "  ls [--at ID] [PATH]  list PATH inside snapshot ID (default: latest, root)\n"
    "  diff ID ID           compare two snapshots\n"
    "\n"
    "The database defaults to $SNAP_DB, then ~/.snap-cpp.xdb.";

namespace {

struct Options {
    std::optional<std::string> db;
    std::optional<std::string> at;
    bool fullHash = false;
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
        } else if (args[i] == "--full-hash") {
            options.fullHash = true;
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

int takeCommand(Store &store, const std::vector<std::string> &params, ScanOptions options, std::optional<int64_t> now,
                std::ostream &out, std::ostream &err) {
    // what can't be read, such as the directories that macOS protects at
    // the top of a volume, is left out of the snapshot and listed after it
    std::vector<Skipped> skipped;
    options.skipped = &skipped;
    const uint64_t id = store.take(params.empty() ? "." : params[0], now, options);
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

int lsCommand(Store &store, const std::vector<std::string> &params, const std::optional<std::string> &at,
              std::ostream &out, std::ostream &err) {
    const std::string path = params.empty() ? "" : params[0];

    const auto snapshot = selectSnapshot(store, at);
    if (!snapshot) {
        err << "No snapshot " << at.value_or("yet") << "\n";
        return 1;
    }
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

int run(const std::vector<std::string> &args, std::ostream &out, std::ostream &err, std::optional<int64_t> now) {
    const Options options = parseArgs(args);
    std::string command;
    std::vector<std::string> params = options.args;
    if (!params.empty()) {
        command = params.front();
        params.erase(params.begin());
    }

    const bool known = command == "take" || command == "list" || command == "ls" || command == "diff";
    ScanOptions scanOptions;
    scanOptions.fullHash = options.fullHash;
    std::optional<uint64_t> jobs;
    if (options.jobs) jobs = parseId(*options.jobs);
    if (jobs) scanOptions.jobs = static_cast<unsigned>(std::min<uint64_t>(*jobs, 256));
    const bool badJobs = options.jobs && (!jobs || *jobs == 0);
    if (!known || (command == "diff" && params.size() != 2) || badJobs) {
        err << usage << "\n";
        return 2;
    }

    const std::string db = options.db.value_or(defaultDb());
    try {
        // only `take` writes. the other commands don't even lock the file,
        // so they work while a `take` is running elsewhere.
        Store store(db, command == "take" ? Store::Mode::ReadWrite : Store::Mode::ReadOnly);
        if (command == "take") return takeCommand(store, params, scanOptions, now, out, err);
        if (command == "list") return listCommand(store, out);
        if (command == "ls") return lsCommand(store, params, options.at, out, err);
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
