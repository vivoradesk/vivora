# SPDX-FileCopyrightText: 2026 Andrii Myronov
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Upload a release's crash-report symbols (VIV-155) to Sentry.
#
#   $env:SENTRY_AUTH_TOKEN = "<org token>"     # never commit it
#   pwsh -File scripts/upload-symbols.ps1 -Org vivora -Project vivora-desktop
#
# Uploads everything the packaging scripts left under dist\symbols (the
# Windows exe + PDB; a dSYM or .debug file copied over from the Mac or Linux
# build works the same way).  Needs sentry-cli on PATH:
#   https://docs.sentry.io/cli/installation/
# An org auth token already knows its region (de.sentry.io for an EU org), so
# no URL is needed for sentry.io; a self-hosted Sentry takes -Url.

param(
    [Parameter(Mandatory)] [string]$Org,
    [Parameter(Mandatory)] [string]$Project,
    [string]$SymbolsDir = "dist\symbols",
    [string]$Url = ""
)
$ErrorActionPreference = "Stop"

if (-not (Get-Command sentry-cli -ErrorAction SilentlyContinue)) {
    throw "sentry-cli not found on PATH. See https://docs.sentry.io/cli/installation/"
}
if (-not $env:SENTRY_AUTH_TOKEN) { throw "Set SENTRY_AUTH_TOKEN first." }
if (-not (Test-Path $SymbolsDir)) { throw "$SymbolsDir does not exist; package a release first." }

$cliArgs = @()
if ($Url) { $cliArgs += @("--url", $Url) }
$cliArgs += @("debug-files", "upload", "--org", $Org, "--project", $Project, "--wait", $SymbolsDir)
& sentry-cli @cliArgs
if ($LASTEXITCODE -ne 0) { throw "sentry-cli upload failed" }
