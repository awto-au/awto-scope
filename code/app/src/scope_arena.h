#ifndef SCOPE_ARENA_H
#define SCOPE_ARENA_H

/* One 4 KB block for the modes that never run together: cal thread stack, adcab step buffers, CAN thread + data
 * (awto-2000#400). A take hands out the whole block; there is no MPU, so an owner only touches what it was told. */
#include <stddef.h>
#include <zephyr/kernel.h>

#define ARENA_SIZE 4096u

/* The block, or NULL while another mode holds it. owner: the thread that will run on it (its stack at offset 0,
 * created after this call), joined before the block is handed on; NULL for a plain data user. */
void *arena_take(struct k_thread *owner);
/* Hand the block back (data users). A thread owner calls arena_end after the thread has exited. */
void arena_give(void);
/* Owner thread was told to exit: waits up to wait for it, then hands the block back. False = still running. */
bool arena_end(k_timeout_t wait);

/* Last thread that ran on the block, or NULL after a data user: for the stack peak query (:SYSTem:STACks?). */
struct k_thread *arena_last_owner(void);

#endif /* SCOPE_ARENA_H */
