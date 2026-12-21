/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host test for charger.c: cc -O2 -Wall -Wextra -Werror -o t test-charger.c charger.c
 * Builds small device trees and ramdisks in memory; touches nothing else.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "selector.h"

void cache_clean(void *p, u64 len) { (void)p; (void)len; }

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s (line %d)\n", what, __LINE__); fails++; } \
	else printf("ok   %s\n", what); } while (0)

/* ---- a tiny FDT writer ---- */
struct fdt { u8 st[4096], str[512]; u32 n, sn; };
static void w32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void tok(struct fdt *f, u32 t) { w32(f->st + f->n, t); f->n += 4; }
static void node(struct fdt *f, const char *name)
{
	u32 l = strlen(name) + 1;
	tok(f, 1); memset(f->st + f->n, 0, (l + 3) & ~3U); memcpy(f->st + f->n, name, l); f->n += (l + 3) & ~3U;
}
static void prop(struct fdt *f, const char *name, const void *v, u32 len)
{
	u32 off = f->sn;
	memcpy(f->str + f->sn, name, strlen(name) + 1); f->sn += strlen(name) + 1;
	tok(f, 3); w32(f->st + f->n, len); w32(f->st + f->n + 4, off); f->n += 8;
	memset(f->st + f->n, 0, (len + 3) & ~3U); memcpy(f->st + f->n, v, len); f->n += (len + 3) & ~3U;
}
static void prop_addr(struct fdt *f, const char *name, u64 a, u32 len)
{
	u8 b[8]; for (u32 i = 0; i < len; i++) b[i] = (u8)(a >> (8 * (len - 1 - i)));
	prop(f, name, b, len);
}
static u8 *finish(struct fdt *f, u8 *out)
{
	u32 off_st = 40, off_str = off_st + f->n, total = off_str + f->sn;
	memset(out, 0, total);
	w32(out, 0xD00DFEED); w32(out + 4, total); w32(out + 8, off_st); w32(out + 12, off_str);
	w32(out + 16, 40); w32(out + 20, 17); w32(out + 24, 16); w32(out + 32, f->sn); w32(out + 36, f->n);
	memcpy(out + off_st, f->st, f->n); memcpy(out + off_str, f->str, f->sn);
	return out;
}

