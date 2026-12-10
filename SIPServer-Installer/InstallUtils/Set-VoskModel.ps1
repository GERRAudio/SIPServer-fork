<#
.SYNOPSIS
    Lists the installed Vosk models, or switches the VoskASR service to another model (run as Administrator).

.DESCRIPTION
    Replaces VOSKModelChangeTOBIGONE.bat / VOSKModelChangeTOsmall.bat (which now call this script).
      -List                show every folder in Vosk\models: complete or not, grammar support, and which one the service runs
      -Model <name|path>   switch the service to that model folder (a name is looked up in Vosk\models)
      -Zip <file.zip>      install the model from this zip first (extracted to Vosk\models\<name>, previous copy kept
                           as <name>.previous)
    The service's port and other options (idle timeout, bind address) are kept. The service is restarted and the script
    waits until the server listens (the large models take one to five minutes to load).
    Supported models: vosk-model-en-us-0.22-lgraph (production) and vosk-model-small-en-us-0.15 (bundled backup). Both
    have a run-time grammar (graph\HCLr.fst + Gr.fst). A model with only graph\HCLG.fst IGNORES the voice-command grammar
    and is not supported - the script asks before switching to one.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File C:\inetpub\SIPServer\Set-VoskModel.ps1 -List
    powershell -ExecutionPolicy Bypass -File C:\inetpub\SIPServer\Set-VoskModel.ps1 -Model vosk-model-en-us-0.22-lgraph -Zip D:\vosk-model-en-us-0.22-lgraph.zip
    powershell -ExecutionPolicy Bypass -File C:\inetpub\SIPServer\Set-VoskModel.ps1 -Model vosk-model-small-en-us-0.15
#>
param(
    [string]$Model = '',
    [string]$Zip = '',
    [switch]$List,
    [switch]$Force,
    [string]$AppDir = $PSScriptRoot,
    [string]$ServiceName = 'VoskASR'
)

$ErrorActionPreference = 'Stop'
$voskDir = Join-Path $AppDir 'Vosk'
$modelsDir = Join-Path $voskDir 'models'
$nssm = Join-Path $AppDir 'nssm.exe'

function Test-ModelComplete([string]$dir) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir -PathType Container)) { return $false }
    $has = { param($r) Test-Path -LiteralPath (Join-Path $dir $r) -PathType Leaf }
    return (& $has 'conf\model.conf') -and (& $has 'am\final.mdl') -and
           ((& $has 'graph\HCLG.fst') -or ((& $has 'graph\HCLr.fst') -and (& $has 'graph\Gr.fst')))
}
function Get-GraphKind([string]$dir) {
    if (Test-Path -LiteralPath (Join-Path $dir 'graph\HCLr.fst') -PathType Leaf) { return 'dynamic' }
    if (Test-Path -LiteralPath (Join-Path $dir 'graph\HCLG.fst') -PathType Leaf) { return 'static' }
    return ''
}
function Get-ServiceArgs {
    $p = (& $nssm get $ServiceName AppParameters 2>$null | Out-String).Replace("`0", '').Trim()
    $m = [regex]::Match($p, '^"?(.+?)"?\s+(\d+)((?:\s+\S+)*)\s*$')
    if ($m.Success) { return @{ Model = $m.Groups[1].Value; Port = [int]$m.Groups[2].Value; Extra = $m.Groups[3].Value.Trim() } }
    return @{ Model = ''; Port = 2700; Extra = '60 0 0.0.0.0' }
}

if (-not (Test-Path -LiteralPath $nssm)) { throw "nssm.exe not found in $AppDir (run this script from the SIPServer folder)" }
$current = Get-ServiceArgs

