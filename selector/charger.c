/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Charging while off after Linux or Windows shut the tablet down.
 *
 * Plugging a charger into a tablet that Android turned off makes ABL boot
 * with bootmonitor.bootmode=poweroff_cg, and Android shows its charging
 * screen. After another system shut it down, ABL boots as if the power key
 * was pressed: the tablet starts Visor and then a system. ABL still says
 * why it woke, in bootinfo.pureason on the command line in /chosen:
 *
 *   0x00030  a USB or DC charger
 *   0x00081  the power key, a hard reset (any restart)
 *
 * Seen on the tablet: 0x40010 woken by USB after a shut down, 0x40001 and
 * 0x80001 after a restart. The bits above the low byte change between
 * boots of the same kind, so only the low byte is read.
 *
 * For a wake by a charger alone, the line androidboot.mode = "charger"
 * is added to the bootconfig block at the end of the ramdisk, the same
 * setting ABL gives Android itself for poweroff_cg, and Android starts.
 *
 * Bootconfig (Linux Documentation/admin-guide/bootconfig.rst) ends the
 * ramdisk as: text, le32 size, le32 checksum (byte sum of the text),
 * "#BOOTCONFIG\n". The block grows by one line, so /chosen's
 * linux,initrd-end moves with it. Nothing changes unless every check
 * passes; then the selector starts Android as usual.
 */
#include "selector.h"

#define FDT_MAGIC	0xD00DFEEDU
#define FDT_BEGIN_NODE	1U
#define FDT_END_NODE	2U
#define FDT_PROP	3U
#define FDT_NOP		4U
#define FDT_END		9U
#define FDT_MAX		(2U << 20)

#define PU_CHARGER	0x00030U
#define PU_KEY_OR_RESET	0x00081U

#define BC_MAGIC	"#BOOTCONFIG\n"
#define BC_MAGIC_LEN	12U
#define BC_MAX		32768U
#define BC_LINE		"androidboot.mode = \"charger\"\n"

