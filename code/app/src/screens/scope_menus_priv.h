#ifndef SCOPE_MENUS_PRIV_H
#define SCOPE_MENUS_PRIV_H

/* Softkey page actions split out of scope_menus.c: each page is a v_ (cell text) / a_ (key action) pair. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "screens/scope_menus.h"

/* scope_menus_meas.c: Measure and Cursor pages */
void mn_v_m0(char *b, size_t n);
void mn_v_m1(char *b, size_t n);
void mn_v_m2(char *b, size_t n);
void mn_v_m3(char *b, size_t n);
void mn_a_m0(void);
void mn_a_m1(void);
void mn_a_m2(void);
void mn_a_m3(void);
bool mn_arrow_meas(uint8_t key);
void mn_v_cmode(char *b, size_t n);
void mn_a_cmode(void);
void mn_v_csrc(char *b, size_t n);
void mn_a_csrc(void);
void mn_v_csel(char *b, size_t n);
void mn_a_csel(void);
bool mn_arrow_cur(uint8_t key);

/* scope_menus_store.c: Save / Recall pages */
void mn_v_slot(char *b, size_t n);
void mn_a_slot(void);
void mn_v_wsave(char *b, size_t n);
void mn_a_wsave(void);
void mn_v_wload(char *b, size_t n);
void mn_a_wload(void);
void mn_wload_stat(uint32_t *n, uint32_t *max_us, uint32_t *expired);
void mn_v_s1(char *b, size_t n);
void mn_a_s1(void);
void mn_v_l1(char *b, size_t n);
void mn_a_l1(void);
void mn_v_s2(char *b, size_t n);
void mn_a_s2(void);
void mn_v_l2(char *b, size_t n);
void mn_a_l2(void);
int mn_fb_rc(void);   /* result of the last save / recall action */

#endif /* SCOPE_MENUS_PRIV_H */
