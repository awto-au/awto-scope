#include "a2k/ui/screen_mgr.h"
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(a2k_screen_mgr, LOG_LEVEL_DBG);

#define STACK_DEPTH 4

static const a2k_screen_ops_t *s_stack[STACK_DEPTH];
static void                   *s_ctx[STACK_DEPTH];
static int                     s_top = -1;
static bool (*s_key_filter)(uint8_t key);   /* app-wide keys, e.g. mode keys */

void a2k_screen_mgr_init(void) { s_top = -1; }

void a2k_screen_push(const a2k_screen_ops_t *ops, void *ctx)
{
    if (s_top + 1 >= STACK_DEPTH) {
        LOG_ERR("screen stack full");
        return;
    }
    /* Only the top screen holds LVGL objects: tear down the one below first, so the
     * heap peak is one screen, not the whole stack (20 KB pool, awto-2000#235). */
    if (s_top >= 0 && s_stack[s_top]->on_exit) { s_stack[s_top]->on_exit(s_ctx[s_top]); }
    s_top++;
    s_stack[s_top] = ops;
    s_ctx[s_top]   = ctx;
    if (ops->on_enter) { ops->on_enter(ctx); }
}

void a2k_screen_set_root(const a2k_screen_ops_t *ops, void *ctx)
{
    if (s_top >= 0 && s_stack[s_top]->on_exit) { s_stack[s_top]->on_exit(s_ctx[s_top]); }
    s_top = 0;
    s_stack[0] = ops;
    s_ctx[0]   = ctx;
    if (ops->on_enter) { ops->on_enter(ctx); }
}

const a2k_screen_ops_t *a2k_screen_top(void) { return s_top < 0 ? NULL : s_stack[s_top]; }

void a2k_screen_set_key_filter(bool (*filter)(uint8_t key)) { s_key_filter = filter; }

void a2k_screen_pop(void)
{
    if (s_top <= 0) { return; }   /* never pop the root: that would leave no screen */
    if (s_stack[s_top]->on_exit) { s_stack[s_top]->on_exit(s_ctx[s_top]); }
    s_top--;
    if (s_top >= 0 && s_stack[s_top]->on_enter) { s_stack[s_top]->on_enter(s_ctx[s_top]); }
}

void a2k_screen_key(uint8_t key)
{
    if (s_key_filter && s_key_filter(key)) { return; }
    if (s_top < 0) { return; }
    if (s_stack[s_top]->on_key) { s_stack[s_top]->on_key(s_ctx[s_top], key); }
}

void a2k_screen_render(void)
{
    if (s_top < 0) { return; }
    if (s_stack[s_top]->on_render) { s_stack[s_top]->on_render(s_ctx[s_top]); }
}

bool a2k_screen_can_pop(void) { return s_top > 0; }
