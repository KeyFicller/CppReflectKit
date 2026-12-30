#pragma once

#include "chat_http.h"
#include "tools.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>

namespace llm {

/// Non-streaming Chat Completions. The endpoint is the full POST URL.
struct ChatOptions {
    std::string endpoint = "https://api.deepseek.com/chat/completions";
    std::string model = "deepseek-flash";
    std::string api_key;
    /// Sent first on every request when set. Preserved by reset().
    std::string system_prompt;
    std::size_t history_turns = 12;
    std::size_t max_rounds = 6;
    std::size_t max_tool_calls = 16;
    long timeout_seconds = 60; // Per model request
};

struct ChatResult {
    std::string text;
    std::size_t rounds = 0;
    std::size_t tool_calls = 0;
};

namespace detail {

using json = nlohmann::json;

inline json first_choice(const std::string &body) {
    auto data = json::parse(body, nullptr, false);
    if (!data.contains("choices") || !data["choices"].is_array() ||
        data["choices"].empty()) {
        throw std::runtime_error("invalid chat response: expected choices");
    }
    auto &choice = data["choices"][0];
    if (!choice.contains("message") || !choice["message"].contains("role") ||
        choice["message"]["role"] != "assistant") {
        throw std::runtime_error(
            "invalid chat response: expected assistant message");
    }
    return std::move(choice);
}

// Check the whole batch before executing even the first tool.
inline void validate_calls(const json &calls) {
    std::unordered_set<std::string> ids;
    for (const auto &call : calls) {
        if (!call.contains("id") || !call["id"].is_string() ||
            call["id"] == "" ||
            !ids.insert(call["id"].get<std::string>()).second ||
            !call.contains("type") || call["type"] != "function" ||
            !call.contains("function") || !call["function"].contains("name") ||
            !call["function"]["name"].is_string() ||
            !call["function"].contains("arguments") ||
            !call["function"]["arguments"].is_string()) {
            throw std::runtime_error("invalid chat tool call");
        }
    }
}

inline void check_cancelled(std::stop_token stop) {
    if (stop.stop_requested()) {
        throw std::runtime_error("turn cancelled");
    }
}

}

/// One agent owns one ordered conversation. Tools run on its worker thread.
class Agent {
    using json = nlohmann::json;
    struct Turn {
        json messages;
        ChatResult answer;
    };
    struct Job {
        std::string question;
        std::promise<ChatResult> reply;
        std::stop_source cancel;
    };

    ChatOptions options_;
    Toolset tools_;
    detail::ChatHttp http_;
    json schemas_;
    std::deque<json> history_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Job> jobs_;
    bool stopping_ = false;
    std::jthread worker_;

    Turn complete(std::string_view question, std::stop_token stop) {
        auto messages = json::array();
        if (!options_.system_prompt.empty()) {
            messages.push_back(
                {{"role", "system"}, {"content", options_.system_prompt}});
        }
        for (const auto &past : history_) {
            messages.insert(messages.end(), past.begin(), past.end());
        }
        const auto offset = messages.size();
        messages.push_back({{"role", "user"}, {"content", question}});
        json request{{"model", options_.model},
                     {"stream", false},
                     {"messages", std::move(messages)}};
        if (!schemas_.empty()) {
            request["tools"] = schemas_;
        }

        auto &context = request.at("messages");
        std::size_t count = 0;
        for (std::size_t round = 1;; ++round) {
            detail::check_cancelled(stop);
            const auto choice =
                detail::first_choice(http_.post(request.dump(), stop));
            const auto &message = choice.at("message");
            const auto reason = choice.value("finish_reason", "");
            if (reason == "length") {
                throw std::runtime_error(
                    "incomplete chat response: length limit");
            }
            const auto calls = message.find("tool_calls");
            if (calls == message.end() || calls->is_null() ||
                (calls->is_array() && calls->empty())) {
                if (reason != "stop" || !message.contains("content") ||
                    !message["content"].is_string() ||
                    message["content"] == "") {
                    throw std::runtime_error(
                        "invalid or incomplete chat response");
                }
                context.push_back(message);
                return {json(context.begin() + offset, context.end()),
                        {message["content"].get<std::string>(), round, count}};
            }
            if (schemas_.empty() || reason != "tool_calls" ||
                !calls->is_array()) {
                throw std::runtime_error("invalid chat tool calls");
            }
            if (round == options_.max_rounds) {
                throw std::runtime_error("chat round limit reached");
            }
            if (calls->size() > options_.max_tool_calls - count) {
                throw std::runtime_error("chat tool call limit reached");
            }
            detail::validate_calls(*calls);
            context.push_back(message);
            for (const auto &call : *calls) {
                detail::check_cancelled(stop);
                ++count;
                const auto output = tools_.invoke(call.at("function"));
                context.push_back({{"role", "tool"},
                                   {"tool_call_id", call.at("id")},
                                   {"content", output}});
            }
        }
    }

    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (jobs_.empty()) {
                return;
            }
            auto &job = jobs_.front();
            if (job.question.empty()) {
                history_.clear();
                jobs_.pop_front();
                continue;
            }
            auto stop = job.cancel.get_token();
            lock.unlock();
            try {
                detail::check_cancelled(stop);
                auto turn = complete(job.question, stop);
                lock.lock();
                detail::check_cancelled(stop);
                history_.push_back(std::move(turn.messages));
                if (history_.size() > options_.history_turns) {
                    history_.pop_front();
                }
                job.reply.set_value(std::move(turn.answer));
            } catch (...) {
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                job.reply.set_exception(std::current_exception());
            }
            jobs_.pop_front();
        }
    }

public:
    explicit Agent(ChatOptions options, Toolset tools = {})
        : options_(std::move(options)), tools_(std::move(tools)),
          http_(options_.endpoint, options_.api_key, options_.timeout_seconds),
          schemas_(tools_.schemas()) {
        if (options_.model.empty() || !options_.max_rounds ||
            options_.timeout_seconds <= 0) {
            throw std::invalid_argument("invalid model or chat limits");
        }
        worker_ = std::jthread([this] { run(); });
    }

    ~Agent() {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        for (auto &job : jobs_) {
            job.cancel.request_stop();
        }
        ready_.notify_one();
    }

    /// A failed or cancelled turn leaves the previous conversation intact.
    std::future<ChatResult> ask_async(std::string question) {
        if (question.empty()) {
            throw std::invalid_argument("empty question");
        }
        std::lock_guard lock(mutex_);
        auto &job = jobs_.emplace_back();
        job.question = std::move(question);
        ready_.notify_one();
        return job.reply.get_future();
    }

    /// Clear history after previously submitted turns, before any new turn.
    void reset() {
        std::lock_guard lock(mutex_);
        jobs_.emplace_back();
        ready_.notify_one();
    }

    /// Cancellation interrupts HTTP and waits for any running local tool.
    bool cancel() {
        std::lock_guard lock(mutex_);
        for (auto &job : jobs_) {
            if (!job.question.empty()) {
                return job.cancel.request_stop();
            }
        }
        return false;
    }
};

}
