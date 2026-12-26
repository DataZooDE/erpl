#Requires -Version 5.1
<#
.SYNOPSIS
    Post-build ERPL smoke test for Windows.

.DESCRIPTION
    Downloads the official DuckDB CLI for the exact version the extension was built against,
    installs the extension, loads it, and verifies SAP functions are registered.
    No SAP connection required.

.PARAMETER ExtensionPath
    Path to erpl.duckdb_extension. Defaults to build\release\extension\erpl\erpl.duckdb_extension.

.PARAMETER DuckdbVersion
    DuckDB version tag, e.g. "v1.5.1". Falls back to DUCKDB_GIT_VERSION env var, then git submodule.

.PARAMETER CliCacheDir
    Directory to cache downloaded DuckDB CLI binaries. Defaults to $env:TEMP\duckdb-cli-cache.
#>
[CmdletBinding()]
param(
    [string]$ExtensionPath,
    [string]$DuckdbVersion,
    [string]$CliCacheDir = "$env:TEMP\duckdb-cli-cache"
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$ProjDir   = Split-Path -Parent $ScriptDir

# ── 1. Resolve extension path ────────────────────────────────────────────────
if (-not $ExtensionPath) {
    $ExtensionPath = Join-Path $ProjDir "build\release\extension\erpl\erpl.duckdb_extension"
}
if (-not (Test-Path $ExtensionPath)) {
    Write-Error "Extension not found: $ExtensionPath"
    exit 1
}

# ── 2. Detect DuckDB version ─────────────────────────────────────────────────
if (-not $DuckdbVersion) { $DuckdbVersion = $env:DUCKDB_GIT_VERSION }
if (-not $DuckdbVersion) {
    try {
        $DuckdbVersion = (& git -C "$ProjDir\duckdb" describe --tags --exact-match 2>$null).Trim()
    } catch {}
}
if (-not $DuckdbVersion) {
    Write-Error "Cannot determine DuckDB version. Set DUCKDB_GIT_VERSION (e.g. v1.5.1)."
    exit 1
}

# ── 3. Download and cache DuckDB CLI ─────────────────────────────────────────
$CliSlug = "windows-amd64"
$CliDir  = Join-Path $CliCacheDir "duckdb-$DuckdbVersion-$CliSlug"
$CliExe  = Join-Path $CliDir "duckdb.exe"

if ($DuckdbVersion -match '^[0-9a-f]{40}$') {
    # Source commits have no release zip. Use the CLI from this build.
    $CliExe = Join-Path $ProjDir 'build\release\Release\duckdb.exe'
    if (-not (Test-Path $CliExe)) {
        $CliExe = Join-Path $ProjDir 'build\release\duckdb.exe'
    }
    if (-not (Test-Path $CliExe)) {
        throw "Source-commit smoke test needs the locally built DuckDB CLI"
    }
} elseif (-not (Test-Path $CliExe)) {
    New-Item -ItemType Directory -Path $CliDir -Force | Out-Null
    # DuckDB 2.0.1 renamed its CLI assets: duckdb_cli-<slug>.zip up to 1.5.x
    # (and 2.0.0), duckdb-cli-<slug>.zip from 2.0.1. Try both, oldest first.
    $Base   = "https://github.com/duckdb/duckdb/releases/download/$DuckdbVersion"
    $ZipTmp = Join-Path $env:TEMP "duckdb-cli-$([System.Guid]::NewGuid()).zip"
    Write-Host "[smoke-test] Downloading DuckDB $DuckdbVersion CLI for $CliSlug ..."
    try {
        Invoke-WebRequest -Uri "$Base/duckdb_cli-$CliSlug.zip" -OutFile $ZipTmp -UseBasicParsing
    } catch {
        Invoke-WebRequest -Uri "$Base/duckdb-cli-$CliSlug.zip" -OutFile $ZipTmp -UseBasicParsing
    }
    Expand-Archive -Path $ZipTmp -DestinationPath $CliDir -Force
    Remove-Item $ZipTmp
} else {
    Write-Host "[smoke-test] Using cached CLI: $CliExe"
}

# ── 4. Isolated APPDATA (DuckDB uses APPDATA for extension storage on Windows) ─
$SmokeAppData = Join-Path $env:TEMP "erpl-smoke-$([System.Guid]::NewGuid())"
New-Item -ItemType Directory -Path $SmokeAppData -Force | Out-Null

# Forward slashes for the SQL INSTALL statement
$ExtPathFwd = $ExtensionPath -replace '\\', '/'

$Sql = @"
INSTALL '$ExtPathFwd';
LOAD erpl;
SELECT extension_name, loaded FROM duckdb_extensions() WHERE extension_name LIKE 'erpl%' ORDER BY extension_name;
SELECT count(*) AS sap_function_count FROM duckdb_functions() WHERE function_name LIKE 'sap_%';
SELECT function_name FROM duckdb_functions() WHERE function_name IN ('sap_read_table', 'sap_rfc_invoke', 'sap_show_tables') ORDER BY function_name;
"@

Write-Host ""
Write-Host "=== ERPL Smoke Test ==="
Write-Host "Extension: $ExtensionPath"
Write-Host "DuckDB:    $DuckdbVersion ($CliSlug)"
Write-Host ""

# ── 5. Run DuckDB with isolated APPDATA ──────────────────────────────────────
$PrevAppData = $env:APPDATA
$env:APPDATA = $SmokeAppData
$ExitCode = 0
$OutputStr = ""
try {
    $Output = & $CliExe -unsigned -c $Sql 2>&1
    $ExitCode = $LASTEXITCODE
    $OutputStr = ($Output | Out-String)
    Write-Host $OutputStr
} finally {
    $env:APPDATA = $PrevAppData
    Remove-Item $SmokeAppData -Recurse -Force -ErrorAction SilentlyContinue
}

# ── 6. Validate results ───────────────────────────────────────────────────────
if ($ExitCode -ne 0) {
    Write-Error "DuckDB exited with code $ExitCode"
    exit $ExitCode
}
if ($OutputStr -notmatch 'erpl.*true') {
    Write-Error "erpl extension is not showing as loaded in duckdb_extensions()"
    exit 1
}
if ($OutputStr -notmatch 'sap_read_table') {
    Write-Error "sap_read_table not found in duckdb_functions()"
    exit 1
}
if ($OutputStr -notmatch 'sap_rfc_invoke') {
    Write-Error "sap_rfc_invoke not found in duckdb_functions()"
    exit 1
}

# ── 7. Step 5: Double-connection regression test (issue #52) ─────────────────
Write-Host "[smoke-test] Step 5/5: Double-connection load regression test (issue #52)..."
$PyVersion = $DuckdbVersion.TrimStart('v')
$pipInstallOk = $false
try {
    # 2>$null avoids wrapping pip's stderr as ErrorRecord objects (which would
    # trigger $ErrorActionPreference='Stop' before we can check $LASTEXITCODE).
    & pip install --quiet '--only-binary=:all:' "duckdb==$PyVersion" 2>$null | Out-Null
    $pipInstallOk = ($LASTEXITCODE -eq 0)
} catch {
    $pipInstallOk = $false
}
if ($pipInstallOk) {
    $PySmokeAppData = Join-Path $env:TEMP "erpl-smoke-py-$([System.Guid]::NewGuid())"
    New-Item -ItemType Directory -Path $PySmokeAppData -Force | Out-Null
    $env:APPDATA = $PySmokeAppData
    try {
        & python "$ProjDir\trampoline\test\python\test_double_load.py" $ExtensionPath
        if ($LASTEXITCODE -ne 0) {
            Write-Error "Double-connection regression test FAILED (exit code $LASTEXITCODE)"
            exit 1
        }
        & python "$ProjDir\trampoline\test\python\test_two_processes.py" $ExtensionPath
        if ($LASTEXITCODE -ne 0) {
            Write-Error "Two-process regression test FAILED (exit code $LASTEXITCODE)"
            exit 1
        }
    } finally {
        $env:APPDATA = $PrevAppData
        Remove-Item $PySmokeAppData -Recurse -Force -ErrorAction SilentlyContinue
    }
} else {
    Write-Host "[smoke-test] WARNING: duckdb Python wheel not available for $PyVersion - skipping Step 5"
}

Write-Host ""
Write-Host "=== Smoke test PASSED ==="
exit 0
