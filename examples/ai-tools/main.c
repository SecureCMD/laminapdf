/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
   SPDX-License-Identifier: MIT
   leyenda-mcp FILE.pdf|FOLDER ...  — MCP server over stdio: one JSON-RPC message per line in, one per line out. */
#include "mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

static void usage(void) {
    fputs("usage: leyenda-mcp FILE.pdf|FOLDER ...\n"
          "Serves the given PDF files (and the PDF files in the given folders) to an MCP client over stdio.\n"
          "Example client configuration:\n"
          "  {\"mcpServers\": {\"pdf\": {\"command\": \"/path/to/leyenda-mcp\", \"args\": [\"/path/to/docs\"]}}}\n",
          stderr);
}

int main(int argc, char** argv) {
    if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
        usage();
        return argc < 2 ? 2 : 0;
    }
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    mcp_server* s = mcp_create((const char* const*)(argv + 1), argc - 1);
    if (!s) {
        fputs("leyenda-mcp: cannot start\n", stderr);
        return 1;
    }
    if (!mcp_file_count(s)) fputs("leyenda-mcp: no PDF files to serve\n", stderr);
    size_t cap = 1 << 16, n = 0;
    char* line = (char*)malloc(cap);
    if (!line) return 1;
    int c;
    for (;;) {
        n = 0;
        while ((c = getchar()) != EOF && c != '\n') {
            if (n + 1 >= cap) {
                if (cap >= ((size_t)64 << 20)) break;  /* a message this large is not ours to read */
                char* bigger = (char*)realloc(line, cap * 2);
                if (!bigger) break;
                line = bigger, cap *= 2;
            }
            line[n++] = (char)c;
        }
        if (n && line[n - 1] == '\r') --n;
        if (n) {
            char* reply = mcp_handle(s, line, n);
            if (reply) {
                fputs(reply, stdout);
                fputc('\n', stdout);
                fflush(stdout);
                free(reply);
            }
        }
        if (c == EOF) break;
    }
    free(line);
    mcp_destroy(s);
    return 0;
}
