/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */

#include "nrvna/runner.hpp"
#include "nrvna/contract.hpp"
#include "nrvna/logger.hpp"
#include "nrvna/safe_file.hpp"
#include "llama_util.hpp"
#include "chat.h"
#include "common.h"
#include "fit.h"
#include "llama.h"
#include "mtmd.h"
#include "mtmd-helper.h"
#include "chat_output.hpp"
#include "think_filter.hpp"
#include "vision_sampling.hpp"
#include "worker_threads.hpp"
#include <chrono>
#include <thread>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>
#include <memory>

namespace nrvna {

// Static member definitions (model is shared, mtmd context is per-worker)
std::shared_ptr<llama_model> Runner::shared_model_ = nullptr;
std::string Runner::current_model_path_ = "";
std::mutex Runner::model_mutex_;

common_chat_templates* Runner::chat_templates_ = nullptr;

// Use these sampling fallbacks when GGUF sampling metadata is not available.
float Runner::gguf_temp_           = 0.8f;
int   Runner::gguf_top_k_          = 40;
float Runner::gguf_top_p_          = 0.9f;
float Runner::gguf_min_p_          = 0.05f;
float Runner::gguf_repeat_penalty_ = 1.1f;
int   Runner::gguf_repeat_last_n_  = 64;

// Vision encoding mutex - serializes mtmd_helper_eval_chunks across all workers
// because the underlying GGML compute graph has shared state that corrupts
// when multiple vision encodings run simultaneously
static std::mutex vision_encoding_mutex_;

static void applyReasoningEffort(common_chat_templates_inputs& inputs) {
    const char* effort = std::getenv("NRVNA_REASONING_EFFORT");
    if (effort && *effort) {
        common_json value = common_json::parse_no_throw(effort);
        if (!value.is_string() && !value.is_number()) {
            value = common_json(std::string(effort));
        }
        inputs.chat_template_kwargs["reasoning_effort"] = value.dump();
        return;
    }

    const char* thinking = std::getenv("NRVNA_THINKING");
    if (thinking && std::string(thinking) == "0") {
        inputs.chat_template_kwargs["reasoning_effort"] = "\"none\"";
    }
}

struct LlamaContextDeleter {
    void operator()(llama_context* ctx) const noexcept {
        if (ctx) llama_free(ctx);
    }
};
using LlamaContextPtr = std::unique_ptr<llama_context, LlamaContextDeleter>;

struct LlamaSamplerDeleter {
    void operator()(llama_sampler* smpl) const noexcept {
        if (smpl) llama_sampler_free(smpl);
    }
};
using LlamaSamplerPtr = std::unique_ptr<llama_sampler, LlamaSamplerDeleter>;

struct MtmdChunksDeleter {
    void operator()(mtmd_input_chunks* chunks) const noexcept {
        if (chunks) mtmd_input_chunks_free(chunks);
    }
};
using MtmdChunksPtr = std::unique_ptr<mtmd_input_chunks, MtmdChunksDeleter>;

struct BitmapList {
    std::vector<mtmd_bitmap*> values;
    ~BitmapList() {
        for (auto* bitmap : values) mtmd_bitmap_free(bitmap);
    }
    void clear() {
        for (auto* bitmap : values) mtmd_bitmap_free(bitmap);
        values.clear();
    }
};

struct LlamaBatchOwner {
    llama_batch value;
    explicit LlamaBatchOwner(int nTokens) : value(llama_batch_init(nTokens, 0, 1)) {}
    ~LlamaBatchOwner() { llama_batch_free(value); }
};

static std::string extractAsrText(const std::string& text) {
    std::string result = detail::stripThinkBlocks(text);
    const std::string marker = "<asr_text>";
    size_t pos = result.find(marker);
    if (pos != std::string::npos) {
        result = result.substr(pos + marker.size());
        size_t end = result.rfind("</asr_text>");
        if (end != std::string::npos) {
            result = result.substr(0, end);
        }
    }
    return detail::trimThinkWhitespace(result);
}

static std::optional<std::string> tokenPiece(const llama_vocab* vocab, llama_token token) {
    char stack[128];
    int n = llama_token_to_piece(vocab, token, stack, sizeof(stack), 0, true);
    if (n >= 0) return std::string(stack, static_cast<size_t>(n));

    std::vector<char> buffer(static_cast<size_t>(-n));
    n = llama_token_to_piece(vocab, token, buffer.data(), buffer.size(), 0, true);
    if (n < 0) return std::nullopt;
    return std::string(buffer.data(), static_cast<size_t>(n));
}

// Read GGUF metadata helpers
static std::string readModelStrMeta(const llama_model* model, const char* key) {
    char buf[256] = {};
    int32_t n = llama_model_meta_val_str(model, key, buf, sizeof(buf));
    return (n > 0) ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

static float readModelFloatMeta(const llama_model* model, const char* key, float fallback) {
    char buf[64] = {};
    int32_t n = llama_model_meta_val_str(model, key, buf, sizeof(buf));
    if (n > 0) {
        try { return std::stof(std::string(buf, static_cast<size_t>(n))); }
        catch (...) {}
    }
    return fallback;
}

static int readModelIntMeta(const llama_model* model, const char* key, int fallback) {
    char buf[64] = {};
    int32_t n = llama_model_meta_val_str(model, key, buf, sizeof(buf));
    if (n > 0) {
        try { return std::stoi(std::string(buf, static_cast<size_t>(n))); }
        catch (...) {}
    }
    return fallback;
}

static void restrictModelToCpu(llama_model_params& params) {
    ggml_backend_dev_t cpu_dev = ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_CPU);
    static ggml_backend_dev_t cpu_only_devices[2] = { nullptr, nullptr };
    cpu_only_devices[0] = cpu_dev;
    cpu_only_devices[1] = nullptr;
    if (cpu_dev) {
        params.devices = cpu_only_devices;
        params.use_extra_bufts = env_int("NRVNA_REPACK", 1) != 0;
    }
}

// Populate ModelInfo from a loaded model pointer
static ModelInfo buildModelInfoFromModel(const llama_model* model) {
    ModelInfo info;
    info.valid = true;

    char desc_buf[256] = {};
    llama_model_desc(model, desc_buf, sizeof(desc_buf));
    info.desc = desc_buf;

    info.arch = readModelStrMeta(model, "general.architecture");
    info.n_ctx_train = llama_model_n_ctx_train(model);
    info.model_size_bytes = llama_model_size(model);
    info.has_chat_template = (llama_model_chat_template(model, nullptr) != nullptr);
    info.has_encoder = llama_model_has_encoder(model);
    info.has_decoder = llama_model_has_decoder(model);
    info.n_embd_out = llama_model_n_embd_out(model);

    return info;
}

ModelInfo Runner::probeModelInfo(const std::string& modelPath) {
    llama_log_set(filtered_llama_log, nullptr);
    ggml_backend_load_all();

    llama_model_params params = llama_model_default_params();
    params.n_gpu_layers = 0;  // Use CPU for a small probe without GPU contention.
    params.no_alloc = true;   // The probe reads GGUF metadata, not model weights.
    params.load_mode = LLAMA_LOAD_MODE_NONE;
    restrictModelToCpu(params);

    llama_model* model = llama_model_load_from_file(modelPath.c_str(), params);
    if (!model) {
        LOG_ERROR("Failed to probe model: " + modelPath);
        return ModelInfo{};
    }

    ModelInfo info = buildModelInfoFromModel(model);
    llama_model_free(model);
    return info;
}

Runner::Runner(const std::string& modelPath, const std::string& mmprojPath, int numWorkers)
    : mmproj_path_(mmprojPath), num_workers_(std::max(1, numWorkers)) {
    llama_log_set(filtered_llama_log, nullptr);
    ggml_backend_load_all();

    // Model loading is shared across workers (thread-safe)
    {
        std::lock_guard<std::mutex> lock(model_mutex_);
        if (!shared_model_ || current_model_path_ != modelPath) {
            LOG_INFO("Loading model: " + modelPath);

            const bool gpuLayersOverridden = std::getenv("NRVNA_GPU_LAYERS") != nullptr;
            llama_model_params model_params = llama_model_default_params();
            common_params fit_params;
            bool fitted = false;
            if (gpuLayersOverridden) {
                model_params.n_gpu_layers = std::max(0, env_int("NRVNA_GPU_LAYERS", 0));
            } else if (llama_supports_gpu_offload()) {
                fit_params.model.path = modelPath;
                const int workers = num_workers_;
                const int batch = env_positive_int("NRVNA_BATCH", 2048);
                const int ubatch = std::min(batch, env_positive_int("NRVNA_UBATCH", batch));
                const auto scaleForWorkers = [workers](int value) {
                    return static_cast<int32_t>(std::min<int64_t>(
                        static_cast<int64_t>(value) * workers,
                        std::numeric_limits<int32_t>::max()));
                };
                // Fit one shared model against the aggregate contexts used by all workers.
                fit_params.n_ctx = scaleForWorkers(env_positive_int("NRVNA_MAX_CTX", 8192));
                fit_params.n_parallel = workers;
                fit_params.n_batch = scaleForWorkers(batch);
                fit_params.n_ubatch = scaleForWorkers(ubatch);
                fit_params.tensor_buft_overrides.resize(llama_max_tensor_buft_overrides());
                model_params = common_model_params_to_llama(fit_params);
                auto context_params = common_context_params_to_llama(fit_params);
                bool fitInputsAvailable = true;
                if (!mmprojPath.empty()) {
                    auto mmproj_params = mtmd_context_params_default();
                    mmproj_params.use_gpu = true;
                    const auto mmproj_usage = mtmd_get_memory_usage(mmprojPath.c_str(), mmproj_params);
                    fitInputsAvailable = !mmproj_usage.backend_mem_usage.empty();
                    if (!fitInputsAvailable) {
                        LOG_WARN("Could not estimate projector GPU memory; using CPU inference");
                    }
                    for (const auto& [device, bytes] : mmproj_usage.backend_mem_usage) {
                        for (size_t i = 0; i < ggml_backend_dev_count(); ++i) {
                            if (ggml_backend_dev_get(i) == device && i < fit_params.fit_params_target.size()) {
                                auto& target = fit_params.fit_params_target[i];
                                target = bytes > std::numeric_limits<size_t>::max() - target
                                    ? std::numeric_limits<size_t>::max()
                                    : target + bytes;
                                break;
                            }
                        }
                    }
                }
                if (fitInputsAvailable) {
                    const auto status = common_fit_params(
                        fit_params.model.get_paths(), &model_params, &context_params,
                        fit_params.tensor_split, fit_params.tensor_buft_overrides.data(),
                        fit_params.fit_params_target.data(), fit_params.fit_params_min_ctx,
                        nullptr, GGML_LOG_LEVEL_ERROR);
                    fitted = status == COMMON_PARAMS_FIT_STATUS_SUCCESS;
                }
                if (!fitted) {
                    if (fitInputsAvailable) LOG_WARN("GPU memory fit failed; using CPU inference");
                    model_params = llama_model_default_params();
                    model_params.n_gpu_layers = 0;
                }
            } else {
                model_params.n_gpu_layers = 0;
            }
            if (!fitted && model_params.n_gpu_layers == 0) {
                restrictModelToCpu(model_params);
            }

            llama_model* model = llama_model_load_from_file(modelPath.c_str(), model_params);
            if (!model) {
                LOG_ERROR("Failed to load model: " + modelPath);
                throw std::runtime_error("Failed to load model: " + modelPath);
            }

            // Free old chat templates before replacing model
            if (chat_templates_) {
                common_chat_templates_free(chat_templates_);
                chat_templates_ = nullptr;
            }

            shared_model_ = std::shared_ptr<llama_model>(model, llama_model_free);
            current_model_path_ = modelPath;
            if (!gpuLayersOverridden) {
                set_auto_gpu_layers(model_params.n_gpu_layers < 0
                    ? static_cast<int>(llama_model_n_layer(model))
                    : model_params.n_gpu_layers);
            }

            // Resolve GGUF sampling defaults once. Log values from the model.
            auto resolveGgufFloat = [&](const char* key, float hardcoded, float& out) {
                float v = readModelFloatMeta(model, key, -1.0f);
                if (v >= 0.0f) {
                    LOG_INFO(std::string("Model sampling hint: ") + key + "=" + std::to_string(v));
                    out = v;
                } else {
                    out = hardcoded;
                }
            };
            auto resolveGgufInt = [&](const char* key, int hardcoded, int& out) {
                int v = readModelIntMeta(model, key, -1);
                if (v >= 0) {
                    LOG_INFO(std::string("Model sampling hint: ") + key + "=" + std::to_string(v));
                    out = v;
                } else {
                    out = hardcoded;
                }
            };
            resolveGgufFloat("general.sampling.temp",           0.8f,  gguf_temp_);
            resolveGgufInt  ("general.sampling.top_k",          40,    gguf_top_k_);
            resolveGgufFloat("general.sampling.top_p",          0.9f,  gguf_top_p_);
            resolveGgufFloat("general.sampling.min_p",          0.05f, gguf_min_p_);
            resolveGgufFloat("general.sampling.penalty_repeat", 1.1f,  gguf_repeat_penalty_);
            resolveGgufInt  ("general.sampling.penalty_last_n", 64,    gguf_repeat_last_n_);

            LOG_INFO("Model loaded successfully");

            // Initialize the Jinja or legacy chat template.
            // NRVNA_CHAT_TEMPLATE_FILE overrides the GGUF template. Some models
            // reject plain string content without this override.
            std::string tmpl_override;
            if (const char* path = std::getenv("NRVNA_CHAT_TEMPLATE_FILE")) {
                std::ifstream f(path);
                if (f) {
                    tmpl_override.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                    LOG_INFO("Chat template overridden from: " + std::string(path));
                } else {
                    throw std::runtime_error("NRVNA_CHAT_TEMPLATE_FILE set but unreadable: " + std::string(path));
                }
            }
            auto tmpl_ptr = common_chat_templates_init(shared_model_.get(), tmpl_override, "", "");
            chat_templates_ = tmpl_ptr.release();
        }
    }

    // Each worker gets its own mtmd context (NOT thread-safe, so per-instance)
    // CRITICAL: Divide CPU threads among workers to prevent contention
    if (!mmprojPath.empty()) {
        LOG_INFO("Loading mmproj: " + mmprojPath);
        mtmd_context_params mparams = mtmd_context_params_default();
        mparams.use_gpu = effective_gpu_layers() != 0;

        // Divide threads among workers to prevent parallel vision corruption
        int total_threads = std::thread::hardware_concurrency();
        mparams.n_threads = detail::threadsPerWorker(total_threads, num_workers_);
        LOG_INFO("Vision threads per worker: " + std::to_string(mparams.n_threads) +
                 " (total: " + std::to_string(total_threads) + ", workers: " + std::to_string(num_workers_) + ")");
        mparams.print_timings = false;
        mparams.warmup = env_int("NRVNA_WARMUP", 0) != 0;

        int image_max_tokens = env_int("NRVNA_IMAGE_MAX_TOKENS", 0);
        if (image_max_tokens > 0) {
            mparams.image_max_tokens = image_max_tokens;
            LOG_INFO("Image max tokens: " + std::to_string(image_max_tokens));
        }

        int flash_attn = env_int("NRVNA_FLASH_ATTN", -1);
        if (flash_attn >= 0) {
            mparams.flash_attn_type = static_cast<llama_flash_attn_type>(flash_attn);
            LOG_INFO("Flash attention: " + std::to_string(flash_attn));
        }

        mtmd_context* ctx = mtmd_init_from_file(mmprojPath.c_str(), shared_model_.get(), mparams);
        if (!ctx) {
            LOG_WARN("Failed to load mmproj: " + mmprojPath + " - running in text-only mode");
            mtmd_ctx_ = nullptr;
        } else {
            mtmd_owned_ = std::shared_ptr<mtmd_context>(ctx, mtmd_free);
            mtmd_ctx_ = ctx;
            LOG_INFO("Multimodal support enabled");
        }
    } else {
        mtmd_ctx_ = nullptr;
    }
}

Runner::~Runner() {
    // chat_templates_ is shared. Free it only when the model changes.
}

Runner::SamplingConfig Runner::buildSamplingConfig() const {
    SamplingConfig config;
    const llama_model* model = shared_model_.get();
    const int n_ctx_train = llama_model_n_ctx_train(model);

    // Precedence: env var > GGUF metadata (cached at model load) > hardcoded default
    config.temp           = env_float("NRVNA_TEMP",           gguf_temp_);
    config.top_k          = env_int  ("NRVNA_TOP_K",          gguf_top_k_);
    config.top_p          = env_float("NRVNA_TOP_P",          gguf_top_p_);
    config.min_p          = env_float("NRVNA_MIN_P",          gguf_min_p_);
    config.repeat_penalty = env_float("NRVNA_REPEAT_PENALTY", gguf_repeat_penalty_);
    config.repeat_last_n  = env_int  ("NRVNA_REPEAT_LAST_N",  gguf_repeat_last_n_);
    config.seed = static_cast<uint32_t>(env_int("NRVNA_SEED", 0));

    config.max_ctx = std::min(n_ctx_train, env_positive_int("NRVNA_MAX_CTX", 8192));
    int n_predict = env_positive_int("NRVNA_PREDICT", 2048);
    if (!std::getenv("NRVNA_PREDICT")) {
        n_predict = env_positive_int("NRVNA_N_PREDICT", 2048);
    }
    config.n_predict = n_predict;

    const int batch = env_positive_int("NRVNA_BATCH", 2048);
    const int ubatch = env_positive_int("NRVNA_UBATCH", batch);
    const int image_max_tokens = env_int("NRVNA_IMAGE_MAX_TOKENS", 0);
    const char* thinking = std::getenv("NRVNA_THINKING");

    LOG_INFO("nrvna runtime config: gpu_layers=" + std::to_string(effective_gpu_layers()) +
             " max_ctx=" + std::to_string(config.max_ctx) +
             " n_predict=" + std::to_string(config.n_predict) +
             " batch=" + std::to_string(batch) +
             " ubatch=" + std::to_string(ubatch) +
             " thinking=" + std::string(thinking && std::string(thinking) == "0" ? "off" : "on") +
             " image_max_tokens=" + (image_max_tokens > 0 ? std::to_string(image_max_tokens) : std::string("default")) +
             " model_ctx=" + std::to_string(n_ctx_train));

    return config;
}

void Runner::buildContextParams(int n_prompt, const SamplingConfig& config, llama_context_params& params) const {
    params = llama_context_default_params();
    const int threads = detail::threadsPerWorker(std::thread::hardware_concurrency(), num_workers_);
    params.n_threads = threads;
    params.n_threads_batch = threads;
    params.n_ctx = std::min(n_prompt + config.n_predict + 64, config.max_ctx);
    const int n_batch = std::max(1, std::min(n_prompt, env_positive_int("NRVNA_BATCH", 2048)));
    params.n_batch = n_batch;
    // Default ubatch to batch so vision encoders can opt into smaller chunks only when needed.
    params.n_ubatch = std::max(1, std::min(n_batch, env_positive_int("NRVNA_UBATCH", n_batch)));
    params.no_perf = false;

    if (effective_gpu_layers() == 0) {
        params.offload_kqv = false;
        params.op_offload = false;
    }
}

llama_sampler* Runner::buildSampler(const SamplingConfig& config, const llama_vocab* vocab,
                                    const std::string& grammar) const {
    auto sparams = llama_sampler_chain_default_params();
    sparams.no_perf = false;
    llama_sampler* smpl = llama_sampler_chain_init(sparams);

    if (!grammar.empty()) {
        llama_sampler* grammarSampler = llama_sampler_init_grammar(vocab, grammar.c_str(), "root");
        if (!grammarSampler) {
            llama_sampler_free(smpl);
            throw std::runtime_error("invalid GBNF grammar");
        }
        llama_sampler_chain_add(smpl, grammarSampler);
    }

    llama_sampler_chain_add(smpl, llama_sampler_init_penalties(
        llama_vocab_n_tokens(vocab),
        config.repeat_last_n,
        config.repeat_penalty,
        0.0f,
        0.0f
    ));

    llama_sampler_chain_add(smpl, llama_sampler_init_top_k(config.top_k));
    llama_sampler_chain_add(smpl, llama_sampler_init_top_p(config.top_p, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_min_p(config.min_p, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_temp(config.temp));
    llama_sampler_chain_add(smpl, llama_sampler_init_dist(config.seed));

    return smpl;
}

RunResult Runner::run(const std::string& prompt, const GenerationOptions& options) {
    return runText(prompt, options);
}

RunResult Runner::transcribe(const std::string& prompt, const std::vector<std::filesystem::path>& audioPaths) {
    return runStt(prompt, audioPaths);
}

EmbedResult Runner::embed(const std::string& text) {
    if (!shared_model_) {
        return {false, {}, "Model not loaded"};
    }

    try {
        const llama_vocab* vocab = llama_model_get_vocab(shared_model_.get());

        // Tokenize input
        const int n_tokens = -llama_tokenize(vocab, text.c_str(), text.size(), nullptr, 0, true, true);
        if (n_tokens <= 0) {
            return {false, {}, "Failed to tokenize input"};
        }

        std::vector<llama_token> tokens(n_tokens);
        if (llama_tokenize(vocab, text.c_str(), text.size(), tokens.data(), tokens.size(), true, true) < 0) {
            return {false, {}, "Failed to tokenize input"};
        }

        const int max_ctx = std::min(llama_model_n_ctx_train(shared_model_.get()), env_positive_int("NRVNA_MAX_CTX", 8192));
        if (n_tokens + 1 > max_ctx) {
            return {false, {}, "Embedding input too large for context budget: input_tokens=" +
                std::to_string(n_tokens) + " max_ctx=" + std::to_string(max_ctx)};
        }

        // Create context with embedding mode enabled
        llama_context_params ctx_params = llama_context_default_params();
        ctx_params.n_ctx = n_tokens + 1;
        ctx_params.n_batch = n_tokens;
        ctx_params.n_ubatch = n_tokens;  // encoder requires n_ubatch >= n_tokens
        const int threads = detail::threadsPerWorker(std::thread::hardware_concurrency(), num_workers_);
        ctx_params.n_threads = threads;
        ctx_params.n_threads_batch = threads;
        ctx_params.embeddings = true;
        ctx_params.pooling_type = LLAMA_POOLING_TYPE_UNSPECIFIED;  // Honor the model's declared pooling strategy.
        if (effective_gpu_layers() == 0) {
            ctx_params.offload_kqv = false;
            ctx_params.op_offload = false;
        }

        LlamaContextPtr ctx(llama_init_from_model(shared_model_.get(), ctx_params));
        if (!ctx) {
            return {false, {}, "Failed to create embedding context"};
        }

        // Create batch and decode
        llama_batch batch = llama_batch_get_one(tokens.data(), tokens.size());
        if (llama_decode(ctx.get(), batch) != 0) {
            return {false, {}, "Failed to decode for embeddings"};
        }

        // Get embeddings
        float* emb = llama_get_embeddings_seq(ctx.get(), 0);
        if (!emb) {
            // Fall back to getting embeddings from last token
            emb = llama_get_embeddings_ith(ctx.get(), -1);
        }

        if (!emb) {
            return {false, {}, "Failed to get embeddings"};
        }

        int n_embd = llama_model_n_embd_out(shared_model_.get());
        std::vector<float> embedding(emb, emb + n_embd);

        // Apply the same L2 normalization as common_embd_normalize(, , , 2).
        // Non-zero stored vectors have unit length. Zero vectors remain zero.
        // This supports direct dot-product comparison without reader-side normalization.
        double norm = 0.0;
        for (float v : embedding) { norm += v * v; }
        norm = std::sqrt(norm);
        if (norm > 0.0) {
            for (float& v : embedding) { v /= norm; }
        }

        LOG_INFO("Generated embedding with " + std::to_string(n_embd) + " dimensions (L2 normalized)");
        return {true, std::move(embedding), ""};

    } catch (const std::exception& e) {
        LOG_ERROR("Embedding error: " + std::string(e.what()));
        return {false, {}, "Embedding error: " + std::string(e.what())};
    }
}

EmbedResult Runner::embedVision(const std::string& prompt, const std::vector<std::filesystem::path>& imagePaths) {
    if (!shared_model_) {
        return {false, {}, "Model not loaded"};
    }

    if (!mtmd_ctx_) {
        return {false, {}, "Vision embedding requires --mmproj flag"};
    }

    if (imagePaths.empty()) {
        return {false, {}, "No images provided for vision embedding"};
    }

    mtmd_input_chunks* chunks = nullptr;
    std::vector<mtmd_bitmap*> bitmaps;
    llama_context* ctx = nullptr;
    try {
        const char* marker = mtmd_get_marker(mtmd_ctx_);
        std::string formatted_prompt = formatMultimodalPrompt(prompt, imagePaths.size(), marker).prompt.str();

        bitmaps = loadImages(imagePaths);
        if (bitmaps.empty()) {
            return {false, {}, "Failed to load image(s)"};
        }

        mtmd_input_text text{formatted_prompt.c_str(), formatted_prompt.size(), true, true};

        chunks = mtmd_input_chunks_init();
        if (!chunks) {
            freeBitmaps(bitmaps);
            return {false, {}, "Failed to init image chunks"};
        }

        std::vector<const mtmd_bitmap*> bitmap_ptrs;
        bitmap_ptrs.reserve(bitmaps.size());
        for (auto* bmp : bitmaps) {
            bitmap_ptrs.push_back(bmp);
        }

        int32_t res = mtmd_tokenize(mtmd_ctx_, chunks, &text, bitmap_ptrs.data(), bitmap_ptrs.size());
        if (res != 0) {
            mtmd_input_chunks_free(chunks);
            chunks = nullptr;
            freeBitmaps(bitmaps);
            return {false, {}, "Failed to tokenize multimodal prompt"};
        }

        const int n_prompt = static_cast<int>(mtmd_helper_get_n_tokens(chunks));
        llama_context_params ctx_params = llama_context_default_params();
        ctx_params.n_ctx = std::max(n_prompt + 8, 128);
        ctx_params.n_batch = std::max(1, std::min(n_prompt, env_int("NRVNA_BATCH", 2048)));
        const int threads = detail::threadsPerWorker(std::thread::hardware_concurrency(), num_workers_);
        ctx_params.n_threads = threads;
        ctx_params.n_threads_batch = threads;
        ctx_params.embeddings = true;
        ctx_params.pooling_type = LLAMA_POOLING_TYPE_MEAN;
        ctx_params.no_perf = false;
        if (effective_gpu_layers() == 0) {
            ctx_params.offload_kqv = false;
            ctx_params.op_offload = false;
        }

        ctx = llama_init_from_model(shared_model_.get(), ctx_params);
        if (!ctx) {
            mtmd_input_chunks_free(chunks);
            chunks = nullptr;
            freeBitmaps(bitmaps);
            return {false, {}, "Failed to create embedding context"};
        }

        llama_pos n_past = 0;
        {
            std::lock_guard<std::mutex> vision_lock(vision_encoding_mutex_);
            if (mtmd_helper_eval_chunks(mtmd_ctx_, ctx, chunks, 0, 0, ctx_params.n_batch, true, &n_past) != 0) {
                llama_free(ctx);
                mtmd_input_chunks_free(chunks);
                chunks = nullptr;
                freeBitmaps(bitmaps);
                return {false, {}, "Failed to eval multimodal prompt"};
            }
        }

        mtmd_input_chunks_free(chunks);
        chunks = nullptr;
        freeBitmaps(bitmaps);

        float* emb = llama_get_embeddings_seq(ctx, 0);
        if (!emb) {
            emb = llama_get_embeddings_ith(ctx, -1);
        }
        if (!emb) {
            llama_free(ctx);
            return {false, {}, "Failed to get multimodal embeddings"};
        }

        int n_embd = llama_model_n_embd_out(shared_model_.get());
        if (n_embd <= 0) {
            n_embd = llama_model_n_embd(shared_model_.get());
        }
        if (n_embd <= 0) {
            llama_free(ctx);
            return {false, {}, "Invalid embedding dimension"};
        }

        std::vector<float> embedding(emb, emb + n_embd);
        llama_free(ctx);

        // Match embed() and upstream common_embd_normalize(, , , 2).
        double norm = 0.0;
        for (float v : embedding) { norm += v * v; }
        norm = std::sqrt(norm);
        if (norm > 0.0) {
            for (float& v : embedding) { v /= norm; }
        }

        LOG_INFO("Generated multimodal embedding with " + std::to_string(n_embd) +
                 " dimensions from " + std::to_string(imagePaths.size()) + " image(s)");
        return {true, std::move(embedding), ""};

    } catch (const std::exception& e) {
        if (ctx) {
            llama_free(ctx);
        }
        if (chunks) {
            mtmd_input_chunks_free(chunks);
        }
        freeBitmaps(bitmaps);
        LOG_ERROR("Vision embedding error: " + std::string(e.what()));
        return {false, {}, "Vision embedding error: " + std::string(e.what())};
    }
}

RunResult Runner::run(const std::string& prompt, const std::vector<std::filesystem::path>& imagePaths,
                      const GenerationOptions& options) {
    if (imagePaths.empty()) {
        return runText(prompt, options);
    }
    return runVision(prompt, imagePaths, options);
}

RunResult Runner::runText(const std::string& prompt, const GenerationOptions& options) {
    if (!shared_model_) {
        return {false, "", "Model not loaded"};
    }

    try {
        SamplingConfig config = buildSamplingConfig();
        auto chat = formatPrompt(prompt);
        std::string formatted_prompt = chat.prompt.str();
        const llama_vocab* vocab = llama_model_get_vocab(shared_model_.get());
        const int n_prompt = -llama_tokenize(vocab, formatted_prompt.c_str(), formatted_prompt.size(), NULL, 0, true, true);
        if (n_prompt <= 0) {
            return {false, "", "Failed to tokenize input"};
        }

        constexpr int kContextOverhead = 64;
        int max_predict = config.max_ctx - n_prompt - kContextOverhead;
        if (max_predict <= 0) {
            return {false, "", "Prompt too large for context budget: prompt_tokens=" +
                std::to_string(n_prompt) + " max_ctx=" + std::to_string(config.max_ctx) +
                " overhead=" + std::to_string(kContextOverhead) +
                " requested_n_predict=" + std::to_string(config.n_predict)};
        }
        if (config.n_predict > max_predict) {
            config.n_predict = max_predict;
        }

        std::vector<llama_token> prompt_tokens(n_prompt);
        if (llama_tokenize(vocab, formatted_prompt.c_str(), formatted_prompt.size(), prompt_tokens.data(), prompt_tokens.size(), true, true) < 0) {
            return {false, "", "Failed to tokenize the prompt"};
        }

        llama_context_params ctx_params;
        buildContextParams(n_prompt, config, ctx_params);
        LlamaContextPtr ctx(llama_init_from_model(shared_model_.get(), ctx_params));
        if (!ctx) {
            return {false, "", "Failed to create context"};
        }

        LOG_DEBUG("Context: " + std::to_string(ctx_params.n_ctx) + " tokens");

        LlamaSamplerPtr smpl(buildSampler(config, vocab, options.grammar));

        llama_token decoder_start_token_id = 0;
        if (llama_model_has_encoder(shared_model_.get())) {
            llama_batch enc_batch = llama_batch_get_one(prompt_tokens.data(), prompt_tokens.size());
            if (llama_encode(ctx.get(), enc_batch)) {
                LOG_ERROR("Failed to encode");
                return {false, "", "Failed to encode"};
            }

            decoder_start_token_id = llama_model_decoder_start_token(shared_model_.get());
            if (decoder_start_token_id == LLAMA_TOKEN_NULL) {
                decoder_start_token_id = llama_vocab_bos(vocab);
            }
        }

        // Decode prompt in n_batch-sized chunks (reference: simple.cpp)
        int n_batch = ctx_params.n_batch;

        if (decoder_start_token_id != 0) {
            // Encoder model: decode the start token
            llama_batch start_batch = llama_batch_get_one(&decoder_start_token_id, 1);
            if (llama_decode(ctx.get(), start_batch)) {
                LOG_ERROR("Failed to decode start token");
                return {false, "", "Failed to decode start token"};
            }
        } else {
            // Standard model: decode prompt in chunks
            for (int i = 0; i < n_prompt; i += n_batch) {
                int n_eval = std::min(n_batch, n_prompt - i);
                llama_batch batch = llama_batch_get_one(prompt_tokens.data() + i, n_eval);
                if (llama_decode(ctx.get(), batch)) {
                    LOG_ERROR("Failed to decode prompt chunk");
                    return {false, "", "Failed to decode prompt"};
                }
            }
        }

        std::string output;
        llama_token new_token_id;
        int generated = 0;
        bool reachedEnd = false;
        for (; generated < config.n_predict; ) {
            new_token_id = llama_sampler_sample(smpl.get(), ctx.get(), -1);

            if (llama_vocab_is_eog(vocab, new_token_id)) {
                reachedEnd = true;
                break;
            }

            auto piece = tokenPiece(vocab, new_token_id);
            if (!piece) {
                LOG_ERROR("Failed to convert token to piece");
                return {false, "", "Failed to convert generated token to text"};
            }
            output += *piece;

            llama_batch gen_batch = llama_batch_get_one(&new_token_id, 1);
            if (llama_decode(ctx.get(), gen_batch)) {
                LOG_ERROR("Failed to decode generated token");
                return {false, "", "Failed to decode generated token"};
            }
            generated += 1;
        }

        LOG_INFO("Generated " + std::to_string(output.size()) + " bytes");
        if (!reachedEnd) {
            return {false, output, "Generation limit reached before end of generation; increase NRVNA_PREDICT or NRVNA_MAX_CTX"};
        }
        if (options.grammar.empty()) {
            output = detail::extractChatOutput(output, chat);
        }
        if (output.empty()) {
            return {false, "", "Model produced no answer text; increase NRVNA_PREDICT or adjust its chat template"};
        }
        return {true, output, ""};

    } catch (const std::exception& e) {
        LOG_ERROR("Inference error: " + std::string(e.what()));
        return {false, "", "Inference error: " + std::string(e.what())};
    }
}

RunResult Runner::runVision(const std::string& prompt, const std::vector<std::filesystem::path>& imagePaths,
                            const GenerationOptions& options) {
    if (!shared_model_) {
        return {false, "", "Model not loaded"};
    }

    if (!mtmd_ctx_) {
        return {false, "", "Vision job requires --mmproj flag"};
    }

    try {
        SamplingConfig config = buildSamplingConfig();

        // Lower temperature for vision tasks (more accurate OCR/descriptions)
        const char* vision_temp = std::getenv("NRVNA_VISION_TEMP");
        const char* general_temp = std::getenv("NRVNA_TEMP");
        const bool has_model_temp = readModelFloatMeta(shared_model_.get(), "general.sampling.temp", -1.0f) >= 0.0f;
        config.temp = detail::resolveVisionTemperature(
            config.temp,
            has_model_temp,
            general_temp != nullptr,
            vision_temp != nullptr,
            vision_temp ? env_float("NRVNA_VISION_TEMP", config.temp) : config.temp);

        LOG_INFO("Vision job: " + std::to_string(imagePaths.size()) + " image(s), temp=" + std::to_string(config.temp));

        const char* marker = mtmd_default_marker();
        auto chat = formatMultimodalPrompt(prompt, imagePaths.size(), marker);
        std::string formatted_prompt = chat.prompt.str();

        auto loadStart = std::chrono::steady_clock::now();
        BitmapList bitmaps{loadImages(imagePaths)};
        if (bitmaps.values.empty()) {
            return {false, "", "Failed to load image(s)"};
        }
        auto loadTime = std::chrono::duration<double>(std::chrono::steady_clock::now() - loadStart).count();
        LOG_DEBUG("Image load time: " + std::to_string(loadTime) + "s");

        mtmd_input_text text{formatted_prompt.c_str(), formatted_prompt.size(), true, true};

        MtmdChunksPtr chunks(mtmd_input_chunks_init());
        if (!chunks) {
            return {false, "", "Failed to init image chunks"};
        }

        std::vector<const mtmd_bitmap*> bitmap_ptrs;
        bitmap_ptrs.reserve(bitmaps.values.size());
        for (auto* bmp : bitmaps.values) {
            bitmap_ptrs.push_back(bmp);
        }

        int32_t res = mtmd_tokenize(mtmd_ctx_, chunks.get(), &text, bitmap_ptrs.data(), bitmap_ptrs.size());
        if (res != 0) {
            return {false, "", "Failed to tokenize multimodal prompt"};
        }

        size_t n_prompt = mtmd_helper_get_n_tokens(chunks.get());
        constexpr int kContextOverhead = 64;
        int max_predict = config.max_ctx - static_cast<int>(n_prompt) - kContextOverhead;
        if (max_predict <= 0) {
            return {false, "", "Prompt too large for context budget: prompt_tokens=" +
                std::to_string(n_prompt) + " max_ctx=" + std::to_string(config.max_ctx) +
                " overhead=" + std::to_string(kContextOverhead) +
                " requested_n_predict=" + std::to_string(config.n_predict)};
        }
        if (config.n_predict > max_predict) {
            config.n_predict = max_predict;
        }
        llama_context_params ctx_params;
        buildContextParams(static_cast<int>(n_prompt), config, ctx_params);
        LlamaContextPtr ctx(llama_init_from_model(shared_model_.get(), ctx_params));
        if (!ctx) {
            return {false, "", "Failed to create context"};
        }

        const llama_vocab* vocab = llama_model_get_vocab(shared_model_.get());
        LlamaSamplerPtr smpl(buildSampler(config, vocab, options.grammar));
        llama_pos n_past = 0;

        // CRITICAL: Serialize vision encoding across all workers
        // The GGML compute graph has shared state that corrupts when multiple
        // vision encodings run simultaneously, even with separate mtmd contexts
        auto encodeStart = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> vision_lock(vision_encoding_mutex_);
            if (mtmd_helper_eval_chunks(mtmd_ctx_, ctx.get(), chunks.get(), 0, 0, ctx_params.n_batch, true, &n_past) != 0) {
                return {false, "", "Failed to eval multimodal prompt"};
            }
        }

        chunks.reset();
        bitmaps.clear();

        auto encodeTime = std::chrono::duration<double>(std::chrono::steady_clock::now() - encodeStart).count();
        LOG_INFO("Vision encoding: " + std::to_string(encodeTime) + "s for " + std::to_string(n_past) + " tokens");

        // Token generation loop with explicit position tracking (matches reference)
        std::string output;
        llama_token new_token_id;
        LlamaBatchOwner batchOwner(1);
        llama_batch& batch = batchOwner.value;
        std::string generationError;
        bool reachedEnd = false;

        for (int i = 0; i < config.n_predict; ++i) {
            new_token_id = llama_sampler_sample(smpl.get(), ctx.get(), -1);

            if (llama_vocab_is_eog(vocab, new_token_id)) {
                reachedEnd = true;
                break;
            }

            auto piece = tokenPiece(vocab, new_token_id);
            if (!piece) {
                generationError = "Failed to convert generated vision token to text";
                break;
            }
            output += *piece;

            // Decode next token with explicit position (like reference)
            batch.n_tokens = 1;
            batch.token[0] = new_token_id;
            batch.pos[0] = n_past++;
            batch.n_seq_id[0] = 1;
            batch.seq_id[0][0] = 0;
            batch.logits[0] = true;

            if (llama_decode(ctx.get(), batch)) {
                generationError = "Failed to decode generated vision token";
                break;
            }
        }

        if (!generationError.empty()) {
            return {false, "", generationError};
        }

        LOG_INFO("Generated " + std::to_string(output.size()) + " bytes before strip");
        if (!reachedEnd) {
            return {false, output, "Generation limit reached before end of generation; increase NRVNA_PREDICT or NRVNA_MAX_CTX"};
        }
        if (options.grammar.empty()) {
            output = detail::extractChatOutput(output, chat);
        }
        if (output.empty()) {
            return {false, "", "Model produced no answer text; increase NRVNA_PREDICT or adjust its chat template"};
        }
        return {true, output, ""};

    } catch (const std::exception& e) {
        return {false, "", "Multimodal inference error: " + std::string(e.what())};
    }
}

RunResult Runner::runStt(const std::string& prompt, const std::vector<std::filesystem::path>& audioPaths) {
    if (!shared_model_) {
        return {false, "", "Model not loaded"};
    }

    if (!mtmd_ctx_) {
        return {false, "", "STT job requires --mmproj flag"};
    }

    if (!mtmd_support_audio(mtmd_ctx_)) {
        return {false, "", "Current mmproj does not support audio input"};
    }

    if (audioPaths.empty()) {
        return {false, "", "No audio file provided for STT"};
    }

    try {
        SamplingConfig config = buildSamplingConfig();
        config.temp = env_float("NRVNA_STT_TEMP", config.temp);
        config.n_predict = env_int("NRVNA_STT_PREDICT", config.n_predict);

        LOG_INFO("STT job: " + std::to_string(audioPaths.size()) + " audio file(s), temp=" + std::to_string(config.temp));

        const char* marker = mtmd_default_marker();
        const auto asr_preset = common_chat_get_asr_prompt(chat_templates_, "");
        const std::string task = prompt.empty()
            ? (asr_preset.user.empty() ? "Transcribe the audio." : asr_preset.user)
            : prompt;
        std::string content = task;
        for (size_t i = 0; i < audioPaths.size(); ++i) {
            content += marker;
        }

        std::string formatted_prompt;
        if (chat_templates_) {
            common_chat_templates_inputs inputs;
            if (!asr_preset.system.empty()) {
                common_chat_msg system;
                system.role = "system";
                system.content = asr_preset.system;
                inputs.messages.push_back(std::move(system));
            }
            common_chat_msg user;
            user.role = "user";
            user.content = std::move(content);
            inputs.messages.push_back(std::move(user));
            inputs.use_jinja = true;
            inputs.add_generation_prompt = true;
            inputs.enable_thinking = false;
            formatted_prompt = common_chat_templates_apply(chat_templates_, inputs).prompt.str();
        } else {
            formatted_prompt = std::move(content);
        }

        std::string loadError;
        BitmapList audioBitmaps{loadAudio(audioPaths, loadError)};
        if (audioBitmaps.values.empty()) {
            return {false, "", "Failed to load audio file(s): " + loadError};
        }

        mtmd_input_text text{formatted_prompt.c_str(), formatted_prompt.size(), true, true};

        MtmdChunksPtr chunks(mtmd_input_chunks_init());
        if (!chunks) {
            return {false, "", "Failed to init audio chunks"};
        }

        std::vector<const mtmd_bitmap*> bitmap_ptrs;
        bitmap_ptrs.reserve(audioBitmaps.values.size());
        for (auto* bmp : audioBitmaps.values) {
            bitmap_ptrs.push_back(bmp);
        }

        int32_t res = mtmd_tokenize(mtmd_ctx_, chunks.get(), &text, bitmap_ptrs.data(), bitmap_ptrs.size());
        if (res != 0) {
            return {false, "", "Failed to tokenize audio prompt"};
        }

        size_t n_prompt = mtmd_helper_get_n_tokens(chunks.get());
        constexpr int kContextOverhead = 64;
        int max_predict = config.max_ctx - static_cast<int>(n_prompt) - kContextOverhead;
        if (max_predict <= 0) {
            return {false, "", "Prompt too large for context budget: prompt_tokens=" +
                std::to_string(n_prompt) + " max_ctx=" + std::to_string(config.max_ctx) +
                " overhead=" + std::to_string(kContextOverhead) +
                " requested_n_predict=" + std::to_string(config.n_predict)};
        }
        if (config.n_predict > max_predict) {
            config.n_predict = max_predict;
        }

        llama_context_params ctx_params;
        buildContextParams(static_cast<int>(n_prompt), config, ctx_params);
        LlamaContextPtr ctx(llama_init_from_model(shared_model_.get(), ctx_params));
        if (!ctx) {
            return {false, "", "Failed to create STT context"};
        }

        const llama_vocab* vocab = llama_model_get_vocab(shared_model_.get());
        LlamaSamplerPtr smpl(buildSampler(config, vocab, ""));
        llama_pos n_past = 0;
        {
            std::lock_guard<std::mutex> media_lock(vision_encoding_mutex_);
            if (mtmd_helper_eval_chunks(mtmd_ctx_, ctx.get(), chunks.get(), 0, 0, ctx_params.n_batch, true, &n_past) != 0) {
                return {false, "", "Failed to eval audio prompt"};
            }
        }

        chunks.reset();
        audioBitmaps.clear();

        std::string output;
        LlamaBatchOwner batchOwner(1);
        llama_batch& batch = batchOwner.value;
        std::string generationError;
        bool reachedEnd = false;

        for (int i = 0; i < config.n_predict; ++i) {
            llama_token new_token_id = llama_sampler_sample(smpl.get(), ctx.get(), -1);

            if (llama_vocab_is_eog(vocab, new_token_id)) {
                reachedEnd = true;
                break;
            }

            auto piece = tokenPiece(vocab, new_token_id);
            if (!piece) {
                generationError = "Failed to convert generated STT token to text";
                break;
            }
            output += *piece;

            batch.n_tokens = 1;
            batch.token[0] = new_token_id;
            batch.pos[0] = n_past++;
            batch.n_seq_id[0] = 1;
            batch.seq_id[0][0] = 0;
            batch.logits[0] = true;

            if (llama_decode(ctx.get(), batch)) {
                generationError = "Failed to decode generated STT token";
                break;
            }
        }

        if (!generationError.empty()) {
            return {false, "", generationError};
        }

        if (!reachedEnd) {
            return {false, output, "Generation limit reached before end of transcription; increase NRVNA_STT_PREDICT or NRVNA_MAX_CTX"};
        }
        output = extractAsrText(output);
        LOG_INFO("STT generated " + std::to_string(output.size()) + " chars");
        if (output.empty()) {
            return {false, "", "Model produced no transcript content"};
        }
        return {true, output, ""};

    } catch (const std::exception& e) {
        return {false, "", "STT inference error: " + std::string(e.what())};
    }
}

bool Runner::supportsLfm3AudioGeneration() const noexcept {
    return mtmd_ctx_ && mtmd_gen_audio_get_info(mtmd_ctx_).type == MTMD_GEN_AUDIO_TYPE_LFM3A;
}

common_chat_params Runner::formatPrompt(const std::string& content) {
    common_chat_params empty;
    if (!chat_templates_) {
        empty.prompt = common_chat_prompt(content);
        return empty;
    }

    common_chat_msg msg;
    msg.role = "user";
    msg.content = content;

    common_chat_templates_inputs inputs;
    inputs.messages = {msg};
    inputs.use_jinja = true;
    inputs.add_generation_prompt = true;
    inputs.enable_thinking = true;

    const char* thinking = std::getenv("NRVNA_THINKING");
    if (thinking && std::string(thinking) == "0") {
        inputs.enable_thinking = false;
    }
    applyReasoningEffort(inputs);

    auto params = common_chat_templates_apply(chat_templates_, inputs);
    return params;
}

common_chat_params Runner::formatMultimodalPrompt(const std::string& prompt, size_t imageCount, const char* marker) {
    std::string content = prompt;
    if (prompt.find(marker) == std::string::npos) {
        std::string prefix;
        for (size_t i = 0; i < imageCount; ++i) {
            prefix += marker;
        }
        content = prefix + prompt;
    }

    common_chat_params empty;
    if (!chat_templates_) {
        empty.prompt = common_chat_prompt(content);
        return empty;
    }

    common_chat_msg msg;
    msg.role = "user";
    msg.content = content;

    common_chat_templates_inputs inputs;
    inputs.messages = {msg};
    inputs.use_jinja = true;
    inputs.add_generation_prompt = true;
    inputs.enable_thinking = true;

    const char* thinking = std::getenv("NRVNA_THINKING");
    if (thinking && std::string(thinking) == "0") {
        inputs.enable_thinking = false;
    }
    applyReasoningEffort(inputs);

    auto params = common_chat_templates_apply(chat_templates_, inputs);
    return params;
}

std::vector<mtmd_bitmap*> Runner::loadImages(const std::vector<std::filesystem::path>& imagePaths) const {
    if (!contract::isValidImageCount(imagePaths.size())) return {};

    std::vector<mtmd_bitmap*> bitmaps;
    bitmaps.reserve(imagePaths.size());
    std::uint64_t totalPixels = 0;
    const auto options = mtmd_helper_init_opt_default();
    const auto maxBytes = static_cast<std::uintmax_t>(env_positive_int("NRVNA_MAX_IMAGE_SIZE", 50 * 1024 * 1024));
    const auto maxPixels = static_cast<std::uint64_t>(env_positive_int(
        "NRVNA_MAX_IMAGE_PIXELS", static_cast<int>(contract::kDefaultMaxImagePixelsPerJob)));
    for (const auto& path : imagePaths) {
        std::vector<unsigned char> data;
        std::string error;
        if (!readBoundedRegularFile(path, maxBytes, data, error)) {
            LOG_ERROR("Image input rejected: " + error);
            freeBitmaps(bitmaps);
            return {};
        }

        mtmd_helper_media_meta media{};
        if (mtmd_helper_get_media_meta(data.data(), data.size(), options, &media) != 0 ||
            media.type != MTMD_HELPER_MEDIA_TYPE_IMAGE ||
            !contract::canAddImagePixels(totalPixels, media.width, media.height, maxPixels)) {
            freeBitmaps(bitmaps);
            return {};
        }
        totalPixels += static_cast<std::uint64_t>(media.width) * media.height;

        auto res = mtmd_helper_bitmap_init_from_buf(mtmd_ctx_, data.data(), data.size(), false, options);
        if (!res.bitmap) {
            if (res.video_ctx) mtmd_helper_video_free(res.video_ctx);
            freeBitmaps(bitmaps);
            return {};
        }
        if (res.video_ctx) mtmd_helper_video_free(res.video_ctx);
        bitmaps.push_back(res.bitmap);
    }
    return bitmaps;
}

std::vector<mtmd_bitmap*> Runner::loadAudio(const std::vector<std::filesystem::path>& audioPaths,
                                            std::string& error) const {
    if (audioPaths.empty()) {
        error = "job contains no audio input";
        return {};
    }

    std::vector<mtmd_bitmap*> bitmaps;
    bitmaps.reserve(audioPaths.size());
    const auto options = mtmd_helper_init_opt_default();
    const auto maxBytes = static_cast<std::uintmax_t>(
        env_positive_int("NRVNA_MAX_AUDIO_SIZE", 200 * 1024 * 1024));
    for (const auto& path : audioPaths) {
        std::vector<unsigned char> data;
        if (!readBoundedRegularFile(path, maxBytes, data, error)) {
            freeBitmaps(bitmaps);
            return {};
        }

        mtmd_helper_media_meta media{};
        if (mtmd_helper_get_media_meta(data.data(), data.size(), options, &media) != 0 ||
            media.type != MTMD_HELPER_MEDIA_TYPE_AUDIO || media.sample_rate <= 0) {
            freeBitmaps(bitmaps);
            error = "not a supported audio file: " + path.string();
            return {};
        }

        auto res = mtmd_helper_bitmap_init_from_buf(mtmd_ctx_, data.data(), data.size(), false, options);
        if (!res.bitmap || !mtmd_bitmap_is_audio(res.bitmap)) {
            if (res.bitmap) {
                mtmd_bitmap_free(res.bitmap);
            }
            if (res.video_ctx) mtmd_helper_video_free(res.video_ctx);
            freeBitmaps(bitmaps);
            error = "audio decode failed: " + path.string();
            return {};
        }
        if (res.video_ctx) mtmd_helper_video_free(res.video_ctx);
        bitmaps.push_back(res.bitmap);
    }
    return bitmaps;
}

void Runner::freeBitmaps(std::vector<mtmd_bitmap*>& bitmaps) const noexcept {
    for (auto* bmp : bitmaps) {
        mtmd_bitmap_free(bmp);
    }
    bitmaps.clear();
}

}
