/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SELECTOR_H
#define SELECTOR_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef long s64;

#define KEY_UP		1U
#define KEY_DOWN	2U
#define KEY_POWER	4U

struct keys {
	int ok;
	u16 pon, gpio;
};

int keys_init(struct keys *k);
u32 keys_read(const struct keys *k);
int pmic_set_restart_reason(u8 reason);

/* /chosen in ABL's device tree (charger.c). */
struct chosen {
	const u8 *args;
	u8 *end_prop;
	u64 initrd_start, initrd_end;
	u32 args_len, end_len, fdt_size;
};

int chosen_read(u8 *fdt, struct chosen *c);
int charger_woke(const struct chosen *c);
int charger_mode(u8 *fdt, const struct chosen *c, u64 keep, u64 keep_len);
void cache_clean(void *p, u64 len);

u64 timer_ticks(void);
u64 timer_freq(void);

#endif
