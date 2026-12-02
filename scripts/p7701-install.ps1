# One window for a new AXIS P7701: enable telnet, upload playerd, arm boot.
# The Axis password stays in this window. It is not written to disk.
param(
    [switch]$SelfTest,
    [switch]$LiveTest
)

$ErrorActionPreference = "Stop"
[System.Net.ServicePointManager]::Expect100Continue = $false

$BootLine = '[ -x /usr/local/playerd ] && [ ! -f /usr/local/p7701.off ] && /usr/local/playerd -b -c /usr/local/p7701-player.url || true'

function Convert-Form([string]$Text) {
    Add-Type -AssemblyName System.Web
    return [System.Web.HttpUtility]::UrlEncode($Text)
}

function Get-EditContent([string]$Html) {
    $match = [regex]::Match($Html, '(?s)<textarea[^>]*name=content[^>]*>\r?\n(.*)</textarea>')
    if (-not $match.Success) {
        throw "De editor gaf geen bestand terug."
    }
    return $match.Groups[1].Value -replace "`r", ""
}

function Test-WroteReply([string]$Html) {
    return $Html -match 'Wrote \d+ bytes'
}

function Enable-TelnetText([string]$Text) {
    if ($Text -match '(?m)^tnet:35:once:/usr/sbin/telnetd\s*$') {
        return $null
    }
    if ($Text -notmatch '(?m)^#\s*tnet:35:once:/usr/sbin/telnetd\s*$') {
        throw "De telnet-regel staat niet in /etc/inittab."
    }
    return [regex]::Replace($Text, '(?m)^#\s*tnet:35:once:/usr/sbin/telnetd\s*$', 'tnet:35:once:/usr/sbin/telnetd')
}

function Add-BootHookText([string]$Text) {
    $clean = $Text -replace "`r", ""
    if ($clean -match 'p7701-player start') {
        return $null
    }
    $lines = $clean -split "`n", -1
    $idx = -1
    for ($i = $lines.Length - 1; $i -ge 0; $i--) {
        if ($lines[$i] -eq 'exit 0') {
            $idx = $i
            break
        }
    }
    if ($idx -lt 0) {
        throw "exit 0 staat niet in /etc/init.d/rc."
    }
    $out = New-Object System.Collections.Generic.List[string]
    for ($i = 0; $i -lt $idx; $i++) {
        $out.Add($lines[$i])
    }
    $out.Add('# p7701-player start')
    $out.Add($BootLine)
    $out.Add('# p7701-player end')
    for ($i = $idx; $i -lt $lines.Length; $i++) {
        if ($i -eq ($lines.Length - 1) -and $lines[$i] -eq '') {
            continue
        }
        $out.Add($lines[$i])
    }
    return (($out -join "`n") + "`n")
}

function Invoke-AxisCurl([string]$User, [string]$Password, [string[]]$CurlArgs) {
    $curl = Join-Path $env:SystemRoot "System32\curl.exe"
    if (-not (Test-Path $curl)) {
        throw "curl.exe ontbreekt."
    }
    $id = [guid]::NewGuid().ToString("N")
    $cfg = Join-Path $env:TEMP ("p7701-curl-" + $id + ".txt")
    $outFile = Join-Path $env:TEMP ("p7701-http-" + $id + ".txt")
    $errFile = Join-Path $env:TEMP ("p7701-http-err-" + $id + ".txt")
    $utf8 = New-Object System.Text.UTF8Encoding $false
    $line = "user = `"$User`:$Password`"`r`ndigest`r`nsilent`r`nshow-error`r`n"
    [System.IO.File]::WriteAllText($cfg, $line, $utf8)
    try {
        & $curl --config $cfg --stderr $errFile -o $outFile @CurlArgs
        $text = ""
        if (Test-Path -LiteralPath $outFile) {
            $text = [System.IO.File]::ReadAllText($outFile)
        }
        return @{ Code = $LASTEXITCODE; Text = $text }
    } finally {
        Remove-Item -LiteralPath $cfg, $outFile, $errFile -Force -ErrorAction SilentlyContinue
    }
}

function Get-AxisText([string]$Ip, [string]$User, [string]$Password, [string]$Path) {
    $url = "http://$Ip/admin-bin/editcgi.cgi?file=$Path"
    $result = Invoke-AxisCurl $User $Password @("--http0.9", "-f", $url)
    if ($result.Code -ne 0) {
        throw "De Axis-pagina weigert de aanmelding of is niet bereikbaar."
    }
    return Get-EditContent $result.Text
}

