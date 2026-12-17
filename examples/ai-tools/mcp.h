/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
   SPDX-License-Identifier: MIT
   lamina-mcp: a Model Context Protocol server over stdio that lets an AI assistant read local PDF files
   through the LaminaPDF C API. Only the files and folders given at start are served; nothing is sent
   anywhere else. */
#ifndef LAMINA_MCP_H
#define LAMINA_MCP_H

#include <stddef.h>

typedef struct mcp_server mcp_server;

/* paths: PDF files, or folders whose PDF files (not recursive) are served. */
mcp_server* mcp_create(const char* const* paths, int count);
void mcp_destroy(mcp_server* server);
/* Files served. */
int mcp_file_count(const mcp_server* server);

/* Handles one JSON-RPC message. Returns the response (malloc'd, without a newline) or NULL for
   notifications. */
char* mcp_handle(mcp_server* server, const char* message, size_t length);

#endif
