/*
 * nrvna - Model daemon (nrvnad)
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */

#include "nrvna/lifecycle.hpp"
#include "nrvna/contract.hpp"
#include "nrvna/flow.hpp"
#include "nrvna/logger.hpp"
#include "nrvna/meta.hpp"
#include "nrvna/runner.hpp"
#include "nrvna/server.hpp"
#include "nrvna/terminal.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <optional>

using namespace nrvna;

constexpr const char * VERSION = NRVNA_VERSION;

static volatile sig_atomic_t g_shutdown_requested = 0;
static std::filesystem::path g_models_dir;
static int g_workspace_lock_fd = -1;

namespace {
class MaintenanceLock {
public:
    explicit MaintenanceLock(const std::filesystem::path& workspace) {
        auto path = workspace / lifecycle::kLockFile;
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
        if (fd_ < 0) return;
        struct stat st{};
        if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode)) {
            (void)::close(fd_);
            fd_ = -1;
            return;
        }
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
                locked_ = true;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    ~MaintenanceLock() {
        if (fd_ >= 0) {
            if (locked_) (void)::flock(fd_, LOCK_UN);
            (void)::close(fd_);
        }
    }
    bool locked() const { return locked_; }
private:
    int fd_ = -1;
    bool locked_ = false;
};

std::uintmax_t attachmentBytes(const std::filesystem::path& path) {
    std::error_code ec;
    const auto rootStatus = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(rootStatus) || !std::filesystem::exists(rootStatus)) return 0;
    std::uintmax_t total = 0;
    if (std::filesystem::is_regular_file(rootStatus)) {
        const auto size = std::filesystem::file_size(path, ec);
        return ec ? 0 : size;
    }
    if (!std::filesystem::is_directory(rootStatus)) return 0;
    for (std::filesystem::recursive_directory_iterator it(path, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_symlink(ec) || ec) { ec.clear(); continue; }
        if (!it->is_regular_file(ec) || ec) { ec.clear(); continue; }
        const auto size = it->file_size(ec);
        if (!ec && size <= std::numeric_limits<std::uintmax_t>::max() - total) total += size;
        ec.clear();
    }
    return total;
}

bool attachmentExists(const std::filesystem::path& path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    return !ec && !std::filesystem::is_symlink(status) && std::filesystem::exists(status);
}