function Save-AxisText([string]$Ip, [string]$User, [string]$Password, [string]$Path, [string]$Content, [string]$Mode) {
    $url = "http://$Ip/admin-bin/editcgi.cgi?file=$Path"
    $body = "save_file=$(Convert-Form $Path)&mode=$(Convert-Form $Mode)&convert_crlf_to_lf=on&content=$(Convert-Form $Content)"
    $bodyFile = Join-Path $env:TEMP ("p7701-body-" + [guid]::NewGuid().ToString("N") + ".txt")
    $utf8 = New-Object System.Text.UTF8Encoding $false
    [System.IO.File]::WriteAllText($bodyFile, $body, $utf8)
    try {
        $result = Invoke-AxisCurl $User $Password @("--http0.9", "-f", "-H", "Expect:", "--data-binary", "@$bodyFile", $url)
    } finally {
        Remove-Item -LiteralPath $bodyFile -Force -ErrorAction SilentlyContinue
    }
    if ($result.Code -ne 0 -or -not (Test-WroteReply $result.Text)) {
        throw "Opslaan van $Path is mislukt."
    }
    $saved = (Get-AxisText $Ip $User $Password $Path).TrimEnd("`n")
    $want = ($Content -replace "`r", "").TrimEnd("`n")
    if ($saved -ne $want) {
        throw "Opslaan van $Path is niet bevestigd."
    }
}

function Restart-Axis([string]$Ip, [string]$User, [string]$Password) {
    $url = "http://$Ip/axis-cgi/admin/restart.cgi"
    $result = Invoke-AxisCurl $User $Password @("--http0.9", "-m", "8", $url)
    if ($result.Code -ne 0 -and $result.Code -ne 28 -and $result.Code -ne 52 -and $result.Code -ne 56) {
        throw "Herstarten is mislukt."
    }
}

function Test-TcpPort([string]$Ip, [int]$Port, [int]$WaitMs) {
    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $wait = $client.BeginConnect($Ip, $Port, $null, $null)
        if (-not $wait.AsyncWaitHandle.WaitOne($WaitMs)) {
            return $false
        }
        $client.EndConnect($wait)
        return $client.Connected
    } catch {
        return $false
    } finally {
        $client.Close()
    }
}

function Wait-TcpPort([string]$Ip, [int]$Port, [int]$TimeoutSec, [scriptblock]$Pulse) {
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    while ((Get-Date) -lt $deadline) {
        if (Test-TcpPort $Ip $Port 1000) {
            return
        }
        if ($Pulse) {
            & $Pulse
        }
        Start-Sleep -Seconds 2
    }
    throw "Poort $Port op $Ip komt niet open."
}

