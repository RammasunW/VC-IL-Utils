#pragma once

#include "jp_movie.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace jp {
template<class Write>
void WriteMovieAtomically(const std::filesystem::path& path, const Write& write, bool replace = false) {
    auto temporary = path;
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    try {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        write(output);
        output.close();
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!output || !MoveFileExW(temporary.c_str(), path.c_str(), flags))
            throw std::runtime_error("Movie could not be saved. Check the destination and try again.");
    } catch (...) {
        DeleteFileW(temporary.c_str());
        throw;
    }
}

inline void WriteMovieFile(const std::filesystem::path& path, const tas::Movie& movie, bool replace = false) {
    WriteMovieAtomically(path, [&](std::ostream& output) { tas::WriteMovie(output, movie); }, replace);
}
}
