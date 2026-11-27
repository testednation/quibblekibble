# QuibbleKibble (QuibbleKeeper)

**QuibbleKibble** is an advanced open-source UEFI bootloader and kernel loader for modern Microsoft Windows operating systems. Building upon Mark Harmstone's original Quibble project, QuibbleKibble extends support to **Windows 11 (22H2 / 23H2 / 24H2)** and **Windows Server 2025 (e.g. Build 29706)**, adds an open-source **UDF 1.02 filesystem driver** (`udf.efi`), resolves critical legacy ISA DMA emulation triple-faults in hypervisors like VMware Workstation, and enables booting Windows directly from optical media (ISO / UDF) and alternative filesystems.

---

## Key Features

- **Modern Windows 11 & Windows Server 2025 Architecture**:
  - Implements the complete `LOADER_PARAMETER_BLOCK_WIN11` structure (`0x170` bytes) with `MemoryDescriptorTree`.
  - Implements the full `LOADER_PARAMETER_EXTENSION_WIN11_22H2` structure (`0xf20` bytes), replacing legacy Windows 10 structures.
  - Dynamically detects build versions and sets `MajorRelease` to `NTDDI_WIN11_GA` (`0x0A00000F`) for builds 26100+ and 29706+.
- **Pure UEFI Legacy Service & DMA Fix**:
  - Corrects the 32-byte displacement of `InternalBootFlags` in Windows 11+ extension blocks.
  - Correctly asserts `DbgNoLegacyServices = 1`, preventing Windows HAL from attempting 4-byte I/O to legacy ISA 8237 DMA controller ports (`0x00`-`0x0F`, `0x80`-`0x8F`) on UEFI systems.
  - Completely eliminates the fatal VMware Workstation vCPU shutdown / triple fault dialog:
    ```text
    A fault has occurred causing a virtual CPU to enter the shutdown state...
    DMA port 2: bad 4 byte access (5)
    Triple fault.
    ```
- **Runtime List Initializations**:
  - Automatically initializes and translates virtual memory pointers for modern kernel lists:
    - `FirmwareDescriptorListHead`
    - `BootApplicationPersistentData`
    - `AttachedHives`
    - `HalExtensionModuleList`
    - `BootLoggersList`
    - `PrmUpdateModuleList`
    - `PrmFirmwareModuleList`
    - `HotPatchList`
    - `ApiSetSchemaExtensions`
- **UDF 1.02 Filesystem EFI Driver (`udf.efi`)**:
  - Standards-compliant ISO 13346 / ECMA-167 UDF 1.02 filesystem driver written for UEFI.
  - Enables direct optical media booting using ARC device paths formatted as:
    `udf(<partition_start><logical_block_size><lvd_serial><fsd_serial>)\Windows`
- **Registry & Boot-Start Storage Handling**:
  - Corrects missing `HardwareConfig\LastId = 1` in SYSTEM hives to ensure clean hardware profile initialization.
  - Ensures boot-start drivers for optical media mounting (`udfs.sys`, `cdrom.sys`, `cdfs.sys` with `Start = 0`) are properly registered and staged.
- **Cross-Hypervisor Verified**:
  - Verified on **VMware Workstation 17.x / 26.x** (AHCI SATA CD-ROM, GOP 2048x1536 graphics mode, transition to runtime).
  - Verified on **QEMU / KVM + OVMF** (loading 104+ boot drivers, paging activation, ACPI mapping, and handoff to `KiSystemStartup`).

---

## Architecture Overview

```
Firmware (UEFI 64-bit)
   │
   ▼
\EFI\BOOT\BOOTX64.EFI (QuibbleKibble Bootloader)
   ├── Loads EFI Drivers: \EFI\BOOT\drivers\udf.efi, ntfs.efi, btrfs.efi
   ├── Reads \EFI\BOOT\freeldr.ini
   ├── Resolves ARC SystemPath: udf(...) or multi(0)disk(0)rdisk(0)partition(1)
   ├── Loads NTOSKRNL.EXE, HAL.DLL, and API Set Schema
   ├── Loads & parses SYSTEM hive (HardwareConfig, Services)
   ├── Loads all boot-start drivers (Classpnp, StorAHCI, CDROM, UDFS, etc.)
   ├── Populates LOADER_PARAMETER_BLOCK_WIN11 & EXTENSION_WIN11_22H2
   ├── Applies Virtual Address Translation & Enables Paging
   │
   ▼
KiSystemStartup (NT Kernel Entry Point)
   │
   ▼
Windows Server 2025 / Windows 11 Runtime
```

### Windows Loader Extension Comparison

| Field / Feature | Windows 10 21H1 | Windows 11 22H2 / Server 2025 |
| :--- | :--- | :--- |
| **Extension Block Size** | `0xdf0` bytes | `0xf20` bytes |
| **Loader Block Size** | `0x160` bytes | `0x170` bytes |
| **`InternalBootFlags` Offset** | `0xa40` | `0xa60` (+32 bytes) |
| **`DbgNoLegacyServices`** | bit 2 of `InternalBootFlags` | bit 2 of `InternalBootFlags` |
| **`HalVirtualAddress` Offset** | `0xb70` | `0xb90` |
| **`MajorRelease`** | `NTDDI_WIN10_20H1` | `NTDDI_WIN11_GA` (`0x0A00000F`) |
| **New Modern Lists** | None | `BootLoggersList`, `PrmUpdateModuleList`, `PrmFirmwareModuleList`, `HotPatchList` |

