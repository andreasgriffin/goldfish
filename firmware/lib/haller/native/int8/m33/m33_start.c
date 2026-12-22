/*
 * Start-up of the Cortex-M33 test programs under QEMU (mps2-an505): vector table, data and bss, FPU enabled, a heap
 * capped at HEAP_SIZE (link.ld) whose overflow is reported, the stack painted to measure its use, and semihosting for
 * the console, the files and the exit code (newlib's rdimon).
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32_t __data_load[], __data_start[], __data_end[], __bss_start[], __bss_end[];
extern uint8_t __heap_start[], __heap_end[], __stack_limit[], __stack_top[];
extern void initialise_monitor_handles(void);
int main(void);

static uint8_t *brk_at;
size_t m33_heap_peak, m33_heap_failed;

void *_sbrk(ptrdiff_t n)
{
    if (!brk_at)
        brk_at = __heap_start;
    if (n > 0 && (size_t)n > (size_t)(__heap_end - brk_at)) {
        m33_heap_failed += (size_t)n;
        printf("HEAP OVERFLOW: %u bytes asked, %u left of %u\n", (unsigned)n, (unsigned)(__heap_end - brk_at),
               (unsigned)(__heap_end - __heap_start));
        errno = ENOMEM;
        return (void *)-1;
    }
    uint8_t *p = brk_at;
    brk_at += n;
    if ((size_t)(brk_at - __heap_start) > m33_heap_peak)
        m33_heap_peak = (size_t)(brk_at - __heap_start);
    return p;
}

#define PAINT 0x5A5A5A5Au
size_t m33_stack_used(void)
{
    const uint32_t *p = (const uint32_t *)__stack_limit;
    while (p < (const uint32_t *)__stack_top && *p == PAINT)
        p++;
    return (size_t)((const uint8_t *)__stack_top - (const uint8_t *)p);
}

size_t m33_heap_size(void) { return (size_t)(__heap_end - __heap_start); }

void reset_handler(void)
{
    for (uint32_t *s = __data_load, *d = __data_start; d < __data_end;)
        *d++ = *s++;
    for (uint32_t *d = __bss_start; d < __bss_end;)
        *d++ = 0;
    /* paint the stack below the current frame */
    uint32_t *sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    for (uint32_t *p = (uint32_t *)__stack_limit; p < sp - 16; p++)
        *p = PAINT;
    /* FPU: full access to CP10 and CP11 */
    *(volatile uint32_t *)0xE000ED88 |= 0xFu << 20;
    __asm__ volatile("dsb\n isb");
    initialise_monitor_handles();
    exit(main());
}

/* fault report: fault status registers and the stacked program counter and link register */
void fault_report(const uint32_t *frame)
{
    printf("FAULT CFSR %08lx HFSR %08lx MMFAR %08lx BFAR %08lx PC %08lx LR %08lx\n",
           (unsigned long)*(volatile uint32_t *)0xE000ED28, (unsigned long)*(volatile uint32_t *)0xE000ED2C,
           (unsigned long)*(volatile uint32_t *)0xE000ED34, (unsigned long)*(volatile uint32_t *)0xE000ED38,
           (unsigned long)frame[6], (unsigned long)frame[5]);
    exit(99);
}

__attribute__((naked)) static void fault(void)
{
    __asm__ volatile("tst lr, #4\n ite eq\n mrseq r0, msp\n mrsne r0, psp\n b fault_report");
}

__attribute__((section(".vectors"), used)) static const void *const vectors[16] = {
    __stack_top, (void *)reset_handler, (void *)fault, (void *)fault, (void *)fault, (void *)fault, (void *)fault,
};
