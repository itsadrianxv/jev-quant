#requires -Version 7
<#
.SYNOPSIS
    Post-merge closeout for the Windows worktree and WSL verification workflow.

.DESCRIPTION
    Runs after the user approves a merge and the agent has fast-forwarded
    master and pushed it to origin. Verifies master with cold Debug and Release
    builds in WSL, fast-forwards the WSL main repo, then cleans up the task
    worktree, branches, and verification build directory.

.PARAMETER Task
    The task/branch name that was just merged into master.
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$Task,
    [string]$WslDistro = 'Ubuntu',
    [string]$WslBuildSubdir = 'build/jev-quant/master',
    [string]$WslMainRepo = $env:JEV_WSL_MAIN_REPO
)

$ErrorActionPreference = 'Stop'
$env:WSL_UTF8 = '1'

$CloneRoot = Split-Path -Parent $PSScriptRoot
$WslHome = (wsl.exe -d $WslDistro --exec bash -lc 'printf %s "$HOME"').Trim()
if (-not $WslHome) { throw 'Unable to resolve WSL HOME directory.' }
$WslBuildPath = "$WslHome/$WslBuildSubdir"
$WslBuildDir = "\\wsl.localhost\$WslDistro$($WslBuildPath -replace '/', '\')"
$CloneRootWsl = (wsl.exe -d $WslDistro --exec wslpath -a $CloneRoot).Trim()

function Assert-LastExit([string]$What) {
    if ($LASTEXITCODE -ne 0) {
        throw "$What failed with exit code $LASTEXITCODE."
    }
}

New-Item -ItemType Directory -Force -Path $WslBuildDir | Out-Null
robocopy $CloneRoot $WslBuildDir /MIR /XD .git .worktrees build tmp /XF .git /NFL /NDL /NJH /NJS /NP
if ($LASTEXITCODE -ge 8) { throw "robocopy failed with exit code $LASTEXITCODE." }

wsl.exe -d $WslDistro --exec bash -lc "rm -rf -- '$WslBuildPath/build'"
Assert-LastExit 'WSL build directory wipe'

wsl.exe -d $WslDistro --cd $WslBuildPath --exec bash -lc 'cmake --preset ci-gcc-debug && cmake --build --preset ci-gcc-debug --parallel 3 && ctest --preset test-ci-gcc-debug && cmake --preset ci-gcc-release && cmake --build --preset ci-gcc-release --parallel 2 && ctest --preset test-ci-gcc-release'
Assert-LastExit 'WSL build/test'

if ($WslMainRepo) {
    wsl.exe -d $WslDistro --cd $WslMainRepo --exec bash -lc "git fetch '$CloneRootWsl' master && git merge --ff-only FETCH_HEAD"
    Assert-LastExit 'WSL main repo fast-forward'
}

$worktreePath = Join-Path $CloneRoot ".worktrees\$Task"
if (Test-Path -LiteralPath $worktreePath) {
    git -C $CloneRoot worktree remove ".worktrees/$Task" --force
    Assert-LastExit 'git worktree remove'
}
git -C $CloneRoot branch -d $Task
Assert-LastExit 'git branch -d'
git -C $CloneRoot push origin --delete $Task
Assert-LastExit 'git push origin --delete'
wsl.exe -d $WslDistro --exec bash -lc "rm -rf -- '$WslBuildPath'"
Assert-LastExit 'WSL verification build cleanup'

Write-Host "Merge closeout for '$Task' complete."
