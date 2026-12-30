#include "chat.h"

#include <chrono>
#include <future>
#include <gtest/gtest.h>
#include <httplib.h>
#include <thread>

namespace {
using json = nlohmann::json;
using namespace std::chrono_literals;

class Counter : public mcp::Server<Counter> {
    int value_ = 0;
    std::string_view server_name() const override { return "counter"; }
    std::string_view server_version() const override { return "1"; }

public:
    [[= mcp::tool{}]] int add(int amount) { return value_ += amount; }
    [[= mcp::tool{}]] int read() { return value_; }
};

TEST(NativeAgent, same_method_on_two_servers_uses_the_selected_instance) {
    Counter left, right;
    llm::Toolset tools;
    tools.add_server("left", left, {"add"});
    tools.add_server("right", right, {"add"});
    EXPECT_THROW(tools.add_server("left", right, {"add", "read"}),
                 std::invalid_argument);
    EXPECT_EQ(tools.schemas().size(), 2);
    EXPECT_EQ(
        tools.invoke({{"name", "left__add"}, {"arguments", R"({"amount":7})"}}),
        "7");
    EXPECT_EQ(tools.invoke(
                  {{"name", "right__add"}, {"arguments", R"({"amount":2})"}}),
              "2");
    EXPECT_EQ(left.read(), 7);
    EXPECT_EQ(right.read(), 2);
    EXPECT_TRUE(
        json::parse(tools.invoke({{"name", "left__read"}, {"arguments", "{}"}}))
            .contains("error"));
}

TEST(NativeAgent, queued_turns_are_ordered_but_separate_agents_can_overlap) {
    std::promise<void> entered, release;
    auto gate = release.get_future().share();
    httplib::Server model;
    model.new_task_queue = [] { return new httplib::ThreadPool(2); };
    model.Post("/chat", [&](const httplib::Request &request,
                            httplib::Response &reply) {
        const auto body = json::parse(request.body);
        const auto &messages = body.at("messages");
        if (messages.back().at("content") == "first") {
            entered.set_value();
            gate.wait_for(5s);
        }
        json answer{{"role", "assistant"}, {"content", messages.dump()}};
        json choice{{"finish_reason", "stop"}, {"message", answer}};
        reply.set_content(json{{"choices", json::array({choice})}}.dump(),
                          "application/json");
    });
    const int port = model.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback on_stop(stop, [&] { model.stop(); });
        model.listen_after_bind();
    });
    model.wait_until_ready();
    llm::ChatOptions options;
    options.endpoint = "http://127.0.0.1:" + std::to_string(port) + "/chat";
    options.timeout_seconds = 8;
    llm::Agent a(options), b(options);
    auto first = a.ask_async("first");
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    auto next = a.ask_async("next");
    auto independent = b.ask_async("other");
    EXPECT_EQ(independent.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(first.wait_for(0s), std::future_status::timeout);
    EXPECT_EQ(next.wait_for(0s), std::future_status::timeout);
    release.set_value();
    EXPECT_EQ(json::parse(independent.get().text),
              json::array({{{"role", "user"}, {"content", "other"}}}));
    auto followup = json::parse(next.get().text);
    ASSERT_EQ(followup.size(), 3);
    EXPECT_EQ(followup[0]["content"], "first");
    EXPECT_EQ(followup[1]["content"], first.get().text);
    EXPECT_EQ(followup[2]["content"], "next");
}

}
