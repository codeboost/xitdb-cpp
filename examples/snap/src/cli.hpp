// The command line. See `usage`.
#ifndef SNAP_CLI_HPP
#define SNAP_CLI_HPP

#include "tree.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

namespace snap {

extern const char *const usage;

/// Runs the command line `args` (without the program's name) and returns
/// the exit code. `now` is the time that `take` records, in milliseconds
/// since the epoch, which defaults to the current time. With `progress`, a
/// terminal, a `take` that lasts more than a moment shows its progress
/// there on a line that it redraws and finally clears.
int run(const std::vector<std::string> &args, std::ostream &out, std::ostream &err,
        std::optional<int64_t> now = std::nullopt, std::ostream *progress = nullptr);

/// Such as "Scanned 1234 files in 56 directories, hashed 12 (3.4 GB,
/// 450.0 MB/s)  footage/day3", cut to fit in `width` columns without
/// wrapping: first the start of the directory, then the end of the line.
/// Each character outside ASCII counts as 2 columns, as CJK ones take.
/// The speed is left out when it's 0.
std::string progressLine(const ProgressCounts &counts, double bytesPerSecond, const std::string &dir, size_t width);

/// What a finished scan did and how long it took, such as "Scanned 1234
/// files in 56 directories, hashed 12 (3.4 GB) in 12.3 s (listing 7.90 s)".
std::string summaryLine(const ProgressCounts &counts, double seconds, double listingSeconds);

/// Shows a ScanProgress on a terminal, as a single line that is drawn over
/// each time, and cleared when the reporter is destroyed.
class ProgressReporter {
public:
    /// `width` gives the terminal's width in columns, at each draw.
    ProgressReporter(const ScanProgress &progress, std::ostream &terminal, std::function<size_t()> width);
    ProgressReporter(const ScanProgress &progress, std::ostream &terminal, size_t width)
        : ProgressReporter(progress, terminal, [width] { return width; }) {}
    ~ProgressReporter();
    ProgressReporter(const ProgressReporter &) = delete;
    ProgressReporter &operator=(const ProgressReporter &) = delete;

    /// Redraws the line every `interval` from another thread, starting
    /// after `delay`, so that a quick scan shows nothing.
    void start(std::chrono::milliseconds delay, std::chrono::milliseconds interval);

    /// Draws the line now.
    void draw();

    /// Stops redrawing, and replaces the line with `summary`, which stays.
    void finish(const std::string &summary);

private:
    using Clock = std::chrono::steady_clock;

    void stop();

    const ScanProgress &progress_;
    std::ostream &terminal_;
    std::function<size_t()> width_;

    std::mutex mutex_;
    std::condition_variable stopping_;
    bool stopped_ = false;
    bool drawn_ = false;
    std::thread thread_;

    // for the speed: the bytes hashed at the previous draw, and when
    uint64_t lastBytes_ = 0;
    Clock::time_point lastTime_;
};

} // namespace snap

#endif // SNAP_CLI_HPP
