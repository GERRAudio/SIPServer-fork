<#
.SYNOPSIS
    SIPServer setup, last step: makes sure the SIPServer service exists, starts it, checks that it keeps running,
    and adds the result to the installation summary.

.DESCRIPTION
    Called by the MSI (deferred, as SYSTEM) at the end of the install, after the SIPServer service was created by
    nssm (InstallService) and, when installed, after the VoskASR service was started (Setup-VoskModel.ps1).

    On an upgrade the previous version's uninstall deletes the SIPServer service. While any program still holds
    a handle to it (services.msc, the dashboard, a monitoring tool) Windows only MARKS it for deletion, and the
    nssm install that follows fails ("marked for deletion"), leaving no service at all. This script waits for
    such a service to disappear and creates it again, with the same settings as the MSI.

    nssm reports the service as running as soon as SIPServer.exe is launched, so the status is checked again
    after a short wait: if SIPServer.exe exits, nssm pauses or stops the service.

    Appends a "SIPSERVER SERVICE" section to -SummaryPath (UTF-16, written earlier by
    Configure-SIPServerConfig.ps1). Never fails the setup.
#>
param(
    [Parameter(Mandatory = $true)] [string]$AppDir,
    [string]$HistoryRoot = 'C:\inetpub\SIPServerConfigBackup',
    [string]$SummaryPath = 'C:\inetpub\SIPServerConfigBackup\InstallSummary.txt',
    [string]$ServiceName = 'SIPServer'
)

$ErrorActionPreference = 'Stop'
$AppDir = [IO.Path]::GetFullPath($AppDir.TrimEnd('.').TrimEnd('\'))
$nssm = Join-Path $AppDir 'nssm.exe'
$exe = Join-Path $AppDir 'SIPServer.exe'
$svcKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName"

$summary = New-Object System.Collections.Generic.List[string]
function S([string]$t) { $summary.Add($t) }
function Write-Log([string]$m) {
    $line = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') [sipserver] $m"
    [Console]::Out.WriteLine($line)
    try {
        if (-not (Test-Path $HistoryRoot)) { New-Item -ItemType Directory -Path $HistoryRoot -Force | Out-Null }
        Add-Content -Path (Join-Path $HistoryRoot 'ConfigSetup.log') -Value $line -Encoding UTF8
    } catch { }
}

function Test-MarkedForDeletion {
    try { return ((Get-ItemProperty -Path $svcKey -Name DeleteFlag -ErrorAction Stop).DeleteFlag -eq 1) } catch { return $false }
}

function Get-Svc { Get-Service -Name $ServiceName -ErrorAction SilentlyContinue }

try {
    Write-Log "Start: app='$AppDir'"
    S ""
    S "SIPSERVER SERVICE"

    # --- 1. Service present (and not just marked for deletion)? ---------------------------------------------------
    if (Test-MarkedForDeletion) {
        Write-Log "service is marked for deletion - waiting for it to go"
        $deadline = (Get-Date).AddSeconds(60)
        while ((Get-Date) -lt $deadline -and (Get-Svc)) { Start-Sleep -Seconds 2 }
    }
    if (-not (Get-Svc)) {
        Write-Log "service missing - creating it"
        & $nssm install $ServiceName $exe | Out-Null
        Write-Log "nssm install (exit $LASTEXITCODE)"
        & $nssm set $ServiceName Start SERVICE_DELAYED_AUTO_START | Out-Null
        & sc.exe failure $ServiceName reset= 259100 actions= restart/10000 | Out-Null
        if (Get-Svc) {
            S "  The service had been removed by the previous version's uninstall - created again."
        }
    }

    $svc = Get-Svc
    if (-not $svc -or (Test-MarkedForDeletion)) {
        S "  SIPServer service: NOT STARTED - the old service is still marked for deletion (another program,"
        S "  e.g. services.msc or a monitoring tool, holds it open). Close it, or restart the server, then run:"
        S "    `"$nssm`" install $ServiceName `"$exe`"   and   sc start $ServiceName"
        Write-Log "service unavailable (marked for deletion)"
    } else {
        # --- 2. Start it and check that it keeps running ---------------------------------------------------------
        if ($svc.Status -ne 'Running') {
            & sc.exe start $ServiceName | Out-Null
            Write-Log "sc start (exit $LASTEXITCODE)"
        } else {
            Write-Log "already running"
        }
        $deadline = (Get-Date).AddSeconds(30)
        while ((Get-Date) -lt $deadline) {
            $svc = Get-Svc
            if ($svc -and $svc.Status -eq 'Running') { break }
            Start-Sleep -Seconds 1
        }
        # nssm shows Running as soon as SIPServer.exe is launched: confirm it is still up a little later
        if ($svc -and $svc.Status -eq 'Running') {
            Start-Sleep -Seconds 15
            $svc = Get-Svc
        }
        $proc = Get-Process -Name 'SIPServer' -ErrorAction SilentlyContinue
        if ($svc -and $svc.Status -eq 'Running' -and $proc) {
            S "  SIPServer service: RUNNING."
        } else {
            S "  SIPServer service: FAILED TO START (status: $(if ($svc) { $svc.Status } else { 'not found' }))."
            S "    Check $(Join-Path $AppDir 'log\freeswitch.log') and the Windows System event log, then: sc start $ServiceName"
        }
        Write-Log "status=$(if ($svc) { $svc.Status } else { 'none' }) process=$([bool]$proc)"
    }
}
catch {
    S "  ERROR: $($_.Exception.Message)"
    S "  Start the service by hand: sc start $ServiceName"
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
