/*
 * nrvna - Work submission tool (wrk)
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */

#include "nrvna/work.hpp"
#include "nrvna/flow.hpp"
#include "nrvna/contract.hpp"
#include "nrvna/logger.hpp"
#include "json-schema-to-grammar.h"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <iterator>
#include <unistd.h>

using namespace nrvna;

constexpr const char* VERSION = NRVNA_VERSION;

namespace {

bool readStructuredFile(const std::filesystem::path& path, std::string& content,
                        std::string& error) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::exists(status)) {
        error = "file does not exist";
        return false;
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error = "path is not a regular file";
        return false;
    }
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec) {
        error = "cannot determine file size";
        return false;
    }
    if (bytes == 0) {
        error = "file is empty";
        return false;
    }
    if (bytes > contract::kMaxStructuredOutputBytes) {
        error = "file exceeds the 1000000-byte limit";
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open file";
        return false;
    }
    content.assign(std::istreambuf_iterator<char>(file), {});
    if (content.size() != bytes) {
        error = "cannot read file";
        return false;
    }
    return true;
}

// Keywords a GBNF grammar cannot enforce: a grammar constrains token shape,
// not numeric value, so these are silently dropped by the schema→grammar
// converter and the model can emit out-of-range numbers that still parse as
// JSON. Reject them at submit rather than publish a schema violation as done.
const char* unsupportedSchemaKeyword(const nlohmann::ordered_json& node) {
    static const char* kUnsupported[] = {
        "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf"};
    if (node.is_object()) {
        for (const char* keyword : kUnsupported) {
            if (node.contains(keyword)) return keyword;
        }
        for (const auto& item : node.items()) {
            if (const char* hit = unsupportedSchemaKeyword(item.value())) return hit;
        }
    } else if (node.is_array()) {
        for (const auto& value : node) {
            if (const char* hit = unsupportedSchemaKeyword(value)) return hit;
        }
    }
    return nullptr;
}

} // namespace

void printUsage() {
    std::cout << "Submit an independent job to a workspace.\n\n";
    std::cout << "Usage:\n";
    std::cout << "  wrk <workspace> [prompt...] [options]\n";
    std::cout << "  wrk <workspace> - [options]\n\n";
    std::cout << "Options:\n";
    std::cout << "  -i, --image <path>        Use an image for vision or embedding (repeatable)\n";
    std::cout << "  -a, --audio <path>        Use audio for transcription (repeatable)\n";
    std::cout << "      --embed               Create embeddings from prompt text or images\n";
    std::cout << "      --tts                 Generate speech from the prompt\n";
    std::cout << "      --parent <job-id>     Record a parent job; its result is not added to the prompt\n";
    std::cout << "      --id <job-id>         Use a stable ID; repeats return the existing job\n";
    std::cout << "      --tag <name>          Add a tag (repeatable)\n";
    std::cout << "      --keep-files          Copy attached files and keep them after success\n";
    std::cout << "      --json-schema <path>  Constrain text or vision output with JSON Schema\n";
    std::cout << "      --grammar <path>      Constrain output with a GBNF grammar file\n";
    std::cout << "  -h, --help                Show help\n";
    std::cout << "  -v, --version             Show version\n";
    std::cout << "\n";
    std::cout << "Examples:\n";
    std::cout << "  wrk ./ws \"Explain why local inference benefits from durable jobs.\"\n";
    std::cout << "  nrvnad ./ws ./models/model.gguf --drain\n";
    std::cout << "  flw ./ws <job-id>\n\n";
    std::cout << "  cat report.txt | wrk ./ws -\n";
    std::cout << "  wrk ./ws -a memo.wav\n";
    std::cout << "Prompt words form one prompt. Use '-' to read prompt text from stdin.\n";
    std::cout << "The first argument is the workspace. Other words form the prompt.\n";
    std::cout << "wrk prints the job ID. A file path alone does not read that file.\n";
    std::cout << "By default, image and audio paths are referenced. Keep source files available until jobs finish, including recovery.\n";
}

