/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct llama_model;
struct llama_context;
struct llama_context_params;
struct llama_sampler;
struct llama_vocab;
struct mtmd_context;
struct mtmd_bitmap;
struct common_chat_templates;
struct common_chat_params;

namespace nrvna {

struct ModelInfo {
    bool        valid = false;
    std::string desc;                 // llama_model_desc() for display only
    std::string arch;                 // general.architecture, such as llama or qwen2
    int         n_ctx_train = 0;      // training context length
    uint64_t    model_size_bytes = 0; // total parameter bytes
    bool        has_chat_template = false;
    bool        has_encoder = false;
    bool        has_decoder = true;
    int         n_embd_out = 0;       // embedding output dimension
};

struct RunResult {
    bool ok = false;
    std::string output; // A failed run can retain raw partial text for response.txt.
    std::string error;
};

struct GenerationOptions {
    std::string grammar;
};

struct EmbedResult {
    bool ok = false;
    std::vector<float> embedding;
    std::string error;
};

class Runner final {
public:
    explicit Runner(const std::string& modelPath, const std::string& mmprojPath, int numWorkers = 1);
    ~Runner();

    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;
    Runner(Runner&&) = delete;
    Runner& operator=(Runner&&) = delete;

    [[nodiscard]] RunResult run(const std::string& prompt, const GenerationOptions& options = {});
    [[nodiscard]] RunResult run(const std::string& prompt, const std::vector<std::filesystem::path>& imagePaths,
                                const GenerationOptions& options = {});
    [[nodiscard]] RunResult transcribe(const std::string& prompt, const std::vector<std::filesystem::path>& audioPaths);
    [[nodiscard]] EmbedResult embed(const std::string& text);
    [[nodiscard]] EmbedResult embedVision(const std::string& prompt, const std::vector<std::filesystem::path>& imagePaths);
    [[nodiscard]] bool supportsLfm3AudioGeneration() const noexcept;
    // Load the model briefly to read GGUF metadata without starting a server.
    [[nodiscard]] static ModelInfo probeModelInfo(const std::string& modelPath);

private:
    struct SamplingConfig {
        int n_predict = 0;
        int max_ctx = 0;
        float temp = 0.8f;
        int top_k = 40;
        float top_p = 0.9f;
        float min_p = 0.05f;
        float repeat_penalty = 1.1f;
        int repeat_last_n = 64;
        uint32_t seed = 0;
    };

    // Shared model (thread-safe), per-worker mtmd context (not thread-safe)
    static std::shared_ptr<llama_model> shared_model_;
    static std::string current_model_path_;
    static std::mutex model_mutex_;

    // Resolve GGUF sampling defaults once. env_*() uses them as fallbacks.
    // If GGUF has no value, these hold the hardcoded defaults.
    static float gguf_temp_;
    static int   gguf_top_k_;
    static float gguf_top_p_;
    static float gguf_min_p_;
    static float gguf_repeat_penalty_;
    static int   gguf_repeat_last_n_;

    // Per-instance mtmd context for thread-safe vision processing
    std::shared_ptr<mtmd_context> mtmd_owned_;
    std::string mmproj_path_;
    int num_workers_ = 1;

    [[nodiscard]] bool initializeModel(const std::string& modelPath) noexcept;
    void cleanup() noexcept;
    common_chat_params formatPrompt(const std::string& content);
    common_chat_params formatMultimodalPrompt(const std::string& prompt, size_t imageCount, const char* marker);
    SamplingConfig buildSamplingConfig() const;
    void buildContextParams(int n_prompt, const SamplingConfig& config, llama_context_params& params) const;
    llama_sampler* buildSampler(const SamplingConfig& config, const llama_vocab* vocab,
                                const std::string& grammar) const;
    RunResult runText(const std::string& prompt, const GenerationOptions& options);
    RunResult runVision(const std::string& prompt, const std::vector<std::filesystem::path>& imagePaths,
                        const GenerationOptions& options);
    RunResult runStt(const std::string& prompt, const std::vector<std::filesystem::path>& audioPaths);
    std::vector<mtmd_bitmap*> loadImages(const std::vector<std::filesystem::path>& imagePaths) const;
    std::vector<mtmd_bitmap*> loadAudio(const std::vector<std::filesystem::path>& audioPaths,
                                        std::string& error) const;
    void freeBitmaps(std::vector<mtmd_bitmap*>& bitmaps) const noexcept;

    mtmd_context* mtmd_ctx_ = nullptr;

    // Shared chat templates (initialized once at model load, like shared_model_)
    static common_chat_templates* chat_templates_;
};

}
