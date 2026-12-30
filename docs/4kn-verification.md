# Verify raw read-only mounts with disposable VHDX files

Run this only in an isolated Windows 11 test VM with Hyper-V, WinFsp and
this build. Use virtual disks only, with no passthrough disks or host volumes.
Start with no other ext4 disks and a free Z letter. Never accept a Windows
prompt to format or initialize the test media.

## Prepare two independent fixtures

In elevated PowerShell create fresh disks with [New-VHD](https://learn.microsoft.com/en-us/powershell/module/hyper-v/new-vhd).
Use a new empty directory for each run.

```powershell
$dir = New-Item -ItemType Directory -Path (Join-Path $env:TEMP ([guid]::NewGuid()))
$native = Join-Path $dir.FullName 'native.vhdx'
$control = Join-Path $dir.FullName 'control.vhdx'
New-VHD -Dynamic -Path $native -SizeBytes 512MB -LogicalSectorSizeBytes 4096 -PhysicalSectorSizeBytes 4096
New-VHD -Dynamic -Path $control -SizeBytes 512MB -LogicalSectorSizeBytes 512 -PhysicalSectorSizeBytes 512
```

For each file separately, attach it as the **only disk** of a disposable
Linux live-ISO guest. Verify the size and logical/physical sectors with
`lsblk -o NAME,SIZE,TYPE,LOG-SEC,PHY-SEC`. Stop on any mismatch. In the
guest's partition editor create GPT and one Linux filesystem partition
starting at 1 MiB. Format as ext4 with 4096-byte filesystem blocks. Mount
in the guest, put a known multi-block file named `known.bin` in the root,
record its size and `sha256sum`, then sync, unmount cleanly, power off and
detach. Do not edit an existing image's sector metadata.

## Check the user-facing path

Test one file at a time. Set the second pair of variables for the control run.
The checks below use the disk returned by [Mount-VHD](https://learn.microsoft.com/en-us/powershell/module/hyper-v/mount-vhd).
Abort and detach on any discrepancy.

```powershell
$path = $native
$sector = 4096
# Second run: $path = $control and $sector = 512
$before = (Get-FileHash $path -Algorithm SHA256).Hash
$disk = Mount-VHD -Path $path -ReadOnly -NoDriveLetter -Passthru -ErrorAction Stop | Get-Disk
$parts = @(Get-Partition -DiskNumber $disk.Number -ErrorAction Stop)
if (!$disk.IsReadOnly -or $disk.IsOffline -or $disk.PartitionStyle -ne 'GPT' -or
    $disk.LogicalSectorSize -ne $sector -or $disk.PhysicalSectorSize -ne $sector -or
    $parts.Count -ne 1 -or $parts[0].Offset -ne 1MB -or (Test-Path 'Z:\')) {
    Dismount-VHD -Path $path
    throw 'Fixture or drive letter check failed'
}
$disk | Format-List Number,LogicalSectorSize,PhysicalSectorSize
$parts | Format-Table DiskNumber,PartitionNumber,Offset,Size
```

1. Launch this build's GUI, scan, select **Read-only** and Z, and match the
   displayed disk and partition numbers before mounting. Cancel if ambiguous.
   Compare `(Get-Item Z:\known.bin).Length` and `Get-FileHash Z:\known.bin`
   with the guest values. Check the mode in mount status and unmount.
2. Repeat from the build directory with `.\ext4windows.exe scan Z: --ro`.
   Select the same verified partition. Check contents and mode again, then
   run `.\ext4windows.exe unmount Z:`. Never use the auto-selecting legacy
   `--scan` or request a write test on these disks.
3. After unmount, detach and verify the whole file. Repeat for the control.

```powershell
Dismount-VHD -Path $path -ErrorAction Stop
if ((Get-FileHash $path -Algorithm SHA256).Hash -ne $before) {
    throw 'VHDX changed'
}
```

The automated tests use a strict mock and generated ext4 data. They cannot
establish which IOCTLs a real Windows storage driver supports or verify a
WinFsp drive letter on a native-sector VHDX.
