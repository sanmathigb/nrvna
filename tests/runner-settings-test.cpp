#include "../src/think_filter.hpp"
#include "../src/chat_output.hpp"
#include "../src/vision_sampling.hpp"
#include "../src/worker_threads.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

static int fail(const char* name) {
    std::cerr << "FAIL: " << name << '\n';
    return 1;
}

int main() {
    using nrvna::detail::promptEndsWithOpenThinkBlock;
    using nrvna::detail::resolveVisionTemperature;
    using nrvna::detail::stripThinkBlocks;
    using nrvna::detail::threadsPerWorker;
    using nrvna::detail::extractChatOutput;

    if (!promptEndsWithOpenThinkBlock("<|im_start|>assistant\n<think>")) return fail("open think prompt");
    if (promptEndsWithOpenThinkBlock("<think>old</think> answer")) return fail("closed think prompt");
    if (stripThinkBlocks("analysis</think>answer", true) != "answer") return fail("prompt-open thought");
    if (!stripThinkBlocks("analysis without close", true).empty()) return fail("truncated thought");
    if (stripThinkBlocks("before<think>hidden</think> after") != "before after") return fail("inline thought");
    if (stripThinkBlocks("visible answer") != "visible answer") return fail("plain answer");

    if (resolveVisionTemperature(0.1f, true, false, false, 0.9f) != 0.1f) return fail("GGUF hint");
    if (resolveVisionTemperature(0.6f, true, true, false, 0.9f) != 0.6f) return fail("general override");
    if (resolveVisionTemperature(0.1f, true, true, true, 0.2f) != 0.2f) return fail("vision override");
    if (resolveVisionTemperature(0.8f, false, false, false, 0.9f) != 0.3f) return fail("vision fallback");
    if (threadsPerWorker(8, 4) != 2) return fail("divide threads across workers");
    if (threadsPerWorker(2, 8) != 1) return fail("keep one thread per worker minimum");
    if (threadsPerWorker(0, 1) != 1) return fail("unknown hardware thread count");

    common_chat_params plain;
    const std::string inkling_output =
        "<|content_thinking|>hidden reasoning<|end_message|>2, 3, 5, 7, 11";
    if (extractChatOutput(inkling_output, plain) != "2, 3, 5, 7, 11") return fail("Inkling output parsing");
    const std::string marked_inkling_output =
        "<|message_model|><|content_thinking|>hidden reasoning<|end_message|>"
        "<|message_model|><|content_text|>2, 3, 5, 7, 11<|end_message|>";
    if (extractChatOutput(marked_inkling_output, plain) != "2, 3, 5, 7, 11") return fail("marked Inkling output parsing");
    if (!extractChatOutput("<|content_thinking|>only reasoning<|end_message|>", plain).empty()) {
        return fail("Inkling reasoning is not returned as answer text");
    }
    return 0;
}
