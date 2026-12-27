# BTL Voice Helper: turns an ear board's recordings into text on this PC, with Cohere Transcribe 2 (run by CrispASR,
# MIT licence; the model is Apache 2.0) or Whisper (run by whisper.cpp, MIT licence). The first run downloads what the
# chosen model needs into this folder. It only listens on your home network and sends nothing out.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Set-Location -LiteralPath $PSScriptRoot
Add-Type -AssemblyName System.Net.Http

$Port = 8090   # what the bridge talks to; the speech programs themselves are only reachable from this PC
$Engines = @{
  cohere = @{ Name = 'Cohere Transcribe 2'; Port = 8091; Model = 'cohere-transcribe-2-q8_0.gguf'; Size = 'about 2.3 GB'; Min = 2000MB; Kind = 'crispasr'
              Url = 'https://huggingface.co/cstr/cohere-transcribe-2.0-GGUF/resolve/main/cohere-transcribe-2-q8_0.gguf' }
  nano   = @{ Name = 'Cohere Transcribe 2 Nano'; Port = 8092; Model = 'cohere-transcribe-2-nano-q8_0.gguf'; Size = 'about 0.5 GB'; Min = 400MB; Kind = 'crispasr'
              Url = 'https://huggingface.co/cstr/cohere-transcribe-2.0-nano-GGUF/resolve/main/cohere-transcribe-2-nano-q8_0.gguf' }
  whisper = @{ Name = 'Whisper small'; Port = 8093; Model = 'ggml-small.en.bin'; Size = 'about 0.5 GB'; Min = 400MB; Kind = 'whisper'
              Url = 'https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-small.en.bin' }
}
$Programs = @{
  crispasr = @{ Exe = 'crispasr.exe'; Url = 'https://github.com/CrispStrobe/CrispASR/releases/download/v0.8.61/crispasr-windows-x86_64-cpu.zip'
                Sha = '35dcb2920a5b0f8f2f9c4f70245baa3ba02b3ad67658e6415273898bb9ae7dee' }
  whisper  = @{ Exe = 'whisper-server.exe'; Url = 'https://github.com/ggml-org/whisper.cpp/releases/download/b5454/whisper-bin-x64.zip'; Sha = '' }
}

Write-Host ''
Write-Host '  BTL Voice Helper' -ForegroundColor Cyan
Write-Host '  ----------------'

# 1. Microsoft's C++ runtime, which the speech programs need
$sys = Join-Path $env:WINDIR 'System32'
if (-not ((Test-Path "$sys\vcruntime140_1.dll") -and (Test-Path "$sys\vcomp140.dll") -and (Test-Path "$sys\msvcp140.dll"))) {
  Write-Host ''
  Write-Host '  This PC is missing Microsoft''s Visual C++ runtime, which the speech programs need.' -ForegroundColor Yellow
  Write-Host '  Opening Microsoft''s download (vc_redist.x64.exe). Run it, click Install,'
  Write-Host '  then start BTL Voice Helper again.'
  Start-Process 'https://aka.ms/vs/17/release/vc_redist.x64.exe'
  exit 1
}

# 2. Which model? Remembers the last choice (choice.txt); Enter keeps it.
$last = '1'
if (Test-Path 'choice.txt') { $t = "$(Get-Content -LiteralPath 'choice.txt' -TotalCount 1)".Trim(); if ($t -match '^[1-4]$') { $last = $t } }
Write-Host ''
Write-Host '  Which speech model?'
Write-Host '    1  Cohere Transcribe 2        most accurate on paper (2.3 GB download, about 5 GB of memory)'
Write-Host '    2  Cohere Transcribe 2 Nano   smaller and faster (0.5 GB)'
Write-Host '    3  Whisper small              (0.5 GB)'
Write-Host '    4  Compare 1 and 3            both hear each recording; Cohere''s words print'
$c = "$(Read-Host "  Type 1 to 4, or just press Enter for $last")".Trim()
if ($c -notmatch '^[1-4]$') { $c = $last }
Set-Content -LiteralPath 'choice.txt' -Value $c -Encoding ascii
$use = @(switch ($c) { '1' { 'cohere' } '2' { 'nano' } '3' { 'whisper' } '4' { 'cohere'; 'whisper' } })   # the first one's words print