int cleanWorkspace(const std::filesystem::path& workspace, bool apply,
                   bool includeKept, bool includeFailed, bool json) {
    std::error_code ec;
    if (!std::filesystem::is_directory(workspace, ec) || ec) {
        std::cerr << "Error: workspace does not exist: " << workspace << "\n";
        return 1;
    }
    MaintenanceLock lock(workspace);
    if (!lock.locked()) {
        std::cerr << "Error: workspace is in use or its lock cannot be acquired: " << workspace << "\n";
        return 1;
    }

    std::array<std::size_t, 4> counts{};
    std::array<std::uintmax_t, 4> bytes{};
    std::size_t removed = 0;
    std::uintmax_t reclaimed = 0;
    bool failed = false;
    for (const bool failedState : {false, true}) {
        const auto parent = workspace / (failedState ? contract::kFailedDir : contract::kOutputDir);
        const auto parentStatus = std::filesystem::symlink_status(parent, ec);
        if (ec || std::filesystem::is_symlink(parentStatus) || !std::filesystem::is_directory(parentStatus)) { ec.clear(); continue; }
        for (std::filesystem::directory_iterator it(parent, ec), end; it != end && !ec; it.increment(ec)) {
            const auto jobStatus = it->symlink_status(ec);
            if (ec || std::filesystem::is_symlink(jobStatus) || !std::filesystem::is_directory(jobStatus)) { ec.clear(); continue; }
            const auto id = it->path().filename().string();
            if (!contract::isValidJobId(id)) continue;
            const auto metaStatus = std::filesystem::symlink_status(it->path() / contract::kMetaFile, ec);
            if (ec || std::filesystem::is_symlink(metaStatus) || !std::filesystem::is_regular_file(metaStatus)) { ec.clear(); continue; }
            const auto meta = readMetaJson(it->path());
            if (!meta) continue;
            if (!failedState && !contract::findOutputArtifact(it->path())) continue;
            if (failedState && !std::filesystem::is_regular_file(it->path() / contract::kErrorFile, ec)) { ec.clear(); continue; }
            // Older jobs retained copied inputs by default.
            const bool kept = meta->keep_files.value_or(true);
            const auto imagesPath = it->path() / contract::kImagesDir;
            const auto audioPath = it->path() / contract::kAudioInputDir;
            if (!attachmentExists(imagesPath) && !attachmentExists(audioPath)) continue;
            const auto images = attachmentBytes(imagesPath);
            const auto audio = attachmentBytes(audioPath);
            const std::size_t bucket = failedState ? (kept ? 3U : 2U) : (kept ? 1U : 0U);
            const auto jobBytes = audio <= std::numeric_limits<std::uintmax_t>::max() - images
                ? images + audio : std::numeric_limits<std::uintmax_t>::max();
            ++counts[bucket];
            if (jobBytes <= std::numeric_limits<std::uintmax_t>::max() - bytes[bucket]) bytes[bucket] += jobBytes;

            const bool eligible = (!failedState || includeFailed) && (!kept || includeKept);
            if (!apply || !eligible) continue;
            bool itemOk = true;
            for (const char* name : {contract::kImagesDir, contract::kAudioInputDir}) {
                std::filesystem::remove_all(it->path() / name, ec);
                if (ec) {
                    std::cerr << "Error: cannot remove " << id << "/" << name << ": " << ec.message() << "\n";
                    ec.clear();
                    itemOk = false;
                }
            }
            if (itemOk) {
                ++removed;
                if (jobBytes <= std::numeric_limits<std::uintmax_t>::max() - reclaimed) reclaimed += jobBytes;
            } else failed = true;
        }
    }

    if (json) {
        std::cout << "{\"mode\":\"" << (apply ? "applied" : "preview") << "\",\"buckets\":{";
        const char* names[] = {"completed_default", "completed_kept", "failed_default", "failed_kept"};
        for (std::size_t i = 0; i < 4; ++i) {
            if (i) std::cout << ',';
            const bool eligible = (i < 2 ? (i == 0 || includeKept) : (includeFailed && (i == 2 || includeKept)));
            std::cout << '"' << names[i] << "\":{\"jobs\":" << counts[i]
                      << ",\"bytes\":" << bytes[i] << ",\"eligible\":" << (eligible ? "true" : "false") << '}';
        }
        std::cout << "},\"removed_jobs\":" << removed << ",\"reclaimed_bytes\":" << reclaimed << "}\n";
    } else {
        std::cout << (apply ? "Cleanup complete.\n" : "Cleanup preview; no files removed.\n");
        const char* labels[] = {"Completed", "Completed (kept by wrk)", "Failed", "Failed (kept by wrk)"};
        for (std::size_t i = 0; i < 4; ++i) {
            const bool eligible = (i < 2 ? (i == 0 || includeKept) : (includeFailed && (i == 2 || includeKept)));
            std::cout << "  " << labels[i] << ": " << counts[i] << " jobs, " << bytes[i]
                      << " bytes" << (eligible ? " (included)" : " (protected)") << "\n";
        }
        if (apply) std::cout << "  Removed: " << removed << " jobs, " << reclaimed << " bytes\n";
        else std::cout << "Run with --apply to remove included attachments.\n";
    }
    return failed ? 1 : 0;
}
}

void signalHandler(int signal) {
    (void) signal;
    if (g_shutdown_requested) {
        // Second signal: caller asked to stop twice. A worker may be mid-inference
        // (no cancellation hook), so graceful join can block. Force exit now.
        const char msg[] = "\nForce exit (signal received twice).\n";
        ssize_t n = ::write(STDERR_FILENO, msg, sizeof(msg) - 1);
        (void) n;
        _exit(130);
    }
    g_shutdown_requested = 1;
}

