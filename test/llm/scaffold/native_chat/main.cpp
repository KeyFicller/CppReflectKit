#include "app_server.h"
#include "chat.h"

#include <asio/post.hpp>
#include <asio/strand.hpp>
#include <asio/thread_pool.hpp>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

namespace {

constexpr auto usage = R"(Usage: native_chat [options] [question]
  -i, --interactive   Read one question per line (default without a question).
  --multi             Use docs__search_documents, math__add and math__multiply.
  --no-tools          Plain chat without local tools.
  --system TEXT       Instruction preserved across turns and resets.
  --history-turns N   Retain N completed turns (default 12).
  --max-rounds N      Model requests per question (default 6).
  --trace             Print tool names and per-turn counters to stderr.
  Commands: /reset clears history, /cancel stops the current turn, /exit drains and exits.
  Default: DeepSeek with search_documents. Use DEEPSEEK_API_KEY or the project's .env.
  Override: CPPREF_CHAT_URL (full URL), CPPREF_CHAT_MODEL, CPPREF_CHAT_API_KEY (optional).
)";

class Calculator : public mcp::Server<Calculator> {
    std::string_view server_name() const override { return "math"; }
    std::string_view server_version() const override { return "1"; }

public:
    [[= mcp::tool{.read_only = true, .open_world = false}]] double
        add(double a, double b) {
        return a + b;
    }

    [[= mcp::tool{.read_only = true, .open_world = false}]] double
        multiply(double a, double b) {
        return a * b;
    }
};

std::string deepseek_key() {
    if (const auto *key = std::getenv("DEEPSEEK_API_KEY")) {
        return key;
    }
    std::ifstream file(CPPREF_CORPUS_ROOT "/.env");
    for (std::string line; std::getline(file, line);) {
        constexpr std::string_view prefix = "DEEPSEEK_API_KEY=";
        if (line.starts_with(prefix)) {
            line.erase(0, prefix.size());
            line.erase(line.find_last_not_of(" \r\t") + 1);
            line.erase(0, line.find_first_not_of(" \t"));
            if (line.size() >= 2 &&
                (line.front() == '"' || line.front() == '\'') &&
                line.front() == line.back()) {
                return line.substr(1, line.size() - 2);
            }
            return line;
        }
    }
    return {};
}

void configure_provider(llm::ChatOptions &options) {
    if (const auto *model = std::getenv("CPPREF_CHAT_MODEL")) {
        options.model = model;
    }
    if (const auto *url = std::getenv("CPPREF_CHAT_URL")) {
        options.endpoint = url;
        if (const auto *key = std::getenv("CPPREF_CHAT_API_KEY")) {
            options.api_key = key;
        }
    } else {
        options.api_key = deepseek_key();
        if (options.api_key.empty()) {
            throw std::runtime_error(
                "set DEEPSEEK_API_KEY in the environment or .env");
        }
    }
}

std::size_t parse_count(std::string_view number, std::string_view flag) {
    const auto *end = number.data() + number.size();
    std::size_t value = 0;
    const auto [ptr, error] = std::from_chars(number.data(), end, value);
    if (error != std::errc{} || ptr != end ||
        (flag == "--max-rounds" && !value)) {
        throw std::invalid_argument("invalid value for " + std::string(flag));
    }
    return value;
}

void print_answer(const llm::ChatResult &answer, bool trace) {
    if (trace) {
        std::cerr << "rounds=" << answer.rounds
                  << " tool_calls=" << answer.tool_calls << '\n';
    }
    std::cout << answer.text << std::endl;
}

void interactive(llm::Agent &agent, bool trace) {
    asio::thread_pool printer(1);
    auto output = asio::make_strand(printer);
    std::cerr << "One question per line. /cancel  /reset  /exit\n";
    for (std::string line; std::getline(std::cin, line);) {
        if (line.ends_with('\r'))
            line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos)
            continue;
        if (line == "/exit" || line == "/quit")
            break;
        if (line == "/cancel") {
            if (!agent.cancel())
                std::cerr << "No pending question.\n";
        } else if (line == "/reset") {
            agent.reset();
        } else if (line == "/help") {
            std::cerr << usage;
        } else {
            asio::post(output, [reply = agent.ask_async(std::move(line)),
                                trace]() mutable {
                try {
                    print_answer(reply.get(), trace);
                } catch (const std::exception &error) {
                    std::cerr << "native_chat: " << error.what() << '\n';
                }
            });
        }
    }
    printer.join();
}

}

int main(int argc, char *argv[]) try {
    llm::ChatOptions options;
    bool trace = false, multi = false, plain = false, session = false;
    std::string question;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help") {
            std::cout << usage;
            return 0;
        } else if (arg == "--no-tools") {
            plain = true;
        } else if (arg == "--multi") {
            multi = true;
        } else if (arg == "--interactive" || arg == "-i") {
            session = true;
        } else if (arg == "--trace") {
            trace = true;
        } else if (arg == "--system" && i + 1 < argc) {
            options.system_prompt = argv[++i];
        } else if (arg == "--max-rounds" && i + 1 < argc) {
            options.max_rounds = parse_count(argv[++i], arg);
        } else if (arg == "--history-turns" && i + 1 < argc) {
            options.history_turns = parse_count(argv[++i], arg);
        } else if (!arg.starts_with("--") && question.empty() && !arg.empty()) {
            question = arg;
        } else {
            std::cerr << usage;
            return 2;
        }
    }
    if ((multi && plain) || (session && !question.empty())) {
        std::cerr << usage;
        return 2;
    }
    configure_provider(options);
    app::CppReflectServer docs;
    Calculator math;
    llm::Toolset tools;
    if (!plain) {
        tools.add_server(multi ? "docs" : "", docs, {"search_documents"});
        if (multi) {
            tools.add_server("math", math, {"add", "multiply"});
        }
    }
    if (trace) {
        tools.on_call = [](std::string_view name) {
            std::cerr << "tool=" + std::string(name) + "\n";
        };
    }
    llm::Agent agent(std::move(options), std::move(tools));
    if (question.empty()) {
        interactive(agent, trace);
    } else {
        print_answer(agent.ask_async(std::move(question)).get(), trace);
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << "native_chat: " << error.what() << '\n';
    return 1;
}
