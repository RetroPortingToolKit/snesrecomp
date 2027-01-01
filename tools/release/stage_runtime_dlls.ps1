param(
  [Parameter(Mandatory = $true)][string]$StageDir,
  [Parameter(Mandatory = $true)][string]$SearchDirsJson,
  [string]$EntryPoint
)
$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot '../../external/shared-cores/recomp-platform-core/windows/stage_runtime_dlls.ps1') @PSBoundParameters