function Send-PlayerFtp([string]$Ip, [string]$User, [string]$Password, [string]$LocalFile) {
    $curl = Join-Path $env:SystemRoot "System32\curl.exe"
    $cfg = Join-Path $env:TEMP ("p7701-ftp-" + [guid]::NewGuid().ToString("N") + ".txt")
    $line = "user = `"$User`:$Password`"`r`nsilent`r`nshow-error`r`ndisable-eprt`r`nftp-pasv`r`n"
    $utf8 = New-Object System.Text.UTF8Encoding $false
    [System.IO.File]::WriteAllText($cfg, $line, $utf8)
    try {
        & $curl --config $cfg -T $LocalFile "ftp://$Ip/tmp/playerd" | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "Upload mislukt."
        }
    } finally {
        Remove-Item -LiteralPath $cfg -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-AxisShell([string]$Ip, [string]$User, [string]$Password, [string[]]$Commands) {
    $client = New-Object System.Net.Sockets.TcpClient
    $client.ReceiveTimeout = 20000
    $client.SendTimeout = 20000
    $client.Connect($Ip, 23)
    $stream = $client.GetStream()
    $buf = New-Object byte[] 4096
    $pending = New-Object System.Collections.Generic.List[byte]
    $text = New-Object System.Text.StringBuilder

    function Pump-Telnet {
        while ($stream.DataAvailable) {
            $n = $stream.Read($buf, 0, $buf.Length)
            for ($k = 0; $k -lt $n; $k++) {
                $pending.Add($buf[$k])
            }
        }
        $i = 0
        while ($i -lt $pending.Count) {
            if ($pending[$i] -eq 255) {
                if (($i + 1) -ge $pending.Count) { break }
                $cmd = $pending[$i + 1]
                if ($cmd -eq 255) {
                    [void]$text.Append([char]255)
                    $i += 2
                    continue
                }
                if ($cmd -eq 250) {
                    $end = -1
                    for ($j = $i + 2; $j -lt ($pending.Count - 1); $j++) {
                        if ($pending[$j] -eq 255 -and $pending[$j + 1] -eq 240) {
                            $end = $j + 2
                            break
                        }
                    }
                    if ($end -lt 0) { break }
                    $i = $end
                    continue
                }
                if (($i + 2) -ge $pending.Count) { break }
                $reply = 252
                if ($cmd -eq 251 -or $cmd -eq 252) { $reply = 254 }
                $out = [byte[]](255, $reply, $pending[$i + 2])
                $stream.Write($out, 0, 3)
                $i += 3
                continue
            }
            $b = $pending[$i]
            if ($b -ge 32 -or $b -eq 10 -or $b -eq 13 -or $b -eq 9) {
                [void]$text.Append([char]$b)
            }
            $i++
        }
        if ($i -gt 0) {
            $pending.RemoveRange(0, $i)
        }
    }

    function Wait-Telnet([string[]]$Needles, [int]$TimeoutMs) {
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        while ($sw.ElapsedMilliseconds -lt $TimeoutMs) {
            Pump-Telnet
            $got = $text.ToString()
            foreach ($needle in $Needles) {
                if ($got.Contains($needle)) {
                    return $got
                }
            }
            Start-Sleep -Milliseconds 40
        }
        throw "Geen antwoord van telnet."
    }

    function Send-Telnet([string]$Line) {
        $bytes = [System.Text.Encoding]::ASCII.GetBytes($Line + "`r`n")
        $stream.Write($bytes, 0, $bytes.Length)
    }

    try {
        $banner = Wait-Telnet @("login:") 20000
        if ($banner -match "incorrect") {
            throw "Aanmelden is geweigerd."
        }
        Send-Telnet $User
        Wait-Telnet @("assword:") 10000 | Out-Null
        $text.Clear() | Out-Null
        Send-Telnet $Password
        $hello = Wait-Telnet @("# ") 15000
        if ($hello -match "incorrect") {
            throw "Aanmelden is geweigerd."
        }
        $results = @()
        foreach ($cmd in $Commands) {
            $text.Clear() | Out-Null
            Send-Telnet $cmd
            $results += (Wait-Telnet @("# ") 30000)
        }
        return ,$results
    } finally {
        $client.Close()
    }
}

function Install-P7701 {
    param(
        [string]$Ip,
        [string]$User,
        [string]$Password,
        [string]$Player,
        [scriptblock]$Log
    )

    if ($Ip -notmatch '^\d{1,3}(\.\d{1,3}){3}$') {
        throw "Het IP-adres klopt niet."
    }
    if (-not $User) {
        throw "Gebruiker ontbreekt."
    }
    if (-not $Password) {
        throw "Wachtwoord ontbreekt."
    }
    if ($User.Contains('"') -or $Password.Contains('"')) {
        throw "Een aanhalingsteken in de naam of het wachtwoord kan dit programma niet doorgeven."
    }
    if (-not (Test-Path -LiteralPath $Player)) {
        throw "Programma niet gevonden: $Player"
    }
    $size = (Get-Item -LiteralPath $Player).Length
    if ($size -lt 50000) {
        throw "Dit lijkt niet het playerd-programma."
    }

    & $Log "Verbinden met ${Ip}."
    $inittab = Get-AxisText $Ip $User $Password "/etc/inittab"
    $telnetText = Enable-TelnetText $inittab
    $openedTelnet = $false
    if ($null -ne $telnetText) {
        & $Log "Telnet aanzetten."
        Save-AxisText $Ip $User $Password "/etc/inittab" $telnetText "0100644"
        $openedTelnet = $true
    } else {
        & $Log "Telnet stond al aan."
    }

    if ($openedTelnet -or -not (Test-TcpPort $Ip 23 800)) {
        & $Log "Toestel herstart. Dit duurt ongeveer een minuut."
        Restart-Axis $Ip $User $Password
        Start-Sleep -Seconds 8
        Wait-TcpPort $Ip 23 180 { & $Log "Wachten op telnet." }
    }

    & $Log "Programma uploaden ($size bytes)."
    Wait-TcpPort $Ip 21 60 { & $Log "Wachten op FTP." }
    Send-PlayerFtp $Ip $User $Password $Player

    & $Log "Programma op /usr/local zetten."
    $steps = @(
        "[ -s /usr/local/rcS.p7701bak ] || cp /etc/init.d/rc /usr/local/rcS.p7701bak && echo p7701-step-ok",
        "cp /tmp/playerd /usr/local/playerd.new && echo p7701-step-ok",
        "chmod 755 /usr/local/playerd.new && echo p7701-step-ok",
        "mv /usr/local/playerd.new /usr/local/playerd && echo p7701-step-ok",
        "ls -l /usr/local/playerd && echo p7701-step-ok"
    )
    $outs = Invoke-AxisShell $Ip $User $Password $steps
    foreach ($out in $outs) {
        if ($out -notmatch "p7701-step-ok") {
            throw "Een opdracht op het toestel is mislukt."
        }
    }
    $listed = $outs[$outs.Length - 1]
    if ($listed -notmatch [regex]::Escape("$size")) {
        throw "De grootte op het toestel komt niet overeen."
    }

    & $Log "Opstartregel zetten."
    $rc = Get-AxisText $Ip $User $Password "/etc/init.d/rc"
    $hooked = Add-BootHookText $rc
    if ($null -eq $hooked) {
        & $Log "Opstartregel stond er al."
    } else {
        Save-AxisText $Ip $User $Password "/etc/init.d/rc" $hooked "0100755"
    }

    if (Test-TcpPort $Ip 8080 800) {
        & $Log "De pagina draait nog met het vorige programma. Het toestel herstart."
        Restart-Axis $Ip $User $Password
        Start-Sleep -Seconds 8
        Wait-TcpPort $Ip 8080 180 { & $Log "Wachten op de pagina." }
    } else {
        & $Log "Pagina starten."
        $start = Invoke-AxisShell $Ip $User $Password @(
            "/usr/local/playerd -b -c /usr/local/p7701-player.url; echo p7701-step-ok"
        )
        if ($start[0] -notmatch "p7701-step-ok") {
            throw "De pagina start niet."
        }
        Wait-TcpPort $Ip 8080 40 { & $Log "Wachten op de pagina." }
    }
    & $Log "Klaar. Open http://${Ip}:8080/ en kies een wachtwoord voor de pagina."
}

function Show-InstallForm {
    Add-Type -AssemblyName System.Windows.Forms
    Add-Type -AssemblyName System.Drawing

    $here = Split-Path -Parent $PSCommandPath
    $playerGuess = [System.IO.Path]::GetFullPath((Join-Path $here "..\dist\playerd"))
    if (-not (Test-Path -LiteralPath $playerGuess)) {
        $beside = Join-Path $here "playerd"
        if (Test-Path -LiteralPath $beside) {
            $playerGuess = $beside
        }
    }

    $form = New-Object System.Windows.Forms.Form
    $form.Text = "P7701 installeren"
    $form.StartPosition = "CenterScreen"
    $form.FormBorderStyle = "FixedDialog"
    $form.MaximizeBox = $false
    $form.ClientSize = New-Object System.Drawing.Size(560, 520)
    $form.Font = New-Object System.Drawing.Font("Segoe UI", 10)

    function Add-Label([string]$Text, [int]$Y) {
        $label = New-Object System.Windows.Forms.Label
        $label.Text = $Text
        $label.Location = New-Object System.Drawing.Point(16, $Y)
        $label.AutoSize = $true
        $form.Controls.Add($label)
    }

    Add-Label "IP-adres" 16
    $script:IpBox = New-Object System.Windows.Forms.TextBox
    $ipBox = $script:IpBox
    $ipBox.Text = ""
    $ipBox.Location = New-Object System.Drawing.Point(16, 38)
    $ipBox.Width = 220
    $form.Controls.Add($ipBox)

    Add-Label "Gebruiker" 72
    $script:UserBox = New-Object System.Windows.Forms.TextBox
    $userBox = $script:UserBox
    $userBox.Text = ""
    $userBox.Location = New-Object System.Drawing.Point(16, 94)
    $userBox.Width = 220
    $form.Controls.Add($userBox)

    Add-Label "Wachtwoord" 128
    $script:PassBox = New-Object System.Windows.Forms.TextBox
    $passBox = $script:PassBox
    $passBox.UseSystemPasswordChar = $true
    $passBox.Location = New-Object System.Drawing.Point(16, 150)
    $passBox.Width = 220
    $form.Controls.Add($passBox)

    Add-Label "Programma" 184
    $script:FileBox = New-Object System.Windows.Forms.TextBox
    $fileBox = $script:FileBox
    $fileBox.Text = $playerGuess
    $fileBox.Location = New-Object System.Drawing.Point(16, 206)
    $fileBox.Width = 420
    $form.Controls.Add($fileBox)

    $browse = New-Object System.Windows.Forms.Button
    $browse.Text = "Bladeren"
    $browse.Location = New-Object System.Drawing.Point(444, 204)
    $browse.Width = 100
    $browse.Add_Click({
        $dlg = New-Object System.Windows.Forms.OpenFileDialog
        $dlg.Filter = "playerd|playerd|Alle bestanden|*.*"
        $dlg.FileName = $script:FileBox.Text
        if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
            $script:FileBox.Text = $dlg.FileName
        }
    })
    $form.Controls.Add($browse)

    $go = New-Object System.Windows.Forms.Button
    $go.Text = "Installeren"
    $go.Location = New-Object System.Drawing.Point(16, 244)
    $go.Width = 140
    $form.Controls.Add($go)

    $log = New-Object System.Windows.Forms.TextBox
    $log.Multiline = $true
    $log.ReadOnly = $true
    $log.ScrollBars = "Vertical"
    $log.Location = New-Object System.Drawing.Point(16, 286)
    $log.Size = New-Object System.Drawing.Size(528, 216)
    $log.Font = New-Object System.Drawing.Font("Consolas", 9)
    $form.Controls.Add($log)
    $script:LogBox = $log

    $go.Add_Click({
        $go.Enabled = $false
        $browse.Enabled = $false
        $log.Clear()
        try {
            Install-P7701 -Ip $script:IpBox.Text.Trim() -User $script:UserBox.Text.Trim() -Password $script:PassBox.Text -Player $script:FileBox.Text.Trim() -Log {
                param($Message)
                $script:LogBox.AppendText(("[{0}] {1}`r`n" -f (Get-Date -Format "HH:mm:ss"), $Message))
                $script:LogBox.SelectionStart = $script:LogBox.TextLength
                $script:LogBox.ScrollToCaret()
                [System.Windows.Forms.Application]::DoEvents()
            }
        } catch {
            $script:LogBox.AppendText(("[{0}] Mislukt: {1}`r`n" -f (Get-Date -Format "HH:mm:ss"), $_.Exception.Message))
            [System.Windows.Forms.MessageBox]::Show($_.Exception.Message, "P7701 installeren") | Out-Null
        } finally {
            $go.Enabled = $true
            $browse.Enabled = $true
        }
    })

    [void]$form.ShowDialog()
}

