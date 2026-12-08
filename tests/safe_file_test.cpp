// Unit tests for the bounded safe-open helper. No framework, no llama.
#include "nrvna/safe_file.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace nrvna;
namespace fs = std::filesystem;

namespace {
int failures = 0;

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        ++failures; \
    } \
} while (0)

void writeFile(const fs::path& path, const std::string& content) {
    std::ofstream file(path, std::ios::binary);
    file << content;
}

// A unique directory per run, removed on every exit path. A fixed path could
// delete an unrelated directory or collide with a concurrent run.
struct TempRoot {
    fs::path path;

    TempRoot() {
        std::string pattern = (fs::temp_directory_path() /
                               "nrvna_safe_file_test_XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) return;
        path = pattern;
    }

    ~TempRoot() {
        if (path.empty()) return;
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
}

int main() {
    TempRoot root;
    if (root.path.empty()) {
        std::fprintf(stderr, "FAIL: cannot create a temporary directory\n");
        return 1;
    }

    std::string error;
    std::vector<unsigned char> data;

    // An ordinary file returns its exact bytes.
    const auto file = root.path / "plain.bin";
    writeFile(file, "abc");
    CHECK(readBoundedRegularFile(file, 1024, data, error));
    CHECK(std::string(data.begin(), data.end()) == "abc");
    CHECK(error.empty());

    // The size limit is checked from fstat, before any allocation.
    error.clear();
    CHECK(!readBoundedRegularFile(file, 2, data, error));
    CHECK(!error.empty());

    // Empty and missing files are rejected.
    const auto empty = root.path / "empty.bin";
    writeFile(empty, "");
    CHECK(!readBoundedRegularFile(empty, 1024, data, error));
    CHECK(!readBoundedRegularFile(root.path / "missing.bin", 1024, data, error));

    // A symlink is not followed.
    const auto link = root.path / "link.bin";
    std::error_code ec;
    fs::create_symlink(file, link, ec);
    CHECK(!ec);
    CHECK(!readBoundedRegularFile(link, 1024, data, error));

    // A FIFO with no writer is rejected without blocking.
    const auto fifo = root.path / "pipe.bin";
    CHECK(::mkfifo(fifo.c_str(), 0600) == 0);
    const auto start = std::chrono::steady_clock::now();
    CHECK(!readBoundedRegularFile(fifo, 1024, data, error));
    const auto elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    CHECK(elapsed < 2.0);

    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    return 0;
}
