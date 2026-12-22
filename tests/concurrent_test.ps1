# Optional end-to-end test. Owns a temporary, visible Glance window.
# PowerShell 7.4+. Close any existing Glance process normally first.
#Requires -Version 7.4
$ErrorActionPreference='Stop'
$exe=(Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\out\Glance.exe')).Path
if(Get-Process -Name Glance -ErrorAction SilentlyContinue){throw 'Existing Glance session. Run the isolated test before starting the tray app.'}
$emptyHome=Join-Path ([IO.Path]::GetTempPath()) ('glance-empty-' + [guid]::NewGuid())
$p=Start-Process -FilePath $exe -ArgumentList '--tray' -WindowStyle Hidden -PassThru -Environment @{CODEX_HOME=$emptyHome}
try {
    Start-Sleep -Milliseconds 700
    if($p.HasExited){throw 'Tray not running'}
    $clients=foreach($i in 1..8) {
        $start=[System.Diagnostics.ProcessStartInfo]::new()
        $start.FileName=$exe
        $start.Arguments='--mcp'
        $start.UseShellExecute=$false
        $start.CreateNoWindow=$true
        $start.WindowStyle='Hidden'
        $start.RedirectStandardInput=$true
        $start.RedirectStandardOutput=$true
        $start.StandardInputEncoding=[Text.UTF8Encoding]::new($false)
        $proc=[System.Diagnostics.Process]::Start($start)
        $proc.StandardInput.WriteLine('{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"demo","version":"0.1"}}}')
        $proc.StandardInput.WriteLine('{"jsonrpc":"2.0","method":"notifications/initialized"}')
        $proc
    }
    for($j=0;$j -lt 4;$j++){
      for($i=0;$i -lt $clients.Count;$i++) {
        $payload=@{jsonrpc='2.0';id=$j+2;method='tools/call';params=@{name='glance_report';arguments=@{agent="Demo";session="test-$i";title="Synthetic session $i";state=@('active','waiting','active','replied')[$j];activity="Phase $j"}}}
        $clients[$i].StandardInput.WriteLine(($payload|ConvertTo-Json -Depth 6 -Compress))
      }
    }
    foreach($proc in $clients) {
      $proc.StandardInput.Close()
      if(!$proc.WaitForExit(5000)){throw 'Reporter timeout'}
      $lines=$proc.StandardOutput.ReadToEnd().Trim().Split([char]10)
      if ($lines.Count -ne 5 -or $proc.ExitCode){throw 'Missing reply'}
      foreach ($line in $lines[1..4]) {
          $json=$line | ConvertFrom-Json
          if($json.result.isError -ne $false) {throw $line}
      }
      $proc.Dispose()
    }
    '8 MCP clients, 32 acknowledged status updates'
    $p.Refresh()
    if ($p.MainWindowHandle -ne 0){throw 'reports unexpectedly opened window'}
    & $exe --show | Out-Null
    Start-Sleep -Milliseconds 650
    $p.Refresh()
    if($p.MainWindowHandle -eq 0 -or !$p.Responding){throw 'no visible window'}
    & $exe --hide | Out-Null
    Start-Sleep -Milliseconds 350
    $p.Refresh()
    if($p.MainWindowHandle -ne 0){throw 'hide failed'}
    'Panel visibility OK'
} finally {
    if (!$p.HasExited) {
        & $exe --quit | Out-Null
        if (!$p.WaitForExit(4000)) { throw 'Panel exit timeout' }
    }
    if ($p.ExitCode) { throw 'Tray failed' }
    $p.Dispose()
}
