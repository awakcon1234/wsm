#pragma once
// wsm mcp: the Model Context Protocol server (docs/MCP.md).

#include <memory>
#include <set>
#include <string>

namespace wsm::mcp {
class Server;

// Serves MCP on stdin/stdout until stdin closes. argv as given to wsm.exe ("wsm", "mcp", ...).
int run_stdio(int argc, char** argv);

// The server with every tool (or only those in `only`, less those in `disabled`), for other
// transports (wsm remote serves it over HTTP). Async: tool calls run in their own threads.
std::unique_ptr<Server> build_server(const std::set<std::string>& only = {}, const std::set<std::string>& disabled = {});

// Keeps the runtime from being paused while an agent works (see keep_awake_loop). Once per process.
void start_keep_awake();
}
