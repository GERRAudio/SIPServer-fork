<#
.SYNOPSIS
    SIPServer setup: installs or checks the bundled Vosk model, points the VoskASR service at a model, starts it,
    and adds the result to the installation summary.

.DESCRIPTION
    Called by the MSI (deferred, as SYSTEM) when the VoskASR feature is installed, after the VoskASR service has
    been created by nssm. The model is NOT an MSI file: the MSI ships it as a zip in Vosk\model_package, so an
    upgrade never deletes or half-replaces a working model.

    Supported models: only models with a run-time grammar (graph\HCLr.fst + Gr.fst). Production model:
    vosk-model-en-us-0.22-lgraph (its zip ships in VoskModels next to the MSI). Backup model: the bundled
    vosk-model-small-en-us-0.15.

    Bundled backup model (models\vosk-model-small-en-us-0.15), compared file by file with the bundled zip:
      matches           -> left alone
      missing           -> installed from the zip
      incomplete/differs-> replaced from the zip; the previous folder is kept as <name>.previous
      zip missing/bad, no disk space, extraction error -> left as it is, and the summary says how to install by hand
    (Text files that differ only in line endings count as matching.)

    Selected model (-SelectedModel, from the "Vosk model" list on the options page or VOSK_MODEL=<folder name> on the
    msiexec command line; 'keep' or empty = no choice): if models\<name> is not complete yet, it is installed from
    <name>.zip found next to the setup file (the MSI's folder, or its VoskModels subfolder) or in Vosk\model_package.
    On a NEW server (no VoskASR service before this setup) 'keep' means the production model
    vosk-model-en-us-0.22-lgraph; when its zip is not found, the bundled small backup model is used.

    Model used by the service: the selected model when it is complete. Otherwise, if the service previously ran another
    model (e.g. set by Set-VoskModel.ps1 / VOSKModelChangeTOBIGONE.bat) and that model is still complete, it is kept.
    Otherwise the bundled backup model is used. The summary warns when the model has a static graph (graph\HCLG.fst
    only): Vosk ignores the grammar with such a model, which is not supported.
    The service is then started and the script waits until the server listens on its port.

    Appends a "VOSK ASR MODEL AND SERVICE" section to -SummaryPath (UTF-16, written earlier by
    Configure-SIPServerConfig.ps1). Never fails the setup.
#>
param(
    [Parameter(Mandatory = $true)] [string]$AppDir,
    [string]$PrevParamsFile = '',
    [string]$HistoryRoot = 'C:\inetpub\SIPServerConfigBackup',
    [string]$SummaryPath = 'C:\inetpub\SIPServerConfigBackup\InstallSummary.txt',
    [int]$DefaultPort = 2700,
    [string]$ServiceName = 'VoskASR',
    [string]$SelectedModel = '',
    [string]$MsiPath = ''
)

$ErrorActionPreference = 'Stop'
$AppDir = [IO.Path]::GetFullPath($AppDir.TrimEnd('.').TrimEnd('\'))
$voskDir = Join-Path $AppDir 'Vosk'
$modelsDir = Join-Path $voskDir 'models'
$modelName = 'vosk-model-small-en-us-0.15'          # bundled backup model
$productionModel = 'vosk-model-en-us-0.22-lgraph'   # production model (run-time grammar), zip beside the MSI
$bundledModel = Join-Path $modelsDir $modelName
$zipPath = Join-Path $voskDir "model_package\$modelName.zip"
$nssm = Join-Path $AppDir 'nssm.exe'
$voskLog = Join-Path $voskDir 'vosk_server.log'
$downloadUrl = "https://alphacephei.com/vosk/models/$modelName.zip"

$summary = New-Object System.Collections.Generic.List[string]
function S([string]$t) { $summary.Add($t) }
function Write-Log([string]$m) {
    $line = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') [vosk] $m"
    [Console]::Out.WriteLine($line)
    try {
        if (-not (Test-Path $HistoryRoot)) { New-Item -ItemType Directory -Path $HistoryRoot -Force | Out-Null }
        Add-Content -Path (Join-Path $HistoryRoot 'ConfigSetup.log') -Value $line -Encoding UTF8
    } catch { }
}

# A model folder Vosk can load: conf\model.conf, am\final.mdl and a graph (HCLG.fst, or HCLr.fst + Gr.fst).
function Test-ModelComplete([string]$dir) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir -PathType Container)) { return $false }
    $has = { param($r) Test-Path -LiteralPath (Join-Path $dir $r) -PathType Leaf }
    return (& $has 'conf\model.conf') -and (& $has 'am\final.mdl') -and
           ((& $has 'graph\HCLG.fst') -or ((& $has 'graph\HCLr.fst') -and (& $has 'graph\Gr.fst')))
}

