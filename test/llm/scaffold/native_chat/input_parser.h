#pragma once

#include "chat.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace app {

struct ChatInput {
    enum class Tools { docs, multi, none };
    llm::ChatOptions options;
    Tools tools = Tools::docs;
    std::string question;
    bool trace = false;
    bool interactive = false;
    bool help = false;
};

struct InputError : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

class InputParser {
    using Tools = ChatInput::Tools;

    static std::size_t count(std::string_view text, std::size_t minimum) {
        std::size_t value = 0;
        const auto *end = text.data() + text.size();
        const auto [ptr, error] = std::from_chars(text.data(), end, value);
        if (error != std::errc{} || ptr != end || value < minimum)
            throw InputError(std::format("expected an integer >= {}", minimum));
        return value;
    }

    static void set_tools(ChatInput &input, Tools mode) {
        if (input.tools != Tools::docs && input.tools != mode)
            throw InputError("--multi and --no-tools are mutually exclusive");
        input.tools = mode;
    }

    struct Option {
        std::string_view name, alias, value, description;
        void (*apply)(ChatInput &, std::string_view);
    };

    static constexpr Option options[] = {
        {"--help", "-h", "", "Show this help.",
         [](ChatInput &in, auto) { in.help = true; }},
        {"--interactive", "-i", "",
         "Read one question per line (default without a question).",
         [](ChatInput &in, auto) { in.interactive = true; }},
        {"--multi", "", "",
         "Use docs__search_documents, math__add and math__multiply.",
         [](ChatInput &in, auto) { set_tools(in, Tools::multi); }},
        {"--no-tools", "", "", "Disable local tools.",
         [](ChatInput &in, auto) { set_tools(in, Tools::none); }},
        {"--trace", "", "", "Print tool names and per-turn counters to stderr.",
         [](ChatInput &in, auto) { in.trace = true; }},
        {"--system", "", "TEXT",
         "Instruction preserved across turns and resets.",
         [](ChatInput &in, auto text) { in.options.system_prompt = text; }},
        {"--history-turns", "", "N", "Retain N completed turns (default 12).",
         [](ChatInput &in, auto text) {
             in.options.history_turns = count(text, 0);
         }},
        {"--max-rounds", "", "N", "Model requests per question (default 6).",
         [](ChatInput &in, auto text) {
             in.options.max_rounds = count(text, 1);
         }},
    };

public:
    static ChatInput parse(int argc, const char *const argv[]) {
        ChatInput input;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (!positional && arg == "--") {
                positional = true;
                continue;
            }
            if (positional || !arg.starts_with('-')) {
                if (arg.empty() || !input.question.empty())
                    throw InputError("expected one non-empty question");
                input.question = arg;
                continue;
            }
            const auto eq = arg.find('=');
            const auto name = arg.substr(0, eq);
            const auto *option =
                std::ranges::find_if(options, [name](const Option &opt) {
                    return name == opt.name || name == opt.alias;
                });
            if (option == std::end(options))
                throw InputError(std::format("unknown option: {}", name));
            std::string_view value;
            if (option->value.empty()) {
                if (eq != arg.npos)
                    throw InputError(std::format("{} takes no value", name));
            } else if (eq != arg.npos) {
                value = arg.substr(eq + 1);
            } else if (++i < argc &&
                       !std::string_view(argv[i]).starts_with('-')) {
                value = argv[i];
            } else {
                throw InputError(
                    std::format("{} requires {}", name, option->value));
            }
            option->apply(input, value);
        }
        if (input.interactive && !input.question.empty())
            throw InputError("--interactive cannot be used with a question");
        input.interactive = input.question.empty();
        return input;
    }

    static std::string usage() {
        std::string text = "Usage: native_chat [options] [--] [question]\n";
        for (const auto &opt : options) {
            std::string label;
            if (!opt.alias.empty())
                label = std::format("{}, ", opt.alias);
            label += opt.name;
            if (!opt.value.empty())
                label += std::format(" {}", opt.value);
            text += std::format("  {:<19} {}\n", label, opt.description);
        }
        return text +
               R"(  Use --system=TEXT for instructions beginning with a dash.
  Commands: /help, /reset clears history, /cancel stops the current turn, /exit drains and exits.
  Default: DeepSeek with search_documents. Use DEEPSEEK_API_KEY or the project's .env.
  Override: CPPREF_CHAT_URL (full URL), CPPREF_CHAT_MODEL, CPPREF_CHAT_API_KEY (optional).
)";
    }
};

}
