# Run only on the disposable Windows CI runner, before the ordinary host starts.
param([Parameter(Mandatory)][string]$Exe)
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
    $bytes = [IO.File]::ReadAllBytes($target)
    $text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    $at = $text.IndexOf("$([char]0xBD)$([char]0x04)$([char]0xEF)$([char]0xFE)$([char]0)$([char]0)$([char]1)$([char]0)", [StringComparison]::Ordinal)
    if ($at -lt 0) { throw 'No version in the exe' }
    [Array]::Clear($bytes, $at + 8, 8)
    $bytes[$at + 10] = 1 # 1.0.0.0
    [IO.File]::WriteAllBytes($older, $bytes)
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
            if ((Get-Date) -gt $deadline) { throw "Timed out: $What" }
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
        (Test-Path -LiteralPath $A) -and (Get-FileHash -LiteralPath $A).Hash -eq (Get-FileHash -LiteralPath $B).Hash
    }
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
    $panel = Wait-Window 'TailRemote.NativePanel' $target
    $h = Wait-Window 'TailRemoteHost' $target
    [void][Assist.Window]::PostMessageW($panel, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
    [void][Assist.Window]::PostMessageW($h, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
    Wait-For 'the app to quit' { !(Get-Process TailRemote -ErrorAction Ignore) }
    Start-ScheduledTask TailRemote # As at login.
    $h = Wait-Window 'TailRemoteHost' $standing
    [void][Assist.Window]::PostMessageW($h, 0x8004, [IntPtr]::Zero, [IntPtr]::Zero)
    Wait-For 'the copy to uninstall itself' { !(Get-Task) -and !(Test-Path (Split-Path $standing)) }
    # Uninstalling leaves nothing, whatever the folder is called and whatever is turned on.
    $gone = Join-Path (New-Item -ItemType Directory (Join-Path $env:RUNNER_TEMP 'A & B %TEMP% ^ (1)!')).FullName 'TailRemote (1).exe'
    Copy-Item -LiteralPath $target -Destination $gone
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
    $h = Wait-Window 'TailRemoteHost' $gone
    [void][Assist.Window]::PostMessageW($h, 0x8004, [IntPtr]::Zero, [IntPtr]::Zero)
    Wait-For 'the exe to delete itself' { !(Test-Path -LiteralPath $gone) }
    if ((Get-Task) -or (Get-Unlock)) { throw 'It would still start by itself' }
    foreach ($left in $gone, (Split-Path $standing), 'HKLM:\Software\TailRemote', "$env:ProgramData\TailRemote", "$env:LOCALAPPDATA\TailRemote", 'HKCU:\Software\TailRemote') {
        if (Test-Path -LiteralPath $left) { throw "Left behind: $left" }
    }
    if (!(Test-Path -LiteralPath $target)) { throw 'It deleted another exe' }
    Write-Host 'Verified taking over from an older exe, starting by itself, quitting and uninstalling'
} finally {
    if (Find-AssistRule) { $policy.Rules.Remove($name) }
}
