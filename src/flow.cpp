/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */

#include "nrvna/flow.hpp"
#include "nrvna/contract.hpp"
#include "nrvna/scanner.hpp"
#include "nrvna/logger.hpp"
#include "nrvna/safe_file.hpp"
#include <algorithm>
#include <cctype>

namespace nrvna {

// Convert filesystem time to system time with minimal race window
static std::chrono::system_clock::time_point toSystemTime(
    const std::filesystem::file_time_type& file_time) noexcept {
    const auto file_now = std::filesystem::file_time_type::clock::now();
    const auto sys_now = std::chrono::system_clock::now();
    const auto delta = file_time - file_now;
    return sys_now + std::chrono::duration_cast<std::chrono::system_clock::duration>(delta);
}

// Read one artifact from a job directory. The directory and the file must both
// be plain: a symlink planted at either place is not this job's own file. An
// empty artifact reads as an empty string.
static bool readArtifact(const std::filesystem::path& jobDir, const std::string& name,
                         std::string& out) {
    out.clear();
    std::error_code ec;
    const auto dirStatus = std::filesystem::symlink_status(jobDir, ec);
    if (ec || std::filesystem::is_symlink(dirStatus) || !std::filesystem::is_directory(dirStatus)) {
        return false;
    }

    const auto path = jobDir / name;
    const auto fileStatus = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(fileStatus) || !std::filesystem::is_regular_file(fileStatus)) {
        return false;
    }
    if (std::filesystem::file_size(path, ec) == 0 && !ec) return true;

    std::vector<unsigned char> bytes;
    std::string error;
    if (!readBoundedRegularFile(path, contract::kMaxArtifactBytes, bytes, error)) {
        LOG_DEBUG("Unreadable artifact " + path.string() + ": " + error);
        return false;
    }
    out.assign(bytes.begin(), bytes.end());
    return true;
}

// State directories are created by nrvnad and each job directory holds one job.
// A symlink at either place is not a location this workspace owns, so every
// reader treats it as absent. The scanner refuses a symlinked job directory in
// the same way.
static bool isPlainDir(const std::filesystem::path& dir) noexcept {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(dir, ec);
    return !ec && std::filesystem::is_directory(status);
}

static bool isJobLocation(const std::filesystem::path& workspace, Status state,
                          const JobId& id) noexcept {
    return isPlainDir(contract::stateDir(workspace, state)) &&
           isPlainDir(contract::jobDir(workspace, state, id));
}

Flow::Flow(const std::filesystem::path& workspace) noexcept
    : workspace_(workspace) {
}

std::optional<Job> Flow::get(const JobId& id) const noexcept {
    try {
        if (!contract::isValidJobId(id)) return std::nullopt;
        Status jobStatus = status(id);

        if (jobStatus == Status::Done) {
            auto outputDir = contract::jobDir(workspace_, Status::Done, id);
            const auto artifact = contract::findOutputArtifact(outputDir);
            if (!artifact) {
                LOG_DEBUG("No result file found for job: " + id);
                return std::nullopt;
            }

            std::string content;
            if (artifact->kind == contract::ArtifactKind::Audio) {
                // Return the absolute audio path instead of binary content.
                content = std::filesystem::absolute(artifact->path).string();
            } else if (!readArtifact(outputDir, artifact->path.filename().string(), content)) {
                LOG_DEBUG("Unreadable artifact for job: " + id);
                return std::nullopt;
            }

            auto timestamp = std::filesystem::last_write_time(outputDir);
            auto sctp = toSystemTime(timestamp);

            return Job{id, Status::Done, content, std::nullopt, sctp};

        } else if (jobStatus == Status::Failed) {
            auto failedDir = contract::jobDir(workspace_, Status::Failed, id);

            std::string errorContent;
            (void)readArtifact(failedDir, contract::kErrorFile, errorContent);
            std::string partialContent;
            const bool hasPartial = readArtifact(failedDir, contract::kResponseFile, partialContent);

            auto timestamp = std::filesystem::last_write_time(failedDir);
            auto sctp = toSystemTime(timestamp);
            std::optional<std::string> partial = std::nullopt;
            if (hasPartial) {
                partial = partialContent;
            }
            return Job{id, Status::Failed, errorContent, partial, sctp};

        } else if (jobStatus == Status::Queued || jobStatus == Status::Running) {
            auto sctp = std::chrono::system_clock::now();
            return Job{id, jobStatus, "", std::nullopt, sctp};
        }

        return std::nullopt;

    } catch (const std::exception& e) {
        LOG_ERROR("Error retrieving job " + id + ": " + e.what());
        return std::nullopt;
    }
}

