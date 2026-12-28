# Run only on the disposable Windows CI runner, before the ordinary host starts.
param([Parameter(Mandatory)][string]$Zip)
$ErrorActionPreference = 'Stop'
$dir = Join-Path $env:RUNNER_TEMP 'Portable Assist'
$name = 'TailRemote Assist (Private LAN UDP)'
$policy = New-Object -ComObject HNetCfg.FwPolicy2
function Find-AssistRule {
    @($policy.Rules | Where-Object { $_.Name -eq $name })
}
if (Find-AssistRule) { throw 'Expected a clean runner' }
Expand-Archive -LiteralPath $Zip -DestinationPath $dir
$exe = (Get-ChildItem $dir -Filter TailRemote.exe -Recurse -File).FullName
try {
    foreach ($attempt in 1..3) {
        if ($attempt -eq 3) {
            $moved = Join-Path $env:RUNNER_TEMP 'Moved Assist'
            Move-Item -LiteralPath $dir -Destination $moved
            $exe = (Get-ChildItem $moved -Filter TailRemote.exe -Recurse -File).FullName
        }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $p = Start-Process -FilePath $exe -ArgumentList '--sync-assist-lan' -PassThru
        if (!$p.WaitForExit(15000)) { throw 'Firewall helper timeout' }
        $timer.Stop()
        $rules = @(Find-AssistRule)
        if ($p.ExitCode -ne 0 -or $rules.Count -ne 1) {
            throw "Attempt $attempt exit $($p.ExitCode), rules $($rules.Count)"
        }
        $r = $rules[0]
        if ($r.ApplicationName -ne $exe -or !$r.Enabled -or $r.Direction -ne 1 -or
            $r.Action -ne 1 -or $r.Protocol -ne 17 -or $r.Profiles -ne 2 -or
            $r.RemoteAddresses -ne 'LocalSubnet' -or $r.EdgeTraversal -or
            $r.LocalPorts -notin @('*','',$null) -or $r.RemotePorts -notin @('*','',$null)) {
            throw "Unexpected firewall scope on attempt $attempt"
        }
        Write-Host "Verified private LAN UDP rule on attempt $attempt in $($timer.ElapsedMilliseconds) ms"
    }
} finally {
    if (Find-AssistRule) { $policy.Rules.Remove($name) }
}
