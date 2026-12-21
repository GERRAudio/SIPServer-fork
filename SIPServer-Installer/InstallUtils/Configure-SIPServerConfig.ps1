<#
.SYNOPSIS
    SIPServer setup: applies the operator's choices for 00_asr.xml / vosk.conf.xml and writes the installation summary.

.DESCRIPTION
    Called by the MSI (deferred, as SYSTEM) after DeployMissingConfigs and SetIP. Before the previous version was
    removed, setup copied conf\dialplan\00_asr.xml and conf\autoload_configs\vosk.conf.xml to -Backup.
      00_asr.xml     is an MSI file, so the upgrade has just replaced it with this version's default.
                     -OverwriteAsrDialplan "1": keep the default.  Otherwise: the site's previous file is put back.
      default.xml    (main dialplan) is an MSI file too: the site's previous file is always put back, so an upgrade
                     never loses the site's dialplan (2026-12-14; before, every upgrade replaced it).
      vosk.conf.xml  is not an MSI file (copied from conf_defaults only when missing).
                     -OverwriteVosk "1": replaced with this version's default.  Otherwise: left as it is.
      aes67.conf.xml -CedarDns dns / direct: puts the CEDAR DNS 8D in or out of the receive path of the ASR and
                     operator endpoints (aes67_asr_input / aes67_op_input); -DnsAddress: the DNS 8D's transmit flow
                     (dns8d_rx_address). "keep" / empty: unchanged. Needs the DNS block (2026-12-18) in the file;
                     an older site file is left alone and the summary says so.
    Every file replaced is first saved to -HistoryRoot\<date>. Then it reports (no changes) the server addresses in
    conf\vars.xml (set from the IP page by SetIP.bat) and the event socket ACL, which must be edited by hand.
    Writes -SummaryPath (UTF-16; shown to the operator at the end of an interactive install). Never fails the setup.
#>
param(
    [Parameter(Mandatory = $true)] [string]$AppDir,
    [Parameter(Mandatory = $true)] [string]$Backup,
    [string]$OverwriteAsrDialplan = '',
    [string]$OverwriteVosk = '',
    [string]$TcpAdr = '',
    [string]$UdpAdr = '',
    [string]$Upgrading = '',
    [string]$HistoryRoot = 'C:\inetpub\SIPServerConfigBackup',
    [string]$SummaryPath = 'C:\inetpub\SIPServerConfigBackup\InstallSummary.txt',
    [string]$Version = '',
    [string]$CedarDns = 'keep',
    [string]$DnsAddress = ''
)

