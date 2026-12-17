# Fetches the 68000 conformance corpus (SingleStepTests/680x0, ~200 MB) into external\680x0 at
# the pinned commit, for peekaboo_cpu_conformance and the cpu_conformance ctest. The corpus is
# not in this repository: it carries no licence.
$ErrorActionPreference = "Stop"
$Pin = "e0d5ece9670205cc84a0101081837deb446f86a3"
$Root = Split-Path -Parent $PSScriptRoot
$Dest = Join-Path $Root "external\680x0"
if (-not (Test-Path (Join-Path $Dest ".git"))) {
    git init -q $Dest
    if ($LASTEXITCODE -ne 0) { throw "git init failed" }
    git -C $Dest remote add origin https://github.com/SingleStepTests/680x0.git
}
git -C $Dest fetch -q --depth 1 origin $Pin
if ($LASTEXITCODE -ne 0) { throw "git fetch failed" }
git -C $Dest -c advice.detachedHead=false checkout -q FETCH_HEAD
if ($LASTEXITCODE -ne 0) { throw "git checkout failed" }
$Count = (Get-ChildItem (Join-Path $Dest "68000\v1") -Filter *.json.gz).Count
Write-Host "68000 corpus at $Dest\68000\v1 ($Count files, $Pin)"
