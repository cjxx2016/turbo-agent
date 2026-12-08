param(
    [Parameter(Mandatory = $true)][string]$TargetDir,
    [string]$CurrentVersion = "",
    [int]$WaitPid = 0,
    [string]$ApiUrl = "https://api.github.com/repos/cjxx2016/turbo-agent/releases/latest",
    [string]$Proxy = "",
    [switch]$Pause
)

$ErrorActionPreference = "Stop"
$Repo = "cjxx2016/turbo-agent"
$TargetDir = (Resolve-Path -LiteralPath $TargetDir).Path
$Exe = Join-Path $TargetDir "turbo-agent.exe"

function Write-Green([string]$Text) { Write-Host $Text -ForegroundColor Green }
function Write-Red([string]$Text) { Write-Host $Text -ForegroundColor Red }

# Keep the update window open long enough to read the final version. Used when
# the updater is spawned by /update in a fresh console; ta update leaves it off.
function Wait-Close {
    if (-not $Pause) { return }
    try {
        if ([Console]::IsInputRedirected) { return }
        Write-Host ""
        Write-Host -NoNewline "Press any key to close (auto-closes in 60s)..."
        $deadline = (Get-Date).AddSeconds(60)
        while ((Get-Date) -lt $deadline) {
            if ([Console]::KeyAvailable) { $null = [Console]::ReadKey($true); break }
            Start-Sleep -Milliseconds 200
        }
        Write-Host ""
    } catch { }
}

function Get-SystemProxyUrl([string]$Explicit) {
    if ($Explicit) {
        if ($Explicit -ieq "direct" -or $Explicit -ieq "none") { return $null }
        return $Explicit
    }
    if ($env:HTTPS_PROXY -or $env:https_proxy -or $env:ALL_PROXY -or $env:all_proxy) {
        return $null   # curl already honors these
    }
    try {
        $settings = Get-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Internet Settings' -ErrorAction Stop
    } catch {
        return $null
    }
    if ([int]$settings.ProxyEnable -ne 1 -or [string]::IsNullOrWhiteSpace($settings.ProxyServer)) {
        return $null
    }
    $override = [string]$settings.ProxyOverride
    if ($override -eq '*') { return $null }
    foreach ($raw in ($override -split ';')) {
        $p = $raw.Trim().ToLowerInvariant()
        if ($p -eq 'github.com' -or $p -eq '*.github.com' -or
            $p -eq 'api.github.com' -or $p -eq 'objects.githubusercontent.com') {
            return $null
        }
    }
    $server = ([string]$settings.ProxyServer).Trim()
    $chosen = $server
    $scheme = 'http'
    if ($server.Contains('=')) {
        $map = @{}
        foreach ($part in ($server -split ';')) {
            $kv = $part -split '=', 2
            if ($kv.Count -eq 2) { $map[$kv[0].Trim().ToLowerInvariant()] = $kv[1].Trim() }
        }
        if ($map.ContainsKey('https')) { $chosen = $map['https'] }
        elseif ($map.ContainsKey('http')) { $chosen = $map['http'] }
        elseif ($map.ContainsKey('socks')) { $chosen = $map['socks']; $scheme = 'socks5h' }
        else { $chosen = $null }
    }
    if ([string]::IsNullOrWhiteSpace($chosen)) { return $null }
    if ($chosen -notmatch '^[a-zA-Z][a-zA-Z0-9+.-]*://') {
        $chosen = "$($scheme)://$chosen"
    }
    return $chosen
}

function Get-CurrentVersion {
    if ($CurrentVersion) { return $CurrentVersion.Trim() }
    if (Test-Path -LiteralPath $Exe) {
        try {
            $v = & $Exe --version 2>$null | Select-Object -First 1
            if ($v) { return $v.Trim() }
        } catch { }
    }
    return "0.0.0"
}

function Get-LatestRelease {
    # curl.exe is bundled with Windows 10/11 and is more reliable here than
    # Invoke-RestMethod, whose proxy discovery can block for the whole timeout.
    $curl = Join-Path $env:SystemRoot "System32\curl.exe"
    if (Test-Path -LiteralPath $curl) {
        $lines = & $curl -sS --fail --location --connect-timeout 15 --max-time 60 `
            -H "User-Agent: turbo-agent-updater" `
            -H "Accept: application/vnd.github+json" $ApiUrl
        if ($LASTEXITCODE -ne 0) {
            throw ("release lookup failed (curl exit {0})" -f $LASTEXITCODE)
        }
        return (($lines -join "`n") | ConvertFrom-Json)
    }
    return Invoke-RestMethod -Uri $ApiUrl -Headers @{
        "User-Agent" = "turbo-agent-updater"
        "Accept" = "application/vnd.github+json"
    } -TimeoutSec 60
}

