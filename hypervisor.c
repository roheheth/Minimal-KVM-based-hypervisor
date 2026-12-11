#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/kvm.h>

#define GUEST_MEMORY_SIZE 0x1000
#define GUEST_CODE_ADDR   0x0000

static const unsigned char guest_code[] = {
	0xb0, 0x4b,
	0xe6, 0xe9, 
	0xf4,
};


int main(void) {
    int kvm_fd, vm_fd, vcpu_fd;
    int ret;

    // Step 1: Open /dev/kvm — our entry point into the KVM subsystem
    kvm_fd = open("/dev/kvm", O_RDWR);
    if (kvm_fd < 0) {
        perror("open /dev/kvm");
        exit(1);
    }

    // Sanity check: confirm the KVM API version matches what we expect
    ret = ioctl(kvm_fd, KVM_GET_API_VERSION, NULL);
    if (ret != 12) {
        fprintf(stderr, "KVM_GET_API_VERSION returned %d, expected 12\n", ret);
        exit(1);
    }
    printf("[+] Opened /dev/kvm, API version = %d\n", ret);

    // Step 2: Create a VM
    vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
    if (vm_fd < 0) {
        perror("KVM_CREATE_VM");
        exit(1);
    }
    printf("[+] Created VM, vm_fd = %d\n", vm_fd);
// Step 3: Allocate memory in OUR (host) process that the guest will use as its RAM
    void *guest_mem = mmap(NULL, GUEST_MEMORY_SIZE,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS,
                            -1, 0);
    if (guest_mem == MAP_FAILED) {
        perror("mmap guest memory");
        exit(1);
    }
    printf("[+] Allocated %d bytes of guest memory at host address %p\n",
           GUEST_MEMORY_SIZE, guest_mem);

    // Copy our hand-written machine code into that memory, at the address
    // we've decided the guest will start executing from
    memcpy((char *)guest_mem + GUEST_CODE_ADDR, guest_code, sizeof(guest_code));
    printf("[+] Copied %zu bytes of guest code into guest memory at offset 0x%x\n",
           sizeof(guest_code), GUEST_CODE_ADDR);

    // Step 4: Tell KVM that this host memory region should be visible to the
    // guest as its physical RAM, starting at guest physical address 0
    struct kvm_userspace_memory_region region = {
        .slot = 0,
        .guest_phys_addr = 0,
        .memory_size = GUEST_MEMORY_SIZE,
        .userspace_addr = (unsigned long)guest_mem,
        .flags = 0,
    };
    ret = ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region);
    if (ret < 0) {
        perror("KVM_SET_USER_MEMORY_REGION");
        exit(1);
    }
    printf("[+] Registered guest memory region with KVM\n");
    // Step 5: Create a virtual CPU (vCPU) inside our VM

    vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);
    if (vcpu_fd < 0) {
        perror("KVM_CREATE_VCPU");
        exit(1);
    }
    printf("[+] Created vCPU, vcpu_fd = %d\n", vcpu_fd);

    // Step 6: Set up the vCPU's segment registers (sregs).
    // Real x86 CPUs boot in 16-bit "real mode" with segmented memory addressing.
    // We instead force the CPU straight into a simple flat 32-bit mode so our
    // addresses behave like plain, ordinary numbers (much easier to reason about).
    struct kvm_sregs sregs;
    ret = ioctl(vcpu_fd, KVM_GET_SREGS, &sregs);
    if (ret < 0) {
        perror("KVM_GET_SREGS");
        exit(1);
    }

    sregs.cs.base = 0;
    sregs.cs.selector = 0;

    ret = ioctl(vcpu_fd, KVM_SET_SREGS, &sregs);
    if (ret < 0) {
        perror("KVM_SET_SREGS");
        exit(1);
    }
    printf("[+] Configured vCPU segment registers (flat mode)\n");

    // Step 7: Set the general-purpose registers, most importantly RIP
    // (the instruction pointer) — this is WHERE the CPU starts executing.
    struct kvm_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rip = GUEST_CODE_ADDR;   // start executing at our guest code's address
    regs.rflags = 0x2;            // bit 1 must always be set on x86 (reserved)

    ret = ioctl(vcpu_fd, KVM_SET_REGS, &regs);
    if (ret < 0) {
        perror("KVM_SET_REGS");
        exit(1);
    }
    printf("[+] Set initial vCPU registers, RIP = 0x%llx\n", regs.rip);
// Step 8: KVM_RUN needs a shared memory region for communicating exit info.
    // First, ask KVM how large that shared structure needs to be.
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
    printf("[+] Mapped kvm_run structure (%d bytes)\n", vcpu_mmap_size);

    // Step 9: The actual run loop
    printf("[+] Starting guest execution...\n\n");
    int running = 1;
    while (running) {
        ret = ioctl(vcpu_fd, KVM_RUN, NULL);
        if (ret < 0) {
            perror("KVM_RUN");
            exit(1);
        }

        switch (run->exit_reason) {
        case KVM_EXIT_IO:
            if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == 0xe9) {
                char *data = (char *)run + run->io.data_offset;
                printf("[GUEST OUTPUT] Guest wrote to port 0xE9: '%c' (0x%02x)\n",
                       *data, (unsigned char)*data);
            } else {
                printf("[!] Unhandled I/O exit: port 0x%x, direction %d\n",
                       run->io.port, run->io.direction);
            }
            break;

        case KVM_EXIT_HLT:
            printf("\n[+] Guest executed HLT — halting VM.\n");
            running = 0;
            break;

        case KVM_EXIT_SHUTDOWN:
            printf("\n[!] Guest triple-faulted / shut down unexpectedly.\n");
            running = 0;
            break;

        default:
            printf("\n[!] Unhandled exit_reason = %d\n", run->exit_reason);
            running = 0;
            break;
        }
    }

    // Step 10: Clean up
    close(vcpu_fd);
    close(vm_fd);
    close(kvm_fd);
    printf("[+] Cleaned up. Done.\n");

    return 0;
}
