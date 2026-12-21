/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Runs before the kernel and picks what starts, from the keys held while
 * the Mi logo shows. Visor (in UEFI) is the menu; this has no screen.
 *
 *   nothing held   UEFI, or Android when the image has no UEFI
 *   volume down    restart into fastboot
 *   volume up      restart into recovery
 *
 * The keys count if pressed within 1.5 s of the selector starting. A boot
 * into recovery, or for charging while off, goes straight to the kernel;
 * so does a start by a charger after Linux or Windows shut down, which
 * becomes Android's charging screen (charger.c).
 *
 * Runs with the MMU and caches off, at EL1, on ABL's state.
 */
#include "selector.h"

/* Restart reasons from the kernel's qcom-reboot-reason driver. */
#define REASON_RECOVERY		0x01
#define REASON_BOOTLOADER	0x02
#define PSCI_SYSTEM_RESET	0x84000009UL

u64 timer_ticks(void)
{
	u64 t;

	__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(t));
	return t;
}

u64 timer_freq(void)
{
	u64 f;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f;
}

static void restart(u8 reason)
{
	pmic_set_restart_reason(reason);
	register u64 x0 __asm__("x0") = PSCI_SYSTEM_RESET;
	__asm__ volatile("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
	for (;;)	/* PSCI does not return; if it does, stay put. */
		__asm__ volatile("wfe");
}

static int can_run(void)
{
	u64 el, sctlr;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	if (el != 4)			/* EL1 only */
		return 0;
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	return !(sctlr & 1);		/* MMU must be off */
}

struct piano_meta {
	char magic[16];
	u64 selector_offset;
	u32 code1, image_size_lo;
	u64 image_size, uefi_offset, uefi_size;
	u64 kernel_size, esp_offset, esp_size;
};

/*
 * Where ABL left Android, for UEFI to start it later without a restart:
 * the kernel entry and ABL's device tree, which holds the ramdisk and the
 * command line, and the ESP image UEFI uses when the tablet has none. Kept
 * in the last page of UEFI's reserved Piano_Log region.
 */
#define ANDROID_HANDOFF		0xD7FFF000UL
#define ANDROID_MAGIC		0x444E41504F4E4950UL	/* "PIANOPAND" */

static void android_handoff(void *fdt, const struct piano_meta *meta, u64 base)
{
	volatile u64 *h = (volatile u64 *)ANDROID_HANDOFF;
	u64 code1 = meta->code1;
	s64 imm = (s64)(code1 << 38) >> 38;	/* imm26 */

	h[1] = base;
	h[2] = base + 4 + (u64)(imm * 4);	/* original primary_entry */
	h[3] = (u64)fdt;
	h[4] = meta->image_size;
	h[5] = meta->esp_offset ? base + meta->esp_offset : 0;
	h[6] = meta->esp_size;
	h[0] = ANDROID_MAGIC;
}

/* ABL's splash framebuffer (cont_splash reservation). */
#define FB_BASE		0xFC800000UL
#define FB_BYTES	0x02B00000UL

/*
 * Clean and invalidate the data cache over [p, p + len). With the MMU off
 * our writes go straight to memory, but lines ABL left dirty could later
 * be written back over them. dc civac works by address with the MMU off.
 */
void cache_clean(void *p, u64 len)
{
	u64 ctr, line, a, end = (u64)p + len;

	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	line = 4UL << ((ctr >> 16) & 0xF);	/* DminLine */
	for (a = (u64)p & ~(line - 1); a < end; a += line)
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * ABL leaves splash lines in the data cache. Clean and invalidate them
 * before UEFI takes the display, or a late eviction writes ABL's stale
 * pixels over what UEFI and then Android put there, and Android started
 * from Visor crashes.
 */
static void fb_clean(void)
{
	cache_clean((void *)FB_BASE, FB_BYTES);
}

/*
 * A restart into recovery loads this same boot image; ABL then says so in
 * the command line in its device tree, as does a start for charging while
 * off. Look for the whole word anywhere in the blob: it only appears in
 * /chosen's bootargs.
 */
static int is_space(u8 c)
{
	return c == 0 || c == ' ' || c == '\t' || c == '\n';
}

static int bootmode_is(const u8 *fdt, const char *mode)
{
	static const char key[] = "bootmonitor.bootmode=";
	u32 size, klen = sizeof(key) - 1, mlen = 0;

	if (fdt[0] != 0xD0 || fdt[1] != 0x0D || fdt[2] != 0xFE || fdt[3] != 0xED)
		return 0;
	size = (u32)fdt[4] << 24 | (u32)fdt[5] << 16 | (u32)fdt[6] << 8 | fdt[7];
	while (mode[mlen])
		mlen++;
	for (u32 i = 0; i + klen + mlen < size; i++) {
		u32 n = 0;

		if (i && !is_space(fdt[i - 1]))
			continue;
		while (n < klen && fdt[i + n] == (u8)key[n])
			n++;
		if (n < klen)
			continue;
		while (n < klen + mlen && fdt[i + n] == (u8)mode[n - klen])
			n++;
		if (n == klen + mlen && is_space(fdt[i + n]))
			return 1;
	}
	return 0;
}

/*
 * Watch the volume keys for a while, so a press that comes a little late
 * still counts. Returns the first volume key seen, or 0.
 */
#define KEY_WINDOW_MS	1500
#define KEY_POLL_MS	20

static u32 keys_wait(const struct keys *k)
{
	u64 freq = timer_freq(), start = timer_ticks();
	u64 window = freq / 1000 * KEY_WINDOW_MS;
	u64 poll = freq / 1000 * KEY_POLL_MS;

	if (!k->ok || !poll)
		return keys_read(k) & (KEY_UP | KEY_DOWN);
	for (;;) {
		u32 held = keys_read(k) & (KEY_UP | KEY_DOWN);
		u64 t = timer_ticks();

		if (held || t - start >= window)
			return held;
		while (timer_ticks() - t < poll)
			;
	}
}

/* Bytes of this boot image in memory from base: kernel, selector, UEFI, ESP. */
static u64 image_end(const struct piano_meta *meta)
{
	u64 end = meta->image_size;

	if (meta->uefi_offset + meta->uefi_size > end)
		end = meta->uefi_offset + meta->uefi_size;
	if (meta->esp_offset + meta->esp_size > end)
		end = meta->esp_offset + meta->esp_size;
	return end;
}

/* Returns 0 to boot Android, 1 to start UEFI. */
int piano_boot(void *fdt, const struct piano_meta *meta, u64 base)
{
	struct keys k;
	u32 held;

	if (!can_run())
		return 0;

	keys_init(&k);

	/*
	 * Recovery and charging while off go straight to the kernel, with no
	 * wait. Volume down still means fastboot; volume up is ignored, as a
	 * restart into recovery from recovery would only come back here.
	 */
	if (bootmode_is(fdt, "recovery") || bootmode_is(fdt, "poweroff_cg")) {
		if (keys_read(&k) & KEY_DOWN)
			restart(REASON_BOOTLOADER);
		return 0;
	}

	/*
	 * Woken from off by a charger after Linux or Windows shut down:
	 * Android's charging screen, as after Android's own shutdown. A held
	 * volume key still wins; see charger.c.
	 */
	if (meta->uefi_offset) {
		struct chosen c;

		if (chosen_read(fdt, &c) && charger_woke(&c)) {
			held = keys_read(&k);
			if (held & KEY_DOWN)
				restart(REASON_BOOTLOADER);
			if (held & KEY_UP)
				restart(REASON_RECOVERY);
			if (charger_mode(fdt, &c, base, image_end(meta)))
				return 0;
		}
	}

	/* Without UEFI there is nothing to wait for: one look at the keys. */
	held = meta->uefi_offset ? keys_wait(&k) : keys_read(&k);
	if (held & KEY_DOWN)
		restart(REASON_BOOTLOADER);
	if (held & KEY_UP)
		restart(REASON_RECOVERY);
	if (!meta->uefi_offset)
		return 0;
	fb_clean();
	android_handoff(fdt, meta, base);
	return 1;
}
