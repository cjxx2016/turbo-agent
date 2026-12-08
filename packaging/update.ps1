param(
    [Parameter(Mandatory = $true)][string]$TargetDir,
    [string]$CurrentVersion = "",
    [int]$WaitPid = 0,
    [string]$ApiUrl = "https://api.github.com/repos/cjxx2016/turbo-agent/releases/latest",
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

try {
    Add-Type -AssemblyName System.Net.Http
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $current = Get-CurrentVersion
    $headers = @{ "User-Agent" = "turbo-agent-updater"; "Accept" = "application/vnd.github+json" }
    $release = Invoke-RestMethod -Uri $ApiUrl -Headers $headers -TimeoutSec 30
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
    $client = New-Object System.Net.Http.HttpClient
    $client.Timeout = [TimeSpan]::FromMinutes(10)
    $response = $client.GetAsync($asset.browser_download_url, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult()
    if (-not $response.IsSuccessStatusCode) {
        throw ("download failed: HTTP {0}" -f [int]$response.StatusCode)
    }
    $total = $response.Content.Headers.ContentLength
    $inStream = $response.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
    $outStream = [IO.File]::Create($zip)
    try {
        $buffer = New-Object byte[] 81920
        [long]$done = 0
        $lastPercent = -1
        while (($read = $inStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
            $outStream.Write($buffer, 0, $read)
            $done += $read
            if ($total -and $total -gt 0) {
                $percent = [int][Math]::Floor($done * 100 / $total)
                if ($percent -ne $lastPercent) {
                    Write-Host -NoNewline ("`rprogress: {0}% " -f $percent)
                    $lastPercent = $percent
                }
            }
        }
        Write-Host ""
    } finally {
        $outStream.Close()
        $inStream.Close()
        $client.Dispose()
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