# 'dynamic' (HCLr.fst + Gr.fst: runtime grammar honoured), 'static' (HCLG.fst only: Vosk ignores the grammar), or ''
function Get-GraphKind([string]$dir) {
    if (Test-Path -LiteralPath (Join-Path $dir 'graph\HCLr.fst') -PathType Leaf) { return 'dynamic' }
    if (Test-Path -LiteralPath (Join-Path $dir 'graph\HCLG.fst') -PathType Leaf) { return 'static' }
    return ''
}

# Installs models\<name> from <name>.zip (staging folder, completeness check, previous folder kept as .previous).
# Returns $null on success, else the reason.
function Install-ModelFromZip([string]$name, [string]$zipFile) {
    $target = Join-Path $modelsDir $name
    $staging = Join-Path $modelsDir '.setup-staging'
    $z = $null
    try {
        try { $z = [IO.Compression.ZipFile]::OpenRead($zipFile) } catch { return "the zip is unreadable ($($_.Exception.Message))" }
        if (-not ($z.Entries | Where-Object { $_.FullName -eq "$name/am/final.mdl" })) { return "the zip does not contain $name/am/final.mdl" }
        $need = ($z.Entries | Measure-Object Length -Sum).Sum
        $z.Dispose(); $z = $null
        $free = (New-Object IO.DriveInfo([IO.Path]::GetPathRoot($voskDir))).AvailableFreeSpace
        if ($free -lt $need * 1.2) { return "not enough disk space ($([math]::Round($free/1MB)) MB free, $([math]::Round($need/1MB)) MB needed)" }
        if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Recurse -Force }
        New-Item -ItemType Directory -Path $staging -Force | Out-Null
        [IO.Compression.ZipFile]::ExtractToDirectory($zipFile, $staging)
        $extracted = Join-Path $staging $name
        if (-not (Test-ModelComplete $extracted)) { return "the extracted model is incomplete" }
        if (Test-Path -LiteralPath $target) {
            $previous = "$target.previous"
            if (Test-Path -LiteralPath $previous) { Remove-Item -LiteralPath $previous -Recurse -Force }
            Move-Item -LiteralPath $target -Destination $previous
        }
        Move-Item -LiteralPath $extracted -Destination $target
        return $null
    } catch {
        return $_.Exception.Message
    } finally {
        if ($z) { $z.Dispose() }
        if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Recurse -Force -ErrorAction SilentlyContinue }
    }
}

function Get-StreamHash([IO.Stream]$s) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($s)) } finally { $sha.Dispose() }
}