# 3. Download what's missing
function Get-File($url, $to, $what) {
  Write-Host "  Downloading $what..."
  & curl.exe -L --fail --progress-bar -o "$to.part" $url
  if ($LASTEXITCODE -ne 0 -or -not (Test-Path "$to.part")) { throw "Downloading $what failed. Check the internet connection and try again." }
  Move-Item "$to.part" $to -Force
}
New-Item -ItemType Directory -Force -Path 'models' | Out-Null
foreach ($n in $use) {
  $e = $Engines[$n]; $g = $Programs[$e.Kind]
  if (-not (Test-Path (Join-Path $e.Kind $g.Exe))) {
    $zip = Join-Path $PSScriptRoot "$($e.Kind).zip"
    Get-File $g.Url $zip "the program for $($e.Name) (about 10 MB)"
    if ($g.Sha -and (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $g.Sha) { Remove-Item $zip; throw 'The downloaded program is not the expected file, so it was deleted. Try again.' }
    $x = Join-Path $PSScriptRoot "$($e.Kind)-new"
    if (Test-Path $x) { Remove-Item $x -Recurse -Force }
    Expand-Archive -LiteralPath $zip -DestinationPath $x -Force
    $exe = Get-ChildItem $x -Recurse -Filter $g.Exe | Select-Object -First 1
    if (-not $exe) { throw "The download has no $($g.Exe) in it." }
    New-Item -ItemType Directory -Force -Path $e.Kind | Out-Null
    Copy-Item (Join-Path $exe.DirectoryName '*') $e.Kind -Recurse -Force
    Remove-Item $zip, $x -Recurse -Force
  }
  $mf = Join-Path 'models' $e.Model
  if (-not (Test-Path $mf) -or (Get-Item $mf).Length -lt $e.Min) { Get-File $e.Url $mf "$($e.Name) ($($e.Size), this can take a while)" }
  if ((Get-Item $mf).Length -lt $e.Min) { Remove-Item $mf; throw "$($e.Name) didn't download completely. Try again." }
}

# 4. Which bridge(s)? Asked once, kept in bridge.txt (delete that file to be asked again).
if (-not (Test-Path 'bridge.txt')) {
  Write-Host ''
  Write-Host '  Which bridge has your ear board? Type its name or address as your browser shows it,'
  Write-Host '  for example  btl-printer-68c8.local  (just 68c8 works too). Several: put commas between them.'
  $a = Read-Host '  Bridge'
  Set-Content -LiteralPath 'bridge.txt' -Value $a.Trim() -Encoding ascii
}
$Bridges = @((Get-Content -LiteralPath 'bridge.txt' -Raw) -split '[,\s]+' | Where-Object { $_ } | ForEach-Object {
  $b = ($_ -replace '^https?://', '') -replace '/.*$', ''
  if ($b -match '^[0-9a-fA-F]{4}$') { "btl-printer-$($b.ToLower()).local" } else { $b }
})

# 5. This PC's address on the home network: the one it uses to talk to the bridge
$ip = $null
$found = @()
foreach ($b in $Bridges) {
  try {
    $bip = [System.Net.Dns]::GetHostAddresses(($b -replace ':\d+$', '')) | Where-Object { $_.AddressFamily -eq 'InterNetwork' } | Select-Object -First 1
    if (-not $bip) { throw 'no address' }
    $u = New-Object System.Net.Sockets.UdpClient
    $u.Connect($bip, 80)
    if (-not $ip) { $ip = $u.Client.LocalEndPoint.Address.ToString() }
    $u.Close()
    $found += [pscustomobject]@{ Name = $b; Url = "http://$bip" }
  } catch { Write-Host "  Couldn't find the bridge $b. Is it on, and on the same Wi-Fi as this PC? (Delete bridge.txt to type another.)" -ForegroundColor Yellow }
}
if (-not $ip) {
  $ip = Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -like '192.168.*' -or $_.IPAddress -like '10.*' -or $_.IPAddress -match '^172\.(1[6-9]|2\d|3[01])\.' } |
    Sort-Object { if ($_.IPAddress -like '192.168.*') { 0 } else { 1 } } | Select-Object -First 1 -ExpandProperty IPAddress
}
if (-not $ip) { throw 'This PC has no home network address. Connect it to your Wi-Fi and try again.' }

# 6. Your word list: names and words the model should expect, one per line in words.txt
if (-not (Test-Path 'words.txt')) { Set-Content -LiteralPath 'words.txt' -Value 'Vietnam' -Encoding ascii }
$words = @(Get-Content -LiteralPath 'words.txt' -Encoding UTF8 | ForEach-Object { ($_ -replace '[",^\\]', ' ').Trim() } | Where-Object { $_ } | Select-Object -First 100)
[IO.File]::WriteAllLines((Join-Path $PSScriptRoot 'words-in-use.txt'), [string[]]$words, (New-Object System.Text.UTF8Encoding $false))

