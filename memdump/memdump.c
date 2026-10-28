/* memdump.c - read physical words through /dev/mem, for RK3128 register work.
 *
 * mmap, not read(): on ARM, read()/write() on /dev/mem go through
 * valid_phys_addr_range() (arch/arm/mm/mmap.c), which only admits addresses
 * inside the RAM span -- every peripheral read fails EFAULT.  mmap() checks
 * only the physical-range limit and maps pages outside RAM non-cached
 * (phys_mem_access_prot), so it reaches the register blocks.
 *
 * Output is one word per line, "0x<addr> <8 lowercase hex digits>": the warp
 * bench scripts (warp-bench/cw14*.sh) parse the value as awk field 2 and match
 * it against literals such as 10000000.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

int main(int argc, char **argv)
{
    if (argc < 3 || strcmp(argv[1], "r") != 0) {
        fprintf(stderr, "usage: %s r <phys-addr> [words]\n", argv[0]);
        return 2;
    }

    unsigned long addr = strtoul(argv[2], NULL, 0);
    unsigned long words = argc > 3 ? strtoul(argv[3], NULL, 0) : 1;
    if (words == 0)
        words = 1;
    if (addr & 3) {
        fprintf(stderr, "%s: address must be 4-byte aligned\n", argv[0]);
        return 2;
    }

    long pg = sysconf(_SC_PAGESIZE);
    if (pg <= 0) {
        perror("memdump: sysconf");
        return 1;
    }
    unsigned long base = addr & ~(unsigned long)(pg - 1);
    size_t len = (size_t)(addr - base) + (size_t)words * 4;

    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) {
        perror("memdump: open /dev/mem");
        return 1;
    }
    void *m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t)base);
    if (m == MAP_FAILED) {
        perror("memdump: mmap");
        close(fd);
        return 1;
    }

    volatile uint32_t *p = (uint32_t *)((char *)m + (addr - base));
    for (unsigned long i = 0; i < words; i++)
        printf("0x%08lx %08x\n", addr + i * 4, p[i]);

    munmap(m, len);
    close(fd);
    return 0;
}
