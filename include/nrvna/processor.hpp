/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */
#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nrvna/types.hpp"
#include <unordered_map>
#include <mutex>

namespace nrvna {

class Runner;
class TtsRunner;

struct PromptReadResult {
    bool ok;
    std::string content;
    std::string error;
};

enum class ProcessResult : uint8_t {
    Success,
    Failed,
    NotFound,
    SystemError
};

class Processor {
public:
    explicit Processor(const std::filesystem::path& workspace,
                       const std::string& modelPath,
                       const std::string& mmprojPath = "",
                       const std::string& vocoderPath = "");
    
    Processor(const Processor&) = delete;
    Processor& operator=(const Processor&) = delete;
    Processor(Processor&&) = delete;
    Processor& operator=(Processor&&) = delete;

    // Pre-initialize runners for all worker threads (MUST be called before threads start)
    bool initializeRunners(int numWorkers);
    bool initializeTtsRunners(int numWorkers);

    [[nodiscard]] ProcessResult process(const JobId& jobId, int workerId) noexcept;

private:
    std::filesystem::path workspace_;
    std::string modelPath_;
    std::string mmprojPath_;
    std::string vocoderPath_;

    // Per-thread Runner instances for Metal compatibility
    std::unordered_map<int, std::unique_ptr<Runner>> runners_;
    std::mutex runnersMutex_;

    // Per-thread TTS Runner instances
    std::unordered_map<int, std::unique_ptr<TtsRunner>> ttsRunners_;
    std::mutex ttsRunnersMutex_;
    
    void completeJob(const std::filesystem::path& jobPath, double elapsed,
                     const std::vector<std::string>& artifacts, const std::string& status);
    [[nodiscard]] bool moveReadyToProcessing(const JobId& jobId) noexcept;
    [[nodiscard]] bool finalizeSuccess(const JobId& jobId, const std::string& result) noexcept;
    [[nodiscard]] bool finalizeFailure(const JobId& jobId, const std::string& error,
                                       std::optional<std::string> partialOutput = std::nullopt) noexcept;
    
    [[nodiscard]] PromptReadResult readPrompt(const JobId& jobId) const noexcept;
    [[nodiscard]] PromptReadResult readGrammar(const JobId& jobId) const noexcept;
    [[nodiscard]] std::optional<JobType> readJobType(const JobId& jobId) const noexcept;
    [[nodiscard]] std::vector<std::filesystem::path> readImages(const JobId& jobId) const noexcept;
    [[nodiscard]] std::vector<std::filesystem::path> readAudio(const JobId& jobId) const noexcept;
    [[nodiscard]] std::filesystem::path getJobPath(const char* phase, const JobId& jobId) const noexcept;
    [[nodiscard]] bool finalizeEmbedding(const JobId& jobId, const std::vector<float>& embedding) noexcept;
    [[nodiscard]] bool finalizeTranscript(const JobId& jobId, const std::string& transcript) noexcept;
    [[nodiscard]] bool finalizeAudio(const JobId& jobId, const std::vector<float>& audio, int sampleRate,
                                     std::string& error) noexcept;

    // Metal-compatible per-thread Runner management
    Runner* getRunnerForWorker(int workerId);
    TtsRunner* getTtsRunnerForWorker(int workerId);
};

}
