#include "cli.hpp"

#include <iostream>

#if defined(__APPLE__) || defined(__unix__)
#include <unistd.h>
#endif

int main(int argc, char **argv) {
    // progress is only shown on a terminal, not in a file or a pipe
    std::ostream *progress = nullptr;
#if defined(__APPLE__) || defined(__unix__)
    if (isatty(STDERR_FILENO)) progress = &std::cerr;
#endif
    return snap::run({argv + 1, argv + argc}, std::cout, std::cerr, std::nullopt, progress);
}
