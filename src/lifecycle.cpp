/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */

#include "nrvna/lifecycle.hpp"
#include "nrvna/meta.hpp"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <memory>
#include <thread>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/param.h>
#endif

namespace nrvna::lifecycle {

namespace {

// Try to acquire the workspace lock. Returns the held fd (caller must
// unlock+close), or -1. daemonHoldsIt distinguishes "a daemon owns it"
// from "no lock file exists".
int tryAcquireLock(const std::filesystem::path& ws, bool& daemonHoldsIt) {
    daemonHoldsIt = false;
    auto lockPath = ws / kLockFile;
    int fd = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
    if (fd < 0) return -1;                    // workspace unwritable/missing
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)::close(fd);
        return -1;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        daemonHoldsIt = true;                 // someone else holds it
        (void)::close(fd);
        return -1;
    }
    return fd;                                // we hold it now
}

// True if a daemon currently holds the workspace lock.
bool lockIsHeld(const std::filesystem::path& ws) {
    bool held = false;
    int fd = tryAcquireLock(ws, held);
    if (fd >= 0) {
        (void)::flock(fd, LOCK_UN);
        (void)::close(fd);
    }
    return held;
}

std::string readRegularFile(const std::filesystem::path& path, std::size_t limit) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    std::unique_ptr<FILE, decltype(&std::fclose)> file(::fdopen(fd, "rb"), &std::fclose);
    if (!file) {
        (void)::close(fd);
        return {};
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::uintmax_t>(st.st_size) > limit) return {};
    std::string value(static_cast<std::size_t>(st.st_size) + 1, '\0');
    const auto bytes = std::fread(value.data(), 1, value.size(), file.get());
    if (std::ferror(file.get()) || bytes != static_cast<std::size_t>(st.st_size)) return {};
    value.resize(bytes);
    return value;
}

int readPidFile(const std::filesystem::path& ws) {
    std::istringstream f(readRegularFile(ws / kPidFile, 64));
    int pid = 0;
    f >> pid;
    return pid;
}

// The current holder writes its PID while it holds the lock. This PID is
// authoritative when .nrvnad.pid is stale.
int readLockHolderPid(const std::filesystem::path& ws) {
    std::istringstream f(readRegularFile(ws / kLockFile, 64));
    int pid = 0;
    f >> pid;
    return pid;
}

// Confirm that the PID belongs to nrvnad before sending a signal.
// The lock remains the source of liveness state.
bool pidLooksLikeNrvnad(int pid) {
#ifdef __APPLE__
    char name[2 * MAXCOMLEN] = {0};
    if (proc_name(pid, name, sizeof(name)) <= 0) return false;
    return std::string(name).find("nrvnad") != std::string::npos;
#else
    std::ifstream f("/proc/" + std::to_string(pid) + "/comm");
    std::string comm;
    std::getline(f, comm);
    return comm.find("nrvnad") != std::string::npos;
#endif
}

// A signal is safe only while the same nrvnad still owns this workspace.
bool workspaceOwnedByNrvnad(const std::filesystem::path& ws, int pid) {
    return pid > 0 && readLockHolderPid(ws) == pid &&
           lockIsHeld(ws) && pidLooksLikeNrvnad(pid);
}

// Minimal extraction from .nrvnad.info; tolerant of missing fields.
void parseInfo(const std::filesystem::path& ws, DaemonInfo& info) {
    std::string s = readRegularFile(ws / kInfoFile, 1'000'000);
    if (s.empty()) return;
    auto field = [&s](const char* key) -> std::string {
        auto k = "\"" + std::string(key) + "\":\"";
        auto i = s.find(k);
        if (i == std::string::npos) return "";
        i += k.size();
        auto j = s.find('"', i);
        return j == std::string::npos ? "" : s.substr(i, j - i);
    };
    info.model = field("model");
    info.mmproj = field("mmproj");
    info.vocoder = field("vocoder");
    info.started_at = field("started_at");
    auto wk = s.find("\"workers\":");
    if (wk != std::string::npos) info.workers = std::atoi(s.c_str() + wk + 10);
}

