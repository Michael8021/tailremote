# Drives the real panel through UI Automation (Windows PowerShell 5.1).
#   panel.ps1 press <AutomationId> [name ...]   wait for the control, optionally under one of the names, and press it
#   panel.ps1 wait <AutomationId> [name ...]
#   panel.ps1 code <name of the copy button>    press it and print the code
#   panel.ps1 shot <file> | names | close
param([Parameter(Mandatory)][string]$Action, [Parameter(ValueFromRemainingArguments)][string[]]$Rest)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes, System.Drawing, System.Windows.Forms
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class Native {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr h, int a, out RECT r, int n);
}
'@
[void][Native]::SetProcessDPIAware()

function Wait-Until([scriptblock]$Check, [string]$What) {
    $deadline = (Get-Date).AddSeconds(25)
    while ((Get-Date) -lt $deadline) {
        $value = & $Check
        if ($value) { return $value }
        Start-Sleep -Milliseconds 100
    }
    throw "timed out: $What"
}
function Get-Panel { [Native]::FindWindowW('TailRemote.NativePanel', [NullString]::Value) }
function Find-Control([string]$Id) {
    $h = Get-Panel
    if ($h -eq [IntPtr]::Zero) { return $null }
    $condition = [Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::AutomationIdProperty, $Id)
    [Windows.Automation.AutomationElement]::FromHandle($h).FindFirst([Windows.Automation.TreeScope]::Children, $condition)
}
function Wait-Control([string]$Id, [string[]]$Names) {
    Wait-Until {
        $c = Find-Control $Id
        if ($c -and $c.Current.IsEnabled -and (-not $Names -or $Names -contains $c.Current.Name)) { $c }
    } "$Id $Names"
}
function Press($Control) { $Control.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke() }

switch ($Action) {
    'press' { Press (Wait-Control $Rest[0] ($Rest | Select-Object -Skip 1)) }
    'wait' { [void](Wait-Control $Rest[0] ($Rest | Select-Object -Skip 1)) }
    'code' {
        # Another program may hold the clipboard for a moment.
        [void](Wait-Until { try { [Windows.Forms.Clipboard]::Clear(); $true } catch { $false } } 'free clipboard')
        $copy = Wait-Control 'AssistPrimary' $Rest
        Press $copy
        $code = Wait-Until { try { $t = [Windows.Forms.Clipboard]::GetText() } catch { $t = '' }; if ($t -match '^\d{6}$') { $t } } 'code on the clipboard'
        "CODE $code"
    }
    'shot' {
        $h = Get-Panel
        [void][Native]::SetForegroundWindow($h)
        Start-Sleep -Milliseconds 900 # Card and tab animations.
        $r = New-Object Native+RECT
        [void][Native]::DwmGetWindowAttribute($h, 9, [ref]$r, 16)
        $bitmap = [Drawing.Bitmap]::new($r.R - $r.L, $r.B - $r.T)
        $g = [Drawing.Graphics]::FromImage($bitmap)
        $g.CopyFromScreen($r.L, $r.T, 0, 0, $bitmap.Size)
        New-Item -ItemType Directory -Force (Split-Path -Parent $Rest[0]) | Out-Null
        $bitmap.Save($Rest[0])
    }
    'names' {
        $h = Get-Panel
        if ($h -eq [IntPtr]::Zero) { 'no panel'; break }
        $all = [Windows.Automation.AutomationElement]::FromHandle($h).FindAll([Windows.Automation.TreeScope]::Children, [Windows.Automation.Condition]::TrueCondition)
        ($all | ForEach-Object { "$($_.Current.AutomationId)=$($_.Current.Name)" }) -join '; '
    }
    'close' { [void][Native]::PostMessageW((Get-Panel), 0x10, [IntPtr]::Zero, [IntPtr]::Zero) }
    default { throw "unknown action $Action" }
}
