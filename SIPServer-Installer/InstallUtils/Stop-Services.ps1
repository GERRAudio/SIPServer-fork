<#
.SYNOPSIS
    SIPServer setup (2026-12-24): stops services and WAITS until they are stopped, then ends leftover processes,
    so setup never replaces files that are still in use. "sc stop" alone returns at once.
.EXAMPLE
    Stop-Services.ps1 -Services SIPServer,'SIP Server' -Processes SIPServer,gst-ptp-helper -TimeoutSec 60
#>
param(
    [string[]]$Services = @(),
    [string[]]$Processes = @(),
    [int]$TimeoutSec = 60
)
# powershell -File passes "a,b" as one string: split on commas
$Services = @($Services | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim().Trim('"') } | Where-Object { $_ })
$Processes = @($Processes | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim().Trim('"') } | Where-Object { $_ })
foreach ($n in $Services) {
    $s = Get-Service -Name $n -ErrorAction SilentlyContinue
    if ($s -and $s.Status -ne 'Stopped') {
        Stop-Service -Name $n -Force -ErrorAction SilentlyContinue
        try { $s.WaitForStatus('Stopped', [TimeSpan]::FromSeconds($TimeoutSec)) } catch { }
    }
}
if ($Processes.Count) {
    Get-Process -Name $Processes -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 1
}
exit 0
