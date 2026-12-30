#pragma once

#include "llm/reflection_mcp.h"

#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace llm {

class Toolset {
    using json = nlohmann::json;
    struct Tool {
        json schema;
        std::function<std::string(const json &)> call;
    };
    std::map<std::string, Tool> tools_;

public:
    std::function<void(std::string_view)> on_call;

    /// Each server must outlive the agent. Only selected methods are callable.
    template <class Derived>
    void add_server(std::string prefix, mcp::Server<Derived> &server,
                    const std::vector<std::string> &names) {
        std::map<std::string, Tool> additions;
        const auto catalog = json::parse(server.tools_as_openai_json());
        for (auto schema : catalog) {
            json &fn = schema.at("function");
            const auto name = fn.at("name").get<std::string>();
            if (!std::ranges::contains(names, name)) {
                continue;
            }
            const auto id = prefix.empty() ? name : prefix + "__" + name;
            constexpr std::string_view allowed =
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
                "_-";
            if (id.size() > 64 ||
                id.find_first_not_of(allowed) != std::string::npos) {
                throw std::invalid_argument("invalid tool name: " + id);
            }
            if (tools_.contains(id) || additions.contains(id)) {
                throw std::invalid_argument("duplicate tool: " + id);
            }
            fn["name"] = id;
            additions.emplace(
                id, Tool{std::move(schema), [&server, name](const json &args) {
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
        } catch (const std::runtime_error &error) {
            return json{{"error", error.what()}}.dump();
        }
    }
};

}