bool acquireWorkspaceLock(const std::filesystem::path& workspace) {
    std::error_code ec;
    std::filesystem::create_directories(workspace, ec);
    if (ec) {
        std::cerr << "Error: cannot create workspace: " << ec.message() << "\n";
        return false;
    }

    auto lockPath = workspace / lifecycle::kLockFile;
    int fd = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
    if (fd < 0) {
        std::cerr << "Error: cannot open workspace lock: " << lockPath << "\n";
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        std::cerr << "Error: workspace lock is not a regular file: " << lockPath << "\n";
        (void)::close(fd);
        return false;
    }
    // Retry briefly: a `nrvnad status` probe holds this lock for microseconds
    // while checking liveness; don't let that blip abort a daemon start.
    int lockAttempts = 0;
    while (::flock(fd, LOCK_EX | LOCK_NB) != 0 && ++lockAttempts < 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (lockAttempts >= 10) {
        std::cerr << "Error: workspace already has a running nrvnad: " << workspace << "\n";
        ::close(fd);
        return false;
    }

    std::string pid = std::to_string(getpid()) + "\n";
    if (::ftruncate(fd, 0) != 0 || ::write(fd, pid.c_str(), pid.size()) != static_cast<ssize_t>(pid.size())) {
        std::cerr << "Error: cannot write workspace lock: " << lockPath << "\n";
        (void)::close(fd);
        return false;
    }
    g_workspace_lock_fd = fd;
    return true;
}

void releaseWorkspaceLock() {
    if (g_workspace_lock_fd >= 0) {
        (void)::flock(g_workspace_lock_fd, LOCK_UN);
        (void)::close(g_workspace_lock_fd);
        g_workspace_lock_fd = -1;
    }
}

std::string toLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool containsToken(const std::string & haystack, const std::string & needle) {
    return haystack.find(needle) != std::string::npos;
}

bool parseIntStrict(const char* raw, int minValue, int maxValue, int& out) {
    if (!raw) return false;
    errno = 0;
    char* end = nullptr;
    long value = std::strtol(raw, &end, 10);
    if (end == raw || *end != '\0' || errno == ERANGE ||
        value < minValue || value > maxValue) return false;
    out = static_cast<int>(value);
    return true;
}

std::filesystem::path resolveModelsDir(const char * argv0) {
    if (const char * env = std::getenv("NRVNA_MODELS_DIR")) {
        return std::filesystem::path(env);
    }

    std::filesystem::path exePath(argv0 ? argv0 : "");
    if (!exePath.empty()) {
        std::error_code ec;
        exePath = std::filesystem::absolute(exePath, ec).lexically_normal();
        if (!ec && std::filesystem::exists(exePath)) {
            auto base = exePath.parent_path();
            if (std::filesystem::exists(base / "models")) {
                return base / "models";
            }
            if (std::filesystem::exists(base.parent_path() / "models")) {
                return base.parent_path() / "models";
            }
        }
    }

    return std::filesystem::current_path() / "models";
}

std::optional<std::filesystem::path> resolveModelPath(const std::string & modelArg) {
    std::filesystem::path candidate(modelArg);
    if (std::filesystem::exists(candidate)) {
        return candidate;
    }

    if (!std::filesystem::exists(g_models_dir)) {
        return std::nullopt;
    }

    std::string needle = toLower(modelArg);
    std::vector<std::filesystem::path> matches;

    for (const auto & entry : std::filesystem::directory_iterator(g_models_dir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const auto & path = entry.path();
        if (path.extension() != ".gguf") {
            continue;
        }
        std::string filename = toLower(path.filename().string());
        if (containsToken(filename, "mmproj")) {
            continue;
        }
        if (containsToken(filename, needle)) {
            matches.push_back(path);
        }
    }

    if (matches.empty()) {
        return std::nullopt;
    }

    std::sort(matches.begin(), matches.end());
    return matches.front();
}

std::optional<std::filesystem::path> resolveMmprojPath(const std::filesystem::path & modelPath) {
    std::filesystem::path dir = modelPath.parent_path();
    if (dir.empty() || !std::filesystem::exists(dir)) {
        return std::nullopt;
    }

    std::string stem = toLower(modelPath.stem().string());
    std::vector<std::filesystem::path> matches;

    for (const auto & entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const auto & path = entry.path();
        if (path.extension() != ".gguf") {
            continue;
        }
        std::string filename = toLower(path.filename().string());
        if (containsToken(filename, "mmproj") && (stem.empty() || containsToken(filename, stem))) {
            matches.push_back(path);
        }
    }

    if (matches.empty()) {
        return std::nullopt;
    }

    std::sort(matches.begin(), matches.end());
    return matches.front();
}

std::optional<std::filesystem::path> resolveVocoderPath(const std::filesystem::path & modelPath) {
    std::filesystem::path dir = modelPath.parent_path();
    if (dir.empty() || !std::filesystem::exists(dir)) {
        return std::nullopt;
    }

    std::string modelName = toLower(modelPath.stem().string());
    if (!containsToken(modelName, "outetts") && !containsToken(modelName, "oute")) {
        return std::nullopt;
    }

    std::vector<std::filesystem::path> matches;
    for (const auto & entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".gguf") continue;
        std::string filename = toLower(entry.path().filename().string());
        if (containsToken(filename, "vocoder") || containsToken(filename, "wavtokenizer")) {
            matches.push_back(entry.path());
        }
    }

    if (matches.empty()) return std::nullopt;
    std::sort(matches.begin(), matches.end());
    return matches.front();
}

void applyDefaultEnv(const char * key,
                     const std::string & value,
                     const std::unordered_set<std::string> & lockedKeys,
                     std::unordered_map<std::string, std::string> & applied) {
    if (lockedKeys.count(key) > 0) {
        return;
    }
    setenv(key, value.c_str(), 1);
    applied[key] = value;
}

void applyModelDefaults(const std::filesystem::path & modelPath, const ModelInfo & info) {
    std::string filename = toLower(modelPath.filename().string());
    std::unordered_set<std::string> lockedKeys;

    if (std::getenv("NRVNA_TEMP")) lockedKeys.insert("NRVNA_TEMP");

    std::unordered_map<std::string, std::string> applied;
    std::string archLower = toLower(info.arch);
    std::string descLower = toLower(info.desc);
    if (containsToken(archLower, "code") || containsToken(descLower, "coder") ||
        containsToken(filename, "coder") || containsToken(filename, "code")) {
        applyDefaultEnv("NRVNA_TEMP", "0.3", lockedKeys, applied);
    } else if (archLower == "deepseek" || containsToken(descLower, "r1") ||
               containsToken(filename, "deepseek") || containsToken(filename, "r1")) {
        applyDefaultEnv("NRVNA_TEMP", "0.6", lockedKeys, applied);
    }

    if (info.n_embd_out > 0 && info.has_encoder && !info.has_decoder) {
        LOG_INFO("Embedding model detected: output dim=" + std::to_string(info.n_embd_out));
    }

    if (!applied.empty()) {
        std::string summary = "Applied defaults:";
        for (const auto & entry : applied) {
            summary += " " + entry.first + "=" + entry.second;
        }
        LOG_INFO(summary);
    }
}

void printHelp() {
    std::cout << "Run queued jobs from one workspace with a local model.\n\n";
    std::cout << "Usage:\n";
    std::cout << "  nrvnad <workspace> <model> [options]\n\n";
    std::cout << "Options:\n";
    std::cout << "      --mmproj <path>    Extra projector file for some vision and audio models\n";
    std::cout << "      --vocoder <path>   Audio decoder file for some speech models\n";
    std::cout << "  -w, --workers <n>      Concurrent jobs (default 1; range 1-64)\n";
    std::cout << "      --drain            Process queued jobs, then exit when idle\n";
    std::cout << "  -h, --help             Show help\n";
    std::cout << "  -v, --version          Show version\n\n";
    std::cout << "Commands:\n";
    std::cout << "  nrvnad status <workspace> [--json]   Check whether a daemon is ready\n";
    std::cout << "  nrvnad stop <workspace> [--timeout <1-3600>]\n";
    std::cout << "    Stop gracefully. Default timeout: 20 seconds.\n\n";
    std::cout << "  nrvnad clean <workspace> [options]\n";
    std::cout << "    Preview copied inputs. Use --apply to remove eligible files.\n";
    std::cout << "    Options: --include-kept, --include-failed, --json\n";
    std::cout << "    Run nrvnad clean --help for details.\n\n";
    std::cout << "Model names resolve under ./models or NRVNA_MODELS_DIR.\n";
    std::cout << "nrvnad detects matching mmproj and vocoder files beside the model.\n\n";
    std::cout << "llama.cpp fits model layers to available GPU memory when supported.\n";
    std::cout << "NRVNA_GPU_LAYERS overrides automatic placement.\n";
    std::cout << "Settings: NRVNA_GPU_LAYERS, NRVNA_WORKERS, NRVNA_MODELS_DIR,\n";
    std::cout << "NRVNA_PREDICT, NRVNA_MAX_CTX. See the installed CONFIGURATION.md.\n\n";
    std::cout << "Example:\n";
    std::cout << "  nrvnad ./ws ./models/model.gguf --drain\n";
    std::cout << "Submit job types with wrk. Each job starts with fresh context.\n";
}

void printStatusHelp() {
    std::cout << "Check whether the daemon for a workspace is ready.\n\n";
    std::cout << "Usage: nrvnad status <workspace> [--json]\n\n";
    std::cout << "Exit codes:\n";
    std::cout << "  0: ready\n";
    std::cout << "  2: starting\n";
    std::cout << "  1: stopped or error\n";
}

void printStopHelp() {
    std::cout << "Stop the daemon for a workspace.\n\n";
    std::cout << "Usage: nrvnad stop <workspace> [--timeout <1-3600>]\n\n";
    std::cout << "The default timeout is 20 seconds.\n";
}

void printCleanHelp() {
    std::cout << "Preview or remove copied inputs from jobs that finished or failed.\n\n";
    std::cout << "Usage: nrvnad clean <workspace> [--apply] [--include-kept] [--include-failed] [--json]\n\n";
    std::cout << "Preview is the default. --apply removes eligible copied image and audio files.\n";
    std::cout << "Use --include-failed for failed jobs. Use --include-kept for kept files.\n";
    std::cout << "Kept files in failed jobs need both flags. Prompts, metadata, and results stay.\n";
    std::cout << "Stop the daemon before cleanup.\n";
}

int main(int argc, char * argv[]) {
    g_models_dir = resolveModelsDir(argv[0]);

    if (argc >= 2 && std::string(argv[1]) == "clean") {
        if ((argc == 3 && (std::string(argv[2]) == "-h" || std::string(argv[2]) == "--help"))) {
            printCleanHelp();
            return 0;
        }
        if (argc < 3 || argv[2][0] == '\0' || argv[2][0] == '-') {
            std::cerr << "Usage: nrvnad clean <workspace> [--apply] [--include-kept] [--include-failed] [--json]\n";
            return 1;
        }
        bool apply = false, includeKept = false, includeFailed = false, json = false;
        for (int i = 3; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--apply") apply = true;
            else if (arg == "--include-kept") includeKept = true;
            else if (arg == "--include-failed") includeFailed = true;
            else if (arg == "--json") json = true;
            else {
                std::cerr << "Error: unknown clean option: " << arg << "\n";
                return 1;
            }
        }
        return cleanWorkspace(std::filesystem::path(argv[2]), apply, includeKept, includeFailed, json);
    }

    if (argc >= 2 && std::string(argv[1]) == "status") {
        if ((argc == 3 && (std::string(argv[2]) == "-h" || std::string(argv[2]) == "--help")) ||
            (argc == 4 && (std::string(argv[3]) == "-h" || std::string(argv[3]) == "--help"))) {
            printStatusHelp();
            return 0;
        }
        if (argc < 3 || argv[2][0] == '\0' || argv[2][0] == '-') {
            std::cerr << "Usage: nrvnad status <workspace> [--json]\n";
            return 1;
        }
        if (argc > 4 || (argc == 4 && std::string(argv[3]) != "--json")) {
            std::cerr << "Usage: nrvnad status <workspace> [--json]\n";
            return 1;
        }
        std::filesystem::path ws = argv[2];
        bool json = (argc >= 4 && std::string(argv[3]) == "--json");
        auto info = lifecycle::query(ws);
        if (json) {
            std::cout << "{\"running\":" << (info.state != lifecycle::DaemonState::NotRunning ? "true" : "false")
                      << ",\"ready\":" << (info.state == lifecycle::DaemonState::Ready ? "true" : "false");
            if (info.pid > 0) std::cout << ",\"pid\":" << info.pid;
            if (!info.model.empty()) std::cout << ",\"model\":\"" << escapeJson(info.model) << "\"";
            if (info.workers > 0) std::cout << ",\"workers\":" << info.workers;
            if (!info.started_at.empty()) std::cout << ",\"started_at\":\"" << escapeJson(info.started_at) << "\"";
            std::cout << "}\n";
        }
        switch (info.state) {
            case lifecycle::DaemonState::Ready:
                if (!json) std::cout << "ready (pid " << info.pid << ", model " << info.model
                                     << ", workers " << info.workers << ")\n";
                return 0;
            case lifecycle::DaemonState::Starting:
                if (!json) std::cout << "starting (pid " << info.pid << ")\n";
                return 2;
            default:
                if (!json) std::cout << "not running\n";
                return 1;
        }
    }

    if (argc >= 2 && std::string(argv[1]) == "stop") {
        if ((argc == 3 && (std::string(argv[2]) == "-h" || std::string(argv[2]) == "--help")) ||
            (argc == 4 && (std::string(argv[3]) == "-h" || std::string(argv[3]) == "--help"))) {
            printStopHelp();
            return 0;
        }
        if (argc < 3 || argv[2][0] == '\0' || argv[2][0] == '-') {
            std::cerr << "Usage: nrvnad stop <workspace> [--timeout <1-3600>]\n";
            return 1;
        }
        std::filesystem::path ws = argv[2];
        int timeout = 20;
        if (argc == 5 && std::string(argv[3]) == "--timeout") {
            if (!parseIntStrict(argv[4], 1, 3600, timeout)) {
                std::cerr << "Usage: nrvnad stop <workspace> [--timeout <1-3600>]\n";
                return 1;
            }
        } else if (argc != 3) {
            std::cerr << "Usage: nrvnad stop <workspace> [--timeout <1-3600>]\n";
            return 1;
        }
        int rc = lifecycle::stopDaemon(ws, timeout);
        if (rc == 0) std::cout << "stopped\n";
        else std::cerr << "Error: daemon still holds " << ws.string() << " after " << timeout << "s\n";
        return rc;
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printHelp();
            return 0;
        }
        if (arg == "-v" || arg == "--version") {
            std::cout << VERSION << "\n";
            return 0;
        }
    }

    std::string workspace;
    std::string modelPath;
    std::string mmprojPath;
    std::string vocoderPath;
    bool drainMode = false;
    int workers = 1;
    if (const char* envWorkers = std::getenv("NRVNA_WORKERS")) {
        if (!parseIntStrict(envWorkers, 1, 64, workers)) {
            std::cerr << "Error: Invalid NRVNA_WORKERS value\n";
            return 1;
        }
    }

    std::vector<std::string> positionalArgs;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-w" || arg == "--workers") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --workers requires a value\n";
                return 1;
            }
            if (!parseIntStrict(argv[++i], 1, 64, workers)) {
                std::cerr << "Error: Invalid worker count\n";
                return 1;
            }
        } else if (arg == "--mmproj") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --mmproj requires a path\n";
                return 1;
            }
            mmprojPath = argv[++i];
        } else if (arg == "--vocoder") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --vocoder requires a path\n";
                return 1;
            }
            vocoderPath = argv[++i];
        } else if (arg == "--drain") {
            drainMode = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Error: unknown option: " << arg << "\n";
            return 1;
        } else if (!arg.empty() && arg[0] != '-') {
            positionalArgs.push_back(arg);
        }
    }

    if (!positionalArgs.empty()) workspace = positionalArgs[0];
    if (positionalArgs.size() > 1) {
        modelPath = positionalArgs[1];
    }
    if (positionalArgs.size() > 2) {
        std::cerr << "Error: unexpected extra positional argument: " << positionalArgs[2] << "\n";
        return 1;
    }

    if (positionalArgs.empty()) {
        printHelp();
        return 0;
    }

    if (modelPath.empty()) {
        std::cerr << "Error: model required\n";
        std::cerr << "Usage: nrvnad <workspace> <model> [--mmproj <path>] [--vocoder <path>] [-w <n>]\n";
        return 1;
    }

    const auto firstAsModel = resolveModelPath(workspace);
    const auto secondAsModel = resolveModelPath(modelPath);
    std::error_code pathError;
    if (firstAsModel && std::filesystem::is_regular_file(*firstAsModel, pathError) &&
        (!secondAsModel || !std::filesystem::is_regular_file(*secondAsModel, pathError))) {
        std::cerr << "Error: arguments appear reversed; use nrvnad <workspace> <model> [options]\n";
        return 1;
    }

    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    if (drainMode && lifecycle::daemonPresent(std::filesystem::path(workspace))) {
        // Drain completes when the queue is quiet. The running daemon does
        // the work; we watch. If it dies with work still queued, take over.
        std::cerr << "nrvnad: workspace has a running daemon. It will drain the queue.\n";
        Flow watchFlow((std::filesystem::path(workspace)));
        auto before = watchFlow.counts();
        bool delegated = true;
        while (delegated) {
            auto c = watchFlow.counts();
            if (c.queued == 0 && c.running == 0) {
                return c.failed > before.failed ? 1 : 0;
            }
            if (!lifecycle::daemonPresent(std::filesystem::path(workspace))) {
                std::cerr << "nrvnad: daemon exited with queued work. This process will try to drain it.\n";
                delegated = false;  // fall through to normal startup + drain
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        }
    }

    if (!acquireWorkspaceLock(std::filesystem::path(workspace))) {
        return 1;
    }

    // We own the workspace now: clear any runtime files a previous unclean
    // exit left behind (a stale .nrvnad.ready would make `status` report a
    // loading daemon as Ready), and publish our pid immediately so Starting
    // shows the real pid.
    lifecycle::removeRuntimeFiles(std::filesystem::path(workspace));
    std::filesystem::path pidPath = std::filesystem::path(workspace) / lifecycle::kPidFile;
    {
        std::string temporary = pidPath.string() + ".XXXXXX";
        const int fd = ::mkstemp(temporary.data());
        const std::string pid = std::to_string(getpid()) + "\n";
        bool written = fd >= 0;
        if (written) {
            written = ::write(fd, pid.data(), pid.size()) == static_cast<ssize_t>(pid.size());
            if (::close(fd) != 0) written = false;
        }
        std::error_code ec;
        if (written) {
            std::filesystem::rename(temporary, pidPath, ec);
            written = !ec;
        }
        if (!written) {
            if (fd >= 0) std::filesystem::remove(temporary, ec);
            std::cerr << "Error: cannot publish daemon PID: " << pidPath << "\n";
            releaseWorkspaceLock();
            return 1;
        }
    }

    if (auto resolved = resolveModelPath(modelPath)) {
        modelPath = resolved->string();
    }

    if (!std::filesystem::exists(std::filesystem::path(modelPath))) {
        std::cerr << "Error: Model not found: " << modelPath << "\n";
        std::cerr << "Place a .gguf under ./models or set NRVNA_MODELS_DIR.\n";
        releaseWorkspaceLock();
        return 1;
    }

    if (mmprojPath.empty()) {
        if (auto resolved = resolveMmprojPath(std::filesystem::path(modelPath))) {
            mmprojPath = resolved->string();
        }
    }

    if (vocoderPath.empty()) {
        if (auto resolved = resolveVocoderPath(std::filesystem::path(modelPath))) {
            vocoderPath = resolved->string();
        }
    }

    if (!vocoderPath.empty() && !std::filesystem::exists(std::filesystem::path(vocoderPath))) {
        std::cerr << "Error: Vocoder not found: " << vocoderPath << "\n";
        releaseWorkspaceLock();
        return 1;
    }

    ModelInfo probeInfo = Runner::probeModelInfo(modelPath);
    if (!probeInfo.valid) {
        std::cerr << "Error: Failed to probe model metadata: " << modelPath << "\n";
        releaseWorkspaceLock();
        return 1;
    }

    applyModelDefaults(std::filesystem::path(modelPath), probeInfo);

    LOG_INFO("nrvna daemon config: model=" + modelPath +
             " workspace=" + workspace +
             " workers=" + std::to_string(workers) +
             " mmproj=" + (mmprojPath.empty() ? std::string("none") : mmprojPath) +
             " vocoder=" + (vocoderPath.empty() ? std::string("none") : vocoderPath) +
             " gpu_layers=" + (std::getenv("NRVNA_GPU_LAYERS")
                 ? std::string(std::getenv("NRVNA_GPU_LAYERS")) : std::string("auto-fit")));

    const bool interactive = terminal::stderrIsTerminal();
    const bool useColor = terminal::colorEnabled(interactive, std::getenv("NO_COLOR"));
    const auto ansi = [useColor](const char* sequence) {
        return terminal::ansi(useColor, sequence);
    };

    std::cerr << "\n";
    if (interactive) {
        std::cerr << "  " << ansi("\033[1m") << "nrvna" << ansi("\033[0m") << " " << VERSION
                  << "                        " << ansi("\033[90m")
                  << "durable · local · inference" << ansi("\033[0m") << "\n";
        std::cerr << "  " << ansi("\033[90m")
                  << "─────────────────────────────────────────────────────────────────"
                  << ansi("\033[0m") << "\n\n";
    } else {
        std::cerr << "nrvna " << VERSION << " - durable local inference\n";
    }

    {
        double gb = static_cast<double>(probeInfo.model_size_bytes) / (1024.0 * 1024.0 * 1024.0);
        std::string sizeStr = std::to_string(gb).substr(0, 3) + " GB";
        std::cerr << "  " << ansi("\033[90m") << "Model: " << probeInfo.desc
                  << ", ctx=" << probeInfo.n_ctx_train
                  << ", " << sizeStr
                  << ", template=" << (probeInfo.has_chat_template ? "yes" : "no")
                  << ", encoder=" << (probeInfo.has_encoder ? "yes" : "no")
                  << ansi("\033[0m") << "\n";
    }

    std::string modelName = std::filesystem::path(modelPath).filename().string();
    std::cerr << "  Loading " << modelName << "\n" << std::flush;

    try {
        // Baseline before workers can touch anything: failures that predate
        // this run must not count against this run's drain verdict.
        Flow drainFlow((std::filesystem::path(workspace)));
        const std::size_t failedBaseline = drainMode ? drainFlow.counts().failed : 0;

        auto server = std::make_unique<Server>(modelPath, workspace, workers, mmprojPath, vocoderPath);

        if (!server->start()) {
            std::cerr << "  " << ansi("\033[31m") << "Failed to start" << ansi("\033[0m") << "\n";
            releaseWorkspaceLock();
            return 1;
        }

        lifecycle::DaemonInfo dinfo;
        dinfo.pid = getpid();
        dinfo.model = modelPath;
        dinfo.mmproj = mmprojPath;
        dinfo.vocoder = vocoderPath;
        dinfo.workers = workers;
        dinfo.started_at = formatTimestamp();
        if (!lifecycle::writeRuntimeFiles(workspace, dinfo)) {
            LOG_WARN("Failed to write lifecycle runtime files (status will report starting)");
        }

        std::cerr << "\n";
        std::cerr << "  " << ansi("\033[1m") << "RUNNING" << ansi("\033[0m") << "\n\n";
        std::cerr << "    Model      " << modelName << "\n";
        std::cerr << "    Workers    " << workers << "\n";
        std::cerr << "    Workspace  " << workspace << "\n";
        if (!mmprojPath.empty()) {
            std::cerr << "    MMProj     " << mmprojPath << "\n";
        }
        if (!vocoderPath.empty()) {
            std::cerr << "    Vocoder    " << vocoderPath << "\n";
        }
        std::cerr << "\n";
        if (interactive) {
            std::cerr << "  " << ansi("\033[90m")
                      << "─────────────────────────────────────────────────────────────────"
                      << ansi("\033[0m") << "\n\n";
            std::cerr << "  Submit:  ./wrk " << workspace << " \"prompt\"\n";
            std::cerr << "  Results: ./flw " << workspace << " <job-id>\n\n";
            std::cerr << "  " << ansi("\033[90m")
                      << "─────────────────────────────────────────────────────────────────"
                      << ansi("\033[0m") << "\n\n";
        }

        // Pessimistic: only an observed-idle queue earns drain success. An
        // interrupted drain (signal, server death) must not report 0.
        int drainExit = drainMode ? 1 : 0;
        if (drainMode) {
            std::cerr << "  Draining queue; will exit when idle.\n\n";
            while (!g_shutdown_requested && server->isRunning()) {
                auto c = drainFlow.counts();
                if (c.queued == 0 && c.running == 0) {
                    drainExit = c.failed > failedBaseline ? 1 : 0;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        } else {
            while (!g_shutdown_requested && server->isRunning()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }

        if (g_shutdown_requested) {
            std::cerr << "\nShutdown requested, stopping daemon..." << std::endl;
        }
        LOG_DEBUG("Shutdown requested, stopping daemon...");
        {
            std::error_code ec;
            std::filesystem::remove(pidPath, ec);
        }
        lifecycle::removeRuntimeFiles(workspace);
        server->shutdown();
        releaseWorkspaceLock();

        if (drainMode) {
            LOG_DEBUG("nrvna daemon drained and stopped");
            return drainExit;
        }

    } catch (const std::exception & e) {
        releaseWorkspaceLock();
        LOG_ERROR("Daemon error: " + std::string(e.what()));
        return 1;
    } catch (...) {
        releaseWorkspaceLock();
        LOG_ERROR("Unknown daemon error");
        return 1;
    }

    LOG_DEBUG("nrvna daemon stopped");
    return 0;
}
