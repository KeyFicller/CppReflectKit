#pragma once

#include "llm/reflection_mcp.h"

#include <algorithm>
#include <exception>
#include <functional>
#include <map>
#include <meta>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace llm {

class Toolset {
    using json = nlohmann::json;
    struct Tool {
        json schema;
        std::function<std::string(const json &)> call;
    };
    using Registry = std::map<std::string, Tool>;
    Registry tools_;

    void register_tool(Registry &target, const std::string &prefix, Tool tool) {
        auto &name =
            tool.schema.at("function").at("name").get_ref<std::string &>();
        auto id = prefix.empty() ? name : prefix + "__" + name;
        constexpr std::string_view allowed =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
        if (id.empty() || id.size() > 64 ||
            id.find_first_not_of(allowed) != std::string::npos)
            throw std::invalid_argument("invalid tool name: " + id);
        if (tools_.contains(id) || target.contains(id))
            throw std::invalid_argument("duplicate tool: " + id);
        name = id;
        target.emplace(std::move(id), std::move(tool));
    }

    template <std::meta::info Fn>
    static std::string invoke_function(const json &args) {
        using Result = decltype(js::invoke_with_json<Fn>(args));
        if constexpr (std::is_void_v<Result>) {
            js::invoke_with_json<Fn>(args);
            return "null";
        } else {
            static_assert(js::detail::can_schema<Result>(),
                          "tool result must be JSON serializable");
            auto result = js::invoke_with_json<Fn>(args);
            if constexpr (std::is_same_v<Result, std::string>)
                return result;
            else if constexpr (std::is_same_v<Result, std::string_view>)
                return std::string(result);
            else
                return js::to_json(result);
        }
    }

public:
    std::function<void(std::string_view)> on_call;

    template <std::meta::info Fn>
        requires(std::meta::is_function(Fn) &&
                 (!std::meta::is_class_member(Fn) ||
                  std::meta::is_static_member(Fn)))
    void add_function(const std::string &prefix = {}) {
        constexpr auto schema =
            js::function_schema<Fn, js::Style::OpenAiTool>();
        register_tool(tools_, prefix,
                      {json::parse(schema), &invoke_function<Fn>});
    }

    /// Each server must outlive the agent. Only selected methods are callable.
    template <class Derived>
    void add_server(const std::string &prefix, mcp::Server<Derived> &server,
                    const std::vector<std::string> &names) {
        Registry additions;
        json catalog = json::parse(server.tools_as_openai_json());
        for (auto &schema : catalog) {
            const auto name =
                schema.at("function").at("name").get<std::string>();
            if (!std::ranges::contains(names, name)) {
                continue;
            }
            register_tool(
                additions, prefix,
                {std::move(schema), [&server, name](const json &args) {
                     return server.call_tool(name, args);
                 }});
        }
        if (additions.size() != names.size()) {
            throw std::invalid_argument("unknown or duplicate tool selection");
        }
        tools_.merge(additions);
    }

    json schemas() const {
        auto result = json::array();
        for (const auto &[id, tool] : tools_) {
            result.push_back(tool.schema);
        }
        return result;
    }

    std::string invoke(const json &fn) const {
        const auto it =
            tools_.find(fn.at("name").get_ref<const std::string &>());
        if (it == tools_.end()) {
            return R"({"error":"tool is not available"})";
        }
        const auto args = json::parse(
            fn.at("arguments").get_ref<const std::string &>(), nullptr, false);
        if (!args.is_object()) {
            return R"({"error":"expected a JSON object for arguments"})";
        }
        if (on_call) {
            on_call(it->first);
        }
        try {
            return it->second.call(args);
        } catch (const std::exception &error) {
            return json{{"error", error.what()}}.dump();
        }
    }
};

}