if ($SelfTest) {
    $sample = @"
# comment
#tnet:35:once:/usr/sbin/telnetd

# System initialization.
si::sysinit:/etc/init.d/rc sysinit
"@
    $enabled = Enable-TelnetText ($sample -replace "`r", "")
    if ($enabled -notmatch '(?m)^tnet:35:once:/usr/sbin/telnetd$') { throw "telnet regel niet gezet" }
    if ($null -ne (Enable-TelnetText $enabled)) { throw "telnet regel werd opnieuw gezet" }

    $rc = "echo hallo`nexit 0`n"
    $hooked = Add-BootHookText $rc
    if ($hooked -notmatch 'p7701-player start') { throw "opstartregel ontbreekt" }
    $hookLines = $hooked -split "`n"
    $startAt = 0
    $exitAt = 0
    for ($i = 0; $i -lt $hookLines.Length; $i++) {
        if ($hookLines[$i] -eq '# p7701-player start') { $startAt = $i }
        if ($hookLines[$i] -eq 'exit 0') { $exitAt = $i }
    }
    if ($startAt -ge $exitAt) { throw "opstartregel staat te laat" }
    if ($null -ne (Add-BootHookText $hooked)) { throw "opstartregel werd verdubbeld" }
    $reply = "<html><body><pre>`nWrote 626 bytes`n</pre></body></html>"
    if (-not (Test-WroteReply $reply)) { throw "opslagantwoord niet herkend" }
    Write-Output "selftest-ok"
    exit 0
}

if ($LiveTest) {
    $ip = $env:P7701_IP
    $user = $env:P7701_USER
    $pass = $env:P7701_PASS
    $tab = Get-AxisText $ip $user $pass "/etc/inittab"
    if ($tab -notmatch 'telnetd') { throw "inittab onleesbaar" }
    $out = Invoke-AxisShell $ip $user $pass @("echo p7701-telnet-ok")
    if ($out[0] -notmatch "p7701-telnet-ok") { throw "telnet antwoord ontbreekt" }
    Write-Output "livetest-ok"
    exit 0
}

if ([System.Threading.Thread]::CurrentThread.GetApartmentState() -ne "STA") {
    $exe = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    & $exe -NoProfile -STA -ExecutionPolicy Bypass -File $PSCommandPath
    exit $LASTEXITCODE
}

Show-InstallForm