$ErrorActionPreference = 'Stop'
$AppDir = [IO.Path]::GetFullPath($AppDir.TrimEnd('.').TrimEnd('\'))
$Backup = [IO.Path]::GetFullPath($Backup.TrimEnd('.').TrimEnd('\'))
$conf = Join-Path $AppDir 'conf'
$defaults = Join-Path $AppDir 'conf_defaults'
$overwriteAsr = $OverwriteAsrDialplan.Trim() -eq '1'
$overwriteVoskFlag = $OverwriteVosk.Trim() -eq '1'
$history = Join-Path $HistoryRoot ("before_v$($Version)_" + (Get-Date -Format 'yyyyMMdd_HHmmss'))

$summary = New-Object System.Collections.Generic.List[string]
function S([string]$t) { $summary.Add($t) }
function Write-Log([string]$m) {
    $line = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss') $m"
    [Console]::Out.WriteLine($line)
    try {
        if (-not (Test-Path $HistoryRoot)) { New-Item -ItemType Directory -Path $HistoryRoot -Force | Out-Null }
        Add-Content -Path (Join-Path $HistoryRoot 'ConfigSetup.log') -Value $line -Encoding UTF8
    } catch { }
}
function Save-ToHistory([string]$source, [string]$rel) {
    $dest = Join-Path $history $rel
    New-Item -ItemType Directory -Path (Split-Path $dest -Parent) -Force | Out-Null
    Copy-Item -LiteralPath $source -Destination $dest -Force
}

try {
    Write-Log "Start (version $Version): app='$AppDir' overwrite00asr=$overwriteAsr overwriteVosk=$overwriteVoskFlag cedarDns='$CedarDns' dnsAddress='$DnsAddress' tcp='$TcpAdr' udp='$UdpAdr' upgrading='$Upgrading'"
    S "SIPServer $Version - installation summary ($(Get-Date -Format 'yyyy-MM-dd HH:mm'))"
    S ""
    S "CONFIGURATION FILES ($conf)"

    # --- 00_asr.xml (ASR dialplan) --------------------------------------------------------------------------
    $asrRel = 'dialplan\00_asr.xml'
    $asrLive = Join-Path $conf $asrRel
    $asrSaved = Join-Path $Backup '00_asr.xml'
    try {
        if (Test-Path -LiteralPath $asrSaved) {
            Save-ToHistory $asrSaved $asrRel
            if ($overwriteAsr) {
                S "  00_asr.xml (ASR dialplan): REPLACED with this version's default (as selected). Previous file saved."
            } else {
                # this version's default (just installed by the MSI) - source of the retry extension below
                $asrDefaultText = if (Test-Path -LiteralPath $asrLive) { [IO.File]::ReadAllText($asrLive) } else { '' }
                Copy-Item -LiteralPath $asrSaved -Destination $asrLive -Force
                S "  00_asr.xml (ASR dialplan): kept (the site's previous file was restored)."

                # Communicator's retry (AsrOptions.xml RetryCount > 0) transfers the call to the single-shot extension
                # 5604 (vosk_asr_retry). A site file from before 2026-12-09 does not have it: add the default's block
                # (nothing else in the site's file changes; the file before the change is in the history folder).
                try {
                    $siteText = [IO.File]::ReadAllText($asrLive)
                    $m = [regex]::Match($asrDefaultText, '(?s)[ \t]*<!-- 2026-12-09: single-shot retry listen.*?<extension name="vosk_asr_retry">.*?</extension>\r?\n')
                    if (-not $m.Success) { $m = [regex]::Match($asrDefaultText, '(?s)[ \t]*<extension name="vosk_asr_retry">.*?</extension>\r?\n') }
                    if ($siteText -notmatch 'name="vosk_asr_retry"' -and $siteText -notmatch 'expression="\^5604\$"' -and $m.Success) {
                        $nl = if ($siteText -match "`r`n") { "`r`n" } else { "`n" }
                        $block = ($m.Value -replace "`r?`n", $nl)
                        $at = $siteText.LastIndexOf('</include>')
                        if ($at -ge 0) {
                            $newText = $siteText.Substring(0, $at) + $block + $nl + $siteText.Substring($at)
                            $raw = [IO.File]::ReadAllBytes($asrLive)
                            $hadBom = $raw.Length -ge 3 -and $raw[0] -eq 0xEF -and $raw[1] -eq 0xBB -and $raw[2] -eq 0xBF
                            $enc = New-Object Text.UTF8Encoding($hadBom)   # keep the site's BOM / no-BOM choice
                            [IO.File]::WriteAllText($asrLive, $newText, $enc)
                            S "    Added the voice-command retry extension 5604 (vosk_asr_retry) from this version's default; the rest of the file is unchanged."
                            Write-Log "00_asr.xml: added vosk_asr_retry (5604)"
                        } else {
                            S "    NOTE: could not add the retry extension 5604 (no </include> in the file). Voice-command retries stay off until it is added."
                        }
                    }
                } catch {
                    S "    NOTE: could not add the retry extension 5604 ($($_.Exception.Message)). Voice-command retries stay off until it is added."
                    Write-Log "WARN 00_asr.xml retry merge: $($_.Exception.Message)"
                }
            }
        } elseif ($Upgrading) {
            S "  00_asr.xml (ASR dialplan): WARNING - the previous file could not be saved; this version's default is installed."
            S "    If the site had changes, restore it from the dated $([IO.Path]::GetDirectoryName($AppDir))\SIPServer_<date> backup."
        } else {
            S "  00_asr.xml (ASR dialplan): new installation - default installed."
        }
    } catch { S "  00_asr.xml: ERROR $($_.Exception.Message)"; Write-Log "ERROR 00_asr.xml: $($_.Exception.Message)" }

    # --- default.xml (main dialplan) - 2026-12-14 -------------------------------------------------------------
    # An MSI file like 00_asr.xml, so the upgrade has just replaced it with this version's copy. The site's file is put
    # back whenever one was saved; this version's copy is kept in the history folder for reference.
    $defRel = 'dialplan\default.xml'
    $defLive = Join-Path $conf $defRel
    $defSaved = Join-Path $Backup 'default.xml'
    try {
        if (Test-Path -LiteralPath $defSaved) {
            $same = (Test-Path -LiteralPath $defLive) -and
                    ((Get-FileHash -LiteralPath $defSaved).Hash -eq (Get-FileHash -LiteralPath $defLive).Hash)
            if ($same) {
                S "  default.xml (main dialplan): unchanged."
            } else {
                if (Test-Path -LiteralPath $defLive) { Save-ToHistory $defLive 'dialplan\default.xml.this-version' }
                Copy-Item -LiteralPath $defSaved -Destination $defLive -Force
                S "  default.xml (main dialplan): kept (the site's previous file was restored; this version's copy is in the history folder)."
                Write-Log "default.xml: site file restored"
            }
        } elseif ($Upgrading) {
            S "  default.xml (main dialplan): WARNING - the previous file could not be saved; this version's copy is installed."
            S "    If the site had changes, restore it from the dated $([IO.Path]::GetDirectoryName($AppDir))\SIPServer_<date> backup."
        } else {
            S "  default.xml (main dialplan): new installation - default installed."
        }
    } catch { S "  default.xml: ERROR $($_.Exception.Message)"; Write-Log "ERROR default.xml: $($_.Exception.Message)" }

    # --- vosk.conf.xml (ASR engine connection) -------------------------------------------------------------
    $voskRel = 'autoload_configs\vosk.conf.xml'
    $voskLive = Join-Path $conf $voskRel
    $voskDefault = Join-Path $defaults $voskRel
    $voskSaved = Join-Path $Backup 'vosk.conf.xml'
    try {
        if (Test-Path -LiteralPath $voskSaved) {
            if ($overwriteVoskFlag -and (Test-Path -LiteralPath $voskDefault)) {
                Save-ToHistory $voskSaved $voskRel
                Copy-Item -LiteralPath $voskDefault -Destination $voskLive -Force
                S "  vosk.conf.xml (ASR engine): REPLACED with this version's default (as selected). Previous file saved."
            } else {
                S "  vosk.conf.xml (ASR engine): kept unchanged."
            }
        } elseif (Test-Path -LiteralPath $voskLive) {
            S "  vosk.conf.xml (ASR engine): was missing - default provided."
        } else {
            S "  vosk.conf.xml (ASR engine): MISSING - copy it from $voskDefault."
        }
    } catch { S "  vosk.conf.xml: ERROR $($_.Exception.Message)"; Write-Log "ERROR vosk.conf.xml: $($_.Exception.Message)" }
    # --- CEDAR DNS 8D in or out of the AES67 receive path (aes67.conf.xml, 2026-12-18) ----------------------
    $aesRel = 'autoload_configs\aes67.conf.xml'
    $aesLive = Join-Path $conf $aesRel
    $mode = $CedarDns.Trim().ToLower()
    $addr = $DnsAddress.Trim()
    try {
        if (-not (Test-Path -LiteralPath $aesLive)) {
            S "  aes67.conf.xml (AES67 streams): MISSING - copy it from $(Join-Path $defaults $aesRel)."
        } else {
            $raw = [IO.File]::ReadAllBytes($aesLive)
            $hadBom = $raw.Length -ge 3 -and $raw[0] -eq 0xEF -and $raw[1] -eq 0xBB -and $raw[2] -eq 0xBF
            $text = (New-Object Text.UTF8Encoding($false)).GetString($raw, $(if ($hadBom) { 3 } else { 0 }), $raw.Length - $(if ($hadBom) { 3 } else { 0 }))
            $reAsr = 'data="aes67_asr_input=([^"]*)"'
            $reOp = 'data="aes67_op_input=([^"]*)"'
            $reAdr = 'data="dns8d_rx_address=([^"]*)"'
            $aesSaved = $false
            $justConverted = $false
            $hasBlock = [regex]::IsMatch($text, $reAsr) -and [regex]::IsMatch($text, $reOp) -and [regex]::IsMatch($text, $reAdr)
            $wantMode = $mode -eq 'dns' -or $mode -eq 'direct'
            $validAdr = $addr -match '^(22[4-9]|23[0-9])\.\d{1,3}\.\d{1,3}\.\d{1,3}$'
            if (-not $hasBlock -and $wantMode) {
                # Older site file: convert it once so the DNS can be switched, keeping the site's own routing.
                # Every ASR_Act_n / Operator_n instream becomes a variable; aes67_dns\asr_direct.xml / op_direct.xml get the
                # site's current values, and asr_dns.xml / op_dns.xml start with the SAME values (still straight from the
                # matrix) until the site maps its DNS channels. So the audio is unchanged until those files are edited.
                $nl = if ($text -match "`r`n") { "`r`n" } else { "`n" }
                $comments = @([regex]::Matches($text, '<!--.*?-->', 'Singleline'))
                $inComment = { param($i) foreach ($c in $comments) { if ($i -ge $c.Index -and $i -lt $c.Index + $c.Length) { return $true } }; return $false }
                $asrSets = New-Object System.Collections.Generic.List[string]
                $opSets = New-Object System.Collections.Generic.List[string]
                $eps = @([regex]::Matches($text, '<endpoint\s+name="((ASR_Act|Operator)_\d+)"\s*>(.*?)</endpoint>', 'Singleline,IgnoreCase'))
                $converted = $text
                for ($k = $eps.Count - 1; $k -ge 0; $k--) {
                    $ep = $eps[$k]
                    if (& $inComment $ep.Index) { continue }
                    $im = [regex]::Match($ep.Groups[3].Value, '(<param\s+name="instream"\s+value=")([^"]+)(")')
                    if (-not $im.Success -or $im.Groups[2].Value -match '\$\$\{') { continue }
                    $var = 'aes67_' + $ep.Groups[1].Value.ToLower() + '_in'
                    $line = "  <X-PRE-PROCESS cmd=""set"" data=""$var=$($im.Groups[2].Value)""/>"
                    if ($ep.Groups[2].Value -ieq 'ASR_Act') { $asrSets.Insert(0, $line) } else { $opSets.Insert(0, $line) }
                    $at = $ep.Groups[3].Index + $im.Groups[2].Index   # both relative to the endpoint body
                    $converted = $converted.Substring(0, $at) + '$${' + $var + '}' + $converted.Substring($at + $im.Groups[2].Length)
                }
                $streamsEnd = [regex]::Match($converted, '</streams>')
                $cfgStart = [regex]::Match($converted, '<configuration[^>]*>')
                if ($asrSets.Count -eq 0 -or -not $streamsEnd.Success -or -not $cfgStart.Success) {
                    S "  aes67.conf.xml: CEDAR DNS 8D setting NOT applied - no ASR_Act endpoints / <streams> found to convert."
                    S "    The file is unchanged. Add the DNS block by hand: Installation Guide, CEDAR DNS 8D section."
                } else {
                    $dnsStream = "`t`t<!-- CEDAR DNS 8D output (receive only): index n = DNS channel n+1 -->$nl`t`t<stream name=""DNS8D-1-8"">$nl`t`t`t<param name=""rx-address"" value=""`$`${dns8d_rx_address}""/>$nl`t`t</stream>$nl`t"
                    $converted = $converted.Substring(0, $streamsEnd.Index) + $dnsStream + $converted.Substring($streamsEnd.Index)
                    $hdr = @(
                        '',
                        "`t<!-- ===================== CEDAR DNS 8D: in or out of the receive path =====================",
                        "`t     aes67_asr_input  dns    = the ASR channels' audio comes back from the DNS 8D",
                        "`t                      direct = straight from the matrix (DNS bypassed)",
                        "`t     aes67_op_input   the same for the operator channels",
                        "`t     dns8d_rx_address the DNS 8D's AES67 transmit flow (Dante Controller: DNS8D, Transmit, multicast flow)",
                        "`t     Which DNS channel serves which endpoint: aes67_dns\asr_dns.xml and op_dns.xml.",
                        "`t     Added by SIPServer setup $Version; the file before it is in SIPServerConfigBackup.",
                        "`t     Keep pre-process lines out of comments: FreeSWITCH runs them even there. -->",
                        "`t<X-PRE-PROCESS cmd=""set"" data=""dns8d_rx_address=239.69.232.35""/>",
                        "`t<X-PRE-PROCESS cmd=""set"" data=""aes67_asr_input=direct""/>",
                        "`t<X-PRE-PROCESS cmd=""set"" data=""aes67_op_input=direct""/>",
                        "`t<X-PRE-PROCESS cmd=""include"" data=""aes67_dns/asr_`$`${aes67_asr_input}.xml""/>",
                        "`t<X-PRE-PROCESS cmd=""include"" data=""aes67_dns/op_`$`${aes67_op_input}.xml""/>",
                        "`t<!-- ======================================================================================= -->") -join $nl
                    $at = $cfgStart.Index + $cfgStart.Length
                    $converted = $converted.Substring(0, $at) + $nl + $hdr + $converted.Substring($at)
                    $dnsDir = Join-Path $conf 'autoload_configs\aes67_dns'
                    New-Item -ItemType Directory -Path $dnsDir -Force | Out-Null
                    $files = @{
                        'asr_direct.xml' = @('  <!-- aes67_asr_input=direct: ASR inputs straight from the matrix (this site''s routing before the DNS block was added) -->') + $asrSets
                        'op_direct.xml'  = @('  <!-- aes67_op_input=direct: operator inputs straight from the matrix (this site''s routing before the DNS block was added) -->') + $opSets
                        'asr_dns.xml'    = @('  <!-- aes67_asr_input=dns: ASR inputs via the CEDAR DNS 8D.',
                                             '       NOT MAPPED YET: these are still the direct values, so "dns" changes nothing until you replace each',
                                             '       value with DNS8D-1-8:<DNS channel - 1> for the DNS channel that receives this ASR channel in Dante Controller.',
                                             '       Installation Guide, CEDAR DNS 8D section. -->') + $asrSets
                        'op_dns.xml'     = @('  <!-- aes67_op_input=dns: operator inputs via the CEDAR DNS 8D.',
                                             '       NOT MAPPED YET: still the direct values (see asr_dns.xml). -->') + $opSets
                    }
                    foreach ($f in $files.Keys) {
                        $fp = Join-Path $dnsDir $f
                        if (Test-Path -LiteralPath $fp) { Save-ToHistory $fp "autoload_configs\aes67_dns\$f" }
                        [IO.File]::WriteAllText($fp, ((@('<include>') + $files[$f] + @('</include>', '')) -join "`r`n"), (New-Object Text.UTF8Encoding($false)))
                    }
                    Save-ToHistory $aesLive $aesRel
                    $aesSaved = $true
                    [IO.File]::WriteAllText($aesLive, $converted, (New-Object Text.UTF8Encoding($hadBom)))
                    Write-Log "aes67.conf.xml: added the CEDAR DNS block ($($asrSets.Count) ASR, $($opSets.Count) operator endpoints)"
                    S "  aes67.conf.xml: CEDAR DNS 8D switch ADDED - $($asrSets.Count) ASR and $($opSets.Count) operator endpoint inputs now come from"
                    S "    autoload_configs\aes67_dns\*.xml, which hold this site's previous routing, so the audio is unchanged."
                    S "    Previous file saved; to undo, copy it back from the history folder and restart SIPServer."
                    $text = $converted
                    $hasBlock = $true
                    $justConverted = $true
                }
            }
            if (-not $hasBlock) {
                if ($addr) {
                    S "  aes67.conf.xml: DNS 8D flow address not applied - this site's file has no CEDAR DNS 8D block."
                } else {
                    S "  aes67.conf.xml (AES67 streams): kept unchanged (no CEDAR DNS 8D block; choose In or Out in setup to add it)."
                }
            } else {
                $new = $text
                if ($wantMode) {
                    $new = [regex]::Replace($new, $reAsr, "data=""aes67_asr_input=$mode""")
                    $new = [regex]::Replace($new, $reOp, "data=""aes67_op_input=$mode""")
                }
                if ($addr -and $validAdr) { $new = [regex]::Replace($new, $reAdr, "data=""dns8d_rx_address=$addr""") }
                elseif ($addr) { S "  NOTE: DNS 8D flow address '$addr' ignored - not a multicast IPv4 address (224.0.0.0 - 239.255.255.255)." }
                if ($new -ne $text) {
                    if (-not $aesSaved) { Save-ToHistory $aesLive $aesRel }
                    [IO.File]::WriteAllText($aesLive, $new, (New-Object Text.UTF8Encoding($hadBom)))
                    Write-Log "aes67.conf.xml: CEDAR DNS mode='$mode' address='$addr'"
                }
                $a = [regex]::Match($new, $reAsr).Groups[1].Value
                $o = [regex]::Match($new, $reOp).Groups[1].Value
                $d = [regex]::Match($new, $reAdr).Groups[1].Value
                $how = if ($justConverted) { 'switch added (see above)' } elseif ($new -ne $text) { 'SET as selected (previous file saved)' } else { 'kept unchanged' }
                S "  aes67.conf.xml (AES67 streams): $how - CEDAR DNS 8D: ASR = $a, operators = $o, DNS flow = $d"
                if ($justConverted -and -not ($addr -and $validAdr)) {
                    S "    NOTE: DNS flow = $d is only the example from the GERR test system. Before choosing In, enter this"
                    S "    site's DNS 8D transmit flow (Dante Controller) in setup or as dns8d_rx_address in aes67.conf.xml."
                }
                foreach ($f in @("asr_$a.xml", "op_$o.xml")) {
                    if (-not (Test-Path -LiteralPath (Join-Path $conf "autoload_configs\aes67_dns\$f"))) {
                        S "    WARNING: autoload_configs\aes67_dns\$f is missing - SIPServer will not load aes67.conf.xml."
                    }
                }
                foreach ($g in @(@($a, 'asr_dns.xml', 'ASR'), @($o, 'op_dns.xml', 'operator'))) {
                    $gf = Join-Path $conf "autoload_configs\aes67_dns\$($g[1])"
                    if ($g[0] -eq 'dns' -and (Test-Path -LiteralPath $gf) -and ([IO.File]::ReadAllText($gf) -match 'NOT MAPPED YET')) {
                        S "    WARNING: $($g[2]) set to dns, but aes67_dns\$($g[1]) is not mapped yet: the audio still comes straight"
                        S "    from the matrix. Map the DNS channels in that file (Installation Guide, CEDAR DNS 8D section)."
                    }
                }
                if ($a -eq 'dns' -or $o -eq 'dns') {
                    S "    DNS in the path: check in Dante Controller that the DNS 8D receives the channels listed in"
                    S "    aes67_dns\asr_dns.xml and transmits to $d (Installation Guide, CEDAR DNS 8D section)."
                }
            }
        }
    } catch { S "  aes67.conf.xml: ERROR $($_.Exception.Message)"; Write-Log "ERROR aes67.conf.xml: $($_.Exception.Message)" }
    S "  Other configuration files: kept; any missing file was provided from conf_defaults."

    # --- Bundled Vosk engine (optional VoskASR feature, "Install the bundled Vosk ASR engine" checkbox) -----
    S ""
    S "ASR ENGINE (VoskASR service)"
    if (Test-Path -LiteralPath (Join-Path $AppDir 'Vosk\Vosk_server.exe')) {
        S "  Bundled Vosk engine: INSTALLED - model and VoskASR service status: see VOSK ASR MODEL AND SERVICE below."
    } else {
        S "  Bundled Vosk engine: NOT installed (checkbox left unticked, and no VoskASR service was found)."
        S "  NOTE: a running Vosk engine service is REQUIRED for ASR to function. Either re-run setup and tick"
        S "  'Install the bundled Vosk ASR engine', or point conf\autoload_configs\vosk.conf.xml at a Vosk server elsewhere."
    }
    if (Test-Path -LiteralPath $history) { S "  Replaced/previous files saved to: $history" }

    # --- ASR audio folder (Communicator AsrOptions.xml SaveAudio / SaveAudioDir default) -------------------------
    # Saved recognition audio is beltpack users' speech: the folder is created once with access limited to SYSTEM
    # (mod_vosk writes), Administrators and IIS_IUSRS (the Communicator app pool deletes / prunes). An existing folder
    # and its permissions are left alone.
    $audioDir = Join-Path $AppDir 'asr-audio'
    try {
        if (-not (Test-Path -LiteralPath $audioDir)) {
            New-Item -ItemType Directory -Path $audioDir -Force | Out-Null
            & icacls.exe $audioDir /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-32-568:(OI)(CI)M' | Out-Null
            S "  ASR audio folder: created $audioDir (SYSTEM, Administrators: full; IIS_IUSRS: modify; no other access)."
        } else {
            S "  ASR audio folder: $audioDir exists - left unchanged."
        }
        S "    Used only when Communicator's AsrOptions.xml has <SaveAudio>true</SaveAudio> (off by default)."
    } catch { S "  ASR audio folder: ERROR $($_.Exception.Message)"; Write-Log "ERROR asr-audio: $($_.Exception.Message)" }

    # --- vars.xml addresses (set from the IP page by SetIP.bat) ----------------------------------------------
    S ""
    S "SERVER ADDRESSES (conf\vars.xml)"
    try {
        $vars = Get-Content -LiteralPath (Join-Path $conf 'vars.xml') -Raw
        $local = @(Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue | ForEach-Object { $_.IPAddress })
        foreach ($item in @(@('setIPv4', 'Admin / SIP (TCP)', $TcpAdr), @('multicastIP', 'AES67 / streaming (UDP)', $UdpAdr))) {
            $m = [regex]::Match($vars, 'data="' + $item[0] + '=([^"]+)"')
            $val = if ($m.Success) { $m.Groups[1].Value } else { '' }
            if (-not $val) { S "  $($item[1]): $($item[0]) NOT FOUND in vars.xml - check the file."; continue }
            $line = "  $($item[1]): $($item[0]) = $val"
            if ($local -contains $val) { $line += "  (assigned to a network adapter on this server)" }
            else { $line += "  WARNING: no network adapter on this server has this address" }
            S $line
            if ($item[2] -and $item[2] -ne $val) {
                S "    NOTE: the IP page had $($item[2]), but vars.xml keeps $val (setup only replaces the factory address). Edit vars.xml if $($item[2]) is correct."
            }
        }
    } catch { S "  Could not read vars.xml: $($_.Exception.Message)" }

    # --- Event socket ACL (manual) -------------------------------------------------------------------------
    S ""
    S "EVENT SOCKET ACCESS (ESL, port 8021) - REVIEW AND EDIT BY HAND IF NEEDED"
    try {
        $es = Get-Content -LiteralPath (Join-Path $conf 'autoload_configs\event_socket.conf.xml') -Raw
        $es = [regex]::Replace($es, '<!--.*?-->', '', 'Singleline')
        $m = [regex]::Match($es, 'name="apply-inbound-acl"\s+value="([^"]+)"')
        $aclName = if ($m.Success) { $m.Groups[1].Value } else { '' }
        S "  conf\autoload_configs\event_socket.conf.xml: apply-inbound-acl = $(if ($aclName) { $aclName } else { '(not set: no ACL)' })"
        if ($aclName -eq 'loopback.auto') {
            S "    Only programs on this server may connect. A dashboard on another server will be refused (Access Denied)."
        } elseif ($aclName) {
            $acl = [xml](Get-Content -LiteralPath (Join-Path $conf 'autoload_configs\acl.conf.xml') -Raw)
            $list = $acl.SelectSingleNode("//list[@name='$aclName']")
            if ($list) {
                $nodes = @($list.SelectNodes('node') | ForEach-Object { "$($_.type) $($_.cidr)$($_.domain)" })
                S "  conf\autoload_configs\acl.conf.xml: list '$aclName' (default $($list.default)): $($nodes -join ', ')"
            } else {
                S "  WARNING: acl.conf.xml has no list '$aclName' - SIPServer will refuse every event socket connection."
            }
        }
        S "  To allow a server (e.g. the dashboard): add <node type=""allow"" cidr=""<its IPv4>/32""/> to that list."
        S "  Use plain IPv4 /32 entries (::ffff: entries are rejected). Restart SIPServer to apply."
    } catch { S "  Could not read the ACL files: $($_.Exception.Message)" }

    S ""
    S "Setup starts the SIPServer service at the end (see SIPSERVER SERVICE below). Log: $(Join-Path $HistoryRoot 'ConfigSetup.log')"
}
catch {
    S "ERROR: $($_.Exception.Message)"
    Write-Log "ERROR: $($_.Exception.Message)"
}
finally {
    try {
        New-Item -ItemType Directory -Path (Split-Path $SummaryPath -Parent) -Force | Out-Null
        Set-Content -Path $SummaryPath -Value ($summary -join "`r`n") -Encoding Unicode
        foreach ($l in $summary) { Write-Log "  | $l" }
    } catch { }
    if (Test-Path -LiteralPath $Backup) { Remove-Item -LiteralPath $Backup -Recurse -Force -ErrorAction SilentlyContinue }
}
exit 0
