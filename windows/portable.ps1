# Turns the release ZIP into one exe that carries the web client itself (see Server::embedded) and asks
# for administrator rights: without them Windows drops all remote input while such a window is in front.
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
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool UpdateResourceW(IntPtr update, IntPtr type, IntPtr name, ushort language, byte[] data, uint size);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool EndUpdateResourceW(IntPtr update, bool discard);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr LoadLibraryExW(string file, IntPtr reserved, uint flags);
    [DllImport("kernel32.dll")] static extern bool FreeLibrary(IntPtr module);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr FindResourceExW(IntPtr module, IntPtr type, IntPtr name, ushort language);
    [DllImport("kernel32.dll")] static extern IntPtr LoadResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32.dll")] static extern IntPtr LockResource(IntPtr data);
    [DllImport("kernel32.dll")] static extern int SizeofResource(IntPtr module, IntPtr resource);
    const ushort Language = 1033; // Where the linker puts it.
    public static string Manifest(string file) {
        IntPtr module = LoadLibraryExW(file, IntPtr.Zero, 2); // LOAD_LIBRARY_AS_DATAFILE
        if (module == IntPtr.Zero) throw new Exception("Cannot open " + file);
        try {
            IntPtr found = FindResourceExW(module, (IntPtr)24, (IntPtr)1, Language);
            if (found == IntPtr.Zero) throw new Exception("No manifest");
            byte[] data = new byte[SizeofResource(module, found)];
            Marshal.Copy(LockResource(LoadResource(module, found)), data, 0, data.Length);
            return System.Text.Encoding.UTF8.GetString(data);
        } finally { FreeLibrary(module); }
    }
    public static bool SetManifest(IntPtr update, string text) {
        byte[] data = new System.Text.UTF8Encoding(false).GetBytes(text);
        return UpdateResourceW(update, (IntPtr)24, (IntPtr)1, Language, data, (uint)data.Length);
    }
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
    $exe = (Resolve-Path -LiteralPath $Out).Path
    # "highest", not "require": somebody without an administrator account can still open it.
    $level = "level=(['`"])asInvoker\1"
    $manifest = [PortableResource]::Manifest($exe)
    if ([regex]::Matches($manifest, $level).Count -ne 1) { throw "Unexpected manifest: $manifest" }
    $update = [PortableResource]::BeginUpdateResourceW($exe, $false)
    if ($update -eq [IntPtr]::Zero) { throw 'BeginUpdateResource failed' }
    foreach ($file in $files) {
        $name = 'WEB_' + ($file.Name.ToUpperInvariant() -replace '[^A-Z0-9]', '_')
        $data = [IO.File]::ReadAllBytes($file.Path)
        if (-not [PortableResource]::UpdateResourceW($update, [IntPtr]10, $name, 0, $data, $data.Length)) { throw "Embedding $name failed" }
    }
    if (-not [PortableResource]::SetManifest($update, [regex]::Replace($manifest, $level, 'level="highestAvailable"'))) { throw 'Replacing the manifest failed' }
    if (-not [PortableResource]::EndUpdateResourceW($update, $false)) { throw 'EndUpdateResource failed' }
    if (-not [PortableResource]::Manifest($exe).Contains('level="highestAvailable"')) { throw 'The manifest was not replaced' }
    "$Out $((Get-Item -LiteralPath $Out).Length) bytes, $($files.Count) files embedded"
} finally {
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
}
