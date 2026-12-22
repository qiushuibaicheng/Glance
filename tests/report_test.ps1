# Synthetic stdio only. No valid tool call is sent to the local tray.
param([string]$Exe = (Join-Path $PSScriptRoot '..\out\Glance.exe'))
$ErrorActionPreference = 'Stop'
$info = New-Object System.Diagnostics.ProcessStartInfo
$info.FileName = (Resolve-Path -LiteralPath $Exe).Path
$info.Arguments = '--mcp'
$info.CreateNoWindow = $true
$info.UseShellExecute = $false
$info.RedirectStandardInput = $true
$info.RedirectStandardOutput = $true
$info.StandardOutputEncoding = [Text.UTF8Encoding]::new($false, $true)
$process = [Diagnostics.Process]::Start($info)
$stdinPipe = $process.StandardInput.BaseStream

function Send-Frame([string]$Line) {
    $bytes = [Text.Encoding]::UTF8.GetBytes($Line + "`n")
    $stdinPipe.Write($bytes, 0, $bytes.Length)
    $stdinPipe.Flush()
}
function Read-Frame([string]$Id) {
    $task = $process.StandardOutput.ReadLineAsync()
    if (!$task.Wait(5000) -or !$task.Result) { throw "No MCP reply for $Id." }
    $result = $task.Result | ConvertFrom-Json
    if ($result.jsonrpc -ne '2.0' -or [string]$result.id -cne $Id) { throw "Invalid envelope: $($task.Result)" }
    return $result
}
function Check-Error([string]$Line, [string]$Id, [int]$Code) {
    Send-Frame $Line
    if ((Read-Frame $Id).error.code -ne $Code) { throw "Expected RPC error $Code for $Id." }
}

try {
    Check-Error '{' '' -32700
    Check-Error '[]' '' -32600
    Check-Error '{"jsonrpc":"2.0","id":1,"method":"tools/list"}' '1' -32002
    Send-Frame '{"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}}'
    $init = (Read-Frame '2').result
    if ($init.serverInfo.name -ne 'Glance' -or $init.protocolVersion -ne '2025-06-18' -or
        $null -eq $init.capabilities.tools) { throw 'Invalid initialize result.' }
    Send-Frame '{"jsonrpc":"2.0","method":"notifications/initialized"}'
    Send-Frame '{"jsonrpc":"2.0","method":"ping","id":"test-ping"}'
    if ($null -eq (Read-Frame 'test-ping').result) { throw 'No ping response.' }
    Send-Frame '{"jsonrpc":"2.0","id":3,"method":"tools/list"}'
    $tools = (Read-Frame '3').result.tools
    if ($tools.Count -ne 1 -or $tools[0].name -ne 'glance_report' -or
        $tools[0].inputSchema.additionalProperties -ne $false) { throw 'Tool schema mismatch.' }
    Check-Error '{"jsonrpc":"2.0","id":4,"method":"unexpected"}' '4' -32601
    Check-Error '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"unknown"}}' '5' -32602
    Check-Error '{"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"glance_report","arguments":[]}}' '6' -32602
    foreach ($bad in @(
        @{},
        @{agent='a:b';session='1';title='test';state='active'},
        @{agent='a';session='s:1';title='test';state='active'},
        @{agent='a';session='s';title='test';state='finished'},
        @{agent='a';session='s';title='test';state='waiting';extra='forbidden'},
        @{agent='a';session='s';title='test';state='waiting';activity=99},
        @{agent='a';session='s';title=('t' * 97);state='failed'},
        @{agent='a';session='s';title=[string][char]7;state='replied'}
    )) {
        $req = @{jsonrpc='2.0';id='bad';method='tools/call';params=@{name='glance_report';arguments=$bad}}
        Send-Frame ($req | ConvertTo-Json -Compress -Depth 5)
        $reply = (Read-Frame 'bad').result
        if (!$reply.isError -or $reply.content[0].text -notmatch 'Invalid fields') { throw 'Invalid report reached delivery.' }
    }
    Check-Error ('x' * 65537) '' -32700
    Send-Frame '{"jsonrpc":"2.0","id":7,"method":"ping"}'
    if ($null -eq (Read-Frame '7').result) { throw 'Framing lost after oversized input.' }
    $stdinPipe.Close()
    if (!$process.WaitForExit(5000) -or $process.ExitCode -ne 0) { throw 'Failed to terminate on EOF.' }
    if ($process.StandardOutput.ReadToEnd().Length) { throw 'Unexpected stdout.' }
    Write-Host 'MCP handshake, validation, framing and EOF checks passed.'
} finally {
    $stdinPipe.Close()
    if (!$process.HasExited -and !$process.WaitForExit(1000)) { $process.Kill() }
    $process.Dispose()
}
