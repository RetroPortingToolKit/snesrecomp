# Shared release primitives. Titles select their payload, defaults and notices.
$platformCore = Join-Path $PSScriptRoot '../../external/shared-cores/recomp-platform-core/windows'
. (Join-Path $platformCore 'RuntimeDllClosure.ps1')
. (Join-Path $platformCore 'Archive.ps1')

function New-RuntimeReleaseArchive {
  param(
    [Parameter(Mandatory = $true)][string]$StageDir,
    [Parameter(Mandatory = $true)][string]$ArchivePath,
    [hashtable]$PlayerSupplied = @{}
  )
  $stage = (Get-Item -LiteralPath $StageDir -ErrorAction Stop).FullName.TrimEnd('\')
  $zip = [IO.Path]::GetFullPath($ArchivePath)
  if ($zip.StartsWith($stage + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw 'The archive must be outside its input stage.'
  }
  foreach ($item in Get-ChildItem -LiteralPath $stage -Recurse -Force) {
    if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
      throw "Release payload cannot contain links: $($item.FullName)"
    }
  }
  New-VerifiedReleaseArchive -Stage $stage -Zip $zip -PlayerSupplied $PlayerSupplied
}
