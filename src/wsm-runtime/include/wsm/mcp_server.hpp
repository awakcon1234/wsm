#pragma once
// wsm mcp: the Model Context Protocol server (docs/MCP.md).

namespace wsm::mcp {
// Serves MCP on stdin/stdout until stdin closes. argv as given to wsm.exe ("wsm", "mcp", ...).
int run_stdio(int argc, char** argv);
}
