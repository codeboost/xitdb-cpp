// The command line. See `usage`.
#ifndef SNAP_CLI_HPP
#define SNAP_CLI_HPP

#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace snap {

extern const char *const usage;

/// Runs the command line `args` (without the program's name) and returns
/// the exit code. `now` is the time that `take` records, in milliseconds
/// since the epoch, which defaults to the current time.
int run(const std::vector<std::string> &args, std::ostream &out, std::ostream &err,
        std::optional<int64_t> now = std::nullopt);

} // namespace snap

#endif // SNAP_CLI_HPP
