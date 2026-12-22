#ifndef A2K_BOARD_ISR_STACK_WATCH_H
#define A2K_BOARD_ISR_STACK_WATCH_H

#include <stddef.h>

/* Bytes of the ISR stack never touched (0xAA fill intact); *size = the stack size. */
size_t isr_stack_unused(size_t *size);

#endif
