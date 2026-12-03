param([Parameter(Mandatory=$true)][string]$Executable)
$ErrorActionPreference = 'Stop'
if (-not ('MineBackupMainManifest' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class MineBackupMainManifest {
    [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr LoadLibraryExW(string path, IntPtr reserved, uint flags);
    [DllImport("kernel32", SetLastError=true)] static extern IntPtr FindResourceW(IntPtr module, IntPtr name, IntPtr type);
    [DllImport("kernel32")] static extern uint SizeofResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32")] static extern IntPtr LoadResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32")] static extern IntPtr LockResource(IntPtr resource);
    [DllImport("kernel32")] static extern bool FreeLibrary(IntPtr module);
    public static string Read(string path) {
        IntPtr module=LoadLibraryExW(path,IntPtr.Zero,0x22);
        if(module==IntPtr.Zero) throw new InvalidOperationException("Cannot inspect executable manifest");
        try {
            IntPtr resource=FindResourceW(module,new IntPtr(1),new IntPtr(24));
            if(resource==IntPtr.Zero) throw new InvalidOperationException("Main manifest resource missing");
            byte[] bytes=new byte[SizeofResource(module,resource)];
            Marshal.Copy(LockResource(LoadResource(module,resource)),bytes,0,bytes.Length);
            return Encoding.UTF8.GetString(bytes);
        } finally { FreeLibrary(module); }
    }
}
'@
}
$manifest = [MineBackupMainManifest]::Read((Resolve-Path -LiteralPath $Executable).Path)
if ($manifest -notmatch '(?s)<longPathAware\b[^>]*>true</longPathAware>') {
    throw 'The host executable main manifest does not enable longPathAware.'
}
Write-Host 'Verified host long-path manifest (RT_MANIFEST/1).'
