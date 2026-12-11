#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <termios.h>

// ---- Terminal Raw Mode Helpers ----
// Allows interactive typing (keystrokes sent directly to the guest shell)
static struct termios orig_termios;
static int termios_saved = 0;

static void restore_terminal(void) {
    if (termios_saved) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
        termios_saved = 0;
    }
}

static void set_raw_terminal(void) {
    if (isatty(STDIN_FILENO)) {
        if (tcgetattr(STDIN_FILENO, &orig_termios) == 0) {
            termios_saved = 1;
            atexit(restore_terminal);

            struct termios raw = orig_termios;
            // Disable echo and canonical mode (line buffering), but leave ISIG
            // enabled so Ctrl+C still works to terminate the hypervisor if needed.
            raw.c_lflag &= ~(ECHO | ECHONL | ICANON | IEXTEN);
            raw.c_iflag &= ~(ICRNL | INLCR);
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        }
    }
}

// Check non-blocking stdin for an available character
static int get_stdin_char(void) {
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        unsigned char ch;
        if (read(STDIN_FILENO, &ch, 1) == 1) {
            return ch;
        }
    }
    return -1;
}

// ---- Watchdog: silent while running, alerts if stuck ----
static int           g_vcpu_fd   = -1;
static volatile int  g_vm_running = 1;

// Watchdog disabled: kernel now boots cleanly into userspace
static void *watchdog_thread(void *arg) {
    (void)arg;
    return NULL;
}

// ---- Memory layout constants for our guest ----
#define GUEST_MEM_SIZE      (256 * 1024 * 1024)   // 256MB of guest RAM
#define KERNEL_LOAD_ADDR     0x100000              // 1MB - standard protected-mode kernel load address
#define GDT_ADDR             0x1000                // where we'll build the in-memory GDT
#define BOOT_PARAMS_ADDR     0x10000               // where we'll build the boot_params struct
#define CMDLINE_ADDR         0x20000               // where we'll place the kernel command line string
#define INITRD_ADDR          0x6000000             // 96MB - safe GPA for initramfs payload

#define KERNEL_CMDLINE \
    "console=ttyS0 earlyprintk=serial,ttyS0,115200 " \
    "noapic no_timer_check lpj=10000000 notsc nohpet rdinit=/init"

// ---- Fixed byte offsets within a vmlinuz file's header ----
#define SETUP_SECTS_OFFSET   0x1f1
#define HEADER_MAGIC_OFFSET  0x202
#define VERSION_OFFSET       0x206
#define LOADFLAGS_OFFSET     0x211
#define CODE32_START_OFFSET  0x214

struct setup_header {
    uint8_t  setup_sects;
    uint16_t root_flags;
    uint32_t syssize;
    uint16_t ram_size;
    uint16_t vid_mode;
    uint16_t root_dev;
    uint16_t boot_flag;
    uint16_t jump;
    uint32_t header;
    uint16_t version;
    uint32_t realmode_swtch;
    uint16_t start_sys_seg;
    uint16_t kernel_version;
    uint8_t  type_of_loader;
    uint8_t  loadflags;
    uint16_t setup_move_size;
    uint32_t code32_start;
    uint32_t ramdisk_image;
    uint32_t ramdisk_size;
    uint32_t bootsect_kludge;
    uint16_t heap_end_ptr;
    uint8_t  ext_loader_ver;
    uint8_t  ext_loader_type;
    uint32_t cmd_line_ptr;
    uint32_t initrd_addr_max;
    uint32_t kernel_alignment;
    uint8_t  relocatable_kernel;
    uint8_t  min_alignment;
    uint16_t xloadflags;
    uint32_t cmdline_size;
    uint32_t hardware_subarch;
    uint64_t hardware_subarch_data;
    uint32_t payload_offset;
    uint32_t payload_length;
    uint64_t setup_data;
    uint64_t pref_address;
    uint32_t init_size;
    uint32_t handover_offset;
} __attribute__((packed));

struct e820_entry {
    uint64_t addr;
    uint64_t size;
    uint32_t type;
} __attribute__((packed));

#define E820_RAM 1

