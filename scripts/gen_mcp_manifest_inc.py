#!/usr/bin/env python3
"""Regenerate src/slic3r/GUI/McpToolsManifest.inc from McpToolsManifest.json.

MSVC rejects string literals longer than 16380 bytes (C2026), so the minified
manifest is emitted as several raw string literals that McpTools.cpp joins at
runtime. Chunks are cut on ASCII bytes only.
"""
import json, pathlib
here = pathlib.Path(__file__).resolve().parents[1] / "src/slic3r/GUI"
data = json.loads((here / "McpToolsManifest.json").read_text(encoding="utf-8"))
text = json.dumps(data, separators=(",", ":"), ensure_ascii=True)
assert ")mcp_manifest\"" not in text
size = 12000
chunks = [text[i:i + size] for i in range(0, len(text), size)]
out = "\n".join('R"mcp_manifest(' + c + ')mcp_manifest",' for c in chunks) + "\n"
(here / "McpToolsManifest.inc").write_text(out, encoding="utf-8", newline="\n")
print(len(data), "tools,", len(chunks), "chunks")
