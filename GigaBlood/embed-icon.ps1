param(
    [Parameter(Mandatory=$true)][string]$ExePath,
    [Parameter(Mandatory=$true)][string]$IcoPath,
    [switch]$SetGuiSubsystem
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @"
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class PeIconEmbedder {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr BeginUpdateResourceW(string pFileName, bool bDeleteExistingResources);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool UpdateResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, byte[] lpData, uint cbData);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool EndUpdateResourceW(IntPtr hUpdate, bool fDiscard);

    public static void Embed(string exePath, string icoPath) {
        byte[] ico = File.ReadAllBytes(icoPath);
        if (ico.Length < 6) throw new Exception("Invalid ICO");
        ushort count = BitConverter.ToUInt16(ico, 4);

        IntPtr h = BeginUpdateResourceW(exePath, false);
        if (h == IntPtr.Zero) throw new Exception("BeginUpdateResourceW failed: " + Marshal.GetLastWin32Error());

        try {
            // Build RT_GROUP_ICON header (6 bytes + 14 bytes * count)
            byte[] grp = new byte[6 + 14 * count];
            Array.Copy(ico, 0, grp, 0, 6);
            for (int i = 0; i < count; i++) {
                int srcOff = 6 + i * 16;
                int dstOff = 6 + i * 14;
                // Copy first 12 bytes (width, height, colorCount, reserved, planes, bpp, bytesInRes)
                Array.Copy(ico, srcOff, grp, dstOff, 12);
                ushort iconId = (ushort)(i + 1);
                grp[dstOff + 12] = (byte)(iconId & 0xFF);
                grp[dstOff + 13] = (byte)((iconId >> 8) & 0xFF);

                uint imgBytes = BitConverter.ToUInt32(ico, srcOff + 8);
                uint imgOff   = BitConverter.ToUInt32(ico, srcOff + 12);
                byte[] imgData = new byte[imgBytes];
                Array.Copy(ico, (int)imgOff, imgData, 0, (int)imgBytes);

                // RT_ICON = 3
                if (!UpdateResourceW(h, (IntPtr)3, (IntPtr)iconId, 1033, imgData, imgBytes))
                    throw new Exception("UpdateResourceW RT_ICON failed: " + Marshal.GetLastWin32Error());
            }
            // RT_GROUP_ICON = 14, resource ID = 1
            if (!UpdateResourceW(h, (IntPtr)14, (IntPtr)1, 1033, grp, (uint)grp.Length))
                throw new Exception("UpdateResourceW RT_GROUP_ICON failed: " + Marshal.GetLastWin32Error());

            if (!EndUpdateResourceW(h, false))
                throw new Exception("EndUpdateResourceW failed: " + Marshal.GetLastWin32Error());
        } catch {
            EndUpdateResourceW(h, true);
            throw;
        }
    }
}
"@

[PeIconEmbedder]::Embed($ExePath, $IcoPath)
Write-Host "Embedded dripping-blood Gigachad icon into $ExePath"

if ($SetGuiSubsystem) {
    $bytes = [System.IO.File]::ReadAllBytes($ExePath)
    $peOff = [BitConverter]::ToInt32($bytes, 0x3C)
    # PE32+ OptionalHeader Subsystem field is at peOff + 4 (sig) + 20 (COFF) + 68 (Subsystem)
    $subOff = $peOff + 24 + 68
    $cur = [BitConverter]::ToUInt16($bytes, $subOff)
    if ($cur -eq 3) {
        $bytes[$subOff]     = 2
        $bytes[$subOff + 1] = 0
        # Clear optional header CheckSum (peOff + 24 + 64) so Windows never rejects stale checksum
        $chkOff = $peOff + 24 + 64
        $bytes[$chkOff] = 0; $bytes[$chkOff + 1] = 0; $bytes[$chkOff + 2] = 0; $bytes[$chkOff + 3] = 0
        [System.IO.File]::WriteAllBytes($ExePath, $bytes)
        Write-Host "Patched PE Subsystem CUI(3) -> GUI(2) on $ExePath (zero conhost.exe spawn!)"
    }
}
