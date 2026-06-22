# Direct driver for the native UE 'unreal' MCP server (bypasses Claude Code's MCP client).
# Usage: powershell -File mcp.ps1 -Name list_toolsets -Arguments '{}'
#        powershell -File mcp.ps1 -Name call_tool -Arguments '{"toolset":"...","tool":"...","arguments":{...}}'
param([string]$Name, [string]$Arguments = "{}")
$ErrorActionPreference = "Stop"
$base = "http://localhost:8000/mcp"
$hdr  = @{ "Accept" = "application/json, text/event-stream"; "Content-Type" = "application/json" }

$init = '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"cc","version":"1"}}}'
$r = Invoke-WebRequest -Uri $base -Method POST -Body $init -Headers $hdr -TimeoutSec 20 -UseBasicParsing
$sid = $r.Headers["Mcp-Session-Id"]
$h = $hdr.Clone(); if ($sid) { $h["Mcp-Session-Id"] = $sid }
Invoke-WebRequest -Uri $base -Method POST -Body '{"jsonrpc":"2.0","method":"notifications/initialized"}' -Headers $h -TimeoutSec 20 -UseBasicParsing | Out-Null

$callBody = '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"' + $Name + '","arguments":' + $Arguments + '}}'
$cr = Invoke-WebRequest -Uri $base -Method POST -Body $callBody -Headers $h -TimeoutSec 180 -UseBasicParsing
$txt = $cr.Content
if ($txt -like "*event:*" -or $txt -like "*data:*") {
    $txt = ($txt -split "`n" | Where-Object { $_ -like "data:*" } | ForEach-Object { $_.Substring(5).Trim() }) -join ""
}
try {
    $j = $txt | ConvertFrom-Json
    if ($j.result.content) { $j.result.content | ForEach-Object { $_.text } }
    elseif ($j.error) { "MCP ERROR: " + ($j.error | ConvertTo-Json -Compress) }
    else { $txt }
} catch { $txt }