std::vector<Job> Flow::list(std::size_t max) const noexcept {
    std::vector<Job> jobs;
    try {
        const std::pair<std::filesystem::path, Status> dirs[] = {
            {contract::stateDir(workspace_, Status::Done),    Status::Done},
            {contract::stateDir(workspace_, Status::Failed),  Status::Failed},
            {contract::stateDir(workspace_, Status::Running), Status::Running},
            {contract::stateDir(workspace_, Status::Queued),  Status::Queued},
        };

        for (const auto& [dir, status] : dirs) {
            if (!isPlainDir(dir)) continue;
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                if (!entry.is_symlink() && entry.is_directory()) {
                    std::string id = entry.path().filename().string();
                    if (!contract::isValidJobId(id)) continue;
                    auto ts = std::filesystem::last_write_time(entry);
                    auto sctp = toSystemTime(ts);
                    jobs.push_back({id, status, "", "", sctp});
                }
            }
        }

        std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) {
            return a.timestamp > b.timestamp;
        });

        if (jobs.size() > max) {
            jobs.resize(max);
        }

    } catch (const std::exception& e) {
        LOG_ERROR("Error listing jobs: " + std::string(e.what()));
    }

    return jobs;
}

Status Flow::status(const JobId& id) const noexcept {
    try {
        if (!contract::isValidJobId(id)) return Status::Missing;
        // Check upstream states first: jobs move queued → running → done/failed,
        // so a mid-check forward rename is re-observed downstream instead of
        // reading as Missing (which callers like `flw -w` treat as terminal).
        // Recovery is the one BACKWARD move (processing → ready) and runs at
        // daemon start; a scan that checks ready before the move and processing
        // after can miss the job in both. Recovery moves each job at most once,
        // so a single re-scan resolves that window.
        // ponytail: two passes; only a pathological repeat-crash loop could
        // move a job backward on both passes. One retry is the ceiling.
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (isJobLocation(workspace_, Status::Queued, id)) {
                return Status::Queued;
            }
            if (isJobLocation(workspace_, Status::Running, id)) {
                return Status::Running;
            }
            if (isJobLocation(workspace_, Status::Done, id)) {
                return Status::Done;
            }
            if (isJobLocation(workspace_, Status::Failed, id)) {
                return Status::Failed;
            }
        }

        return Status::Missing;

    } catch (...) {
        return Status::Missing;
    }
}

std::optional<JobMeta> Flow::meta(const JobId& id) const noexcept {
    try {
        if (!contract::isValidJobId(id)) return std::nullopt;
        for (Status state : {Status::Done, Status::Failed, Status::Running, Status::Queued}) {
            if (!isJobLocation(workspace_, state, id)) continue;
            auto meta = readMetaJson(contract::jobDir(workspace_, state, id));
            if (meta.has_value()) return meta;
        }

        // The staging directory holds a job only before publication.
        const auto stagingRoot = workspace_ / contract::kWritingDir;
        const auto staging = stagingRoot / id;
        if (isPlainDir(stagingRoot) && isPlainDir(staging)) {
            auto meta = readMetaJson(staging);
            if (meta.has_value()) return meta;
        }
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

static std::size_t countSubdirs(const std::filesystem::path& dir) noexcept {
    std::size_t n = 0;
    try {
        if (!isPlainDir(dir)) return 0;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            if (!entry.is_symlink() && entry.is_directory()) {
                std::string id = entry.path().filename().string();
                if (contract::isValidJobId(id)) ++n;
            }
        }
    } catch (...) {}
    return n;
}

WorkspaceCounts Flow::counts() const noexcept {
    WorkspaceCounts c;
    c.queued  = Scanner(workspace_).readyJobCount();
    c.running = countSubdirs(contract::stateDir(workspace_, Status::Running));
    c.done    = countSubdirs(contract::stateDir(workspace_, Status::Done));
    c.failed  = countSubdirs(contract::stateDir(workspace_, Status::Failed));
    return c;
}

}
