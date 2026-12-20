param([string]$Port)
$ErrorActionPreference = "Stop"
& (Join-Path $PSScriptRoot "PROJECT.ps1") -Action flash -Port $Port
