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
                     -OverwriteVosk "1": replaced with this version's default.  Otherwise: kept, and listening settings /
                     lead words it does not have yet are added (2026-12-28, Merge-VoskConf); its own values stay.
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

# 2026-12-28: bring a kept vosk.conf.xml up to date. Adds the listening settings (endpoint-*, no-input-timeout-ms) it does not
# have, and the words missing from its word lists. Values the site has, its server address and its grammar are not changed;
# comments, line endings and BOM stay. A pre-1.20 file has no "airlock" lead word: "airlock two" was heard as "airlock".
# Returns the list of changes (empty = up to date); throws, with the file untouched, when either file cannot be read.
function Merge-VoskConf([string]$live, [string]$default) {
    $bytes = [IO.File]::ReadAllBytes($live)
    $bom = $bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF
    $text = (New-Object Text.UTF8Encoding($false, $true)).GetString($bytes)
    if ($bom) { $text = $text.Substring(1) }
    $nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $site = New-Object Xml.XmlDocument; $site.LoadXml($text)
    $new = New-Object Xml.XmlDocument; $new.Load($default)
    if (-not $site.SelectSingleNode('/configuration/settings')) { throw 'no <settings> section' }
    $blank = { param($m) ' ' * $m.Length }
    $lists = 'endpoint-incomplete-words', 'endpoint-ignore-words', 'endpoint-alias-words'
    $changes = @(); $missing = @()
    foreach ($p in $new.SelectNodes('/configuration/settings/param')) {
        $name = $p.GetAttribute('name')
        if ($name -notmatch '^(endpoint-|no-input-timeout-ms$)') { continue }
        $value = $p.GetAttribute('value')
        $have = $site.SelectSingleNode("/configuration/settings/param[@name='$name']")
        if (-not $have) {
            $missing += '    <param name="{0}" value="{1}"/>' -f $name, [Security.SecurityElement]::Escape($value).Replace('&apos;', "'")
            $changes += "$name added"
            continue
        }
        if ($lists -notcontains $name) { continue }
        $words = @($have.GetAttribute('value').ToLower() -split '[ ,]+' | Where-Object { $_ })
        $add = @($value.ToLower() -split '[ ,]+' | Where-Object { $_ -and $words -notcontains $_ } | Select-Object -Unique)
        if (-not $add.Count) { continue }
        # comments are blanked (same length) so a commented-out line is never edited
        $code = [regex]::Replace($text, '(?s)<!--.*?-->', [Text.RegularExpressions.MatchEvaluator]$blank)
        $m = [regex]::Match($code, '<param\s+name="' + $name + '"\s+value="([^"]*)"')
        if (-not $m.Success) { throw "$name could not be located in the file" }
        $text = $text.Insert($m.Groups[1].Index + $m.Groups[1].Length, ' ' + [Security.SecurityElement]::Escape($add -join ' ').Replace('&apos;', "'"))
        $changes += "${name}: $($add -join ' ')"
    }
    if ($missing.Count) {
        $code = [regex]::Replace($text, '(?s)<!--.*?-->', [Text.RegularExpressions.MatchEvaluator]$blank)
        $end = [regex]::Match($code, '[ \t]*</settings>')
        if (-not $end.Success) { throw 'no </settings> in the file' }
        $text = $text.Insert($end.Index, "    <!-- added by setup $(Get-Date -Format 'yyyy-MM-dd') (not in the site's file) -->$nl" + ($missing -join $nl) + $nl)
    }
    if ($changes.Count) {
        (New-Object Xml.XmlDocument).LoadXml($text)   # never write a file SIPServer cannot read
        [IO.File]::WriteAllText($live, $text, (New-Object Text.UTF8Encoding($bom)))
    }
    return , $changes
}

