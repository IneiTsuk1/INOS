/* memtest: grow the heap, use it, give it back, many times (step 44).
   Each time it gives memory back, the kernel must make every TLB forget
   those pages. Run a few at once with start, then look at tlb. */
#include "syscall.h"

#define PAGES  64
#define ROUNDS 200

int main(void) {
    uint64_t sum = 0;
    for (int round = 0; round < ROUNDS; round++) {
        uint64_t *heap = memory(PAGES);
        if (heap == (uint64_t *)-1) {
            print_error("memtest: out of memory\n");
            return 1;
        }
        for (int page = 0; page < PAGES; page++) {
            uint64_t *word = heap + page * 512;     /* 512 words in a page */
            if (*word != 0) {                       /* new memory must be zero */
                print_error("memtest: memory was not cleared\n");
                return 1;
            }
            *word = round + page;
            sum += *word;
        }
        memory(0);                                  /* give it all back */
    }
    print("memtest: ");
    print_number(ROUNDS);
    print(" rounds of ");
    print_number(PAGES);
    print(" pages, checksum ");
    print_number(sum);
    print("\n");
    return 0;
}