struct boot_params {
    uint8_t  pad1[0x1e8];
    uint8_t  e820_entries;
    uint8_t  pad2[0x1e9 - 0x1e9 + 8];
    uint8_t  pad3[0x1f1 - 0x1f1];
    struct setup_header hdr;
    uint8_t  pad4[0x2d0 - (0x1f1 + sizeof(struct setup_header))];
    struct e820_entry e820_table[128];
} __attribute__((packed));

static unsigned char *read_file(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    unsigned char *buf = malloc(size);
    if (!buf) {
        fclose(f);
        return NULL;
    }

    if (fread(buf, 1, size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return NULL;
    }

    fclose(f);
    *out_size = (size_t)size;
    return buf;
}

static unsigned char *read_kernel_file(const char *path, size_t *out_size) {
    size_t size = 0;
    unsigned char *buf = read_file(path, &size);
    if (!buf) {
        perror("fopen kernel file");
        exit(1);
    }

    uint32_t magic;
    memcpy(&magic, buf + HEADER_MAGIC_OFFSET, sizeof(magic));
    if (magic != 0x53726448) {
        fprintf(stderr, "Invalid kernel header magic: 0x%08x (expected 0x53726448)\n", magic);
        exit(1);
    }

    printf("[+] Read kernel file: %zu bytes, header magic valid (HdrS)\n", size);
    *out_size = size;
    return buf;
}

static void setup_cpuid(int kvm_fd, int vcpu_fd) {
    struct kvm_cpuid2 *cpuid;
    int max_entries = 100;
    
    cpuid = malloc(sizeof(*cpuid) + max_entries * sizeof(struct kvm_cpuid_entry2));
    if (!cpuid) {
        perror("malloc cpuid");
        exit(1);
    }
    cpuid->nent = max_entries;
    
    if (ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid) < 0) {
        perror("KVM_GET_SUPPORTED_CPUID");
        free(cpuid);
        exit(1);
    }
    
    if (ioctl(vcpu_fd, KVM_SET_CPUID2, cpuid) < 0) {
        perror("KVM_SET_CPUID2");
        free(cpuid);
        exit(1);
    }
    free(cpuid);
    printf("[+] Configured CPUID for vCPU (passthrough)\n");
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <path-to-vmlinuz> [path-to-initramfs]\n", argv[0]);
        exit(1);
    }
    const char *kernel_path = argv[1];
    const char *initrd_path = (argc >= 3) ? argv[2] : "initramfs.cpio.gz";

    int kvm_fd, vm_fd, vcpu_fd;
    int ret;

    // ---- Read and validate the kernel file ----
    size_t kernel_file_size;
    unsigned char *kernel_data = read_kernel_file(kernel_path, &kernel_file_size);

    uint8_t setup_sects = kernel_data[SETUP_SECTS_OFFSET];
    if (setup_sects == 0) setup_sects = 4;

    size_t setup_size = (setup_sects + 1) * 512;
    unsigned char *kernel_code = kernel_data + setup_size;
    size_t kernel_code_size = kernel_file_size - setup_size;

    printf("[+] setup_sects = %d, setup_size = %zu bytes\n", setup_sects, setup_size);
    printf("[+] Protected-mode kernel code: %zu bytes, starting at file offset 0x%zx\n",
           kernel_code_size, setup_size);

    // ---- Check for optional Initramfs ----
    size_t initrd_size = 0;
    unsigned char *initrd_data = read_file(initrd_path, &initrd_size);
    if (initrd_data) {
        printf("[+] Found initramfs (%s): %zu bytes\n", initrd_path, initrd_size);
    } else {
        printf("[-] No initramfs loaded (could not open %s)\n", initrd_path);
    }

    // ---- Open /dev/kvm and create a VM ----
    kvm_fd = open("/dev/kvm", O_RDWR);
    if (kvm_fd < 0) {
        perror("open /dev/kvm");
        exit(1);
    }

    ret = ioctl(kvm_fd, KVM_GET_API_VERSION, NULL);
    if (ret != 12) {
        fprintf(stderr, "Unexpected KVM API version: %d\n", ret);
        exit(1);
    }

    vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
    if (vm_fd < 0) {
        perror("KVM_CREATE_VM");
        exit(1);
    }
    printf("[+] Opened /dev/kvm and created VM\n");

    // ---- Allocate 256MB of guest RAM ----
    void *guest_mem = mmap(NULL, GUEST_MEM_SIZE,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS,
                            -1, 0);
    if (guest_mem == MAP_FAILED) {
        perror("mmap guest memory");
        exit(1);
    }
    printf("[+] Allocated %d MB of guest memory at host address %p\n",
           GUEST_MEM_SIZE / (1024 * 1024), guest_mem);

    struct kvm_userspace_memory_region region = {
        .slot = 0,
        .guest_phys_addr = 0,
        .memory_size = GUEST_MEM_SIZE,
        .userspace_addr = (unsigned long)guest_mem,
        .flags = 0,
    };
    ret = ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region);
    if (ret < 0) {
        perror("KVM_SET_USER_MEMORY_REGION");
        exit(1);
    }
    printf("[+] Registered guest memory region with KVM\n");

    // Copy the protected-mode kernel code to 1MB
    memcpy((char *)guest_mem + KERNEL_LOAD_ADDR, kernel_code, kernel_code_size);
    printf("[+] Copied %zu bytes of kernel code to guest address 0x%x\n",
           kernel_code_size, KERNEL_LOAD_ADDR);

    // Copy initramfs to safe high GPA if present
    if (initrd_data && initrd_size > 0) {
        if (INITRD_ADDR + initrd_size > GUEST_MEM_SIZE) {
            fprintf(stderr, "[-] Error: Initramfs too large for guest memory!\n");
            exit(1);
        }
        memcpy((char *)guest_mem + INITRD_ADDR, initrd_data, initrd_size);
        printf("[+] Copied initramfs to guest address 0x%x (%zu bytes)\n",
               INITRD_ADDR, initrd_size);
    }

    // Write command line string
    strcpy((char *)guest_mem + CMDLINE_ADDR, KERNEL_CMDLINE);
    printf("[+] Wrote command line \"%s\" to guest address 0x%x\n",
           KERNEL_CMDLINE, CMDLINE_ADDR);

    // Build the boot_params structure
    struct boot_params *boot_params = (struct boot_params *)((char *)guest_mem + BOOT_PARAMS_ADDR);
    memset(boot_params, 0, sizeof(struct boot_params));

    memcpy(&boot_params->hdr, kernel_data + SETUP_SECTS_OFFSET, sizeof(struct setup_header));

    boot_params->hdr.type_of_loader = 0xff;
    boot_params->hdr.loadflags |= 0x01; // LOADED_HIGH
    boot_params->hdr.loadflags |= 0x80; // CAN_USE_HEAP
    boot_params->hdr.heap_end_ptr = 0xfe00;
    boot_params->hdr.cmd_line_ptr = CMDLINE_ADDR;
    boot_params->hdr.cmdline_size = strlen(KERNEL_CMDLINE);

    if (initrd_data && initrd_size > 0) {
        boot_params->hdr.ramdisk_image = INITRD_ADDR;
        boot_params->hdr.ramdisk_size = (uint32_t)initrd_size;
    }

    // Build E820 memory map
    boot_params->e820_table[0].addr = 0;
    boot_params->e820_table[0].size = GUEST_MEM_SIZE;
    boot_params->e820_table[0].type = E820_RAM;
    boot_params->e820_entries = 1;

    printf("[+] Built boot_params at guest address 0x%x (E820: 1 entry, %d MB RAM)\n",
           BOOT_PARAMS_ADDR, GUEST_MEM_SIZE / (1024 * 1024));

    // Create interrupt controller (IRQCHIP) and PIT
    ret = ioctl(vm_fd, KVM_CREATE_IRQCHIP, NULL);
    if (ret < 0) {
        perror("KVM_CREATE_IRQCHIP");
        exit(1);
    }
    printf("[+] Created in-kernel interrupt controller (IRQCHIP)\n");

    struct kvm_pit_config pit_config = { .flags = 0 };
    ret = ioctl(vm_fd, KVM_CREATE_PIT2, &pit_config);
    if (ret < 0) {
        perror("KVM_CREATE_PIT2");
        exit(1);
    }
    printf("[+] Created in-kernel PIT (Programmable Interval Timer)\n");

    // Create vCPU
    vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);
    if (vcpu_fd < 0) {
        perror("KVM_CREATE_VCPU");
        exit(1);
    }
    printf("[+] Created vCPU\n");
    setup_cpuid(kvm_fd, vcpu_fd);

    // Build in-memory GDT
    uint64_t *gdt = (uint64_t *)((char *)guest_mem + GDT_ADDR);
    gdt[0] = 0x0000000000000000ULL; // Null descriptor
    gdt[1] = 0x00cf9b000000ffffULL; // Flat Code descriptor
    gdt[2] = 0x00cf93000000ffffULL; // Flat Data descriptor
    printf("[+] Wrote GDT to guest address 0x%x\n", GDT_ADDR);

    // Configure segment registers
    struct kvm_sregs sregs;
    ret = ioctl(vcpu_fd, KVM_GET_SREGS, &sregs);
    if (ret < 0) {
        perror("KVM_GET_SREGS");
        exit(1);
    }

    struct kvm_segment flat_code = {
        .base = 0, .limit = 0xffffffff, .selector = 1 << 3,
        .type = 0x0b, .present = 1, .dpl = 0, .db = 1,
        .s = 1, .l = 0, .g = 1,
    };
    struct kvm_segment flat_data = {
        .base = 0, .limit = 0xffffffff, .selector = 2 << 3,
        .type = 0x03, .present = 1, .dpl = 0, .db = 1,
        .s = 1, .l = 0, .g = 1,
    };

    sregs.cs = flat_code;
    sregs.ds = flat_data;
    sregs.es = flat_data;
    sregs.fs = flat_data;
    sregs.gs = flat_data;
    sregs.ss = flat_data;

    sregs.gdt.base = GDT_ADDR;
    sregs.gdt.limit = (3 * sizeof(uint64_t)) - 1;

    sregs.cr0 |= 0x1;          // PE = 1
    sregs.cr0 &= ~(1u << 31);  // PG = 0

    ret = ioctl(vcpu_fd, KVM_SET_SREGS, &sregs);
    if (ret < 0) {
        perror("KVM_SET_SREGS");
        exit(1);
    }
    printf("[+] Configured vCPU for 32-bit protected mode (paging disabled)\n");

    // Set general-purpose registers
    struct kvm_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rflags = 0x2;
    regs.rip = boot_params->hdr.code32_start;
    regs.rsi = BOOT_PARAMS_ADDR;
    regs.rsp = 0x200000;

    ret = ioctl(vcpu_fd, KVM_SET_REGS, &regs);
    if (ret < 0) {
        perror("KVM_SET_REGS");
        exit(1);
    }
    printf("[+] Set vCPU registers: RIP=0x%llx, RSI=0x%x\n", regs.rip, BOOT_PARAMS_ADDR);

    // Map kvm_run structure
    int vcpu_mmap_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, NULL);
    if (vcpu_mmap_size < 0) {
        perror("KVM_GET_VCPU_MMAP_SIZE");
        exit(1);
    }
    struct kvm_run *run = mmap(NULL, vcpu_mmap_size,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED, vcpu_fd, 0);
    if (run == MAP_FAILED) {
        perror("mmap kvm_run");
        exit(1);
    }

    #define SERIAL_PORT 0x3f8

    struct {
        uint8_t ier;
        uint8_t lcr;
        uint8_t mcr;
        uint8_t scr;
        uint8_t dll;
        uint8_t dlm;
    } uart;
    memset(&uart, 0, sizeof(uart));

    g_vcpu_fd = vcpu_fd;
    pthread_t watchdog;
    pthread_create(&watchdog, NULL, watchdog_thread, NULL);

    // Setup interactive terminal mode
    set_raw_terminal();

    printf("[+] Starting kernel boot...\n\n");
    printf("---------------- GUEST OUTPUT ----------------\n");

    static int g_rx_char = -1;
    int running = 1;

    while (running) {
        ret = ioctl(vcpu_fd, KVM_RUN, NULL);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0) {
            perror("KVM_RUN");
            exit(1);
        }

        switch (run->exit_reason) {
        case KVM_EXIT_IO: {
            int is_uart = (run->io.port >= SERIAL_PORT &&
                           run->io.port <= SERIAL_PORT + 7);

            if (run->io.direction == KVM_EXIT_IO_OUT) {
                if (is_uart) {
                    int reg = run->io.port - SERIAL_PORT;
                    char *data = (char *)run + run->io.data_offset;
                    for (int i = 0; i < run->io.count; i++) {
                        uint8_t b = (uint8_t)data[i];
                        switch (reg) {
                        case 0:
                            if (uart.lcr & 0x80) { // DLAB divisor latch low
                                uart.dll = b;
                            } else {
                                if (b == '\n') putchar('\r');
                                putchar(b);
                                fflush(stdout);
                            }
                            break;
                        case 1:
                            if (uart.lcr & 0x80) uart.dlm = b;
                            else uart.ier = b;
                            break;
                        case 3: uart.lcr = b; break;
                        case 4: uart.mcr = b; break;
                        case 7: uart.scr = b; break;
                        }
                    }
                }
            } else {
                unsigned char *data = (unsigned char *)run + run->io.data_offset;
                unsigned char val = 0x00;

                if (is_uart) {
                    int reg = run->io.port - SERIAL_PORT;
                    switch (reg) {
                    case 0:
                        if (uart.lcr & 0x80) {
                            val = uart.dll;
                        } else {
                            if (g_rx_char != -1) {
                                val = (unsigned char)g_rx_char;
                                g_rx_char = -1;
                            } else {
                                int ch = get_stdin_char();
                                val = (ch != -1) ? (unsigned char)ch : 0x00;
                            }
                        }
                        break;
                    case 1:
                        val = (uart.lcr & 0x80) ? uart.dlm : uart.ier;
                        break;
                    case 2:
                        val = 0x01; // no interrupt pending
                        break;
                    case 3:
                        val = uart.lcr;
                        break;
                    case 4:
                        val = uart.mcr;
                        break;
                    case 5: // LSR
                        if (g_rx_char == -1) {
                            g_rx_char = get_stdin_char();
                        }
                        val = 0x60; // THRE | TEMT (transmitter ready)
                        if (g_rx_char != -1) val |= 0x01; // Data Ready (DR)
                        break;
                    case 6: // MSR
                        val = 0xb0; // CTS | DSR | DCD
                        break;
                    case 7: // SCR (scratchpad register)
                        val = uart.scr;
                        break;
                    default:
                        val = 0x00;
                        break;
                    }
                } else {
                    switch (run->io.port) {
                    case 0x0061:
                        val = 0x20;
                        break;
                    default:
                        val = 0x00;
                        break;
                    }
                }
                for (int i = 0; i < run->io.count; i++) data[i] = val;
            }
            break;
        }

        case KVM_EXIT_HLT:
            break;

        case KVM_EXIT_MMIO:
            if (!run->mmio.is_write) {
                memset(run->mmio.data, 0, run->mmio.len);
            }
            break;

        case KVM_EXIT_SHUTDOWN:
            printf("\n[!] Guest shut down (triple fault or reboot).\n");
            running = 0;
            break;

        case KVM_EXIT_FAIL_ENTRY:
            printf("\n[!] KVM_EXIT_FAIL_ENTRY: hardware_entry_failure_reason = 0x%llx\n",
                   run->fail_entry.hardware_entry_failure_reason);
            running = 0;
            break;

        case KVM_EXIT_INTERNAL_ERROR:
            printf("\n[!] KVM_EXIT_INTERNAL_ERROR: suberror = %d\n",
                   run->internal.suberror);
            running = 0;
            break;

        default:
            printf("\n[!] Unhandled exit_reason = %d\n", run->exit_reason);
            running = 0;
            break;
        }
    }

    printf("------------------------------------------------\n");

    restore_terminal();

    close(vcpu_fd);
    close(vm_fd);
    close(kvm_fd);
    free(kernel_data);
    if (initrd_data) free(initrd_data);

    return 0;
}