try {
    $proxyUrl = Get-SystemProxyUrl -Explicit $Proxy
    if ($proxyUrl) {
        $env:HTTPS_PROXY = $proxyUrl
        $env:HTTP_PROXY = $proxyUrl
        Write-Host "using the Windows system proxy"
    }
    $current = Get-CurrentVersion
    $release = $null
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            $release = Get-LatestRelease
            break
        } catch {
            if ($attempt -eq 3) { throw }
            Write-Host ("release lookup failed, retrying ({0}/3): {1}" -f $attempt, $_.Exception.Message)
            Start-Sleep -Seconds (2 * $attempt)
        }
    }
    $latest = [string]$release.tag_name
    if ($latest.StartsWith("v") -or $latest.StartsWith("V")) { $latest = $latest.Substring(1) }
    Write-Host ("current: {0}" -f $current)
    Write-Host ("latest:  {0}" -f $latest)

    $currentVer = [version]$current
    $latestVer = [version]$latest
    if ($latestVer -le $currentVer) {
        Write-Green ("turbo-agent {0} is already up to date." -f $current)
        exit 0
    }

    $asset = $release.assets | Where-Object { $_.name -like "*.zip" } | Select-Object -First 1
    if (-not $asset) { throw "latest release has no .zip asset" }

    $tempRoot = Join-Path ([IO.Path]::GetTempPath()) ("turbo-agent-update-" + [guid]::NewGuid().ToString("N"))
    $zip = Join-Path $tempRoot "release.zip"
    $stage = Join-Path $tempRoot "stage"
    New-Item -ItemType Directory -Path $tempRoot -Force | Out-Null

    Write-Host ("downloading {0}" -f $asset.name)
    $curl = Join-Path $env:SystemRoot "System32\curl.exe"
    if (-not (Test-Path -LiteralPath $curl)) {
        throw "curl.exe not found; Windows 10 1803 or newer is required for automatic updates"
    }
    & $curl --fail --location --retry 3 --retry-delay 2 --connect-timeout 30 --max-time 300 --output $zip $asset.browser_download_url
    if ($LASTEXITCODE -ne 0) {
        throw ("download failed (curl exit {0})" -f $LASTEXITCODE)
    }

    if ($WaitPid -gt 0) {
        $deadline = (Get-Date).AddSeconds(120)
        while (Get-Process -Id $WaitPid -ErrorAction SilentlyContinue) {
            if ((Get-Date) -gt $deadline) {
                throw "the running turbo-agent did not exit; close it and run: ta update"
            }
            Start-Sleep -Milliseconds 200
        }
    }

    $stopServer = Join-Path (Split-Path $TargetDir -Parent) "server\stop-server.bat"
    if (Test-Path -LiteralPath $stopServer) {
        Write-Host "stopping local server..."
        Start-Process -FilePath $stopServer -Wait -WindowStyle Hidden | Out-Null
    }

    Expand-Archive -LiteralPath $zip -DestinationPath $stage -Force
    if (-not (Test-Path -LiteralPath (Join-Path $stage "turbo-agent.exe"))) {
        throw "release archive does not contain turbo-agent.exe at its root"
    }

    Get-ChildItem -LiteralPath $stage -Force | ForEach-Object {
        if ($_.Name -ieq "update.ps1") { return }
        if ($_.Name -ieq "skills" -and (Test-Path -LiteralPath (Join-Path $TargetDir "skills"))) {
            return
        }
        Copy-Item -LiteralPath $_.FullName -Destination $TargetDir -Recurse -Force
    }

    $newVersion = (& $Exe --version 2>$null | Select-Object -First 1)
    if (-not $newVersion) { throw "updated executable did not report a version" }
    Write-Green ("turbo-agent {0} updated successfully." -f $newVersion.Trim())
    Write-Host "restart later with: ta"
} catch {
    Write-Red ("update failed: {0}" -f $_.Exception.Message)
    exit 1
} finally {
    if ($tempRoot -and (Test-Path -LiteralPath $tempRoot)) {
        Remove-Item -LiteralPath $tempRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
    Wait-Close
}