static u32 be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static u32 le32(const u8 *p)
{
	return (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
}

static void put_le32(u8 *p, u32 v)
{
	for (int i = 0; i < 4; i++)
		p[i] = (u8)(v >> (8 * i));
}

static void put_be(u8 *p, u64 v, u32 len)
{
	for (u32 i = 0; i < len; i++)
		p[i] = (u8)(v >> (8 * (len - 1 - i)));
}

static u64 get_be(const u8 *p, u32 len)
{
	u64 v = 0;

	for (u32 i = 0; i < len; i++)
		v = v << 8 | p[i];
	return v;
}

/* s is NUL-terminated within max bytes and equals t. */
static int str_is(const u8 *s, u32 max, const char *t)
{
	u32 i = 0;

	for (; i < max && t[i]; i++)
		if (s[i] != (u8)t[i])
			return 0;
	return i < max && !t[i] && !s[i];
}

static u32 align4(u32 n)
{
	return (n + 3) & ~3U;
}

/*
 * Finds /chosen's bootargs and ramdisk bounds. Every offset is checked
 * against the blob's own sizes before it is read.
 */
int chosen_read(u8 *fdt, struct chosen *c)
{
	u32 total, off_struct, size_struct, off_str, size_str, p, end;
	u32 depth = 0;
	int in_chosen = 0, seen_chosen = 0;

	c->args = 0;
	c->args_len = c->end_len = c->fdt_size = 0;
	c->initrd_start = c->initrd_end = 0;
	c->end_prop = 0;
	if (be32(fdt) != FDT_MAGIC)
		return 0;
	total = be32(fdt + 4);
	off_struct = be32(fdt + 8);
	off_str = be32(fdt + 12);
	size_str = be32(fdt + 32);
	size_struct = be32(fdt + 36);
	if (total < 40 || total > FDT_MAX || (off_struct & 3) ||
	    off_struct > total || size_struct > total - off_struct ||
	    off_str > total || size_str > total - off_str)
		return 0;
	c->fdt_size = total;

	p = off_struct;
	end = off_struct + size_struct;
	while (p + 4 <= end) {
		u32 tok = be32(fdt + p);

		p += 4;
		if (tok == FDT_BEGIN_NODE) {
			u32 n = 0;

			while (p + n < end && fdt[p + n])
				n++;
			if (p + n >= end)
				return 0;
			depth++;
			if (depth == 2 && str_is(fdt + p, n + 1, "chosen")) {
				if (seen_chosen)
					return 0;	/* two /chosen: refuse */
				in_chosen = seen_chosen = 1;
			}
			p += align4(n + 1);
		} else if (tok == FDT_END_NODE) {
			if (!depth)
				return 0;
			if (depth == 2)
				in_chosen = 0;
			depth--;
		} else if (tok == FDT_PROP) {
			u32 len, name;
			const u8 *val;

			if (p + 8 > end)
				return 0;
			len = be32(fdt + p);
			name = be32(fdt + p + 4);
			p += 8;
			if (len > end - p || name >= size_str)
				return 0;
			val = fdt + p;
			if (in_chosen && depth == 2) {
				const u8 *s = fdt + off_str + name;
				u32 max = size_str - name;

				if (str_is(s, max, "bootargs")) {
					c->args = val;
					c->args_len = len;
				} else if (str_is(s, max, "linux,initrd-start") &&
					   (len == 4 || len == 8)) {
					c->initrd_start = get_be(val, len);
				} else if (str_is(s, max, "linux,initrd-end") &&
					   (len == 4 || len == 8)) {
					c->initrd_end = get_be(val, len);
					c->end_prop = fdt + p;
					c->end_len = len;
				}
			}
			p += align4(len);
		} else if (tok == FDT_END) {
			break;
		} else if (tok != FDT_NOP) {
			return 0;
		}
	}
	return seen_chosen && c->args;
}

/* Value of a whole-word "key=" in the command line, as hex, if present. */
static int arg_hex(const struct chosen *c, const char *key, u32 *out)
{
	const u8 *a = c->args;
	u32 n = c->args_len, klen = 0, count = 0;
	u32 v = 0;

	while (key[klen])
		klen++;
	for (u32 i = 0; i + klen < n; i++) {
		u32 j = 0, d = 0;
		u32 x = 0;

		if (i && a[i - 1] != ' ')
			continue;
		while (j < klen && a[i + j] == (u8)key[j])
			j++;
		if (j < klen)
			continue;
		i += klen;
		if (i + 1 < n && a[i] == '0' && (a[i + 1] == 'x' || a[i + 1] == 'X'))
			i += 2;
		for (; i < n && a[i] && a[i] != ' '; i++, d++) {
			u8 ch = a[i];
			u32 h;

			if (ch >= '0' && ch <= '9')
				h = ch - '0';
			else if (ch >= 'a' && ch <= 'f')
				h = ch - 'a' + 10;
			else if (ch >= 'A' && ch <= 'F')
				h = ch - 'A' + 10;
			else
				return 0;
			x = x << 4 | h;
		}
		if (!d || d > 8)
			return 0;
		v = x;
		count++;
	}
	if (count != 1)		/* missing, or said twice: do not guess */
		return 0;
	*out = v;
	return 1;
}

int charger_woke(const struct chosen *c)
{
	u32 pu;

	if (!arg_hex(c, "bootinfo.pureason=", &pu))
		return 0;
	return (pu & PU_CHARGER) && !(pu & PU_KEY_OR_RESET);
}

/* A line that starts with the key androidboot.mode. */
static int has_mode(const u8 *t, u32 n)
{
	static const char key[] = "androidboot.mode";
	u32 klen = sizeof(key) - 1;

	for (u32 i = 0; i < n; i++) {
		u32 j = 0;

		if (i && t[i - 1] != '\n')
			continue;
		while (i + j < n && (t[i + j] == ' ' || t[i + j] == '\t'))
			j++;
		u32 k = 0;
		while (k < klen && i + j + k < n && t[i + j + k] == (u8)key[k])
			k++;
		if (k == klen && i + j + k < n &&
		    (t[i + j + k] == ' ' || t[i + j + k] == '=' || t[i + j + k] == '\t'))
			return 1;
	}
	return 0;
}

static int overlap(u64 a, u64 alen, u64 b, u64 blen)
{
	return alen && blen && a < b + blen && b < a + alen;
}

/*
 * Adds the charger line. keep/keep_len: memory that must not be written
 * (this boot image). The ramdisk may only grow inside the 4 KiB page its
 * end is already in, which ABL's own allocation covers; if the line does
 * not fit there, nothing is changed.
 */
int charger_mode(u8 *fdt, const struct chosen *c, u64 keep, u64 keep_len)
{
	static const char magic[] = BC_MAGIC, line[] = BC_LINE;
	u32 llen = sizeof(line) - 1;
	u64 start = c->initrd_start, end = c->initrd_end;
	u8 *tail, *text;
	u32 size, sum, len, grow, newsize;
	u64 newend, limit;

	if (!c->end_prop || !start || end <= start || end - start < 20 + 1)
		return 0;
	tail = (u8 *)end;
	for (u32 i = 0; i < BC_MAGIC_LEN; i++)
		if (tail[-(long)BC_MAGIC_LEN + i] != (u8)magic[i])
			return 0;
	size = le32(tail - 20);
	sum = le32(tail - 16);
	if (!size || size > BC_MAX || size + 20 > end - start)
		return 0;
	text = tail - 20 - size;
	{
		u32 s = 0;

		for (u32 i = 0; i < size; i++)
			s += text[i];
		if (s != sum)
			return 0;
	}
	if (has_mode(text, size))
		return 0;

	len = size;
	while (len && !text[len - 1])
		len--;
	grow = (len && text[len - 1] != '\n') ? 1 : 0;
	newsize = len + grow + llen;
	/* ABL ends the block on a 4-byte boundary; do the same. */
	newsize += (u32)((4 - (((u64)text + newsize + 20) & 3)) & 3);
	if (newsize > BC_MAX)
		return 0;
	newend = (u64)text + newsize + 20;
	limit = (end + 4095) & ~4095UL;
	if (newend > limit || (c->end_len == 4 && newend > 0xFFFFFFFFUL))
		return 0;
	if (overlap((u64)text, newend - (u64)text, (u64)fdt, c->fdt_size) ||
	    overlap((u64)text, newend - (u64)text, keep, keep_len))
		return 0;

	cache_clean(text, newend - (u64)text);
	cache_clean(c->end_prop, c->end_len);

	{
		u32 i = len, s = 0;

		if (grow)
			text[i++] = '\n';
		for (u32 j = 0; j < llen; j++)
			text[i++] = (u8)line[j];
		while (i < newsize)
			text[i++] = 0;
		for (i = 0; i < newsize; i++)
			s += text[i];
		put_le32(text + newsize, newsize);
		put_le32(text + newsize + 4, s);
		for (i = 0; i < BC_MAGIC_LEN; i++)
			text[newsize + 8 + i] = (u8)magic[i];
	}
	put_be(c->end_prop, newend, c->end_len);

	cache_clean(text, newend - (u64)text);
	cache_clean(c->end_prop, c->end_len);
	return 1;
}
