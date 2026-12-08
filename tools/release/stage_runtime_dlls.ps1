param(
  [Parameter(Mandatory = $true)][string]$StageDir,
  [Parameter(Mandatory = $true)][string]$SearchDirsJson,
  [string]$EntryPoint
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'RuntimeDllClosure.ps1')
# Windows PowerShell 5 wraps the JSON array in another array with @(...).
$searchDirs = ConvertFrom-Json -InputObject $SearchDirsJson
Copy-RuntimeDllClosure -StageDir $StageDir -SearchDirs $searchDirs -EntryPoint $EntryPoint | Out-Host
if ($EntryPoint) {
  $pe = Get-PeInfo -Path $EntryPoint
  if (-not $pe) { throw "Runtime entry point is not a PE image: $EntryPoint" }
  Assert-RuntimeDllClosure -StageDir $StageDir -EntryPoint $EntryPoint -ExpectedMachine $pe.Machine | Out-Null
} else {
  Assert-RuntimeDllClosure -StageDir $StageDir | Out-Null
}
