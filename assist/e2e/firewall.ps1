# Run only on the disposable Windows CI runner, before the ordinary host starts.
param([Parameter(Mandatory)][string]$Exe, [Parameter(Mandatory)][string]$Setup)
$ErrorActionPreference = 'Stop'
$dir = Join-Path $env:RUNNER_TEMP 'Portable Assist'
$name = 'TailRemote Assist (UDP)'
$old = 'TailRemote Assist (Private LAN UDP)' # What earlier versions left behind.
$policy = New-Object -ComObject HNetCfg.FwPolicy2
function Find-AssistRule {
    @($policy.Rules | Where-Object { $_.Name -eq $name })
}
if (Find-AssistRule) { throw 'Expected a clean runner' }
New-Item -ItemType Directory $dir | Out-Null
New-NetFirewallRule -DisplayName $old -Direction Inbound -Action Allow -Protocol UDP -Profile Private | Out-Null
$target = Join-Path $dir 'TailRemote.exe'
Copy-Item -LiteralPath $Exe -Destination $target
try {
    foreach ($attempt in 1..3) {
        if ($attempt -eq 3) {
            $moved = Join-Path $env:RUNNER_TEMP 'Moved Assist'
            Move-Item -LiteralPath $dir -Destination $moved
            $target = Join-Path $moved 'TailRemote.exe'
        }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $p = Start-Process -FilePath $target -ArgumentList '--sync-assist-firewall' -PassThru
        if (!$p.WaitForExit(15000)) { throw 'Firewall helper timeout' }
        $timer.Stop()
        $rules = @(Find-AssistRule)
        if ($p.ExitCode -ne 0 -or $rules.Count -ne 1) {
            throw "Attempt $attempt exit $($p.ExitCode), rules $($rules.Count)"
        }
        if ($policy.Rules | Where-Object { $_.Name -eq $old }) { throw 'The old rule is still there' }
        $r = $rules[0]
        if ($r.ApplicationName -ne $target -or !$r.Enabled -or $r.Direction -ne 1 -or
            $r.Action -ne 1 -or $r.Protocol -ne 17 -or $r.EdgeTraversal -or
            $r.RemoteAddresses -ne '*' -or ($r.Profiles -band 7) -ne 7 -or
            $r.LocalPorts -notin @('*','',$null) -or $r.RemotePorts -notin @('*','',$null)) {
            throw "Unexpected firewall scope on attempt $attempt"
        }
        Write-Host "Verified UDP rule on attempt $attempt in $($timer.ElapsedMilliseconds) ms"
    }
    # A newer exe takes over from an older one, and quitting takes the firewall rule along.
    Add-Type -Namespace Assist -Name Window -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
[DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
'@
    function Wait-Window([string]$Class, [string]$Path) {
        $deadline = (Get-Date).AddSeconds(25)
        while ((Get-Date) -lt $deadline) {
            $h = [Assist.Window]::FindWindowW($Class, [NullString]::Value)
            [uint32]$id = 0
            [void][Assist.Window]::GetWindowThreadProcessId($h, [ref]$id)
            if ($id -and (Get-Process -Id $id -ErrorAction SilentlyContinue).Path -eq $Path) { return $h }
            Start-Sleep -Milliseconds 200
        }
        throw "No $Class of $Path"
    }
    # The same exe with a lower number in its version (VS_FIXEDFILEINFO).
    $older = Join-Path (New-Item -ItemType Directory (Join-Path $env:RUNNER_TEMP 'Old Assist')).FullName 'TailRemote.exe'
    function Find-Bytes([byte[]]$Bytes, [byte[]]$What) {
        $latin = [Text.Encoding]::GetEncoding(28591)
        $at = $latin.GetString($Bytes).IndexOf($latin.GetString($What), [StringComparison]::Ordinal)
        if ($at -lt 0) { throw 'Not found in the exe' }
        $at
    }
    function Save-Older([string]$From, [string]$To) {
        $bytes = [IO.File]::ReadAllBytes($From)
        $at = Find-Bytes $bytes (0xBD, 0x04, 0xEF, 0xFE, 0, 0, 1, 0)
        [Array]::Clear($bytes, $at + 8, 8)
        $bytes[$at + 10] = 1 # 1.0.0.0
        [IO.File]::WriteAllBytes($To, $bytes)
    }
    Save-Older $target $older
    $first = Start-Process -FilePath $older -PassThru
    [void](Wait-Window 'TailRemoteHost' $older)
    [void](Wait-Window 'TailRemote.NativePanel' $older)
    $p = Start-Process -FilePath $target -PassThru
    $h = Wait-Window 'TailRemoteHost' $target
    $panel = Wait-Window 'TailRemote.NativePanel' $target
    if (!$first.HasExited -or (Get-Process TailRemote | Where-Object Path -eq $older)) { throw 'The older app is still running' }
    Start-Sleep 3
    if ($policy.Rules | Where-Object { $_.Name -like 'TailRemote (*' }) { throw 'A port was opened that nobody asked for' }
    [void][Assist.Window]::PostMessageW($panel, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
    [void][Assist.Window]::PostMessageW($h, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
    if (!$p.WaitForExit(20000)) { $p.Kill(); throw 'The app did not quit' }
    if (Find-AssistRule) { throw 'The rule is still there after quitting' }
    # It starts by itself only when asked to, and then from a copy that only administrators can change.
    function Wait-For([string]$What, [scriptblock]$Check) {
        $deadline = (Get-Date).AddSeconds(40)
        while (!(& $Check)) {
            if ((Get-Date) -gt $deadline) { Show-Stuck; throw "Timed out: $What" }
            Start-Sleep -Milliseconds 200
        }
    }
    function Press([string]$Id) {
        powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot/panel.ps1" press $Id
        if ($LASTEXITCODE) { throw "Cannot press $Id" }
    }
    function Get-Task { Get-ScheduledTask -TaskName TailRemote -ErrorAction Ignore }
    function Get-Unlock { Get-CimInstance Win32_Service -Filter "Name='TailRemote'" }
    $standing = "$env:ProgramFiles\TailRemote Single\TailRemote.exe"
    # The service, and the host it starts at the desktop.
    function Test-Unlock {
        $service = Get-Unlock
        $service -and $service.State -eq 'Running' -and $service.PathName -eq "`"$standing`" --service" -and
            (Get-Process TailRemote -ErrorAction Ignore | Where-Object { $_.Path -eq $standing -and $_.SessionId })
    }
    function Test-Same([string]$A, [string]$B) {
        (Get-FileHash -LiteralPath $A -ErrorAction Ignore).Hash -eq (Get-FileHash -LiteralPath $B).Hash # It may be changing just now.
    }
    # What an app that does not go on is doing: its windows, with the text of a message nobody closed, and its threads.
    function Show-Stuck {
        Get-CimInstance Win32_Process -Filter "Name like '%TailRemote%' or Name like '%setup%'" | Format-List ProcessId, CommandLine, CreationDate | Out-String | Write-Host
        try { Write-Host "update: $((Invoke-Host '/api/status').update | ConvertTo-Json -Compress)" } catch { Write-Host "no answer: $_" }
        Get-ChildItem "$env:windir\Temp" -Filter 'TailRemoteUpdate*' | Get-ChildItem -Recurse | ForEach-Object { Write-Host "$($_.FullName) $($_.Length)" }
        Get-Content "$env:RUNNER_TEMP\site.log" -Tail 5 -ErrorAction Ignore | ForEach-Object { Write-Host "site: $_" }
        $cdb = "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\cdb.exe"
        Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
        foreach ($p in Get-Process *TailRemote*, *setup* -ErrorAction Ignore) {
            $mine = [Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::ProcessIdProperty, $p.Id)
            [Windows.Automation.AutomationElement]::RootElement.FindAll('Children', $mine) | ForEach-Object {
                Write-Host "window of $($p.Id) '$($_.Current.ClassName)' '$($_.Current.Name)'"
                if ($_.Current.ClassName -eq '#32770') {
                    $_.FindAll('Descendants', [Windows.Automation.Condition]::TrueCondition) | ForEach-Object { Write-Host "  '$($_.Current.Name)'" }
                }
            }
            if (Test-Path $cdb) { & $cdb -pv -p $p.Id -c '~*k 30; qd' 2>&1 | Where-Object { $_ -notmatch 'NatVis|Repositor|Nuget' } | Out-Host }
        }
    }
    function Stop-App([string]$Path) {
        [void][Assist.Window]::PostMessageW((Wait-Window 'TailRemote.NativePanel' $Path), 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
        [void][Assist.Window]::PostMessageW((Wait-Window 'TailRemoteHost' $Path), 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
        Wait-For 'the app to quit' { !(Get-Process TailRemote -ErrorAction Ignore) }
    }
    # Everything an app can leave on a PC. Somewhere new to write to belongs in here.
    function Get-Traces {
        $software = 'Software\Microsoft\Windows\CurrentVersion'
        $names = {
            param($Kind, $Path, $Filter = '*')
            Get-ChildItem -LiteralPath $Path -Force -ErrorAction Ignore | Where-Object Name -like $Filter | ForEach-Object { "$Kind $($_.Name)" }
        }
        @(
            Get-CimInstance Win32_Service | ForEach-Object { 'service ' + ($_.Name -replace '_[0-9a-f]{4,}$') }
            Get-ScheduledTask -TaskPath '\' -ErrorAction Ignore | ForEach-Object { "task $($_.TaskName)" }
            $policy.Rules | ForEach-Object { "firewall $($_.Name)" }
            Get-ChildItem Cert:\LocalMachine\TrustedPublisher | ForEach-Object { "publisher $($_.Thumbprint)" }
            Get-PnpDevice -Class Display -ErrorAction Ignore | ForEach-Object { "device $($_.InstanceId)" }
            pnputil /enum-drivers | Select-String '\.inf' | ForEach-Object { "driver $("$_".Trim())" }
            & $names 'drive' "$env:SystemDrive\"
            foreach ($path in $env:ProgramFiles, $env:ProgramData, $env:LOCALAPPDATA, $env:APPDATA, "$env:PUBLIC\Desktop",
                "$env:ProgramData\Microsoft\Windows\Start Menu\Programs") { & $names $path $path }
            foreach ($path in $env:TEMP, "$env:windir\Temp") { & $names $path $path '*TailRemote*' }
            foreach ($path in 'HKLM:\Software', 'HKCU:\Software', "HKLM:\$software\Uninstall") { & $names $path $path }
            foreach ($path in "HKLM:\$software\Run", "HKCU:\$software\Run", "HKLM:\$software\Policies\System",
                'HKLM:\System\CurrentControlSet\Control\Session Manager\Environment') {
                $key = Get-Item -LiteralPath $path -ErrorAction Ignore
                if ($key) { $key.GetValueNames() | ForEach-Object { "$path $_ = $($key.GetValue($_))" } }
            }
        ) | Where-Object { $_ -notmatch '[ \\]Mozilla$' } | Sort-Object -Unique # The Firefox of GitHub's machines wakes up on its own.
    }
    function Assert-NoTraces([string[]]$Before, [string]$What) {
        $deadline = (Get-Date).AddSeconds(40)
        do {
            Start-Sleep 1
            $changes = @(Compare-Object $Before (Get-Traces) | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" })
        } while ($changes -and (Get-Date) -lt $deadline)
        if ($changes) { throw "Uninstalling $What did not put everything back:`n$($changes -join "`n")" }
        Write-Host "Uninstalling $What left no trace"
    }
    function Invoke-Host([string]$Path, $Body) {
        $key = @{ 'X-TailRemote-Local' = (Get-Content -Raw "$env:ProgramData\TailRemote\local.key").Trim(); Origin = 'http://127.0.0.1:17581' }
        $more = if ($Body) { @{ Method = 'Post'; Body = $Body; ContentType = 'application/json' } } else { @{} }
        Invoke-RestMethod "http://127.0.0.1:17581$Path" -Headers $key -TimeoutSec 90 @more
    }
    function Wait-Host { Wait-For 'the service to answer' { try { (Invoke-Host '/api/status').remoteUnlock } catch { } } }
    function Test-Driver { Get-PnpDevice -Class Display -ErrorAction Ignore | Where-Object HardwareID -contains 'Root\MttVDD' }
    # A new download next to the older one takes its place and its name, and leaves other files alone.
    $downloads = (New-Item -ItemType Directory (Join-Path $env:RUNNER_TEMP 'Downloads')).FullName
    $plain = Join-Path $downloads 'TailRemote.exe'
    Copy-Item -LiteralPath $older -Destination $plain
    Copy-Item -LiteralPath $older -Destination "$downloads\TailRemote (1).exe"
    Copy-Item -LiteralPath $older -Destination "$downloads\TailRemote mine.exe"
    Set-Content -LiteralPath "$downloads\TailRemote (7).exe" 'something else'
    Start-Process -FilePath $plain
    [void](Wait-Window 'TailRemote.NativePanel' $plain)
    Copy-Item -LiteralPath $target -Destination "$downloads\TailRemote (2).exe"
    Start-Process -FilePath "$downloads\TailRemote (2).exe"
    Wait-For 'the new download to take the place of the old one' { Test-Same $plain $target }
    [void](Wait-Window 'TailRemote.NativePanel' $plain)
    $left = (Get-ChildItem $downloads | Sort-Object Name).Name -join ', '
    if ($left -ne 'TailRemote (7).exe, TailRemote mine.exe, TailRemote.exe') { throw "Unexpected files: $left" }
    Stop-App $plain
    # Updating from the window. This copy asks a server on this machine instead of the real one.
    $url = "https://$env:TAILREMOTE_ASSIST_SERVER/assist/latest.json"
    $local = 'http://127.0.0.1:18080/latest.json'
    if ($local.Length -gt $url.Length) { throw 'No room for the address' }
    function Set-Server([string]$Path) {
        $bytes = [IO.File]::ReadAllBytes($Path)
        [Text.Encoding]::Unicode.GetBytes($local.PadRight($url.Length, [char]0)).CopyTo($bytes, (Find-Bytes $bytes ([Text.Encoding]::Unicode.GetBytes($url))))
        [IO.File]::WriteAllBytes($Path, $bytes)
    }
    Copy-Item -LiteralPath $older -Destination $plain
    Set-Server $plain
    $site = (New-Item -ItemType Directory (Join-Path $env:RUNNER_TEMP 'site')).FullName
    Copy-Item -LiteralPath $target -Destination "$site\download"
    Copy-Item -LiteralPath $Setup -Destination "$site\setup"
    function Set-Latest([string]$Hash) {
        function Get-Entry([string]$File, [string]$Hash) { @{ version = $env:FULL_VERSION; urls = @("http://127.0.0.1:18080/$File"); sha256 = $Hash } }
        @{ platforms = @{ 'windows-x64' = Get-Entry download $Hash; 'windows-x64-setup' = Get-Entry setup (Get-FileHash -LiteralPath $Setup).Hash } } |
            ConvertTo-Json -Depth 5 | Set-Content "$site\latest.json"
    }
    $server = Start-Process python -ArgumentList '-m', 'http.server', '18080', '--bind', '127.0.0.1', '--directory', "`"$site`"" -PassThru -RedirectStandardError "$env:RUNNER_TEMP\site.log"
    function Update-App {
        Press FooterVersion
        Wait-For 'the question whether to update' { [Assist.Window]::FindWindowW('#32770', 'TailRemote') -ne [IntPtr]::Zero }
        Start-Sleep -Milliseconds 500
        [void][Assist.Window]::PostMessageW([Assist.Window]::FindWindowW('#32770', 'TailRemote'), 0x466, [IntPtr]1001, [IntPtr]::Zero) # TDM_CLICK_BUTTON
    }
    try {
        Set-Latest ('0' * 64)
        Start-Process -FilePath $plain
        [void](Wait-Window 'TailRemote.NativePanel' $plain)
        Update-App
        Wait-For 'the wrong download' { Select-String -LiteralPath "$env:RUNNER_TEMP\site.log" -SimpleMatch 'GET /download' -Quiet }
        Wait-For 'the wrong download to be thrown away' { !(Get-ChildItem "$env:windir\Temp" -Filter 'TailRemoteUpdate*') }
        if (Test-Same $plain $target) { throw 'It installed something that is not what the server announced' }
        Stop-App $plain
        Set-Latest (Get-FileHash -LiteralPath $target).Hash
        Start-Process -FilePath $plain
        [void](Wait-Window 'TailRemote.NativePanel' $plain)
        Update-App
        Wait-For 'the update' { Test-Same $plain $target }
        [void](Wait-Window 'TailRemote.NativePanel' $plain)
        Wait-For 'the update to clean up' { !(Get-ChildItem "$env:windir\Temp" -Filter 'TailRemoteUpdate*') }
        Stop-App $plain
        # The installed app, by its installer.
        $installed = "$env:ProgramFiles\TailRemote\TailRemote.exe"
        function Invoke-Setup([string]$File, [string[]]$Arguments) {
            $p = Start-Process -FilePath $File -ArgumentList $Arguments -PassThru
            if (!$p.WaitForExit(90000) -or $p.ExitCode) { throw "$File $Arguments failed: $($p.ExitCode)" }
        }
        # What the single exe above left, as nobody uninstalled it.
        Remove-Item 'HKLM:\Software\TailRemote', 'HKCU:\Software\TailRemote', "$env:ProgramData\TailRemote", "$env:LOCALAPPDATA\TailRemote" -Recurse -Force -ErrorAction Ignore
        $before = Get-Traces
        Invoke-Setup $Setup '/VERYSILENT', '--open-panel', '--no-remote-unlock'
        Stop-App $installed
        function Test-InstalledTask {
            $task = Get-Task
            $task -and $task.Actions[0].Execute -eq $installed -and $task.Actions[0].Arguments -eq '--tray' -and $task.Principal.RunLevel -eq 'Highest'
        }
        if (!(Test-InstalledTask)) { throw 'The installed app does not start at login with administrator rights' }
        # Earlier versions started from the Run key.
        $run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
        Unregister-ScheduledTask TailRemote -Confirm:$false
        if (!(Test-Path $run)) { New-Item $run | Out-Null } # Not on every runner.
        Set-ItemProperty $run TailRemote "`"$installed`" --tray"
        Start-Process -FilePath $installed
        [void](Wait-Window 'TailRemote.NativePanel' $installed)
        Wait-For 'the Run key to become a task' { (Test-InstalledTask) -and !(Get-ItemProperty $run).TailRemote }
        Press Login
        Wait-For 'the login task to go' { !(Get-Task) }
        Start-Sleep 3 # The window notices.
        Press Login
        Wait-For 'the login task to come back' { Test-InstalledTask }
        Stop-App $installed
        Start-ScheduledTask TailRemote # As at login.
        [void][Assist.Window]::PostMessageW((Wait-Window 'TailRemoteHost' $installed), 0x8003, [IntPtr]::Zero, [IntPtr]::Zero)
        Stop-App $installed
        $released = (Get-FileHash -LiteralPath $installed).Hash
        Save-Older $installed $installed
        Set-Server $installed
        Start-Process -FilePath $installed
        [void](Wait-Window 'TailRemote.NativePanel' $installed)
        Update-App
        Wait-For 'the update of the installed app' { (Get-FileHash -LiteralPath $installed -ErrorAction Ignore).Hash -eq $released }
        if (!(Test-InstalledTask)) { throw 'The update lost the login task' }
        Stop-App $installed
        # Uninstalling from the tray menu, with everything turned on, leaves nothing.
        Start-Process -FilePath $installed
        [void](Wait-Window 'TailRemote.NativePanel' $installed)
        Press RemoteUnlock
        Wait-For 'remote unlock of the installed app' { (Get-Unlock).State -eq 'Running' }
        # Without a screen, connecting adds a virtual one. It goes again when there is another screen.
        function Show-Screens([string]$When) {
            $s = Invoke-Host '/api/status'
            Write-Host "$When, headless $($s.headless): $($s.displays | ConvertTo-Json -Compress)"
            $s
        }
        Wait-Host
        $s = Show-Screens 'With a screen'
        if ($s.headless) { throw 'There is a screen' }
        $new = '{"width":2560,"height":1440,"hiDPI":false,"auto":true}'
        if ((Invoke-Host '/api/displays' $new).isVirtual -or (Test-Driver)) {
            throw 'Added a screen next to another one'
        }
        $publishers = "$((Get-ChildItem Cert:\LocalMachine\TrustedPublisher).Thumbprint)"
        $cards = @(Get-PnpDevice -Class Display -Status OK)
        $cards | Disable-PnpDevice -Confirm:$false
        $problem = $null
        try {
            Start-Sleep 5
            $s = Show-Screens 'Without a screen'
            if (!$s.headless) { throw 'Not noticed that there is no screen' }
            $timer = [Diagnostics.Stopwatch]::StartNew()
            $d = Invoke-Host '/api/displays' $new
            Write-Host "Added in $($timer.Elapsed.TotalSeconds) s: $($d | ConvertTo-Json -Compress)"
            if ("$((Get-ChildItem Cert:\LocalMachine\TrustedPublisher).Thumbprint)" -ne $publishers) { throw 'The publisher is still trusted' }
            if (@((Invoke-Host '/api/status').displays).Count -ne 1) { throw 'Another screen is left next to it' }
            if (!$d.isVirtual -or !$d.primary -or $d.pixelWidth -ne 2560 -or $d.pixelHeight -ne 1440) { throw 'Not the screen asked for' }
            Start-Sleep 12
            $s = Show-Screens 'With the virtual screen'
            if ($s.headless -or !($s.displays | Where-Object isVirtual)) { throw 'The only screen went away' }
            if (@($s.displays).Count -ne 1) { throw 'Another screen came back next to it' }
        } catch { $problem = $_ } finally { $cards | Enable-PnpDevice -Confirm:$false }
        if ($problem) { Start-Sleep 5; [void](Show-Screens "After '$problem'"); throw $problem }
        Wait-For 'the virtual screen to give way' {
            $all = (Invoke-Host '/api/status').displays
            $all -and !($all | Where-Object isVirtual)
        }
        [void](Show-Screens 'With the screen back')
        [void][Assist.Window]::PostMessageW((Wait-Window 'TailRemoteHost' $installed), 0x8004, [IntPtr]::Zero, [IntPtr]::Zero)
        Assert-NoTraces $before 'the installed app'
    } finally { Stop-Process $server }
    Start-Process -FilePath $older
    [void](Wait-Window 'TailRemote.NativePanel' $older)
    if ((Get-Task) -or (Get-Unlock) -or (Test-Path $standing)) { throw 'It starts by itself without being asked' }
    Press Login
    Wait-For 'the login task' { Get-Task }
    $task = Get-Task
    if ($task.Actions[0].Execute -ne $standing -or $task.Actions[0].Arguments -ne '--tray' -or $task.Principal.RunLevel -ne 'Highest' -or
        $task.Settings.ExecutionTimeLimit -ne 'PT0S' -or $task.Settings.DisallowStartIfOnBatteries) { throw "Unexpected task: $(Export-ScheduledTask TailRemote)" }
    if (!(Test-Same $standing $older)) { throw 'The copy is not this exe' }
    $writers = (Get-Acl $standing).Access + (Get-Acl (Split-Path $standing)).Access |
        Where-Object { $_.IdentityReference -notmatch 'SYSTEM|Administrators' -and $_.FileSystemRights -band [Security.AccessControl.FileSystemRights]'Write, Delete' }
    if ($writers) { throw "Others can change the copy: $($writers.IdentityReference)" }
    Press RemoteUnlock
    Wait-For 'remote unlock' { Test-Unlock }
    [void](Wait-Window 'TailRemoteHost' $older)
    # Opening a newer exe brings the copy along.
    Start-Process -FilePath $target
    [void](Wait-Window 'TailRemote.NativePanel' $target)
    Wait-For 'the newer copy' { (Test-Same $standing $target) -and (Test-Unlock) }
    Press RemoteUnlock
    Wait-For 'remote unlock to go' { !(Get-Unlock) }
    if ($policy.Rules | Where-Object { $_.Name -like 'TailRemote (*' }) { throw 'The rules of the service are still there' }
    Start-Sleep 3 # The app takes over from the service.
    Stop-App $target
    Start-ScheduledTask TailRemote # As at login.
    $h = Wait-Window 'TailRemoteHost' $standing
    [void][Assist.Window]::PostMessageW($h, 0x8004, [IntPtr]::Zero, [IntPtr]::Zero)
    Wait-For 'the copy to uninstall itself' { !(Get-Task) -and !(Test-Path (Split-Path $standing)) }
    # Uninstalling leaves nothing, whatever the folder is called and whatever is turned on.
    $gone = Join-Path (New-Item -ItemType Directory (Join-Path $env:RUNNER_TEMP 'A & B %TEMP% ^ (1)!')).FullName 'TailRemote (1).exe'
    Copy-Item -LiteralPath $target -Destination $gone
    $before = Get-Traces
    $p = Start-Process -FilePath $gone -PassThru
    $h = Wait-Window 'TailRemoteHost' $gone
    [void](Wait-Window 'TailRemote.NativePanel' $gone)
    Start-Sleep 2
    if (!(Test-Path "$env:ProgramData\TailRemote")) { throw 'No settings to clear, so this proves nothing' }
    Press Login
    Wait-For 'the login task' { Get-Task }
    Press RemoteUnlock
    Wait-For 'remote unlock' { Test-Unlock }
    Wait-For 'the first app to quit' { $p.HasExited }
    Wait-Host
    if (!(Invoke-Host '/api/displays' '{"width":1920,"height":1080}').isVirtual -or !(Test-Driver)) { throw 'No virtual display' }
    $h = Wait-Window 'TailRemoteHost' $gone
    [void][Assist.Window]::PostMessageW($h, 0x8004, [IntPtr]::Zero, [IntPtr]::Zero)
    Wait-For 'the exe to delete itself' { !(Test-Path -LiteralPath $gone) }
    Assert-NoTraces $before 'the single exe'
    if (!(Test-Path -LiteralPath $target)) { throw 'It deleted another exe' }
    Write-Host 'Verified taking over from an older exe, a new download, an update, starting by itself, quitting and uninstalling'
} finally {
    if (Find-AssistRule) { $policy.Rules.Remove($name) }
}
