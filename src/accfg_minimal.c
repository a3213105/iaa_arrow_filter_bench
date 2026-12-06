// Minimal IAA user-submission smoke test, bypassing QPL entirely.
// Shared WQ submission uses ENQCMD: it carries the process PASID that the
// idxd driver set up at open(); ZF=0 means the device refused the descriptor.
// Then we poll the completion record: status 0x1 = success.
// Usage: accfg_minimal [/dev/iax/wq1.0]
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct dsa_hw_desc {
    uint32_t int_handle;
    uint16_t opcode;           // 0 = Nominal (no-op)
    uint16_t flags;
    uint64_t completion_addr;
    uint64_t src_addr;
    uint64_t dst_addr;
    uint32_t size;
    uint16_t op_specific16;
    uint32_t op_specific32;
    uint64_t reserved[5];
} __attribute__((packed));

struct dsa_completion {
    uint32_t status;           // 0 pending, 0x1 success, bit7 (0x80) fault
    uint32_t bytes_completed;
    uint64_t fault_addr;
    uint16_t invalid_flags;
    uint16_t bytes_ref;
    uint32_t op_specific;
    uint64_t reserved[2];
} __attribute__((packed));

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static int enqcmd_submit(volatile void *portal, const void *desc) {
    uint8_t zf;
    asm volatile(
        "enqcmd (%[dst]), %[src]\n\t"
        "setz %[zf]"
        : [zf] "=r"(zf)
        : [dst] "r"(portal), [src] "r"(desc)
        : "memory");
    return zf;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/dev/iax/wq1.0";
    int fd = open(path, O_RDWR);
    if (fd < 0) { perror("open"); return 1; }
    printf("open OK fd=%d\n", fd);

    void *portal = mmap(NULL, 4096, PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
    if (portal == MAP_FAILED) { perror("mmap"); return 2; }
    printf("mmap OK portal=%p\n", portal);

    static struct dsa_hw_desc  desc __attribute__((aligned(64)));
    static struct dsa_completion comp __attribute__((aligned(32)));
    memset(&desc, 0, sizeof(desc));
    memset(&comp, 0, sizeof(comp));
    desc.opcode = 0;   // Nominal
    desc.completion_addr = (uint64_t)(uintptr_t)&comp;

    if (!enqcmd_submit(portal, &desc)) {
        printf("ENQCMD REJECTED (ZF=0): no valid PASID / portal busy or unsupported\n");
        return 3;
    }
    printf("ENQCMD accepted, polling completion...\n");

    const uint64_t deadline = now_ns() + 3000000000ull;  // 3 s
    while (comp.status == 0) {
        if (now_ns() > deadline) {
            printf("TIMEOUT: completion never written (comp.status=%u)\n", comp.status);
            return 4;
        }
        __builtin_ia32_pause();
    }
    if (comp.status == 1) {
        printf("SUCCESS: nominal descriptor completed\n");
        return 0;
    }
    printf("FAILED: comp.status=0x%x fault_addr=0x%llx invalid_flags=0x%x\n",
           comp.status, (unsigned long long)comp.fault_addr, comp.invalid_flags);
    return 5;
}
