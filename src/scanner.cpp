/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */

#include "nrvna/scanner.hpp"
#include "nrvna/contract.hpp"
#include "nrvna/logger.hpp"
#include "nrvna/meta.hpp"
#include "llama_util.hpp"
#include <algorithm>
#include <fstream>

namespace nrvna {

Scanner::Scanner(const std::filesystem::path& workspace) noexcept 
    : workspace_(workspace), readyPath_(workspace / contract::kReadyDir) {
}

std::vector<JobId> Scanner::scan() const noexcept {
    std::vector<JobId> jobs;
    
    try {
        std::error_code ec;
        const auto readyStatus = std::filesystem::symlink_status(readyPath_, ec);
        if (ec || std::filesystem::is_symlink(readyStatus) || !std::filesystem::is_directory(readyStatus)) {
            LOG_DEBUG("Ready directory does not exist: " + readyPath_.string());
            return jobs;
        }

        for (const auto& entry : std::filesystem::directory_iterator(readyPath_)) {
            const auto entryStatus = entry.symlink_status(ec);
            if (!ec && !std::filesystem::is_symlink(entryStatus) && std::filesystem::is_directory(entryStatus)) {
                JobId jobId = extractJobId(entry.path());
                if (contract::isValidJobId(jobId) && isValidJobDirectory(entry.path())) {
                    jobs.push_back(jobId);
                    LOG_TRACE("Found job: " + jobId);
                }
            }
            ec.clear();
        }

        // Sort by job ID for consistent ordering (timestamp is in the ID)
        std::sort(jobs.begin(), jobs.end());
        
        if (!jobs.empty()) {
            LOG_DEBUG("Scanner found " + std::to_string(jobs.size()) + " ready jobs");
        }
        
    } catch (const std::exception& e) {
        LOG_ERROR("Scanner error: " + std::string(e.what()));
    } catch (...) {
        LOG_ERROR("Unknown scanner error");
    }
    
    return jobs;
}

std::size_t Scanner::readyJobCount() const noexcept {
    std::size_t count = 0;
    
    try {
        std::error_code ec;
        const auto readyStatus = std::filesystem::symlink_status(readyPath_, ec);
        if (ec || std::filesystem::is_symlink(readyStatus) || !std::filesystem::is_directory(readyStatus)) {
            return 0;
        }

        for (const auto& entry : std::filesystem::directory_iterator(readyPath_)) {
            const auto entryStatus = entry.symlink_status(ec);
            if (!ec && !std::filesystem::is_symlink(entryStatus) && std::filesystem::is_directory(entryStatus) &&
                contract::isValidJobId(extractJobId(entry.path())) &&
                isValidJobDirectory(entry.path())) {
                ++count;
            }
            ec.clear();
        }
    } catch (...) {
        // Return what we counted so far
    }
    
    return count;
}

bool Scanner::isValidJobDirectory(const std::filesystem::path& dir) const noexcept {
    try {
        // Never follow a job-directory symlink outside the workspace.
        std::error_code ec;
        const auto dirStatus = std::filesystem::symlink_status(dir, ec);
        if (ec || std::filesystem::is_symlink(dirStatus) || !std::filesystem::is_directory(dirStatus)) {
            return false;
        }

        // Must contain a bounded regular prompt.txt. The queue is disk-backed,
        // so reject symlinks/FIFOs/huge files before a worker opens them.
        auto promptFile = dir / contract::kPromptFile;
        auto st = std::filesystem::symlink_status(promptFile, ec);
        if (ec || !std::filesystem::exists(st) || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
            LOG_DEBUG("Invalid job directory (bad prompt.txt): " + dir.string());
            return false;
        }
        auto promptBytes = std::filesystem::file_size(promptFile, ec);
        if (ec) {
            LOG_DEBUG("Invalid job directory (cannot stat prompt.txt): " + dir.string());
            return false;
        }
        // An oversize prompt is a job to fail, not to hide: the processor
        // rejects it (readPrompt) and moves it to failed/ with an error.
        // Rejecting it here would strand it in ready/ forever, invisible to
        // counts and drain. Only structural problems (symlink/FIFO/missing)
        // disqualify a directory from being a job.

        // Prompt file must not be empty, except for media-backed jobs that have
        // a useful default prompt at execution time.
        if (promptBytes == 0) {
            auto typeFile = dir / contract::kTypeFile;
            auto imagesDir = dir / contract::kImagesDir;
            auto audioDir = dir / contract::kAudioInputDir;
            std::string type;
            auto typeSt = std::filesystem::symlink_status(typeFile, ec);
            if (!ec && std::filesystem::exists(typeSt) && !std::filesystem::is_symlink(typeSt) && std::filesystem::is_regular_file(typeSt)) {
                std::ifstream in(typeFile);
                std::getline(in, type);
            }
            const JobType jobType = contract::parseJobType(type);
            const auto meta = readMetaJson(dir);
            const bool hasReferencedMedia = meta && meta->reference_inputs &&
                !meta->input_paths.empty() && meta->mode == contract::toString(jobType);
            const bool allowEmptyPrompt =
                (jobType == JobType::Embed &&
                    ((std::filesystem::exists(imagesDir) && std::filesystem::is_directory(imagesDir)) || hasReferencedMedia)) ||
                (jobType == JobType::Stt &&
                    ((std::filesystem::exists(audioDir) && std::filesystem::is_directory(audioDir) && !std::filesystem::is_empty(audioDir)) || hasReferencedMedia));
            if (!allowEmptyPrompt) {
                LOG_DEBUG("Invalid job directory (empty prompt.txt): " + dir.string());
                return false;
            }
        }

        return true;
    } catch (...) {
        return false;
    }
}

JobId Scanner::extractJobId(const std::filesystem::path& dir) const noexcept {
    try {
        return dir.filename().string();
    } catch (...) {
        return "";
    }
}

}
