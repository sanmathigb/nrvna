#pragma once

#include "chat.h"
#include "think_filter.hpp"

namespace nrvna::detail {

inline std::string extractInklingOutput(const std::string& generated) {
    const std::string thinking = "<|content_thinking|>";
    const std::string end = "<|end_message|>";
    std::string result = generated;

    size_t pos = 0;
    while ((pos = result.find(thinking, pos)) != std::string::npos) {
        const size_t blockEnd = result.find(end, pos + thinking.size());
        if (blockEnd == std::string::npos) return "";
        result.erase(pos, blockEnd + end.size() - pos);
    }

    for (const std::string& marker : {"<|message_model|>", "<|content_text|>", "<|end_message|>"}) {
        pos = 0;
        while ((pos = result.find(marker, pos)) != std::string::npos) {
            result.erase(pos, marker.size());
        }
    }
    return stripThinkBlocks(result);
}

inline std::string extractChatOutput(const std::string& generated, const common_chat_params& chat) {
    if (generated.find("<|message_model|>") != std::string::npos ||
        generated.find("<|content_thinking|>") != std::string::npos ||
        generated.find("<|content_text|>") != std::string::npos) {
        return extractInklingOutput(generated);
    }

    common_chat_parser_params parser(chat);
    parser.parser = chat.parser;
    const auto message = common_chat_parse(common_chat_input(generated), true, parser);
    return stripThinkBlocks(message.content);
}

} // namespace nrvna::detail
