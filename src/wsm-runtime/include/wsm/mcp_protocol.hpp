#pragma once
// Model Context Protocol (MCP) over stdio: JSON-RPC 2.0, one message per line.
// Transport-independent: the caller feeds lines in (handle_line) and gives a sink for the
// lines out. Tool calls can run concurrently (async), with progress notifications and
// cancellation (notifications/cancelled). See docs/MCP.md.

#include "wsm/json.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace wsm::mcp {

using json::Value;
using json::obj;
using json::arr;

inline constexpr const char* kLatestProtocol = "2025-06-18";
inline bool supported_protocol(const std::string& v) {
    return v == "2025-06-18" || v == "2025-03-26" || v == "2024-11-05";
}

// A failure a tool reports to the agent as an error result (isError), not a protocol error.
struct ToolError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct CallContext {
    std::atomic<bool> cancelled{false};
    // Sends notifications/progress when the client asked for it; otherwise does nothing.
    std::function<void(const std::string& message)> progress;
    bool is_cancelled() const { return cancelled.load(); }
    void report(const std::string& message) { if (progress) progress(message); }
};

struct ToolResult {
    Value content = Value::array();
    bool is_error = false;
    Value structured;   // null: none

    static ToolResult text(const std::string& t) { ToolResult r; r.add_text(t); return r; }
    static ToolResult error(const std::string& t) { ToolResult r; r.add_text(t); r.is_error = true; return r; }
    ToolResult& add_text(const std::string& t) {
        content.push(obj({{"type", "text"}, {"text", t}}));
        return *this;
    }
    ToolResult& add_image(const std::string& base64, const std::string& mime) {
        content.push(obj({{"type", "image"}, {"data", base64}, {"mimeType", mime}}));
        return *this;
    }
    Value to_json() const {
        Value v = obj({{"content", content}});
        if (is_error) v.set("isError", true);
        if (!structured.is_null()) v.set("structuredContent", structured);
        return v;
    }
};

using Handler = std::function<ToolResult(const Value& args, CallContext& ctx)>;

struct Tool {
    std::string name;
    std::string title;
    std::string description;
    Value input_schema;
    Value annotations;   // null or {readOnlyHint, destructiveHint, idempotentHint, openWorldHint}
    Handler handler;
};

// Builds a JSON Schema for tool arguments.
class Schema {
public:
    Schema& str(const std::string& name, const std::string& desc, bool required = false,
                const std::vector<std::string>& choices = {}) {
        Value p = obj({{"type", "string"}, {"description", desc}});
        if (!choices.empty()) {
            Value e = Value::array();
            for (const auto& c : choices) e.push(c);
            p.set("enum", e);
        }
        return add(name, p, required);
    }
    Schema& integer(const std::string& name, const std::string& desc, bool required = false) {
        return add(name, obj({{"type", "integer"}, {"description", desc}}), required);
    }
    Schema& number(const std::string& name, const std::string& desc, bool required = false) {
        return add(name, obj({{"type", "number"}, {"description", desc}}), required);
    }
    Schema& boolean(const std::string& name, const std::string& desc, bool required = false) {
        return add(name, obj({{"type", "boolean"}, {"description", desc}}), required);
    }
    Schema& strings(const std::string& name, const std::string& desc, bool required = false) {
        return add(name, obj({{"type", "array"}, {"items", obj({{"type", "string"}})}, {"description", desc}}), required);
    }
    // String values only: environment variables, build settings.
    Schema& string_map(const std::string& name, const std::string& desc) {
        return add(name, obj({{"type", "object"}, {"additionalProperties", obj({{"type", "string"}})}, {"description", desc}}), false);
    }
    Schema& object(const std::string& name, const std::string& desc, Value properties = Value::object(), bool required = false) {
        Value p = obj({{"type", "object"}, {"description", desc}});
        if (properties.size()) p.set("properties", properties);
        return add(name, p, required);
    }
    Schema& array_of(const std::string& name, const std::string& desc, Value item_schema, bool required = false) {
        return add(name, obj({{"type", "array"}, {"items", item_schema}, {"description", desc}}), required);
    }
    Schema& any(const std::string& name, const std::string& desc, bool required = false) {
        return add(name, obj({{"description", desc}}), required);
    }
    Value build() const {
        Value v = obj({{"type", "object"}, {"properties", props_}});
        if (required_.size()) v.set("required", required_);
        return v;
    }
    operator Value() const { return build(); }

private:
    Schema& add(const std::string& name, Value p, bool required) {
        props_.set(name, std::move(p));
        if (required) required_.push(name);
        return *this;
    }
    Value props_ = Value::object();
    Value required_ = Value::array();
};

inline Value annotations(bool read_only, bool destructive, bool idempotent = false, bool open_world = false) {
    return obj({{"readOnlyHint", read_only}, {"destructiveHint", destructive},
                {"idempotentHint", idempotent}, {"openWorldHint", open_world}});
}

class Server {
public:
    using Sink = std::function<void(const std::string& line)>;

    Server(std::string name, std::string version, std::string instructions = {})
        : name_(std::move(name)), version_(std::move(version)), instructions_(std::move(instructions)) {}

    void set_sink(Sink sink) { sink_ = std::move(sink); }
    // Tool calls in their own threads, so long ones (builds) don't hold up pings and cancels.
    void set_async(bool async) { async_ = async; }

    void add(Tool t) { tools_.push_back(std::move(t)); }
    const std::vector<Tool>& tools() const { return tools_; }
    const Tool* find(const std::string& name) const {
        for (const auto& t : tools_) if (t.name == name) return &t;
        return nullptr;
    }

