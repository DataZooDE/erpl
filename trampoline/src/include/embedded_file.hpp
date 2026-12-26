#pragma once

// Writes the files embedded in the trampoline to disk.
//
// Every process that loads ERPL extracts the same files to the same directory, and maps
// them as shared libraries. Opening such a file for writing truncates it in place, which
// pulls the pages out from under every OTHER process that has it mapped: that process
// then dies with SIGBUS, or with SIGSEGV when it jumps through a table that was read
// back without its relocations -- while it runs, or in the destructors at exit. So a file
// that is already right is left alone, and any other file is replaced as a whole: written
// under a temporary name next to the target and then renamed over it. A process that maps
// the old file keeps the old file.

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace erpl {

inline bool FileHasContent(const std::string &filename, const char *data, std::size_t size)
{
    std::ifstream ifs(filename, std::ios::binary | std::ios::ate);
    if (!ifs || ifs.tellg() != static_cast<std::streamoff>(size)) {
        return false;
    }
    ifs.seekg(0);
    std::vector<char> buffer(1 << 20);
    for (std::size_t done = 0; done < size;) {
        auto n = size - done < buffer.size() ? size - done : buffer.size();
        if (!ifs.read(buffer.data(), static_cast<std::streamsize>(n)) || std::memcmp(buffer.data(), data + done, n) != 0) {
            return false;
        }
        done += n;
    }
    return true;
}

inline void WriteEmbeddedFile(const std::string &filename, const char *data, std::size_t size)
{
    if (FileHasContent(filename, data, size)) {
        return;
    }

    // Random, not the process id: containers that share a volume can share process ids.
    std::random_device random;
    auto temporary = filename + ".tmp" + std::to_string(random()) + std::to_string(random());
    {
        std::ofstream ofs(temporary, std::ios::binary);
        if (!ofs) {
            throw std::runtime_error("Failed to open file: " + temporary);
        }
        ofs.write(data, static_cast<std::streamsize>(size));
        ofs.close();
        if (!ofs) {
            std::remove(temporary.c_str());
            throw std::runtime_error("Failed to write file (disk full?): " + filename);
        }
    }

#ifdef _WIN32
    // Windows refuses to replace a DLL another process has loaded.
    bool replaced = MoveFileExA(temporary.c_str(), filename.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    bool replaced = std::rename(temporary.c_str(), filename.c_str()) == 0;
#endif
    if (!replaced) {
        std::remove(temporary.c_str());
        throw std::runtime_error("Failed to replace file (in use by another process with another ERPL version?): " +
                                 filename);
    }
}

} // namespace erpl