# 7. Start the speech program(s), reachable only from this PC
$threads = [Math]::Max(2, [Math]::Min(8, [Environment]::ProcessorCount))
$busy = @($Port) + @($use | ForEach-Object { $Engines[$_].Port }) | Where-Object { Get-NetTCPConnection -State Listen -LocalPort $_ -ErrorAction SilentlyContinue }
if ($busy) { throw "Something already uses port $($busy -join ', '). Is another BTL Voice Helper window open? Close it first." }
[System.Net.ServicePointManager]::Expect100Continue = $false
$h = New-Object System.Net.Http.HttpClientHandler
$h.UseProxy = $false
$http = New-Object System.Net.Http.HttpClient $h
$http.Timeout = [TimeSpan]::FromSeconds(14)   # the bridge waits 15
$procs = @{}
$listener = $null
try {
  foreach ($n in $use) {
    $e = $Engines[$n]; $mf = Join-Path 'models' $e.Model
    if ($e.Kind -eq 'crispasr') {
      $a = "--server --backend cohere_v2 -m `"$mf`" --host 127.0.0.1 --port $($e.Port) -t $threads -l en -ng"
      if ($words.Count) { $a += ' --hotwords-file words-in-use.txt' }
    } else {
      $a = "-m `"$mf`" --host 127.0.0.1 --port $($e.Port) -t $threads -l en -nt -sns -nf -bs 5"
      if ($words.Count) { $a += " --prompt `"$($words -join ', ')`"" }
    }
    Write-Host "  Starting $($e.Name)..."
    $procs[$n] = Start-Process -FilePath (Join-Path $PSScriptRoot (Join-Path $e.Kind $Programs[$e.Kind].Exe)) -NoNewWindow -PassThru -WorkingDirectory $PSScriptRoot -ArgumentList $a `
      -RedirectStandardOutput "$n-out.log" -RedirectStandardError "$n-log.txt"
  }
  foreach ($n in $use) {
    $e = $Engines[$n]; $path = if ($e.Kind -eq 'crispasr') { '/health' } else { '/' }
    $up = $false
    for ($i = 0; $i -lt 180 -and -not $up; $i++) {   # a big model takes a while to load the first time
      if ($procs[$n].HasExited) { break }
      Start-Sleep -Milliseconds 1000
      try { $up = $http.GetAsync("http://127.0.0.1:$($e.Port)$path").GetAwaiter().GetResult().IsSuccessStatusCode } catch { }
    }
    if (-not $up) {
      if (Test-Path "$n-log.txt") { Get-Content "$n-log.txt" -Tail 8 | ForEach-Object { Write-Host "    $_" -ForegroundColor DarkGray } }
      throw "$($e.Name) did not start. Send a picture of this window to get help."
    }
  }

  # 8. Listen for the bridge. Windows may ask to allow this through the firewall.
  Write-Host '  If Windows Firewall asks: tick Private networks only, then Allow.'
  $listener = New-Object System.Net.Sockets.TcpListener ([System.Net.IPAddress]::Parse($ip)), $Port
  $listener.Start()

  function Send-Answer($st, [int]$code, [string]$type, [string]$body) {
    $b = [Text.Encoding]::UTF8.GetBytes($body)
    $h = [Text.Encoding]::ASCII.GetBytes("HTTP/1.1 $code $(if ($code -eq 200) { 'OK' } else { 'Error' })`r`nContent-Type: $type`r`nContent-Length: $($b.Length)`r`nConnection: close`r`n`r`n")
    $st.Write($h, 0, $h.Length); $st.Write($b, 0, $b.Length); $st.Flush()
  }
  function Read-Text($task) {   # the text a speech program answered with
    $r = $task.GetAwaiter().GetResult()
    $t = [Text.Encoding]::UTF8.GetString($r.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult())
    if (-not $r.IsSuccessStatusCode) { throw "error $([int]$r.StatusCode)" }
    return "$(($t | ConvertFrom-Json).text)".Trim()
  }
  function Serve-One($cl) {
    $cl.ReceiveTimeout = 10000; $cl.SendTimeout = 5000; $cl.NoDelay = $true
    $st = $cl.GetStream()
    $buf = New-Object byte[] 65536; $got = 0; $end = -1
    while ($end -lt 0) {   # the request's headers
      if ($got -eq $buf.Length) { return }
      $k = $st.Read($buf, $got, $buf.Length - $got); if ($k -le 0) { return }
      $got += $k
      $end = [Text.Encoding]::ASCII.GetString($buf, 0, $got).IndexOf("`r`n`r`n")
    }
    $head = [Text.Encoding]::ASCII.GetString($buf, 0, $end); $start = $end + 4
    if ($head -notmatch '^POST /inference ') { Send-Answer $st 200 'text/plain' 'BTL Voice Helper is running.'; return }
    if ($head -notmatch '(?im)^Content-Length:\s*(\d{1,7})\s*$') { Send-Answer $st 400 'text/plain' 'no length'; return }
    $len = [int]$Matches[1]
    if ($len -gt 2000000 -or $head -notmatch '(?im)^Content-Type:\s*(multipart/form-data;[^\r\n]+)') { Send-Answer $st 400 'text/plain' 'not a recording'; return }
    $type = $Matches[1].Trim()
    $body = New-Object byte[] $len
    $have = [Math]::Min($len, $got - $start)
    [Array]::Copy($buf, $start, $body, 0, $have)
    while ($have -lt $len) { $k = $st.Read($body, $have, $len - $have); if ($k -le 0) { return }; $have += $k }

    $clock = [Diagnostics.Stopwatch]::StartNew()
    $jobs = [ordered]@{}
    foreach ($n in $use) {   # all at the same time, each with the same recording
      $ct = New-Object System.Net.Http.ByteArrayContent (,$body)
      [void]$ct.Headers.TryAddWithoutValidation('Content-Type', $type)
      $jobs[$n] = $http.PostAsync("http://127.0.0.1:$($Engines[$n].Port)/inference", $ct)
    }
    $row = [ordered]@{ Time = (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') }
    $first = $true
    foreach ($n in $use) {
      $text = $null; $err = $null
      try { $text = Read-Text $jobs[$n] } catch { $err = $_.Exception.GetBaseException().Message }
      $sec = [Math]::Round($clock.Elapsed.TotalSeconds, 1)
      if ($first) {   # answer the bridge right away, before waiting for the other model
        try {
          if ($err) { Send-Answer $st 500 'text/plain' 'the speech program failed' }
          else { Send-Answer $st 200 'application/json' (@{ text = $text } | ConvertTo-Json -Compress) }
        } catch { Write-Host '  The bridge stopped waiting for the answer.' -ForegroundColor Yellow }
        $cl.Close()
        Write-Host ''
      }
      $first = $false
      $show = if ($err) { "($err)" } elseif ($text) { $text } else { '(no words)' }
      Write-Host ("  {0,-26} {1}   ({2} s)" -f $Engines[$n].Name, $show, $sec) -ForegroundColor $(if ($err) { 'Yellow' } else { 'White' })
      $row[$Engines[$n].Name] = $show; $row["$($Engines[$n].Name) seconds"] = $sec
    }
    if ($use.Count -gt 1) { try { [pscustomobject]$row | Export-Csv -LiteralPath 'compare.csv' -Append -NoTypeInformation -Encoding UTF8 } catch { Write-Host '  Could not add this to compare.csv (is it open in Excel?)' -ForegroundColor Yellow } }
  }

  Write-Host ''
  foreach ($b in $found) {
    try {
      Invoke-WebRequest -Uri "$($b.Url)/voice-set?pc=$($ip):$Port" -UseBasicParsing -TimeoutSec 8 | Out-Null
      Write-Host "  Told the bridge $($b.Name) to use this PC." -ForegroundColor Green
    } catch { Write-Host "  The bridge $($b.Name) didn't take this PC's address (does it have a page password?). Type it on the bridge's Voice page yourself." -ForegroundColor Yellow }
  }
  Write-Host ''
  Write-Host "  Running with $(($use | ForEach-Object { $Engines[$_].Name }) -join ' and '). This PC's address for the bridge's Voice page:  $($ip):$Port" -ForegroundColor Cyan
  Write-Host "  Word list: $($words.Count) word(s) from words.txt. Change that file and start the helper again to use new ones."
  Write-Host '  Keep this window open (minimise it). Close it to stop; labels then use the ear''s own words.'
  while ($true) {
    foreach ($n in $use) { if ($procs[$n].HasExited) { throw "$($Engines[$n].Name) stopped. Start the helper again." } }
    if (-not $listener.Pending()) { Start-Sleep -Milliseconds 30; continue }
    $cl = $listener.AcceptTcpClient()
    try { Serve-One $cl } catch { Write-Host "  A recording didn't get through: $($_.Exception.Message)" -ForegroundColor Yellow } finally { $cl.Close() }
  }
} finally {
  if ($listener) { $listener.Stop() }
  foreach ($q in $procs.Values) { if ($q -and -not $q.HasExited) { Stop-Process -Id $q.Id -Force } }
}
