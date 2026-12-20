param([string]$Port)
$ErrorActionPreference = "Stop"
& (Join-Path $PSScriptRoot "PROJECT.ps1") -Action build -Port $Port