// Publish a fixed-name workspace file without following a symlink: write a
// temp file and rename over the target, so a linked path is replaced, not
// its external target. Same technique as the daemon PID write.
bool writeFileAtomically(const std::filesystem::path& path, const std::string& content) {
    std::string tmp = path.string() + ".XXXXXX";
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0) return false;
    bool ok = ::write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size());
    if (::close(fd) != 0) ok = false;
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(tmp, path, ec);
        ok = !ec;
    }
    if (!ok) std::filesystem::remove(tmp, ec);
    return ok;
}

} // namespace

bool daemonPresent(const std::filesystem::path& ws) {
    return lockIsHeld(ws);
}

DaemonInfo query(const std::filesystem::path& ws) {
    DaemonInfo info;
    std::error_code ec;
    if (!std::filesystem::exists(ws, ec) || ec) return info;

    bool daemonHoldsIt = false;
    int fd = tryAcquireLock(ws, daemonHoldsIt);
    if (!daemonHoldsIt) {
        // No daemon. Clean stale files WHILE holding the lock, so a daemon
        // starting concurrently can't have its fresh files deleted.
        if (fd >= 0) {
            std::filesystem::remove(ws / kPidFile, ec);
            std::filesystem::remove(ws / kReadyFile, ec);
            std::filesystem::remove(ws / kInfoFile, ec);
            (void)::flock(fd, LOCK_UN);
            (void)::close(fd);
        }
        return info;
    }

    info.pid = readPidFile(ws);
    if (std::filesystem::exists(ws / kReadyFile, ec) && !ec) {
        info.state = DaemonState::Ready;
        parseInfo(ws, info);
    } else {
        info.state = DaemonState::Starting;
    }
    return info;
}

int stopDaemon(const std::filesystem::path& ws, int timeoutSeconds) {
    auto info = query(ws);
    if (info.state == DaemonState::NotRunning) return 0;
    // The lock holder writes its PID while it holds the flock. Prefer this PID
    // over the separate PID file, which can be stale.
    if (int lockPid = readLockHolderPid(ws); lockPid > 0) info.pid = lockPid;
    if (info.pid <= 0) return 1;  // lock held but pid unknown: refuse to guess
    // Refuse when the PID does not identify the nrvnad process that owns this
    // workspace.
    if (!workspaceOwnedByNrvnad(ws, info.pid)) return 1;

    (void)::kill(info.pid, SIGTERM);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    bool escalated = false;
    while (lockIsHeld(ws)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            // Revalidate identity before every escalation signal. The flock
            // being held implies the holder is alive, but the pid we signal
            // must still be an nrvnad at the moment we signal it.
            if (!workspaceOwnedByNrvnad(ws, info.pid)) return 1;
            if (!escalated) {
                // nrvnad treats a second signal as "force exit now"
                (void)::kill(info.pid, SIGTERM);
                escalated = true;
                deadline += std::chrono::seconds(3);
            } else {
                (void)::kill(info.pid, SIGKILL);
                std::this_thread::sleep_for(std::chrono::seconds(1));
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (lockIsHeld(ws)) return 1;
    std::error_code ec;
    std::filesystem::remove(ws / kPidFile, ec);
    std::filesystem::remove(ws / kReadyFile, ec);
    std::filesystem::remove(ws / kInfoFile, ec);
    return 0;
}

bool writeRuntimeFiles(const std::filesystem::path& ws, const DaemonInfo& info) {
    try {
        const std::string infoJson =
            "{\"pid\":" + std::to_string(info.pid)
            + ",\"model\":\"" + escapeJson(info.model) + "\""
            + ",\"mmproj\":\"" + escapeJson(info.mmproj) + "\""
            + ",\"vocoder\":\"" + escapeJson(info.vocoder) + "\""
            + ",\"workers\":" + std::to_string(info.workers)
            + ",\"started_at\":\"" + escapeJson(info.started_at) + "\"}\n";
        if (!writeFileAtomically(ws / kInfoFile, infoJson)) return false;
        if (!writeFileAtomically(ws / kReadyFile, info.started_at + "\n")) return false;
        return true;
    } catch (...) {
        return false;
    }
}

void removeRuntimeFiles(const std::filesystem::path& ws) {
    std::error_code ec;
    std::filesystem::remove(ws / kReadyFile, ec);
    std::filesystem::remove(ws / kInfoFile, ec);
}

} // namespace nrvna::lifecycle