# 2026-12-24: CEDAR DNS 8D inline mapping from the direct (matrix) set lines. Standard slot table, as on a new server:
# ASR claims DNS channels 7, 8, 6, 5, 4, 3, 2, 1; Operator_n gets DNS channel n unless ASR took it; anything without a
# free channel stays direct. Route = the Dante receive routing the DNS 8D needs (DNS RX n <- what feeds the endpoint).
function New-DnsMapping([string[]]$asrSets, [string[]]$opSets) {
    $taken = @{}; $asrDns = @(); $opDns = @(); $route = @()
    $slotOrder = 7, 8, 6, 5, 4, 3, 2, 1
    $ai = 0
    foreach ($l in $asrSets) {
        $m = [regex]::Match($l, 'data="(aes67_asr_act_(\d+)_in)=([^"]+)"')
        if ($m.Success -and $ai -lt $slotOrder.Count) {
            $s = $slotOrder[$ai]; $taken[$s] = $true
            $asrDns += "  <X-PRE-PROCESS cmd=""set"" data=""$($m.Groups[1].Value)=DNS8D-1-8:$($s - 1)""/>"
            $route += ('         DNS RX {0} <- ASR_Act_{1,-4} (today: {2})' -f $s, $m.Groups[2].Value, $m.Groups[3].Value)
        } else { $asrDns += $l }
        $ai++
    }
    foreach ($l in $opSets) {
        $m = [regex]::Match($l, 'data="(aes67_operator_(\d+)_in)=([^"]+)"')
        $s = if ($m.Success) { [int]$m.Groups[2].Value } else { 0 }
        if ($s -ge 1 -and $s -le 8 -and -not $taken[$s]) {
            $taken[$s] = $true
            $opDns += "  <X-PRE-PROCESS cmd=""set"" data=""$($m.Groups[1].Value)=DNS8D-1-8:$($s - 1)""/>"
            $route += ('         DNS RX {0} <- Operator_{1,-3} (today: {2})' -f $s, $s, $m.Groups[3].Value)
        } else { $opDns += $l }
    }
    $route = @($route | Sort-Object { [int]($_ -replace '^\s*DNS RX (\d+).*', '$1') })
    @{
        Route = $route
        AsrDns = @('  <!-- aes67_asr_input=dns: ASR inputs come back from the CEDAR DNS 8D (stream DNS8D-1-8, index = DNS channel - 1).',
                   '       Dante Controller must route the DNS 8D receive channels like this:') + $route +
                 @('       Set up by SIPServer setup; Installation Guide, CEDAR DNS 8D section. -->') + $asrDns
        OpDns  = @('  <!-- aes67_op_input=dns: operator inputs via the CEDAR DNS 8D. Dante routing: see asr_dns.xml. -->') + $opDns
    }
}
function Write-DnsInclude([string]$path, [string[]]$lines) {
    [IO.File]::WriteAllText($path, ((@('<include>') + $lines + @('</include>', '')) -join "`r`n"), (New-Object Text.UTF8Encoding($false)))
}
# 2026-12-24: checks that aes67.conf.xml + the selected aes67_dns files load and route: every $${aes67_*_in} used by an
# endpoint is defined, every input names a stream that exists (index 0-7 on the DNS 8D), and in dns mode the DNS 8D
# stream exists with a multicast address no other stream uses. Returns the problems (empty = OK).
function Test-Aes67Dns([string]$text, [string]$asrMode, [string]$opMode, [string]$dnsDir) {
    $p = @()
    $plain = [regex]::Replace($text, '<!--.*?-->', '', 'Singleline')
    $streams = @{}
    foreach ($m in [regex]::Matches($plain, '<stream\s+name="([^"]+)"\s*>(.*?)</stream>', 'Singleline,IgnoreCase')) { $streams[$m.Groups[1].Value] = $m.Groups[2].Value }
    $defs = @{}
    foreach ($f in @("asr_$asrMode.xml", "op_$opMode.xml")) {
        $fp = Join-Path $dnsDir $f
        if (-not (Test-Path -LiteralPath $fp)) { $p += "aes67_dns\$f is missing (SIPServer would not load aes67.conf.xml)"; continue }
        $ft = [regex]::Replace([IO.File]::ReadAllText($fp), '<!--.*?-->', '', 'Singleline')
        foreach ($m in [regex]::Matches($ft, 'data="(aes67_\w+_in)=([^"]*)"')) { $defs[$m.Groups[1].Value] = $m.Groups[2].Value }
    }
    $used = @([regex]::Matches($plain, '\$\$\{(aes67_\w+_in)\}') | ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique)
    foreach ($v in $used) {
        if (-not $defs.ContainsKey($v)) { $p += "$v is used by an endpoint but not set in aes67_dns\asr_$asrMode.xml / op_$opMode.xml"; continue }
        $sm = [regex]::Match($defs[$v], '^(.+):(\d+)$')
        if (-not $sm.Success) { $p += "$v = '$($defs[$v])' is not stream:index"; continue }
        if (-not $streams.ContainsKey($sm.Groups[1].Value)) { $p += "$v uses stream '$($sm.Groups[1].Value)', which is not in <streams>"; continue }
        if ($sm.Groups[1].Value -eq 'DNS8D-1-8' -and [int]$sm.Groups[2].Value -gt 7) { $p += "$v uses DNS channel $([int]$sm.Groups[2].Value + 1) (the DNS 8D has 8)" }
    }
    if ($asrMode -eq 'dns' -or $opMode -eq 'dns') {
        if (-not $streams.ContainsKey('DNS8D-1-8')) { $p += 'stream DNS8D-1-8 is missing' }
        $dAdr = [regex]::Match($plain, 'data="dns8d_rx_address=([^"]*)"').Groups[1].Value
        if ($dAdr -notmatch '^(22[4-9]|23[0-9])\.\d{1,3}\.\d{1,3}\.\d{1,3}$') { $p += "DNS 8D address '$dAdr' is not a multicast IPv4 address" }
        foreach ($k in $streams.Keys) {
            if ($k -eq 'DNS8D-1-8') { continue }
            if ([regex]::IsMatch($streams[$k], 'value="' + [regex]::Escape($dAdr) + '"')) { $p += "DNS 8D address $dAdr is also used by stream '$k'" }
        }
    }
    , $p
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
                $voskChanges = @()
                try {
                    Save-ToHistory $voskLive $voskRel
                    $voskChanges = Merge-VoskConf $voskLive $voskDefault
                    if ($voskChanges.Count) {
                        S "  vosk.conf.xml (ASR engine): kept, brought up to date (your own values are unchanged). Previous file saved. Added:"
                        foreach ($c in $voskChanges) { S "    $c" }
                        Write-Log "vosk.conf.xml: added $($voskChanges -join '; ')"
                    } else {
                        Remove-Item -LiteralPath (Join-Path $history $voskRel) -Force -ErrorAction SilentlyContinue
                        S "  vosk.conf.xml (ASR engine): kept unchanged (up to date)."
                    }
                } catch {
                    S "  vosk.conf.xml (ASR engine): kept unchanged. WARNING - could not check it for missing settings ($($_.Exception.Message))."
                    S "    Compare it with $voskDefault, or run setup again with 'Overwrite vosk.conf.xml' ticked."
                    Write-Log "WARN vosk.conf.xml merge: $($_.Exception.Message)"
                }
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
                    # 2026-12-24: the dns files get the standard DNS 8D slot table (New-DnsMapping), so choosing Inline
                    # really puts the DNS 8D in the path.
                    $map = New-DnsMapping $asrSets $opSets
                    $route = $map.Route
                    $files = @{
                        'asr_direct.xml' = @('  <!-- aes67_asr_input=direct: ASR inputs straight from the matrix (DNS bypassed; this site''s routing before the DNS block was added) -->') + $asrSets
                        'op_direct.xml'  = @('  <!-- aes67_op_input=direct: operator inputs straight from the matrix (DNS bypassed; this site''s routing before the DNS block was added) -->') + $opSets
                        'asr_dns.xml'    = $map.AsrDns
                        'op_dns.xml'     = $map.OpDns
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
                    S "    autoload_configs\aes67_dns\*.xml: direct = this site's previous routing; dns = the standard DNS 8D channels."
                    S "    For dns, Dante Controller must route the DNS 8D receive channels as listed in aes67_dns\asr_dns.xml:"
                    foreach ($r in $route) { S "  $r" }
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
                    S "  aes67.conf.xml (AES67 streams): kept unchanged (no CEDAR DNS 8D block; choose Inline or Bypassed in setup to add it)."
                }
            } else {
                $new = $text
                # 2026-12-24: In the path needs this site's DNS 8D address. On a new server or a just-converted file the
                # address is only the shipped example, so without an address the DNS stays bypassed (silent ASR otherwise).
                if ($mode -eq 'dns' -and -not ($addr -and $validAdr) -and ($justConverted -or (-not $Upgrading -and [regex]::Match($text, $reAdr).Groups[1].Value -eq '239.69.232.35'))) {
                    S "  CEDAR DNS 8D: Inline NOT applied - no DNS 8D transmit address was entered. The DNS stays bypassed."
                    S "    Run setup again with the address (Dante Controller: DNS 8D, Transmit), or set dns8d_rx_address and"
                    S "    aes67_asr_input / aes67_op_input = dns in aes67.conf.xml, then restart SIPServer."
                    $mode = 'direct'
                }
                $dnsDir = Join-Path $conf 'autoload_configs\aes67_dns'
                # 2026-12-24: dns files left "NOT MAPPED YET" by 1.23 setup are mapped now (from the direct files), so
                # Inline really routes through the DNS 8D.
                if ($mode -eq 'dns') {
                    $ad = Join-Path $dnsDir 'asr_direct.xml'; $od = Join-Path $dnsDir 'op_direct.xml'
                    $an = Join-Path $dnsDir 'asr_dns.xml'; $on = Join-Path $dnsDir 'op_dns.xml'
                    $unmapped = @($an, $on | Where-Object { (Test-Path -LiteralPath $_) -and ([IO.File]::ReadAllText($_) -match 'NOT MAPPED YET') })
                    if ($unmapped.Count -and (Test-Path -LiteralPath $ad) -and (Test-Path -LiteralPath $od)) {
                        $setRe = '<X-PRE-PROCESS\s+cmd="set"\s+data="aes67_\w+_in=[^"]*"\s*/>'
                        $strip = { param($f) [regex]::Replace([IO.File]::ReadAllText($f), '<!--.*?-->', '', 'Singleline') }
                        $aSets = @([regex]::Matches((& $strip $ad), $setRe) | ForEach-Object { '  ' + $_.Value })
                        $oSets = @([regex]::Matches((& $strip $od), $setRe) | ForEach-Object { '  ' + $_.Value })
                        $map = New-DnsMapping $aSets $oSets
                        Save-ToHistory $an 'autoload_configs\aes67_dns\asr_dns.xml'; Save-ToHistory $on 'autoload_configs\aes67_dns\op_dns.xml'
                        Write-DnsInclude $an $map.AsrDns
                        Write-DnsInclude $on $map.OpDns
                        S "  aes67_dns\asr_dns.xml / op_dns.xml: mapped to the standard DNS 8D channels. Dante Controller must route:"
                        foreach ($r in $map.Route) { S "  $r" }
                    }
                }
                if ($wantMode) {
                    $new = [regex]::Replace($new, $reAsr, "data=""aes67_asr_input=$mode""")
                    $new = [regex]::Replace($new, $reOp, "data=""aes67_op_input=$mode""")
                }
                if ($addr -and $validAdr) { $new = [regex]::Replace($new, $reAdr, "data=""dns8d_rx_address=$addr""") }
                elseif ($addr) { S "  NOTE: DNS 8D flow address '$addr' ignored - not a multicast IPv4 address (224.0.0.0 - 239.255.255.255)." }
                # 2026-12-24: check the result; if Inline would not load or route, fall back to Bypassed.
                $ca = [regex]::Match($new, $reAsr).Groups[1].Value; $co = [regex]::Match($new, $reOp).Groups[1].Value
                $probs = Test-Aes67Dns $new $ca $co $dnsDir
                if ($probs.Count -and ($ca -eq 'dns' -or $co -eq 'dns')) {
                    S "  CEDAR DNS 8D: Inline NOT applied - the configuration would not work. The DNS stays bypassed:"
                    foreach ($q in $probs) { S "    - $q" }
                    $new = [regex]::Replace($new, $reAsr, 'data="aes67_asr_input=direct"')
                    $new = [regex]::Replace($new, $reOp, 'data="aes67_op_input=direct"')
                    $probs = Test-Aes67Dns $new 'direct' 'direct' $dnsDir
                }
                if ($probs.Count) {
                    S "  WARNING: aes67.conf.xml / aes67_dns have problems (fix by hand; Installation Guide, CEDAR DNS 8D section):"
                    foreach ($q in $probs) { S "    - $q" }
                }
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
                    S "    NOTE: DNS flow = $d is only the example from the GERR test system. Before choosing Inline, enter this"
                    S "    site's DNS 8D transmit flow (Dante Controller) in setup or as dns8d_rx_address in aes67.conf.xml."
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
            # 2026-12-23: IIS_IUSRS modify is added if missing (the folder may predate the grant); nothing else changes
            & icacls.exe $audioDir /grant '*S-1-5-32-568:(OI)(CI)M' | Out-Null
            S "  ASR audio folder: $audioDir exists - kept (IIS_IUSRS modify ensured)."
        }
        S "    Used only when Communicator's AsrOptions.xml has <SaveAudio>true</SaveAudio> (off by default)."
    } catch { S "  ASR audio folder: ERROR $($_.Exception.Message)"; Write-Log "ERROR asr-audio: $($_.Exception.Message)" }

    # --- sounds\custom: Communicator writes the temporary time WAV there (AsrOptions.xml SoundsPath) -----------
    # 2026-12-23 (MCR 5): a stock server only lets Users read under C:\inetpub, and an upgrade recreates this folder, so
    # IIS_IUSRS modify is ensured on every install (Communicator 3.1.44 setup grants it too).
    $customDir = Join-Path $AppDir 'sounds\custom'
    try {
        if (Test-Path -LiteralPath $customDir) {
            & icacls.exe $customDir /grant '*S-1-5-32-568:(OI)(CI)M' | Out-Null
            S "  Prompt folder: $customDir - IIS_IUSRS modify ensured (exit $LASTEXITCODE)."
        }
    } catch { S "  Prompt folder: ERROR $($_.Exception.Message)"; Write-Log "ERROR sounds\custom: $($_.Exception.Message)" }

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