# Compare a model folder with the zip. Returns 'missing', 'matches', or 'differs: <reason>'.
function Compare-ModelWithZip([string]$dir, $zip, [string]$prefix) {
    if (-not (Test-Path -LiteralPath $dir -PathType Container)) { return 'missing' }
    $bad = New-Object System.Collections.Generic.List[string]
    foreach ($e in $zip.Entries) {
        if (-not $e.FullName.StartsWith($prefix) -or $e.FullName.EndsWith('/')) { continue }
        $rel = $e.FullName.Substring($prefix.Length).Replace('/', '\')
        $f = Join-Path $dir $rel
        if (-not (Test-Path -LiteralPath $f -PathType Leaf)) { $bad.Add("$rel missing"); continue }
        $len = (Get-Item -LiteralPath $f).Length
        if ($len -eq $e.Length) {
            $zs = $e.Open(); try { $zh = Get-StreamHash $zs } finally { $zs.Dispose() }
            $fs = [IO.File]::OpenRead($f); try { $fh = Get-StreamHash $fs } finally { $fs.Dispose() }
            if ($zh -eq $fh) { continue }
        }
        if ($e.Length -lt 65536 -and $len -lt 65536) {
            # small text files: ignore CR/LF differences
            $zs = New-Object IO.StreamReader($e.Open()); try { $zt = $zs.ReadToEnd() } finally { $zs.Dispose() }
            $ft = [IO.File]::ReadAllText($f)
            if ($zt.Replace("`r", '') -eq $ft.Replace("`r", '')) { continue }
        }
        $bad.Add("$rel differs")
    }
    if ($bad.Count -eq 0) { return 'matches' }
    return "differs: $(($bad | Select-Object -First 4) -join ', ')$(if ($bad.Count -gt 4) { " (+$($bad.Count - 4) more)" })"
}

function Add-ManualSteps {
    S "  ACTION REQUIRED - install the model by hand:"
    S "    1. Get $modelName.zip (from another SIPServer installation, or $downloadUrl)."
    S "    2. Extract it so that $bundledModel\am\final.mdl exists."
    S "    3. Start the VoskASR service (services.msc, or: sc start VoskASR)."
}

try {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    Write-Log "Start: app='$AppDir'"
    S ""
    S "VOSK ASR MODEL AND SERVICE"

    # --- 1. Bundled model: check, install or replace ----------------------------------------------------------
    $bundledOk = $false
    $zip = $null
    try {
        if (-not (Test-Path -LiteralPath $zipPath)) { throw "the bundled model package $zipPath is missing" }
        try { $zip = [IO.Compression.ZipFile]::OpenRead($zipPath) } catch { throw "the bundled model package is unreadable ($($_.Exception.Message))" }
        $prefix = "$modelName/"
        if (-not ($zip.Entries | Where-Object { $_.FullName -eq "${prefix}am/final.mdl" })) { throw "the bundled model package does not contain $modelName/am/final.mdl" }

        $state = Compare-ModelWithZip $bundledModel $zip $prefix
        Write-Log "bundled model state: $state"
        if ($state -eq 'matches') {
            S "  Bundled model ${modelName}: already installed and up to date - left unchanged."
            $bundledOk = $true
        } else {
            $need = ($zip.Entries | Measure-Object Length -Sum).Sum
            $free = (New-Object IO.DriveInfo([IO.Path]::GetPathRoot($voskDir))).AvailableFreeSpace
            if ($free -lt $need * 1.2) { throw "not enough disk space ($([math]::Round($free/1MB)) MB free, $([math]::Round($need/1MB)) MB needed)" }

            $staging = Join-Path $modelsDir ".setup-staging"
            if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Recurse -Force }
            New-Item -ItemType Directory -Path $staging -Force | Out-Null
            $zip.Dispose(); $zip = $null
            [IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $staging)
            $extracted = Join-Path $staging $modelName
            if (-not (Test-ModelComplete $extracted)) { throw "the extracted model is incomplete" }

            $previous = "$bundledModel.previous"
            if ($state -ne 'missing') {
                if (Test-Path -LiteralPath $previous) { Remove-Item -LiteralPath $previous -Recurse -Force }
                Move-Item -LiteralPath $bundledModel -Destination $previous
            }
            Move-Item -LiteralPath $extracted -Destination $bundledModel
            Remove-Item -LiteralPath $staging -Recurse -Force -ErrorAction SilentlyContinue

            if ($state -eq 'missing') {
                S "  Bundled model ${modelName}: was not installed - INSTALLED from the setup package."
            } else {
                S "  Bundled model ${modelName}: was out of date or incomplete ($($state.Substring(9))) - REPLACED from the setup package."
                S "    The previous folder was kept as $previous (delete it once ASR is confirmed working)."
            }
            $bundledOk = Test-ModelComplete $bundledModel
        }
    } catch {
        Write-Log "ERROR bundled model: $($_.Exception.Message)"
        $bundledOk = Test-ModelComplete $bundledModel
        S "  Bundled model ${modelName}: COULD NOT BE INSTALLED - $($_.Exception.Message)."
        if ($bundledOk) { S "    The model already on this server looks complete and was left in place." }
        else { Add-ManualSteps }
    } finally {
        if ($zip) { $zip.Dispose() }
        $stg = Join-Path $modelsDir ".setup-staging"
        if (Test-Path -LiteralPath $stg) { Remove-Item -LiteralPath $stg -Recurse -Force -ErrorAction SilentlyContinue }
    }

    # --- 1b. Model selected on the options page / VOSK_MODEL --------------------------------------------------
    $selectedReady = $null
    $sel = $SelectedModel.Trim()
    # New server (setup found no VoskASR service): 'keep' / no choice means the production model
    $newServer = -not ($PrevParamsFile -and (Test-Path -LiteralPath $PrevParamsFile) -and
                       ((Get-Content -LiteralPath $PrevParamsFile -Raw) -match 'AppParameters'))
    $defaultSel = $false
    if ($newServer -and (-not $sel -or $sel -eq 'keep')) { $sel = $productionModel; $defaultSel = $true }
    Write-Log "model choice: selected='$SelectedModel' new_server=$newServer -> '$sel'"
    if ($sel -and $sel -ne 'keep') {
        if ($sel -notmatch '^[A-Za-z0-9._-]+$') {
            S "  Selected model '$sel': not a valid model folder name - ignored."
        } else {
            $selDir = Join-Path $modelsDir $sel
            if (Test-ModelComplete $selDir) {
                S "  Selected model ${sel}: already installed."
                $selectedReady = $selDir
            } else {
                $setupDir = if ($MsiPath) { Split-Path -Parent $MsiPath } else { '' }
                $candidates = @()
                if ($setupDir) { $candidates += (Join-Path $setupDir "$sel.zip"), (Join-Path $setupDir "VoskModels\$sel.zip") }
                $candidates += (Join-Path $voskDir "model_package\$sel.zip")
                $zipFound = $candidates | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
                Write-Log "selected model '$sel': zip candidates $($candidates -join '; ') -> '$zipFound'"
                if (-not $zipFound -and $defaultSel) {
                    S "  Production model ${sel}: its zip was not found next to the setup file (or in its VoskModels folder),"
                    S "    so the bundled small backup model is used. To switch later: copy $sel.zip next to the MSI and run setup"
                    S "    again, or run $AppDir\Set-VoskModel.ps1 -Model $sel -Zip <path to $sel.zip>."
                } elseif (-not $zipFound) {
                    S "  Selected model ${sel}: NOT INSTALLED - $sel.zip was not found next to the setup file (or in its VoskModels folder)."
                    S "    Copy $sel.zip next to the MSI (or into VoskModels beside it) and run setup again, or extract it by hand"
                    S "    to $selDir and run $AppDir\Set-VoskModel.ps1 -Model $sel."
                } else {
                    $err = Install-ModelFromZip $sel $zipFound
                    if ($err) {
                        S "  Selected model ${sel}: COULD NOT BE INSTALLED from $zipFound - $err."
                    } else {
                        S "  Selected model ${sel}: INSTALLED from $zipFound."
                        $selectedReady = $selDir
                    }
                }
            }
        }
    }

    # --- 2. Which model the service runs -------------------------------------------------------------------
    $port = $DefaultPort
    $prevModel = ''
    # vosk_server.exe <model> <port> [idle_timeout_sec] [max_session_sec] [bind_address]. It listens on 127.0.0.1
    # unless a bind address is given; 0.0.0.0 keeps it reachable by the dashboard's port check (as the older
    # vosk_server.exe, which always listened on all interfaces).
    $extraArgs = '60 0 0.0.0.0'
    if ($PrevParamsFile -and (Test-Path -LiteralPath $PrevParamsFile)) {
        # "$(...)": an empty file (new server: no VoskASR service yet) reads as $null and Match threw (2026-12-23 fix;
        # the error skipped the model setup, so a new server ran the small backup model instead of the production one).
        # A [string] cast is not enough in PowerShell 5.1: it still passes $null.
        $m = [regex]::Match("$(Get-Content -LiteralPath $PrevParamsFile -Raw)", 'AppParameters\s+REG_\w+\s+(.+?)\s+(\d+)((?:[ \t]+\S+)*)[ \t\r]*$', 'Multiline')
        if ($m.Success) {
            $prevModel = $m.Groups[1].Value.Trim('"'); $port = [int]$m.Groups[2].Value
            if ($m.Groups[3].Value.Trim()) { $extraArgs = $m.Groups[3].Value.Trim() }   # the site's own options are kept
        }
        Remove-Item -LiteralPath $PrevParamsFile -Force -ErrorAction SilentlyContinue
    }
    Write-Log "previous service model='$prevModel' port=$port options='$extraArgs'"

    # 2026-12-24: the production model, installed or from its zip beside the MSI; '' when neither is available.
    # Used when a previous install left the service on a missing / incomplete model, or on the small backup model
    # (1.22-1.23 new servers ran it by mistake, 18-23 Dec).
    function Resolve-ProductionModel {
        $d = Join-Path $modelsDir $productionModel
        if (Test-ModelComplete $d) { return $d }
        $setupDir = if ($MsiPath) { Split-Path -Parent $MsiPath } else { '' }
        $c = @()
        if ($setupDir) { $c += (Join-Path $setupDir "$productionModel.zip"), (Join-Path $setupDir "VoskModels\$productionModel.zip") }
        $c += (Join-Path $voskDir "model_package\$productionModel.zip")
        $z = $c | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
        if (-not $z) { return '' }
        $e = Install-ModelFromZip $productionModel $z
        if ($e) { Write-Log "production model from $z failed: $e"; return '' }
        if (Test-ModelComplete $d) { return $d }
        return ''
    }

    $useModel = $bundledModel
    if ($selectedReady) {
        $useModel = $selectedReady
        if ($defaultSel) { S "  Service model: $useModel (production model, new server)." }
        else { S "  Service model: $useModel (selected during setup)." }
    } elseif ($prevModel -and ([IO.Path]::GetFullPath($prevModel).TrimEnd('\') -ne $bundledModel)) {
        if (Test-ModelComplete $prevModel) {
            $useModel = [IO.Path]::GetFullPath($prevModel).TrimEnd('\')
            S "  Service model: kept the site's choice $useModel (it is complete)."
        } else {
            $prod = Resolve-ProductionModel
            if ($prod) {
                $useModel = $prod
                S "  Service model: the previous model $prevModel is missing or incomplete - switched to the production model $useModel."
            } else {
                S "  Service model: the previous model $prevModel is missing or incomplete - switched to the bundled $modelName."
            }
        }
    } else {
        $prod = Resolve-ProductionModel
        if ($prod) {
            $useModel = $prod
            S "  Service model: $useModel (production model; the service was on the small backup model or had none)."
            S "    To go back to the backup model: $AppDir\Set-VoskModel.ps1 -Model $modelName"
        } else {
            S "  Service model: $modelName (bundled backup model)."
        }
    }
    switch (Get-GraphKind $useModel) {
        'static' {
            S "  WARNING: $(Split-Path -Leaf $useModel) has a static graph (graph\HCLG.fst): Vosk IGNORES the voice-command grammar"
            S "    with it, so any English word can be returned. Not supported: use $productionModel."
        }
        'dynamic' { S "  Grammar: honoured by this model (dynamic graph)." }
    }
    & $nssm set $ServiceName AppParameters "$useModel $port $extraArgs" | Out-Null
    Write-Log "nssm AppParameters='$useModel $port $extraArgs' (exit $LASTEXITCODE)"

    # 2026-12-23: the service log is set here. The SetLogVoskService cmd chain lost its quoting (cmd /c strips the first
    # and last quote), so since 18 Dec the service had no log. Rotate at 5 MB while running; nssm never deletes rotated
    # files (.10 had 665 of them, 1.4 GB): keep the newest 20.
    $voskLog = Join-Path $voskDir 'vosk_server.log'
    foreach ($kv in @(@('AppStdout', $voskLog), @('AppStderr', $voskLog), @('AppRotateFiles', '1'),
                      @('AppRotateOnline', '1'), @('AppRotateBytes', '5242880'))) {
        & $nssm set $ServiceName $kv[0] $kv[1] | Out-Null
        if ($LASTEXITCODE -ne 0) { Write-Log "nssm set $($kv[0]) failed (exit $LASTEXITCODE)" }
    }
    $old = @(Get-ChildItem -LiteralPath $voskDir -Filter 'vosk_server-*.log' -File -ErrorAction SilentlyContinue |
             Sort-Object LastWriteTime -Descending | Select-Object -Skip 20)
    if ($old.Count) { $old | Remove-Item -Force -ErrorAction SilentlyContinue; Write-Log "removed $($old.Count) old rotated vosk_server logs" }

    # --- 3. Start the service and check it listens -------------------------------------------------------------
    if (-not (Test-ModelComplete $useModel)) {
        S "  VoskASR service: NOT started - no complete model. ASR will not work until the model is installed (see above)."
    } else {
        $logStart = if (Test-Path -LiteralPath $voskLog) { (Get-Item -LiteralPath $voskLog).Length } else { 0 }
        & sc.exe start $ServiceName | Out-Null
        $timeout = if ($useModel -eq $bundledModel) { 60 } else { 300 }   # the large model takes minutes to load
        $deadline = (Get-Date).AddSeconds($timeout)
        $listening = $false
        while ((Get-Date) -lt $deadline) {
            if (Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue) { $listening = $true; break }
            Start-Sleep -Seconds 2
        }
        $svc = Get-Service $ServiceName -ErrorAction SilentlyContinue
        $newLog = ''
        try {
            if (Test-Path -LiteralPath $voskLog) {
                $fs = [IO.File]::Open($voskLog, 'Open', 'Read', 'ReadWrite')
                try { if ($fs.Length -ge $logStart) { [void]$fs.Seek($logStart, 'Begin') }; $newLog = (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Dispose() }
            }
        } catch { }
        if ($listening) {
            S "  VoskASR service: RUNNING - model loaded, listening on port $port."
        } elseif ($newLog -match 'Failed to load model|does not contain model files') {
            S "  VoskASR service: FAILED - the engine could not load $useModel. ASR will not work."
            S "    See $voskLog. Reinstall the model (re-run setup, or install it by hand)."
        } else {
            S "  VoskASR service: $(if ($svc) { $svc.Status } else { 'not found' }) - not yet listening on port $port after $timeout s."
            S "    The model may still be loading. Check later: services.msc, and $voskLog."
        }
        $errs = @($newLog -split "`r?`n" | Where-Object { $_ -match 'ERROR|Failed' } | Select-Object -Last 3)
        foreach ($l in $errs) { S "    log: $($l.Trim())" }
        Write-Log "service status=$($svc.Status) listening=$listening"
    }
}
catch {
    S "  ERROR: $($_.Exception.Message)"
    Add-ManualSteps
    Write-Log "ERROR: $($_.Exception.Message)"
}
finally {
    try {
        New-Item -ItemType Directory -Path (Split-Path $SummaryPath -Parent) -Force | Out-Null
        Add-Content -Path $SummaryPath -Value ($summary -join "`r`n") -Encoding Unicode
        foreach ($l in $summary) { Write-Log "  | $l" }
    } catch { }
}
exit 0
