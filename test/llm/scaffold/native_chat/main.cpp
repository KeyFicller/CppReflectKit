#include "app_server.h"
#include "chat.h"
#include "input_parser.h"

#include <asio/post.hpp>
#include <asio/strand.hpp>
#include <asio/thread_pool.hpp>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

namespace {

class Calculator : public mcp::Server<Calculator> {
    std::string_view server_name() const override { return "math"; }
    std::string_view server_version() const override { return "1"; }

public:
    [[= mcp::tool{.read_only = true, .open_world = false}]] double
        add(double a, double b) {
        return a + b;
    }
};

[[= js::doc{.text = js::str("Multiply two numbers.")}]] double
    multiply(double a, double b) {
    return a * b;
}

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
            std::cerr << app::InputParser::usage();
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
    auto cli = app::InputParser::parse(argc, argv);
    if (cli.help) {
        std::cout << app::InputParser::usage();
        return 0;
    }
    configure_provider(cli.options);
    app::CppReflectServer docs;
    Calculator math;
    llm::Toolset tools;
    using Tools = app::ChatInput::Tools;
    if (cli.tools != Tools::none) {
        tools.add_server(cli.tools == Tools::multi ? "docs" : "", docs,
                         {"search_documents"});
        if (cli.tools == Tools::multi) {
            tools.add_server("math", math, {"add"});
            tools.add_function<^^multiply>("math");
        }
    }
    if (cli.trace) {
        tools.on_call = [](std::string_view name) {
            std::cerr << "tool=" + std::string(name) + "\n";
        };
    }
    llm::Agent agent(std::move(cli.options), std::move(tools));
    if (cli.interactive) {
        interactive(agent, cli.trace);
    } else {
        print_answer(agent.ask_async(std::move(cli.question)).get(), cli.trace);
    }
    return 0;
} catch (const app::InputError &error) {
    std::cerr << "native_chat: " << error.what()
              << "\nRun with --help for usage.\n";
    return 2;
} catch (const std::exception &error) {
    std::cerr << "native_chat: " << error.what() << '\n';
    return 1;
}
