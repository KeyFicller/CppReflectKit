#include "bridge.h"

#include <iostream>

#include "app_server.h"

// GCC 16 can emit duplicate symbols when direct and enumerated member
// reflections instantiate the same binding in one translation unit.
app::CppReflectServer::CppReflectServer() = default;

// MCP entries. `--mcp` is the local transport (an agent owns the process).
// `--http` is the external one (this process is already up; agents POST /mcp).
int bridge::run_mcp() {
    app::CppReflectServer server;
    return server.stdio();
}

int bridge::run_http(int _port, const char *_host) {
    app::CppReflectServer server;
    return _host ? server.serve_http(_host, _port) : server.serve_http(_port);
}
