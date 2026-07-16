#ifndef XIAOZHI_MCP_CLIENT_H
#define XIAOZHI_MCP_CLIENT_H

#include <string>
#include "json.hpp"

void mcp_client_init_context(const std::string& session_id,
                             const std::string& device_id,
                             const std::string& client_id);
void mcp_client_update_session(const std::string& session_id);
void mcp_handle_payload(const nlohmann::json& payload);

#endif
