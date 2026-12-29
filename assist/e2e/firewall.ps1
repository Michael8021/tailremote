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
} finally {
    if (Find-AssistRule) { $policy.Rules.Remove($name) }
}
