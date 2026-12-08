/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */
#pragma once
#include "nrvna/types.hpp"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace nrvna {

struct JobMeta {
    // Submission phase (written by Work)
    std::string submitted_at;
    std::string mode;           // "text", "embed", "vision", "tts", "stt"
    bool reference_inputs = false;
    bool has_images = false;    // submission had image inputs, kept or referenced
    std::vector<std::string> input_paths;
    JobId parent;               // empty if none
    std::vector<std::string> tags;
    std::string output_format;  // "json_schema" or "gbnf"; empty if unconstrained
    std::optional<bool> keep_files; // absent in older jobs; explicit on new submissions
    unsigned int recovery_attempts = 0;

    // Completion phase (written by Processor)
    std::string completed_at;
    double duration_s = -1.0;   // negative = not yet completed
    std::vector<std::string> artifacts;
    std::string status;         // contract::toString(Status::Done|Failed)
    std::string model_name;
    std::string mmproj_name;
    std::string vocoder_name;
};

bool writeMetaJson(const std::filesystem::path& dir, const JobMeta& meta);
std::optional<JobMeta> readMetaJson(const std::filesystem::path& dir);

std::string formatTimestamp();
std::string escapeJson(const std::string& s);

} // namespace nrvna
