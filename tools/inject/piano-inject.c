// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * piano-inject: put the selector and UEFI into an Android boot.img, the way
 * tools/pack.py does, on the device (recovery has no Python).
 *
 *   piano-inject BOOT.IMG SELECTOR.BIN UEFI.BIN ESP.IMG|--no-esp OUT.IMG
 *   piano-inject --remove BOOT.IMG OUT.IMG
 *   piano-inject --from DONOR.IMG BOOT.IMG OUT.IMG
 *   piano-inject --status BOOT.IMG
 *   piano-inject --keep ACTIVE OTHER
 *
 * BOOT.IMG may already carry a selector; it is taken out first, so running
 * this again replaces an older selector or UEFI, and --remove gives back the
 * plain boot.img. UEFI.BIN is the kernel part of the Mu-piano boot image
 * (BootShim + FD); ESP.IMG is the FAT image UEFI uses as its ESP when the
 * tablet has none (legacy). --no-esp embeds no disk. The output gets a fresh
 * unsigned AVB hash footer for an unlocked device.
 *
 * --from takes the selector and UEFI out of DONOR.IMG, a boot image this tool
 * wrapped before, and wraps BOOT.IMG with them: the same UEFI goes on.
 *
 * --status prints what BOOT.IMG holds: "piano-uefi" (wrapped by this tool),
 * "stock" (a plain Android kernel), "sunuefi" or "piano-multiboot" (another
 * boot loader's wrapping, never touched here), or "unknown".
 *
 * --keep is for Android after a ROM update, which writes a plain boot image
 * to the slot it updates. When ACTIVE (the running slot's boot) is stock and
 * OTHER (the other slot's) is wrapped, ACTIVE gets OTHER's selector and UEFI.
 * Anything else is left alone. With the UEFI uninstalled, neither slot is
 * wrapped, so nothing happens.
 *
 * Every image written is read back and compared. When OUT is the boot image
 * itself (a partition) and the comparison fails, the original goes back.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "piano-avb.h"

#define PAGE           4096u
#define BRANCH_RANGE   (1u << 27)
#define META_SIZE      80u

static const char meta_magic[16] = "PIANO-UEFI-SEL1";

static void fail(const char *msg)
{
	fprintf(stderr, "piano-inject: %s\n", msg);
	exit(1);
}

static uint64_t align(uint64_t n, uint64_t a)
{
	return (n + a - 1) / a * a;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* Reads a file or a block device whole; NULL when it cannot. */
static uint8_t *try_load(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	uint8_t *buf;
	long n;

	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET)) {
		fclose(f);
		return NULL;
	}
	*size = (size_t)n;
	buf = malloc(*size ? *size : 1);
	if (!buf || fread(buf, 1, *size, f) != *size) {
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	return buf;
}

static uint8_t *load(const char *path, size_t *size)
{
	uint8_t *buf = try_load(path, size);

	if (!buf)
		fail(path);
	return buf;
}

/* Writes BUF to PATH, flushes it to the disk and reads it back. */
static int write_checked(const char *path, const uint8_t *buf, size_t size)
{
	FILE *f = fopen(path, "r+b");
	uint8_t *back;
	size_t back_size;
	int ok;

	if (!f)
		f = fopen(path, "wb");	/* a new file; a partition always exists */
	if (!f)
		return 0;
	ok = fwrite(buf, 1, size, f) == size && !fflush(f) && !fsync(fileno(f));
	if (fclose(f) || !ok)
		return 0;
	back = try_load(path, &back_size);
	ok = back && back_size >= size && !memcmp(back, buf, size);
	free(back);
	/* A file must not keep a longer old tail; a partition is always this size. */
	if (ok && back_size > size && truncate(path, (off_t)size))
		ok = 0;
	return ok;
}

static const uint8_t *find(const uint8_t *hay, size_t n, const void *needle, size_t m)
{
	const uint8_t first = *(const uint8_t *)needle;

	for (size_t i = 0; i + m <= n; i++) {
		const uint8_t *p = memchr(hay + i, first, n - m + 1 - i);

		if (!p)
			return NULL;
		i = (size_t)(p - hay);
		if (!memcmp(p, needle, m))
			return p;
	}
	return NULL;
}

/*
 * Other boot loaders for piano that wrap the kernel in boot. Their images are
 * never changed here: each has its own way back to a plain boot image.
 */
static const char *foreign(const uint8_t *img, size_t size)
{
	static const struct { const char *magic, *name; } marks[] = {
		{ "SUNUEFI-SPLITv", "sunuefi" },
		{ "SUNUEFI-RSTRv", "sunuefi" },
		{ "SUNUEFI-EMBEDv", "sunuefi" },
		{ "PIANO-MULTIv", "piano-multiboot" },
	};

	for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++)
		if (find(img, size, marks[i].magic, strlen(marks[i].magic)))
			return marks[i].name;
	return NULL;
}

/* A boot image this tool can read: header v3/v4 with a raw arm64 kernel. */
struct boot {
	uint8_t *img;
	size_t size;
	uint8_t *kernel;
	uint32_t kernel_size;
};

static const char *parse(struct boot *b)
{
	uint32_t ramdisk_size, header_size, version;

	if (b->size < PAGE || memcmp(b->img, "ANDROID!", 8))
		return "not an Android boot image";
	b->kernel_size = rd32(b->img + 8);
	ramdisk_size = rd32(b->img + 12);
	header_size = rd32(b->img + 20);
	version = rd32(b->img + 40);
	if (version != 3 && version != 4)
		return "only boot header v3/v4 is supported";
	if (header_size > PAGE || PAGE + align(b->kernel_size, PAGE) + ramdisk_size > b->size)
		return "boot image is truncated";
	b->kernel = b->img + PAGE;
	if (b->kernel_size < 64 || memcmp(b->kernel, "MZ", 2) || memcmp(b->kernel + 56, "ARMd", 4))
		return "kernel is not a raw arm64 Image";
	if (rd32(b->kernel + 4) >> 26 != 0x5)
		return "kernel code1 is not a branch";
	return NULL;
}

/* The selector's metadata block when KERNEL is wrapped, else NULL. */
static const uint8_t *wrapped(const uint8_t *kernel, size_t size)
{
	uint32_t code1 = rd32(kernel + 4);
	uint64_t sel_off = 4 + (uint64_t)(code1 & 0x3ffffff) * 4;
	const uint8_t *meta;

	if (sel_off >= size)
		return NULL;            /* branch into the kernel: not wrapped */
	meta = find(kernel + sel_off, size - sel_off, meta_magic, sizeof(meta_magic));
	if (!meta || rd64(meta + 16) != sel_off || (size_t)(meta - kernel) + META_SIZE > size)
		return NULL;
	return meta;
}

/* Undo an earlier wrap: restore the kernel header and drop what follows it. */
static size_t unwrap(uint8_t *kernel, size_t size)
{
	const uint8_t *meta = wrapped(kernel, size);
	uint64_t sel_off;

	if (!meta)
		return size;
	sel_off = rd64(meta + 16);
	wr32(kernel + 4, rd32(meta + 24));
	wr64(kernel + 16, rd64(meta + 32));
	if (rd64(meta + 56) && rd64(meta + 56) <= sel_off)
		return rd64(meta + 56);
	/* Older selectors did not keep the kernel size. The kernel file never
	 * extends past image_size, which also covers its BSS. */
	return sel_off < rd64(meta + 32) ? sel_off : rd64(meta + 32);
}

static const char *status(struct boot *b)
{
	const char *other = foreign(b->img, b->size);

	if (other)
		return other;
	if (parse(b))
		return "unknown";
	return wrapped(b->kernel, b->kernel_size) ? "piano-uefi" : "stock";
}

/* The boot image with KERNEL in place of its kernel and a new AVB footer. */
static uint8_t *build_boot(const struct boot *b, const uint8_t *kernel, uint64_t kernel_len)
{
	uint32_t ramdisk_size = rd32(b->img + 12);
	uint32_t header_size = rd32(b->img + 20), version = rd32(b->img + 40);
	const uint8_t *ramdisk = b->img + PAGE + align(b->kernel_size, PAGE);
	size_t img_size;
	uint8_t *img;

	/* piano_avb_footer refuses an image that leaves no room for its footer. */
	img_size = PAGE + align(kernel_len, PAGE) + align(ramdisk_size, PAGE);
	img = calloc(1, img_size);
	if (!img)
		fail("out of memory");
	/* Header: new kernel size, no boot signature (it no longer matches). */
	memcpy(img, b->img, header_size);
	wr32(img + 8, (uint32_t)kernel_len);
	if (version == 4)
		wr32(img + 1580, 0);
	memcpy(img + PAGE, kernel, kernel_len);
	memcpy(img + PAGE + align(kernel_len, PAGE), ramdisk, ramdisk_size);
	return piano_avb_footer(img, img_size, b->size, b->img);
}

/*
 * Writes the new image to PATH. ORIGINAL is what PATH held when it is the
 * boot image itself: put back if the new image does not read back right.
 */
static void put(const char *path, const uint8_t *img, size_t size, const uint8_t *original)
{
	if (write_checked(path, img, size))
		return;
	if (original && write_checked(path, original, size))
		fail("write failed; the original image is back");
	fail(original ? "write failed and the original could not be put back" : "write failed");
}

/* A copy of B's image as read, when OUT is B itself; unwrap changes B. */
static uint8_t *original_if_same(const struct boot *b, const char *in, const char *out)
{
	uint8_t *copy;

	if (strcmp(in, out))
		return NULL;
	copy = malloc(b->size);
	if (!copy)
		fail("out of memory");
	memcpy(copy, b->img, b->size);
	return copy;
}

struct payload {
	const uint8_t *sel, *uefi, *esp;
	size_t sel_size, uefi_size, esp_size;
};

/*
 * Wraps B's kernel (KERNEL_LEN bytes, already unwrapped) with P. Returns the
 * whole partition image, B->size bytes.
 */
static uint8_t *wrap(const struct boot *b, uint64_t kernel_len, const struct payload *p)
{
	uint32_t code1 = rd32(b->kernel + 4);
	uint64_t image_size = rd64(b->kernel + 16);
	uint64_t sel_off, uefi_off, esp_off, end, total;
	const uint8_t *meta;
	size_t meta_off;
	uint8_t *out, *m, *img;

	if (code1 >> 26 != 0x5 || image_size < kernel_len || (rd64(b->kernel + 24) & 1))
		fail("unexpected kernel header");
	meta = find(p->sel, p->sel_size, meta_magic, sizeof(meta_magic));
	if (!meta || (size_t)(meta - p->sel) + META_SIZE > p->sel_size ||
	    find(meta + 1, p->sel_size - (size_t)(meta + 1 - p->sel), meta_magic, sizeof(meta_magic)))
		fail("selector metadata block not found exactly once");
	meta_off = (size_t)(meta - p->sel);

	sel_off = align(image_size, PAGE);
	uefi_off = align(sel_off + p->sel_size + 16384, 0x10000);
	esp_off = align(uefi_off + p->uefi_size, PAGE);
	end = p->esp_size ? esp_off + p->esp_size : uefi_off + p->uefi_size;
	if (!p->esp_size)
		esp_off = 0;
	total = align(end, PAGE);
	if (sel_off - 4 >= BRANCH_RANGE)
		fail("selector out of branch range");

	out = calloc(1, end);
	if (!out)
		fail("out of memory");
	memcpy(out, b->kernel, kernel_len);
	memcpy(out + sel_off, p->sel, p->sel_size);
	memcpy(out + uefi_off, p->uefi, p->uefi_size);
	if (p->esp_size)
		memcpy(out + esp_off, p->esp, p->esp_size);

	m = out + sel_off + meta_off;
	wr64(m + 16, sel_off);
	wr32(m + 24, code1);
	wr32(m + 28, (uint32_t)image_size);
	wr64(m + 32, image_size);
	wr64(m + 40, uefi_off);
	wr64(m + 48, p->uefi_size);
	wr64(m + 56, kernel_len);
	wr64(m + 64, esp_off);
	wr64(m + 72, p->esp_size);
	wr32(out + 4, 0x14000000u | (uint32_t)((sel_off - 4) / 4));
	wr64(out + 16, total);

	img = build_boot(b, out, end);
	printf("kernel %llu bytes, selector at %#llx, uefi at %#llx\n",
	       (unsigned long long)kernel_len, (unsigned long long)sel_off,
	       (unsigned long long)uefi_off);
	free(out);
	return img;
}

/*
 * The selector, UEFI and legacy ESP inside DONOR, a boot image this tool
 * wrapped. The selector is what lies between it and the UEFI, without the
 * zero padding; its metadata is rewritten when it goes on again.
 */
static const char *take_payload(const struct boot *donor, struct payload *p)
{
	const uint8_t *k = donor->kernel, *meta = wrapped(k, donor->kernel_size);
	uint64_t size = donor->kernel_size, sel_off, uefi_off, uefi_size, esp_off, esp_size, sel_end;

	if (!meta)
		return "the donor image has no UEFI";
	sel_off = rd64(meta + 16);
	uefi_off = rd64(meta + 40);
	uefi_size = rd64(meta + 48);
	esp_off = rd64(meta + 64);
	esp_size = rd64(meta + 72);
	if (!uefi_off || !uefi_size || uefi_off > size || uefi_size > size - uefi_off ||
	    (uint64_t)(meta - k) + META_SIZE > uefi_off)
		return "the donor's UEFI is out of bounds";
	if (esp_size && (esp_off < uefi_off + uefi_size || esp_off > size || esp_size > size - esp_off))
		return "the donor's ESP image is out of bounds";
	sel_end = uefi_off;
	while (sel_end > (uint64_t)(meta - k) + META_SIZE && !k[sel_end - 1])
		sel_end--;
	p->sel = k + sel_off;
	p->sel_size = (size_t)(sel_end - sel_off);
	p->uefi = k + uefi_off;
	p->uefi_size = (size_t)uefi_size;
	p->esp = esp_size ? k + esp_off : NULL;
	p->esp_size = (size_t)esp_size;
	return NULL;
}

static void open_boot(struct boot *b, const char *path)
{
	const char *err;

	b->img = load(path, &b->size);
	if (foreign(b->img, b->size))
		fail("another boot loader wraps this image; restore stock boot with its own tool first");
	err = parse(b);
	if (err)
		fail(err);
}

/* Android, after a ROM update. Says what it did; never fails on a choice. */
static int keep(const char *active_path, const char *other_path)
{
	struct boot active = { 0 }, other = { 0 };
	struct payload p;
	const char *st, *err;
	uint8_t *img;
	size_t len;

	active.img = load(active_path, &active.size);
	st = status(&active);
	if (strcmp(st, "stock")) {
		printf("%s: %s, left alone\n", active_path, st);
		return 0;
	}
	other.img = try_load(other_path, &other.size);
	if (!other.img || strcmp(status(&other), "piano-uefi")) {
		printf("%s: no UEFI in the other slot, nothing to keep\n", active_path);
		return 0;
	}
	err = take_payload(&other, &p);
	if (err)
		fail(err);
	/* Stock: unwrap changes nothing, so active.img is still the original. */
	len = unwrap(active.kernel, active.kernel_size);
	img = wrap(&active, len, &p);
	put(active_path, img, active.size, active.img);
	printf("%s: UEFI put back from %s\n", active_path, other_path);
	return 0;
}

int main(int argc, char **argv)
{
	struct boot b = { 0 }, donor = { 0 };
	struct payload p = { 0 };
	const char *err, *boot_path = NULL;
	uint8_t *img, *orig;
	size_t len;

	if (argc == 3 && !strcmp(argv[1], "--status")) {
		b.img = load(argv[2], &b.size);
		puts(status(&b));
		return 0;
	}
	if (argc == 4 && !strcmp(argv[1], "--keep"))
		return keep(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "--remove")) {
		open_boot(&b, argv[2]);
		orig = original_if_same(&b, argv[2], argv[3]);
		len = unwrap(b.kernel, b.kernel_size);
		img = build_boot(&b, b.kernel, len);
		put(argv[3], img, b.size, orig);
		printf("kernel %llu bytes, boot.img %zu bytes\n", (unsigned long long)len, b.size);
		return 0;
	}
	if (argc == 5 && !strcmp(argv[1], "--from")) {
		donor.img = load(argv[2], &donor.size);
		err = parse(&donor);
		if (err || (err = take_payload(&donor, &p)))
			fail(err);
		boot_path = argv[3];
		open_boot(&b, boot_path);
	} else if (argc == 6) {
		boot_path = argv[1];
		open_boot(&b, boot_path);
		p.sel = load(argv[2], &p.sel_size);
		p.uefi = load(argv[3], &p.uefi_size);
		if (strcmp(argv[4], "--no-esp"))
			p.esp = load(argv[4], &p.esp_size);
	} else {
		fail("usage: piano-inject BOOT.IMG SELECTOR.BIN UEFI.BIN ESP.IMG|--no-esp OUT.IMG\n"
		     "       piano-inject --remove BOOT.IMG OUT.IMG\n"
		     "       piano-inject --from DONOR.IMG BOOT.IMG OUT.IMG\n"
		     "       piano-inject --status BOOT.IMG\n"
		     "       piano-inject --keep ACTIVE OTHER");
	}
	orig = original_if_same(&b, boot_path, argv[argc - 1]);
	len = unwrap(b.kernel, b.kernel_size);
	img = wrap(&b, len, &p);
	put(argv[argc - 1], img, b.size, orig);
	printf("boot.img %zu bytes\n", b.size);
	return 0;
}