---

## Repository Layout

```
quibblekibble/
├── src/                    # QuibbleKibble core bootloader source (C++)
│   ├── boot.cpp            # Loader parameter block, paging, handoff
│   ├── win.h               # NT kernel data structures & static assertions
│   ├── peload.cpp          # PE image loader & relocations
│   ├── apiset.cpp          # Windows API Set schema resolution
│   ├── print.cpp           # Graphical text & console rendering
│   └── hw.cpp              # ACPI, disk, and hardware probing
├── udf/                    # UDF 1.02 filesystem driver source
│   ├── src/                # Driver entry point, file handles, volume descriptors
│   └── CMakeLists.txt      # Build configuration for udf.efi
├── btrfs/                  # Btrfs filesystem driver
├── ntfs/                   # NTFS filesystem driver
├── freetype/               # FreeType rasterizer
├── harfbuzz/               # HarfBuzz text shaper
├── tools/                  # Automation scripts for ISO and testing
│   ├── build_quibble.ps1   # Compiles quibble.efi using LLVM-MinGW & Ninja
│   ├── make-fatimg.js      # Creates FAT16 El Torito ESP boot images
│   ├── udf-arcname.js      # Computes ARC device paths for UDF discs
│   ├── test_long_boot.ps1  # Automated QEMU boot test with screendumps
│   └── run_vmware_test.ps1 # Automated VMware Workstation test harness
├── CMakeLists.txt          # Root CMake build configuration
└── README.md               # Project documentation
```

---

## Building QuibbleKibble

### Prerequisites

- **Toolchain**: LLVM-MinGW (`clang++`, `lld`) or MinGW-w64 with POSIX threads & UCRT.
- **Build System**: CMake (>= 3.20) and Ninja.
- **Node.js**: Required for disk image and ARC naming scripts.
- **Windows ADK (Optional)**: `oscdimg.exe` for premastering UDF bootable ISOs.

### Step 1: Compile the Bootloader

Run the automated build script:
```powershell
powershell -ExecutionPolicy Bypass -File .\tools\build_quibble.ps1
```
Or manually with CMake:
```bash
mkdir build && cd build
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=../clang-amd64.cmake -DCMAKE_BUILD_TYPE=Release ..
ninja quibble.efi
```

### Step 2: Compile the UDF Driver

```bash
cd udf
mkdir build && cd build
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=../../clang-amd64.cmake -DCMAKE_BUILD_TYPE=Release ..
ninja udf.efi
```

---

## Boot Configuration (`freeldr.ini`)

Place `freeldr.ini` inside `\EFI\BOOT\` alongside `BOOTX64.EFI` and drivers in `\EFI\BOOT\drivers\`:

```ini
[FREELOADER]
DefaultOS=Windows 29706
TimeOut=3

[Operating Systems]
Windows 29706="Boot Windows Server 29706 via Quibble"

[Windows 29706]
SystemPath=udf(08000130000000020000000055444700)\Windows
Options=/NOEXECUTE=OPTIN /DEBUG /DEBUGPORT=COM1 /BAUDRATE=115200 /SOS
```

---

## Creating Bootable Optical Media (UDF ISO)

1. **Stage the ESP**:
   Place `quibble.efi` at `\EFI\BOOT\BOOTX64.EFI`, `udf.efi` at `\EFI\BOOT\drivers\udf.efi`, `freeldr.ini`, and `font.ttf`.
2. **Generate El Torito FAT Boot Image**:
   ```powershell
   node .\tools\make-fatimg.js udf-esp.img <esp_staged_dir> 16777216
   ```
3. **Master the UDF ISO**:
   ```powershell
   oscdimg -m -o -u2 -udfver102 -b"udf-esp.img" -pEF "<windows_root_dir>" "QuibbleKeeper-Boot.iso"
   ```
4. **Compute ARC Path**:
   ```powershell
   node .\tools\udf-arcname.js "QuibbleKeeper-Boot.iso"
   ```
   Ensure the output matches the `SystemPath` in `freeldr.ini`.

---

## Testing in Virtual Machines

### VMware Workstation
In your `.vmx` configuration file:
```ini
firmware = "efi"
guestOS = "windows11-64"
numvcpus = "2"
memsize = "4096"
sata0.present = "TRUE"
sata0:0.present = "TRUE"
sata0:0.deviceType = "cdrom-image"
sata0:0.fileName = "QuibbleKeeper-Boot.iso"
ide1:0.present = "FALSE"
serial0.present = "TRUE"
serial0.fileType = "file"
serial0.fileName = "vmware-serial.log"
msg.autoAnswer = "TRUE"
```

### QEMU / OVMF
```powershell
qemu-system-x86_64.exe `
  -m 4096 -smp 2 -no-reboot `
  -drive if=pflash,format=raw,readonly=on,file=ovmf.fd `
  -device ich9-ahci,id=ahci `
  -drive file=QuibbleKeeper-Boot.iso,if=none,id=cdrom,format=raw `
  -device ide-cd,bus=ahci.0,drive=cdrom `
  -serial file:qemu-serial.log
```

---

## License

- QuibbleKibble core is licensed under the **GNU Lesser General Public License v3.0** (LGPLv3).
- UDF and helper components are licensed under the MIT / BSD licenses.
- FreeType and HarfBuzz are licensed under their respective open-source licenses.
