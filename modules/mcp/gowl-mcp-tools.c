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
 * gowl-mcp-tools.c - Master tool registration.
 *
 * Calls all per-category registration functions.  Individual tool
 * files will be added as they are implemented.
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-mcp"

#include "gowl-module-mcp.h"
#include "gowl-mcp-tools.h"
#include "gowl-mcp-dispatch.h"

/* The real one, past the macro in gowl-mcp-tools.h. */
#undef mcp_server_add_tool

/*
 * A tool behind the lock gate: its handler, and whether it only reads.
 */
typedef struct {
	McpToolHandler  handler;
	gpointer        user_data;
	GDestroyNotify  destroy;
	gboolean        read_only;
	GowlModuleMcp  *module;
} GatedTool;

static void
gated_tool_free(gpointer data)
{
	GatedTool *g = data;

	if (g->destroy != NULL)
		g->destroy(g->user_data);
	g_free(g);
}

/*
 * gated_tool_call:
 *
 * The lock gate.  A tool that does not declare itself read-only is
 * refused while the session is locked, and every compositor dispatch
 * it makes is refused on the compositor thread too if the lock comes
 * up in between (gowl_mcp_dispatch_set_refuse_locked()).  The socket's
 * module commands are refused the same way; this is the MCP server's
 * door to the same things (macros, broadcast, input, screenshots, the
 * clipboard), and it had none.
 */
static McpToolResult *
gated_tool_call(
	McpServer   *server,
	const gchar *name,
	JsonObject  *arguments,
	gpointer     user_data
){
	GatedTool *g = user_data;
	McpToolResult *result;

	if (!g->read_only && g->module != NULL
	    && g->module->compositor != NULL
	    && gowl_compositor_is_locked(g->module->compositor)) {
		result = mcp_tool_result_new(TRUE);
		mcp_tool_result_add_text(result, "the session is locked");
		return result;
	}
	gowl_mcp_dispatch_set_refuse_locked(!g->read_only);
	result = g->handler(server, name, arguments, g->user_data);
	gowl_mcp_dispatch_set_refuse_locked(FALSE);
	return result;
}

void
gowl_mcp_add_tool(
	McpServer      *server,
	McpTool        *tool,
	McpToolHandler  handler,
	gpointer        user_data,
	GDestroyNotify  destroy
){
	GatedTool *g;

	g = g_new0(GatedTool, 1);
	g->handler = handler;
	g->user_data = user_data;
	g->destroy = destroy;
	g->read_only = mcp_tool_get_read_only_hint(tool);
	g->module = g_object_get_data(G_OBJECT(server), "gowl-mcp-module");
	mcp_server_add_tool(server, tool, handler != NULL ? gated_tool_call
	                                                  : NULL,
	                    g, gated_tool_free);
}

void
gowl_mcp_register_all_tools(McpServer *server, GowlModuleMcp *module)
{
	g_return_if_fail(server != NULL);
	g_return_if_fail(module != NULL);

	/* For gowl_mcp_add_tool()'s lock gate. */
	g_object_set_data(G_OBJECT(server), "gowl-mcp-module", module);

	/*
	 * Per-category registrations will be enabled as each tool
	 * file is implemented.  Each function internally checks
	 * gowl_module_mcp_is_tool_allowed() before registering.
	 */

	gowl_mcp_register_query_tools(server, module);
	gowl_mcp_register_window_tools(server, module);
	gowl_mcp_register_tag_tools(server, module);
	gowl_mcp_register_layout_tools(server, module);
	gowl_mcp_register_config_tools(server, module);
	gowl_mcp_register_process_tools(server, module);
	gowl_mcp_register_compound_tools(server, module);
	gowl_mcp_register_input_tools(server, module);
	gowl_mcp_register_record_tools(server, module);
	gowl_mcp_register_screenshot_tools(server, module);
	gowl_mcp_register_inputremap_tools(server, module);
	gowl_mcp_register_broadcast_tools(server, module);
	gowl_mcp_register_macro_tools(server, module);
	gowl_mcp_register_grab_tools(server, module);
	/* The clipboard history tools were written and left out of this
	   list, so no agent ever saw them; test-mcp-grab lists them now. */
	gowl_mcp_register_clipboard_tools(server, module);

	/* TODO: enable as tool files are implemented
	gowl_mcp_register_resources(server, module);
	*/

	g_debug("gowl-mcp: tool registration complete");
}
