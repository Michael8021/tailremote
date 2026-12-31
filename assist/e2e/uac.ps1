# uac.ps1 ask <file>    Has a program without administrator rights ask Windows for them, to write the file.
# uac.ps1 rights        Who runs the session, and what an ended one left. Only for machines nobody uses.
param([string]$Action, [string]$File)
$ErrorActionPreference = 'Stop'
if ($Action -eq 'ask') {
    $policy = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System'
    Set-ItemProperty $policy ConsentPromptBehaviorAdmin 2 # Yes or no, on the desktop that programs cannot reach.
    Set-ItemProperty $policy PromptOnSecureDesktop 1
    # Windows never asks the built-in administrator, who runs these machines.
    $password = ConvertTo-SecureString "Aa1!$([guid]::NewGuid())" -AsPlainText -Force
    New-LocalUser TailRemoteTest -Password $password | Out-Null
    Add-LocalGroupMember -SID S-1-5-32-544 -Member TailRemoteTest
    $run = "Start-Process cmd -Verb RunAs -ArgumentList '/c echo yes> ""$File""'"
    Start-Process powershell -Credential ([pscredential]::new("$env:COMPUTERNAME\TailRemoteTest", $password)) -WorkingDirectory $env:SystemRoot `
        -ArgumentList "-NoProfile -WindowStyle Hidden -EncodedCommand $([Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($run)))"
    for ($i = 0; $i -lt 60 -and !(Get-Process consent -ErrorAction Ignore); $i++) { Start-Sleep -Milliseconds 250 }
    Write-Output "EnableLUA $((Get-ItemProperty $policy).EnableLUA), consent $([bool](Get-Process consent -ErrorAction Ignore))"
    Start-Sleep 2
} else {
    Get-CimInstance Win32_Process -Filter "Name='TailRemote.exe'" | ForEach-Object {
        $owner = Invoke-CimMethod -InputObject $_ -MethodName GetOwner
        Write-Output "process $($owner.User) $($_.CommandLine)"
    }
    Get-Service TailRemote* | ForEach-Object { Write-Output "service $($_.Name)" }
    Get-ChildItem $env:ProgramFiles -Filter 'TailRemote*' | ForEach-Object { Write-Output "folder $($_.Name)" }
    (New-Object -ComObject HNetCfg.FwPolicy2).Rules | Where-Object Name -like 'TailRemote*' | ForEach-Object { Write-Output "rule $($_.Name) $($_.ApplicationName)" }
}
