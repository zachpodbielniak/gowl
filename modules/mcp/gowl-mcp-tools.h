/*
 * gowl - GObject Wayland Compositor
 * Copyright (C) 2026  Zach Podbielniak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * gowl-mcp-tools.h - Tool registration declarations for each category.
 *
 * Each tool file exports a registration function that adds its
 * tools to the given McpServer, filtered by the module's allowlist.
 */

#ifndef GOWL_MCP_TOOLS_H
#define GOWL_MCP_TOOLS_H

#include "mcp.h"

G_BEGIN_DECLS

/* forward declaration */
typedef struct _GowlModuleMcp GowlModuleMcp;

/**
 * gowl_mcp_register_all_tools:
 * @server: the #McpServer to register tools on
 * @module: the MCP module instance
 *
 * Master registration function: calls all per-category registration
 * functions, filtering by the module's tool allowlist.
 */
void gowl_mcp_register_all_tools(McpServer *server, GowlModuleMcp *module);

/* Per-category registration functions */
void gowl_mcp_register_query_tools   (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_window_tools  (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_tag_tools     (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_layout_tools  (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_config_tools  (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_input_tools   (McpServer *server, GowlModuleMcp *module);
/* Input *recording* is its own category on purpose: a `tools:`
 * allowlist must be able to grant injection without granting
 * capture.  See modules/mcp/gowl-mcp-tools-record.c. */
void gowl_mcp_register_record_tools  (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_screenshot_tools(McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_clipboard_tools(McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_process_tools (McpServer *server, GowlModuleMcp *module);
void gowl_mcp_register_compound_tools(McpServer *server, GowlModuleMcp *module);
/* Per-device input remapping: thin wrappers over the opt-in inputremap
 * module's IPC words.  See modules/mcp/gowl-mcp-tools-inputremap.c. */
void gowl_mcp_register_inputremap_tools(McpServer *server, GowlModuleMcp *module);

/* Input broadcasting (multiboxing): thin wrappers over the opt-in
 * broadcast module's IPC words.  See modules/mcp/gowl-mcp-tools-broadcast.c. */
void gowl_mcp_register_broadcast_tools(McpServer *server, GowlModuleMcp *module);

/* Macros: thin wrappers over the opt-in macro module's IPC words.  See
 * modules/mcp/gowl-mcp-tools-macro.c. */
void gowl_mcp_register_macro_tools(McpServer *server, GowlModuleMcp *module);
/* Text and colours off the screen: screen_text, pick_color.  See
 * modules/mcp/gowl-mcp-tools-grab.c. */
void gowl_mcp_register_grab_tools(McpServer *server, GowlModuleMcp *module);

/*
 * Every tool goes in through gowl_mcp_add_tool(), which refuses a tool
 * that is not read-only while the session is locked: an agent driving
 * the desktop is exactly what a lock screen is locked against.  The
 * macro keeps every registration site as it was.
 */
void gowl_mcp_add_tool(McpServer      *server,
                       McpTool        *tool,
                       McpToolHandler  handler,
                       gpointer        user_data,
                       GDestroyNotify  destroy);
#define mcp_server_add_tool gowl_mcp_add_tool

/* Resource registration */
void gowl_mcp_register_resources     (McpServer *server, GowlModuleMcp *module);

G_END_DECLS

#endif /* GOWL_MCP_TOOLS_H */