    void handle_line(const std::string& line) {
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) return;
        Value msg;
        if (!Value::parse(line, msg)) {
            send(error_response(Value(), -32700, "Parse error"));
            return;
        }
        if (msg.is_array()) {
            send(error_response(Value(), -32600, "Batches are not supported"));
            return;
        }
        if (!msg.is_object()) {
            send(error_response(Value(), -32600, "Invalid request"));
            return;
        }
        const Value& id = msg["id"];
        const std::string method = msg.get_string("method");
        const bool is_request = msg.contains("id") && !method.empty();
        if (method.empty()) return;   // a response to us (we send no requests): ignore
        const Value& params = msg["params"];

        if (!is_request) { notification(method, params); return; }

        if (method == "initialize") {
            std::string v = params.get_string("protocolVersion");
            if (!supported_protocol(v)) v = kLatestProtocol;
            Value result = obj({
                {"protocolVersion", v},
                {"capabilities", obj({{"tools", obj({{"listChanged", false}})}})},
                {"serverInfo", obj({{"name", name_}, {"version", version_}})},
            });
            if (!instructions_.empty()) result.set("instructions", instructions_);
            send(result_response(id, result));
        } else if (method == "ping") {
            send(result_response(id, Value::object()));
        } else if (method == "tools/list") {
            Value list = Value::array();
            for (const auto& t : tools_) {
                Value d = obj({{"name", t.name}, {"description", t.description}, {"inputSchema", t.input_schema}});
                if (!t.title.empty()) d.set("title", t.title);
                if (!t.annotations.is_null()) d.set("annotations", t.annotations);
                list.push(d);
            }
            send(result_response(id, obj({{"tools", list}})));
        } else if (method == "tools/call") {
            call_tool(id, params);
        } else if (method == "resources/list") {
            send(result_response(id, obj({{"resources", Value::array()}})));
        } else if (method == "prompts/list") {
            send(result_response(id, obj({{"prompts", Value::array()}})));
        } else {
            send(error_response(id, -32601, "Method not found: " + method));
        }
    }

    // Waits for running tool calls (async mode) to finish.
    void wait_idle() {
        std::unique_lock<std::mutex> l(mu_);
        idle_.wait(l, [this] { return active_ == 0; });
    }

    // Runs a tool directly (tests, and tools that use other tools).
    ToolResult invoke(const std::string& name, const Value& args, CallContext& ctx) const {
        const Tool* t = find(name);
        if (!t) return ToolResult::error("Unknown tool: " + name);
        return run(*t, args, ctx);
    }

    static std::string missing_required(const Value& schema, const Value& args) {
        std::string missing;
        const Value& req = schema["required"];
        for (const auto& r : req.items()) {
            const Value& v = args[r.str()];
            if (v.is_null() || (v.is_string() && v.str().empty()))
                missing += (missing.empty() ? "" : ", ") + r.str();
        }
        return missing;
    }

private:
    static Value result_response(const Value& id, Value result) {
        return obj({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}});
    }
    static Value error_response(const Value& id, int code, const std::string& message) {
        return obj({{"jsonrpc", "2.0"}, {"id", id}, {"error", obj({{"code", code}, {"message", message}})}});
    }
    void send(const Value& v) {
        if (!sink_) return;
        std::lock_guard<std::mutex> l(send_mu_);
        sink_(v.dump());
    }

    void notification(const std::string& method, const Value& params) {
        if (method == "notifications/cancelled") {
            const std::string key = params["requestId"].dump();
            std::lock_guard<std::mutex> l(mu_);
            auto it = running_.find(key);
            if (it != running_.end()) it->second->cancelled = true;
        }
        // notifications/initialized and others need nothing.
    }

    static ToolResult run(const Tool& t, const Value& args, CallContext& ctx) {
        const std::string missing = missing_required(t.input_schema, args);
        if (!missing.empty()) return ToolResult::error("Missing required argument(s): " + missing);
        try {
            return t.handler(args, ctx);
        } catch (const std::exception& e) {
            return ToolResult::error(e.what());
        } catch (...) {
            return ToolResult::error("The tool failed unexpectedly.");
        }
    }

    void call_tool(const Value& id, const Value& params) {
        const std::string name = params.get_string("name");
        const Tool* t = find(name);
        if (!t) { send(error_response(id, -32602, "Unknown tool: " + name)); return; }
        Value args = params["arguments"].is_object() ? params["arguments"] : Value::object();

        auto ctx = std::make_shared<CallContext>();
        const Value token = params["_meta"]["progressToken"];
        if (!token.is_null()) {
            auto counter = std::make_shared<std::atomic<long long>>(0);
            ctx->progress = [this, token, counter](const std::string& message) {
                Value p = obj({{"progressToken", token}, {"progress", static_cast<double>(++*counter)}});
                if (!message.empty()) p.set("message", message);
                send(obj({{"jsonrpc", "2.0"}, {"method", "notifications/progress"}, {"params", p}}));
            };
        }
        const std::string key = id.dump();
        {
            std::lock_guard<std::mutex> l(mu_);
            running_[key] = ctx;
            ++active_;
        }
        auto work = [this, t, args, ctx, id, key] {
            ToolResult r = run(*t, args, *ctx);
            send(result_response(id, r.to_json()));
            std::lock_guard<std::mutex> l(mu_);
            running_.erase(key);
            if (--active_ == 0) idle_.notify_all();
        };
        if (async_) std::thread(work).detach();
        else work();
    }

    std::string name_, version_, instructions_;
    std::vector<Tool> tools_;
    Sink sink_;
    bool async_ = false;
    std::mutex send_mu_;
    std::mutex mu_;
    std::condition_variable idle_;
    int active_ = 0;
    std::map<std::string, std::shared_ptr<CallContext>> running_;
};

} // namespace wsm::mcp