/* ---- ramdisk with a bootconfig block, its end at page offset `at` ---- */
static u8 *page;
static void le(u8 *p, u32 v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void ramdisk(u32 at, const char *text, int bad_sum, u64 *start, u64 *end)
{
	u32 tl = strlen(text), size = (tl + 3) & ~3U, sum = 0;
	u8 *e = page + 4096 + at, *t = e - 20 - size;
	memset(page, 0x5A, 3 * 4096);
	memset(t, 0, size); memcpy(t, text, tl);
	for (u32 i = 0; i < size; i++) sum += t[i];
	le(e - 20, size); le(e - 16, sum + (bad_sum ? 1 : 0)); memcpy(e - 12, "#BOOTCONFIG\n", 12);
	*start = (u64)(page + 64); *end = (u64)e;
}

static u8 fdtbuf[8192];
static u8 *make(const char *args, u64 s, u64 e, u32 alen, int nested)
{
	static struct fdt f; memset(&f, 0, sizeof(f));
	node(&f, "");
	node(&f, "chosen");
	if (nested) { node(&f, "inner"); prop(&f, "bootargs", args, strlen(args) + 1); tok(&f, 2); }
	else prop(&f, "bootargs", args, strlen(args) + 1);
	prop_addr(&f, "linux,initrd-start", s, alen);
	prop_addr(&f, "linux,initrd-end", e, alen);
	tok(&f, 2); tok(&f, 2); tok(&f, 9);
	return finish(&f, fdtbuf);
}

/* Parse the result back the way Linux does. */
static int trailer_ok(u64 end, const char *want)
{
	u8 *e = (u8 *)end; u32 size, sum, s = 0;
	if (memcmp(e - 12, "#BOOTCONFIG\n", 12)) return 0;
	size = e[-20] | e[-19] << 8 | e[-18] << 16 | (u32)e[-17] << 24;
	sum = e[-16] | e[-15] << 8 | e[-14] << 16 | (u32)e[-13] << 24;
	for (u32 i = 0; i < size; i++) s += e[-20 - (int)size + (int)i];
	if (s != sum) return 0;
	return memmem(e - 20 - size, size, want, strlen(want)) != NULL && (end & 3) == 0;
}

static u64 prop_end(const struct chosen *c)
{
	u64 v = 0; for (u32 i = 0; i < c->end_len; i++) v = v << 8 | c->end_prop[i]; return v;
}

int main(void)
{
	struct chosen c; u64 s, e; u8 snap[3 * 4096];
	page = aligned_alloc(4096, 3 * 4096);

	const char *base = "androidboot.hardware=qcom\nandroidboot.serialno=123\n";

	/* 1. charger wake, 8-byte props */
	ramdisk(1000, base, 0, &s, &e);
	u8 *fdt = make("console=ttyMSM0 bootinfo.pureason=0x80010 bootmonitor.bootmode=normal", s, e, 8, 0);
	CHECK(chosen_read(fdt, &c), "reads /chosen");
	CHECK(c.initrd_start == s && c.initrd_end == e, "ramdisk bounds");
	CHECK(charger_woke(&c), "0x80010 is a charger wake");
	CHECK(charger_mode(fdt, &c, 0, 0), "adds the charger line");
	CHECK(prop_end(&c) > e && trailer_ok(prop_end(&c), "androidboot.mode = \"charger\"\n"), "valid bootconfig, end moved");
	CHECK(trailer_ok(prop_end(&c), "androidboot.serialno=123\n"), "old lines kept");

	/* 2b. charger wakes as seen on the tablet */
	{
		const char *yes[] = { "bootinfo.pureason=0x40010", "bootinfo.pureason=0x20", "bootinfo.pureason=0x40030" };
		struct chosen y;
		for (unsigned i = 0; i < sizeof(yes) / sizeof(*yes); i++) {
			u8 *f = make(yes[i], s, e, 8, 0);
			char what[128]; snprintf(what, sizeof(what), "charger wake: %s", yes[i]);
			CHECK(chosen_read(f, &y) && charger_woke(&y), what);
		}
	}

	/* 3. not a charger wake */
	const char *no[] = { "bootinfo.pureason=0x80001", "bootinfo.pureason=0x80011",
		"bootinfo.pureason=0x40001", "bootinfo.pureason=0x40011", "bootinfo.pureason=0x80090", "bootinfo.pureason=0x40000", "bootinfo.pureason=zz",
		"bootinfo.pureason=0x80010 bootinfo.pureason=0x80010", "xbootinfo.pureason=0x80010",
		"console=tty0", "bootinfo.pureason=0x123456789" };
	for (unsigned i = 0; i < sizeof(no) / sizeof(*no); i++) {
		fdt = make(no[i], s, e, 8, 0);
		char what[128]; snprintf(what, sizeof(what), "not a charger wake: %s", no[i]);
		CHECK(chosen_read(fdt, &c) && !charger_woke(&c), what);
	}
	fdt = make("bootinfo.pureason=80030", s, e, 8, 0);
	CHECK(chosen_read(fdt, &c) && charger_woke(&c), "hex without 0x, DC charger");

	/* 4. nothing written when a check fails */
	struct { const char *what; u32 at; const char *text; int bad; u64 keep_off; } bad[] = {
		{ "mode already set", 1000, "androidboot.mode = \"normal\"\n", 0, 0 },
		{ "mode already set, indented", 1000, "a=1\n  androidboot.mode=x\n", 0, 0 },
		{ "bad checksum", 1000, base, 1, 0 },
		{ "no room in the page", 4090, base, 0, 0 },
		{ "would write over the boot image", 1000, base, 0, 1 },
	};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		ramdisk(bad[i].at, bad[i].text, bad[i].bad, &s, &e);
		fdt = make("bootinfo.pureason=0x80010", s, e, 8, 0);
		chosen_read(fdt, &c);
		memcpy(snap, page, sizeof(snap));
		u8 fsnap[8192]; memcpy(fsnap, fdtbuf, sizeof(fsnap));
		int r = charger_mode(fdt, &c, bad[i].keep_off ? e - 8 : 0, bad[i].keep_off ? 64 : 0);
		char what[128]; snprintf(what, sizeof(what), "refused, nothing changed: %s", bad[i].what);
		CHECK(!r && !memcmp(snap, page, sizeof(snap)) && !memcmp(fsnap, fdtbuf, sizeof(fsnap)), what);
	}

	/* 5. broken trees */
	ramdisk(1000, base, 0, &s, &e);
	fdt = make("bootinfo.pureason=0x80010", s, e, 8, 1);
	CHECK(!chosen_read(fdt, &c), "bootargs only in a child of /chosen: ignored");
	fdt = make("bootinfo.pureason=0x80010", s, e, 8, 0);
	fdt[7] = 20;	/* totalsize too small */
	CHECK(!chosen_read(fdt, &c), "bad header refused");
	fdt = make("bootinfo.pureason=0x80010", s, e, 8, 0);
	fdt[0] = 0;
	CHECK(!chosen_read(fdt, &c), "bad magic refused");

	printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
	return fails != 0;
}