if ($List -or -not $Model) {
    Write-Host "Vosk models in ${modelsDir}:"
    foreach ($d in Get-ChildItem -LiteralPath $modelsDir -Directory -ErrorAction SilentlyContinue | Sort-Object Name) {
        if ($d.Name -like '.*') { continue }
        $complete = Test-ModelComplete $d.FullName
        $kind = Get-GraphKind $d.FullName
        $grammar = switch ($kind) { 'dynamic' { 'grammar honoured' } 'static' { 'IGNORES the grammar' } default { 'no graph' } }
        $active = if ($current.Model -and ([IO.Path]::GetFullPath($current.Model).TrimEnd('\') -eq $d.FullName)) { '  <== service model' } else { '' }
        Write-Host ("  {0,-34} {1,-11} {2}{3}" -f $d.Name, $(if ($complete) { 'complete' } else { 'INCOMPLETE' }), $grammar, $active)
    }
    Write-Host "Service: $ServiceName, port $($current.Port), options '$($current.Extra)'"
    if (-not $Model) { exit 0 }
}

$name = if ([IO.Path]::IsPathRooted($Model)) { Split-Path -Leaf $Model } else { $Model }
$target = if ([IO.Path]::IsPathRooted($Model)) { [IO.Path]::GetFullPath($Model).TrimEnd('\') } else { Join-Path $modelsDir $Model }

if ($Zip) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $z = [IO.Compression.ZipFile]::OpenRead($Zip)
    try {
        if (-not ($z.Entries | Where-Object { $_.FullName -eq "$name/am/final.mdl" })) { throw "$Zip does not contain $name/am/final.mdl" }
        $need = ($z.Entries | Measure-Object Length -Sum).Sum
    } finally { $z.Dispose() }
    $free = (New-Object IO.DriveInfo([IO.Path]::GetPathRoot($modelsDir))).AvailableFreeSpace
    if ($free -lt $need * 1.2) { throw "not enough disk space: $([math]::Round($free/1MB)) MB free, $([math]::Round($need/1MB)) MB needed" }
    $staging = Join-Path $modelsDir '.setvosk-staging'
    if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Recurse -Force }
    New-Item -ItemType Directory -Path $staging -Force | Out-Null
    try {
        Write-Host "Extracting $Zip ..."
        [IO.Compression.ZipFile]::ExtractToDirectory($Zip, $staging)
        if (-not (Test-ModelComplete (Join-Path $staging $name))) { throw "the extracted model is incomplete" }
        if (Test-Path -LiteralPath $target) {
            if (Test-Path -LiteralPath "$target.previous") { Remove-Item -LiteralPath "$target.previous" -Recurse -Force }
            Move-Item -LiteralPath $target -Destination "$target.previous"
            Write-Host "Previous copy kept as $target.previous"
        }
        Move-Item -LiteralPath (Join-Path $staging $name) -Destination $target
    } finally {
        Remove-Item -LiteralPath $staging -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if (-not (Test-ModelComplete $target)) {
    throw "$target is missing or incomplete (needs conf\model.conf, am\final.mdl and graph\HCLG.fst or HCLr.fst + Gr.fst). Use -Zip <file> to install it."
}
if ((Get-GraphKind $target) -eq 'static' -and -not $Force) {
    Write-Warning "$name has a static graph (HCLG.fst): Vosk IGNORES the voice-command grammar with it, so any English word can be returned."
    $a = Read-Host "Switch anyway? (y/N)"
    if ($a -notmatch '^[yY]') { Write-Host "Not changed."; exit 1 }
}

$newArgs = "$target $($current.Port) $($current.Extra)".Trim()
Write-Host "Stopping $ServiceName ..."
& sc.exe stop $ServiceName | Out-Null
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Service $ServiceName).Status -ne 'Stopped' -and (Get-Date) -lt $deadline) { Start-Sleep -Seconds 1 }
& $nssm set $ServiceName AppParameters $newArgs | Out-Null
Write-Host "AppParameters = $newArgs"
& sc.exe start $ServiceName | Out-Null
Write-Host "Waiting for the model to load (up to 5 minutes) ..."
$deadline = (Get-Date).AddSeconds(300)
while ((Get-Date) -lt $deadline) {
    if (Get-NetTCPConnection -LocalPort $current.Port -State Listen -ErrorAction SilentlyContinue) {
        Write-Host "OK: $ServiceName is listening on port $($current.Port) with $name."
        exit 0
    }
    Start-Sleep -Seconds 2
}
Write-Warning "$ServiceName is not listening on port $($current.Port) yet - check $voskDir\vosk_server.log."
exit 2
