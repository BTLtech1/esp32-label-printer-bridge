# BTL Voice Helper: turns an ear board's recordings into text on this PC, using Whisper
# (whisper.cpp, MIT licence). First run downloads the program (about 9 MB) and the speech
# model (about 470 MB) into this folder. It only listens on your home network and sends nothing out.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Set-Location -LiteralPath $PSScriptRoot

$Model   = 'small.en'      # base.en = faster but less accurate, small.en = good balance
$Port    = 8090
$ZipUrl  = 'https://github.com/ggml-org/whisper.cpp/releases/download/b5454/whisper-bin-x64.zip'
$ModelUrl = "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-$Model.bin"

Write-Host ''
Write-Host '  BTL Voice Helper' -ForegroundColor Cyan
Write-Host '  ----------------'

# 1. Microsoft's C++ runtime, which the Whisper program needs
$sys = Join-Path $env:WINDIR 'System32'
if (-not ((Test-Path "$sys\vcruntime140_1.dll") -and (Test-Path "$sys\vcomp140.dll") -and (Test-Path "$sys\msvcp140.dll"))) {
  Write-Host ''
  Write-Host '  This PC is missing Microsoft''s Visual C++ runtime, which Whisper needs.' -ForegroundColor Yellow
  Write-Host '  Opening Microsoft''s download (vc_redist.x64.exe). Run it, click Install,'
  Write-Host '  then start BTL Voice Helper again.'
  Start-Process 'https://aka.ms/vs/17/release/vc_redist.x64.exe'
  exit 1
}

# 2. The Whisper program
if (-not (Test-Path 'whisper\whisper-server.exe')) {
  Write-Host '  Downloading the Whisper program (about 9 MB)...'
  $tmp = Join-Path $env:TEMP 'btl-whisper.zip'
  & curl.exe -L --fail -s -o $tmp $ZipUrl
  if ($LASTEXITCODE -ne 0 -or -not (Test-Path $tmp)) { throw 'The Whisper program download failed. Check the internet connection and try again.' }
  $x = Join-Path $env:TEMP 'btl-whisper'
  if (Test-Path $x) { Remove-Item $x -Recurse -Force }
  Expand-Archive -LiteralPath $tmp -DestinationPath $x -Force
  New-Item -ItemType Directory -Force -Path 'whisper' | Out-Null
  $exe = Get-ChildItem $x -Recurse -Filter 'whisper-server.exe' | Select-Object -First 1
  if (-not $exe) { throw 'The Whisper download has no whisper-server.exe in it.' }
  Copy-Item (Join-Path $exe.DirectoryName '*') 'whisper' -Recurse -Force
  Remove-Item $tmp, $x -Recurse -Force
}

# 3. The speech model
New-Item -ItemType Directory -Force -Path 'models' | Out-Null
$mf = "models\ggml-$Model.bin"
if (-not (Test-Path $mf) -or (Get-Item $mf).Length -lt 100MB) {
  Write-Host "  Downloading the speech model ($Model, about 470 MB). This takes a few minutes..."
  & curl.exe -L --fail --progress-bar -o "$mf.part" $ModelUrl
  if ($LASTEXITCODE -ne 0 -or -not (Test-Path "$mf.part") -or (Get-Item "$mf.part").Length -lt 100MB) { throw 'The model download failed. Check the internet connection and try again.' }
  Move-Item "$mf.part" $mf -Force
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

# 6. Run Whisper, listening only on that address. Windows may ask to allow it through the firewall.
if (Get-NetTCPConnection -State Listen -LocalPort $Port -ErrorAction SilentlyContinue) { throw "Something already uses port $Port. Is another BTL Voice Helper window open? Close it first." }
$threads = [Math]::Max(2, [Math]::Min(8, [Environment]::ProcessorCount))
Write-Host ''
Write-Host '  Starting Whisper. If Windows Firewall asks: tick Private networks only, then Allow.'
$srv = Start-Process -FilePath (Join-Path $PSScriptRoot 'whisper\whisper-server.exe') -NoNewWindow -PassThru -WorkingDirectory $PSScriptRoot `
  -ArgumentList "-m `"$mf`" --host $ip --port $Port -t $threads -l en -nt -sns -nf -bs 5"
try {
  $up = $false
  for ($i = 0; $i -lt 60 -and -not $up -and -not $srv.HasExited; $i++) {
    Start-Sleep -Milliseconds 1000
    try { $r = Invoke-WebRequest -Uri "http://$($ip):$Port/" -UseBasicParsing -TimeoutSec 3; $up = $r.StatusCode -eq 200 } catch { }
  }
  if (-not $up) { throw 'Whisper did not start. Send a picture of this window to get help.' }
  Write-Host ''
  foreach ($b in $found) {
    try {
      Invoke-WebRequest -Uri "$($b.Url)/voice-set?pc=$($ip):$Port" -UseBasicParsing -TimeoutSec 8 | Out-Null
      Write-Host "  Told the bridge $($b.Name) to use this PC." -ForegroundColor Green
    } catch { Write-Host "  The bridge $($b.Name) didn't take this PC's address (does it have a page password?). Type it on the bridge's Voice page yourself." -ForegroundColor Yellow }
  }
  Write-Host ''
  Write-Host "  Running. This PC's address for the bridge's Voice page:  $($ip):$Port" -ForegroundColor Cyan
  Write-Host '  Keep this window open (minimise it). Close it to stop; labels then use the ear''s own words.'
  Write-Host ''
  Wait-Process -Id $srv.Id
  Write-Host '  Whisper stopped.' -ForegroundColor Yellow
} finally { if (-not $srv.HasExited) { Stop-Process -Id $srv.Id -Force } }
