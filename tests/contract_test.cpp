// Unit tests for the job contract. Plain asserts, no framework, no llama.
#include "nrvna/contract.hpp"
#include "nrvna/structured_output.hpp"
#include "nrvna/terminal.hpp"
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using namespace nrvna;
namespace fs = std::filesystem;

namespace {
// A unique directory per run, removed on every exit path. A fixed path could
// delete an unrelated directory or collide with a concurrent run.
struct TempRoot {
    fs::path path;

    TempRoot() {
        std::string pattern = (fs::temp_directory_path() /
                               "nrvna_contract_test_XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) return;
        path = pattern;
    }

    ~TempRoot() {
        if (path.empty()) return;
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
}  // namespace

static int failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } \
} while (0)

int main() {
    // State directories
    CHECK(contract::stateDir("/ws", Status::Queued)  == fs::path("/ws/input/ready"));
    CHECK(contract::stateDir("/ws", Status::Running) == fs::path("/ws/processing"));
    CHECK(contract::stateDir("/ws", Status::Done)    == fs::path("/ws/output"));
    CHECK(contract::stateDir("/ws", Status::Failed)  == fs::path("/ws/failed"));
    CHECK(contract::stateDir("/ws", Status::Missing).empty());
    CHECK(contract::jobDir("/ws", Status::Done, "42") == fs::path("/ws/output/42"));
    CHECK(contract::jobDir("/ws", Status::Missing, "42").empty());

    // Status names (as written to meta.json and --json)
    CHECK(std::string(contract::toString(Status::Queued))  == "queued");
    CHECK(std::string(contract::toString(Status::Running)) == "running");
    CHECK(std::string(contract::toString(Status::Done))    == "done");
    CHECK(std::string(contract::toString(Status::Failed))  == "failed");
    CHECK(std::string(contract::toString(Status::Missing)) == "missing");

    // JobType round-trip through type.txt spelling
    for (JobType t : {JobType::Text, JobType::Embed, JobType::Vision, JobType::Tts, JobType::Stt}) {
        CHECK(contract::parseJobType(contract::toString(t)) == t);
    }
    CHECK(contract::parseJobType("") == JobType::Text);        // absent type.txt
    CHECK(contract::parseJobType("garbage") == JobType::Text); // unknown = text (today's behavior)
    CHECK(contract::tryParseJobType("text") == JobType::Text);
    CHECK(contract::tryParseJobType("embed") == JobType::Embed);
    CHECK(contract::tryParseJobType("text\r") == JobType::Text);
    CHECK(contract::tryParseJobType("  embed\n") == JobType::Embed);
    CHECK(!contract::tryParseJobType("garbage").has_value());

    // Job ID grammar
    CHECK(contract::isValidJobId("00001781482179019396_4090_000000"));
    CHECK(!contract::isValidJobId(""));
    CHECK(!contract::isValidJobId("_123"));
    CHECK(!contract::isValidJobId("123_"));
    CHECK(contract::isValidCallerJobId("p_abcdef0123456789"));
    CHECK(!contract::isValidCallerJobId("123_456"));
    CHECK(!contract::isValidJobId("bad/id"));
    CHECK(!contract::isValidJobId(std::string(129, '1')));

    // Bound decoded image memory before the multimodal decoder allocates pixels.
    CHECK(contract::isValidImageCount(1));
    CHECK(contract::isValidImageCount(contract::kMaxImagesPerJob));
    CHECK(!contract::isValidImageCount(contract::kMaxImagesPerJob + 1));
    CHECK(contract::canAddImagePixels(0, 3840, 2160));
    CHECK(!contract::canAddImagePixels(0, 5000, 4000));
    CHECK(!contract::canAddImagePixels(contract::kDefaultMaxImagePixelsPerJob, 1, 1));
    CHECK(contract::canAddImagePixels(0, 5000, 4000, 20'000'000));
    CHECK(!contract::canAddImagePixels(0, 0, 1));

    // Terminal color: only interactive stderr without NO_COLOR.
    CHECK(terminal::colorEnabled(true, nullptr));
    CHECK(!terminal::colorEnabled(false, nullptr));
    CHECK(!terminal::colorEnabled(true, ""));

    // Output artifact rule: result > transcript > audio > embedding
    {
        TempRoot root;
        if (root.path.empty()) {
            std::printf("FAIL: cannot create a temporary directory\n");
            return 1;
        }
        auto tmp = root.path;

        CHECK(!contract::findOutputArtifact(tmp).has_value());

        std::ofstream(tmp / contract::kEmbeddingFile) << "{}";
        auto a = contract::findOutputArtifact(tmp);
        CHECK(a && a->kind == contract::ArtifactKind::Embedding);
        CHECK(a && a->path == tmp / contract::kEmbeddingFile);

        std::ofstream(tmp / contract::kAudioFile) << "x";
        a = contract::findOutputArtifact(tmp);
        CHECK(a && a->kind == contract::ArtifactKind::Audio);

        std::ofstream(tmp / contract::kTranscriptFile) << "x";
        a = contract::findOutputArtifact(tmp);
        CHECK(a && a->kind == contract::ArtifactKind::Transcript);

        std::ofstream(tmp / contract::kResultFile) << "x";
        a = contract::findOutputArtifact(tmp);
        CHECK(a && a->kind == contract::ArtifactKind::Result);
        CHECK(std::string(contract::toString(a->kind)) == "result");

        // A symlinked artifact or job directory is not an artifact. Every path
        // lives under tmp, so the test cannot touch another process's files.
        auto plainJob = tmp / "plain-job";
        fs::create_directories(plainJob);
        std::ofstream(plainJob / contract::kResultFile) << "x";
        auto outside = tmp / "outside.bin";
        std::ofstream(outside) << "outside";
        std::error_code ec;
        auto symDir = tmp / "sym-artifact-job";
        fs::create_directories(symDir);
        fs::create_symlink(outside, symDir / contract::kResultFile, ec);
        CHECK(!ec);
        CHECK(!contract::findOutputArtifact(symDir).has_value());

        auto linkedDir = tmp / "linked-job";
        fs::create_directory_symlink(plainJob, linkedDir, ec);
        CHECK(!ec);
        CHECK(contract::findOutputArtifact(plainJob).has_value());
        CHECK(!contract::findOutputArtifact(linkedDir).has_value());
    }

    // Structured output validation: valid JSON passes, truncated JSON fails.
    CHECK(!validateStructuredOutput("{\"answer\":\"first\"}", "json_schema").has_value());
    auto structured_error = validateStructuredOutput("{\"answer\":\"first\"", "json_schema");
    CHECK(structured_error.has_value());
    CHECK(validateStructuredOutput("anything", "gbnf").has_value() == false);

    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::printf("contract_test: all checks passed\n");
    return 0;
}
