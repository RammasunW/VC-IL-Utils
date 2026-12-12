#include "replay.h"

#include <fstream>
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: tas-compare baseline.vctas candidate.vctas\n";
        return 2;
    }
    try {
        std::ifstream baseline(argv[1], std::ios::binary);
        std::ifstream candidate(argv[2], std::ios::binary);
        if (!baseline || !candidate)
            throw std::runtime_error("Could not open both movies");
        return tas::Compare(std::cout, tas::ReadMovie(baseline),
                            tas::ReadMovie(candidate)) ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
