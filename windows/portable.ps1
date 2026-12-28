# Turns the release ZIP into one exe that carries the web client itself (see Server::embedded).
param([Parameter(Mandatory)][string]$Zip, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class PortableResource {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr BeginUpdateResourceW(string file, bool deleteExisting);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool UpdateResourceW(IntPtr update, IntPtr type, string name, ushort language, byte[] data, uint size);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool EndUpdateResourceW(IntPtr update, bool discard);
}
'@
$stage = Join-Path ([IO.Path]::GetTempPath()) ('portable-' + [Guid]::NewGuid().ToString('N'))
try {
    Expand-Archive -LiteralPath $Zip -DestinationPath $stage
    $bundle = Join-Path $stage 'TailRemote'
    $web = Join-Path $bundle 'Web'
    $files = @(Get-ChildItem -LiteralPath $web -File -Recurse | ForEach-Object {
        @{ Path = $_.FullName; Name = $_.FullName.Substring($web.Length + 1) }
    })
    $files += foreach ($doc in 'LICENSE', 'THIRD_PARTY_LICENSES.md') { @{ Path = (Join-Path $bundle $doc); Name = $doc } }
    Copy-Item -LiteralPath (Join-Path $bundle 'TailRemote.exe') -Destination $Out -Force
    $update = [PortableResource]::BeginUpdateResourceW((Resolve-Path -LiteralPath $Out).Path, $false)
    if ($update -eq [IntPtr]::Zero) { throw 'BeginUpdateResource failed' }
    foreach ($file in $files) {
        $name = 'WEB_' + ($file.Name.ToUpperInvariant() -replace '[^A-Z0-9]', '_')
        $data = [IO.File]::ReadAllBytes($file.Path)
        if (-not [PortableResource]::UpdateResourceW($update, [IntPtr]10, $name, 0, $data, $data.Length)) { throw "Embedding $name failed" }
    }
    if (-not [PortableResource]::EndUpdateResourceW($update, $false)) { throw 'EndUpdateResource failed' }
    "$Out $((Get-Item -LiteralPath $Out).Length) bytes, $($files.Count) files embedded"
} finally {
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
}
