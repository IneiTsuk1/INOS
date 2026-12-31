#pragma once
/* What was printed on the "screen" since stub_forget_printed. */
extern char stub_printed[4096];
void stub_forget_printed(void);

/* The device number of the graphics card that test_intel_gpu.c plays, and its BARs. */
#define SIMULATED_GPU 9
void *simulated_bar(int n, uint64_t offset, uint64_t size);