int main(int argc, char* argv[]) {
    // Default to WARN for clean piping; NRVNA_LOG_LEVEL overrides
    if (!std::getenv("NRVNA_LOG_LEVEL"))
        Logger::setLevel(LogLevel::WARN);

    // Handle --help and --version before anything else
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printUsage();
            return 0;
        }
        if (arg == "-v" || arg == "--version") {
            std::cout << VERSION << "\n";
            return 0;
        }
    }

    if (argc < 2) {
        printUsage();
        return 1;
    }

    std::string workspace = argv[1];
    std::string prompt;
    std::vector<std::filesystem::path> imagePaths;
    std::vector<std::filesystem::path> audioPaths;
    std::vector<std::string> promptParts;
    bool useEmbed = false;
    std::string mode;
    SubmitOptions submitOptions;
    std::filesystem::path schemaPath;
    std::filesystem::path grammarPath;

    // Detect stdin input: `wrk ws` with piped stdin, or `wrk ws - ...`
    bool readStdin = false;
    if (argc == 2 && !isatty(fileno(stdin))) {
        readStdin = true;
    } else if (argc >= 3 && std::string(argv[2]) == "-") {
        readStdin = true;
    }

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--") {
            while (++i < argc) promptParts.push_back(argv[i]);
            break;
        } else if (arg == "--image" || arg == "-i") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --image requires a path\n";
                return 1;
            }
            imagePaths.emplace_back(argv[++i]);
        } else if (arg == "--audio" || arg == "-a") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --audio requires a path\n";
                return 1;
            }
            audioPaths.emplace_back(argv[++i]);
        } else if (arg == "--parent") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --parent requires a job ID\n";
                return 1;
            }
            submitOptions.parent = argv[++i];
            if (!contract::isValidJobId(submitOptions.parent)) {
                std::cerr << "Error: invalid parent job ID\n";
                return 1;
            }
        } else if (arg == "--id") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --id requires a job ID\n";
                return 1;
            }
            submitOptions.id = argv[++i];
            if (!contract::isValidCallerJobId(submitOptions.id)) {
                std::cerr << "Error: --id must be a safe lowercase ID containing a letter (max 128 characters)\n";
                return 1;
            }
        } else if (arg == "--tag") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --tag requires a value\n";
                return 1;
            }
            std::string tag = argv[++i];
            if (!Work::isValidTag(tag)) {
                std::cerr << "Error: invalid tag '" << tag << "'\n";
                return 1;
            }
            submitOptions.tags.push_back(tag);
        } else if (arg == "--keep-files") {
            submitOptions.keep_files = true;
        } else if (arg == "--json-schema") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --json-schema requires a path\n";
                return 1;
            }
            schemaPath = argv[++i];
        } else if (arg == "--grammar") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --grammar requires a path\n";
                return 1;
            }
            grammarPath = argv[++i];
        } else if (arg == "--embed") {
            useEmbed = true;
        } else if (arg == "--tts") {
            mode = "tts";
        } else if (arg.size() > 1 && arg[0] == '-') {
            std::cerr << "Error: unknown option: " << arg << "\n";
            return 1;
        } else {
            promptParts.push_back(arg);
        }
    }

    if (readStdin) {
        prompt.assign((std::istreambuf_iterator<char>(std::cin)),
                       std::istreambuf_iterator<char>());
        // Remove one trailing newline from stdin input.
        if (!prompt.empty() && prompt.back() == '\n') {
            prompt.pop_back();
        }
    } else {
        for (size_t i = 0; i < promptParts.size(); ++i) {
            if (i > 0) prompt += ' ';
            prompt += promptParts[i];
        }
    }

    if (!audioPaths.empty() && useEmbed) {
        std::cerr << "Error: --audio cannot be combined with --embed\n";
        return 1;
    }

    // Audio input selects transcription.
    if (!audioPaths.empty() && mode.empty()) {
        mode = "stt";
    }

    if (prompt.empty() && !(useEmbed && !imagePaths.empty()) && !(mode == "stt" && !audioPaths.empty())) {
        std::cerr << "Error: Empty prompt provided\n";
        return 1;
    }

    if (useEmbed && !mode.empty()) {
        std::cerr << "Error: --embed cannot be combined with --tts\n";
        return 1;
    }

    if (mode == "tts" && (!imagePaths.empty() || !audioPaths.empty())) {
        std::cerr << "Error: --tts cannot be combined with --image or --audio\n";
        return 1;
    }

    if (mode == "stt" && !imagePaths.empty()) {
        std::cerr << "Error: --audio and --image are mutually exclusive\n";
        return 1;
    }

    if (!schemaPath.empty() && !grammarPath.empty()) {
        std::cerr << "Error: --json-schema and --grammar are mutually exclusive\n";
        return 1;
    }

    if ((!schemaPath.empty() || !grammarPath.empty()) && (useEmbed || !mode.empty())) {
        std::cerr << "Error: structured output requires a text or vision job\n";
        return 1;
    }

    if (!schemaPath.empty()) {
        try {
            std::string error;
            if (!readStructuredFile(schemaPath, submitOptions.schema, error)) {
                std::cerr << "Error: cannot read JSON Schema " << schemaPath << ": " << error << "\n";
                return 1;
            }
            auto schema = nlohmann::ordered_json::parse(submitOptions.schema);
            if (const char* keyword = unsupportedSchemaKeyword(schema)) {
                std::cerr << "Error: JSON Schema keyword '" << keyword
                          << "' cannot be enforced by grammar-constrained generation; "
                             "remove it or validate the result yourself\n";
                return 1;
            }
            submitOptions.grammar = json_schema_to_grammar(common_json::parse(schema.dump()), true);
            submitOptions.output_format = "json_schema";
        } catch (const std::exception& e) {
            std::cerr << "Error: invalid JSON Schema: " << e.what() << "\n";
            return 1;
        }
    } else if (!grammarPath.empty()) {
        std::string error;
        if (!readStructuredFile(grammarPath, submitOptions.grammar, error)) {
            std::cerr << "Error: cannot read GBNF grammar " << grammarPath << ": " << error << "\n";
            return 1;
        }
        submitOptions.output_format = "gbnf";
    }

    try {
        Work work(workspace, true); // Create workspace if missing

        SubmitResult result;
        if (mode == "tts") {
            result = work.submit(prompt, JobType::Tts, {}, submitOptions);
        } else if (mode == "stt") {
            result = work.submitAudio(prompt, audioPaths, submitOptions);
        } else if (useEmbed && !imagePaths.empty()) {
            result = work.submit(prompt, JobType::Embed, imagePaths, submitOptions);
        } else if (useEmbed) {
            result = work.submit(prompt, JobType::Embed, {}, submitOptions);
        } else if (!imagePaths.empty()) {
            result = work.submit(prompt, JobType::Vision, imagePaths, submitOptions);
        } else {
            result = work.submit(prompt, JobType::Text, {}, submitOptions);
        }

        if (result.ok) {
            // Just the job ID - clean for piping, no noise
            std::cout << result.id << std::endl;
            return 0;
        } else {
            std::cerr << "Error: " << result.message << std::endl;
            return 1;
        }

    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    } catch (...) {
        std::cerr << "Error: Unknown error submitting job\n";
        return 1;
    }
}
