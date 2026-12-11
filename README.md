# Minimal KVM-Based Hypervisor

A minimal Type-2 hypervisor and direct Linux kernel bootloader written from scratch in C using the raw Linux KVM API (`/dev/kvm`), without QEMU or external virtualization libraries.

It boots an unmodified 64-bit Linux `bzImage` kernel (`vmlinuz`) directly into userspace (`PID 1`) with an optional BusyBox `initramfs`.

---

## Project Structure

- **`hypervisor.c`** — Minimal proof-of-concept KVM hypervisor that allocates a 4 KB guest page, executes 5 bytes of x86 machine code writing `'K'` to debug port `0xe9`, and halts on `KVM_EXIT_HLT`.
- **`boot_kernel.c`** — Full Linux kernel bootloader and Virtual Machine Monitor (VMM) implementing the x86 Linux Boot Protocol, in-memory GDT, `boot_params`, CPUID passthrough, in-kernel IRQCHIP/PIT, and `KVM_EXIT_IO` emulation.
- **`build_initramfs.sh`** — Builds a BusyBox-based `initramfs.cpio.gz` root filesystem with static `/dev` nodes and an `/init` script for verifying userspace (`PID 1`) execution.
- **`Makefile`** — Builds `hypervisor` and `boot_kernel`.

---

## Architecture & Guest Memory Layout

`boot_kernel.c` allocates 256 MB of anonymous host RAM via `mmap()` and maps it at Guest Physical Address `0x0` using `KVM_SET_USER_MEMORY_REGION`:

| Guest Physical Address | Contents |
|:---|:---|
| `0x0000000` | Reserved / untouched low memory |
| `0x0001000` | 3-entry flat GDT (Null, 4 GB Code, 4 GB Data) |
| `0x0010000` | `boot_params` zero-page (setup header, E820 RAM map, ramdisk pointers) |
| `0x0020000` | Kernel command line (`console=ttyS0 earlyprintk=serial,ttyS0,115200 noapic no_timer_check lpj=10000000 notsc nohpet rdinit=/init`) |
| `0x0100000` | Protected-mode Linux kernel (`bzImage` payload after `HdrS` validation) |
| `0x0200000` | Initial stack (`RSP`) |
| `0x6000000` | Optional `initramfs.cpio.gz` payload (96 MB mark) |

### Key Virtual Hardware & Boot Features
- **Linux x86 Boot Protocol**: Validates `HdrS` (`0x53726448`) at offset `0x202`, computes `setup_size` from `setup_sects` at `0x1f1`, sets `CR0.PE = 1` / `CR0.PG = 0`, `RIP = code32_start`, and `RSI = BOOT_PARAMS_ADDR`.
- **CPUID Passthrough**: Queries host CPU capabilities via `KVM_GET_SUPPORTED_CPUID` and loads them into the vCPU with `KVM_SET_CPUID2`.
- **In-Kernel Interrupts & Timer**: Instantiates the Local APIC / IOAPIC / PIC (`KVM_CREATE_IRQCHIP`) and i8254 PIT (`KVM_CREATE_PIT2`) inside KVM.
- **Stateful 16550 UART (`0x3f8`–`0x3ff`)**: Emulates COM1 registers (`IER`, `LCR`, `MCR`, `SCR`, `DLL`, `DLM`, `LSR`, `MSR`) and forwards serial TX/RX to the host terminal.
- **Timer Calibration Port (`0x61`)**: Returns `0x20` (PIT Channel 2 `OUT2` set) so `pit_calibrate_tsc()` exits cleanly instead of spinning indefinitely under nested virtualization.

---

## Prerequisites

- Linux (or WSL2) with `/dev/kvm` enabled
- `gcc`, `make`
- `busybox-static`, `cpio`, `gzip` (to build the optional initramfs)
- Read access to a Linux `bzImage` kernel (e.g., `/boot/vmlinuz`)

```bash
sudo apt-get update && sudo apt-get install -y build-essential busybox-static cpio gzip
```

---

## Build & Run

### 1. Compile the hypervisor binaries
```bash
make
```

### 2. Run Milestone 1 (Minimal 5-byte x86 guest)
```bash
sudo ./hypervisor
```

### 3. Build the BusyBox initramfs (optional, for userspace boot)
```bash
sudo ./build_initramfs.sh
```

### 4. Boot the Linux kernel
With initramfs (boots to `PID 1` BusyBox `/init`):
```bash
sudo ./boot_kernel /boot/vmlinuz initramfs.cpio.gz
```

Without initramfs (boots kernel through early init up to rootfs mount panic):
```bash
sudo ./boot_kernel /boot/vmlinuz
```
