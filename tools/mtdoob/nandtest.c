/*
 * nandtest - contained NAND write test on ONE free block (WRITES FLASH).
 *
 *   nandtest /dev/mtdN BLOCK yes
 *
 * Proves that mainline programs pages in the stock (vendor) layout, without
 * going through jffs2 and without stock ever seeing a bad page:
 *   1. refuse unless BLOCK is a stock-format free block: not bad, page 0 =
 *      0xff data + spare "ff 19 85 20 03 00 00 00 08" + 0xff, every other
 *      page fully erased
 *   2. program page 0 (spare holds the cleanmarker) and page 1 (control)
 *      with random data through the normal ECC write path
 *   3. read both back with ECC: no uncorrectable sector, data identical;
 *      raw: page 0 kept its cleanmarker
 *   4. erase the block; raw read: all 0xff
 *   5. write the cleanmarker spare-only (jffs2's way); raw page 0 must equal
 *      the stock free-block layout byte for byte (ECC bytes still 0xff), and
 *      an ECC read of it must be clean
 * Any failure after step 2 erases the block again and stops: an erased block
 * without a cleanmarker is re-erased and re-marked by stock's own jffs2.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <mtd/mtd-user.h>

static const uint8_t cm[8] = { 0x19, 0x85, 0x20, 0x03, 0, 0, 0, 8 };
static struct mtd_info_user mi;
static int fd;
static long long blk;
static int paths_ok = 1;	/* all write paths verified in step 3 */

static int rd(long long off, void *d, void *o, int mode, struct mtd_read_req_ecc_stats *st)
{
	struct mtd_read_req r;

	memset(&r, 0, sizeof(r));
	r.start = off;
	r.len = d ? mi.writesize : 0;
	r.ooblen = o ? mi.oobsize : 0;
	r.usr_data = (uintptr_t)d;
	r.usr_oob = (uintptr_t)o;
	r.mode = mode;
	if (ioctl(fd, MEMREAD, &r) < 0 && errno != EUCLEAN && errno != EBADMSG)
		return -errno;
	if (st)
		*st = r.ecc_stats;
	return 0;
}

static int wr(long long off, const void *d, size_t dlen, const void *o, size_t olen, int mode)
{
	struct mtd_write_req w;

	memset(&w, 0, sizeof(w));
	w.start = off;
	w.len = d ? dlen : 0;
	w.ooblen = o ? olen : 0;
	w.usr_data = (uintptr_t)d;
	w.usr_oob = (uintptr_t)o;
	w.mode = mode;
	return ioctl(fd, MEMWRITE, &w) < 0 ? -errno : 0;
}

static int erase_blk(void)
{
	struct erase_info_user e = { .start = blk, .length = mi.erasesize };

	return ioctl(fd, MEMERASE, &e) < 0 ? -errno : 0;
}

static int all(const uint8_t *p, size_t n, uint8_t v)
{
	while (n--)
		if (*p++ != v)
			return 0;
	return 1;
}

static void hex(const char *tag, const uint8_t *p, size_t n)
{
	printf("  %s ", tag);
	while (n--)
		printf("%02x", *p++);
	printf("\n");
}

static int fail(const char *why, int cleanup)
{
	printf("FAIL: %s\n", why);
	if (cleanup) {
		int r = erase_blk();

		printf("cleanup: erase block -> %s (stock re-marks an erased block itself)\n",
		       r ? strerror(-r) : "ok");
	}
	return 1;
}

int main(int argc, char **argv)
{
	uint8_t *d, *d2, *t0, *t1, o[64], free_spare[64];
	struct mtd_read_req_ecc_stats st;
	unsigned int pg, npg;
	long long off;

	if (argc != 4 || strcmp(argv[3], "yes")) {
		fprintf(stderr, "usage: %s /dev/mtdN BLOCK yes   (WRITES FLASH)\n", argv[0]);
		return 2;
	}
	fd = open(argv[1], O_RDWR);
	if (fd < 0 || ioctl(fd, MEMGETINFO, &mi) < 0 || mi.oobsize != 64) {
		perror(argv[1]);
		return 2;
	}
	blk = strtoll(argv[2], NULL, 0) * (long long)mi.erasesize;
	npg = mi.erasesize / mi.writesize;
	d = malloc(mi.writesize);
	d2 = malloc(mi.writesize);
	t0 = malloc(mi.writesize);
	t1 = malloc(mi.writesize);
	if (!d || !d2 || !t0 || !t1)
		return 2;
	/* the stock free-block spare: BBM 0xff, cleanmarker at 1-8, rest 0xff */
	memset(free_spare, 0xff, sizeof(free_spare));
	memcpy(free_spare + 1, cm, sizeof(cm));

	printf("== 1: block %s @0x%llx must be a stock-format free block\n", argv[2], blk);
	off = blk;
	if (ioctl(fd, MEMGETBADBLOCK, &off) != 0)
		return fail("block is marked bad", 0);
	for (pg = 0; pg < npg; pg++) {
		if (rd(blk + pg * mi.writesize, d, o, MTD_OPS_RAW, NULL))
			return fail("raw read error", 0);
		if (!all(d, mi.writesize, 0xff) ||
		    (pg == 0 && memcmp(o, free_spare, 64)) ||
		    (pg != 0 && !all(o, 64, 0xff))) {
			printf("  page %u not in the free layout\n", pg);
			hex("spare", o, 64);
			return fail("not a stock-format free block: nothing written", 0);
		}
	}
	printf("  ok: page 0 = cleanmarker only, pages 1-%u erased\n", npg - 1);

	printf("== 2: program test pages (random data)\n"
	       "   p0,p1: data only (driver read-modify-write path)\n"
	       "   p2: data + explicit 0xff spare (plain path)\n"
	       "   p3: data + explicit spare holding the cleanmarker\n"
	       "   p4: cleanmarker spare-only first, then data + the same spare\n");
	{
		int r = open("/dev/urandom", O_RDONLY);
		uint8_t *tp[5];
		uint8_t ffsp[64];
		int verdict[5] = { 0 };

		for (pg = 0; pg < 5; pg++) {
			tp[pg] = malloc(mi.writesize);
			if (!tp[pg] || r < 0 || read(r, tp[pg], mi.writesize) != (ssize_t)mi.writesize)
				return fail("no random data", 0);
		}
		close(r);
		memset(ffsp, 0xff, sizeof(ffsp));
		if (wr(blk, tp[0], mi.writesize, NULL, 0, MTD_OPS_PLACE_OOB) ||
		    wr(blk + 1 * mi.writesize, tp[1], mi.writesize, NULL, 0, MTD_OPS_PLACE_OOB) ||
		    wr(blk + 2 * mi.writesize, tp[2], mi.writesize, ffsp, 64, MTD_OPS_PLACE_OOB) ||
		    wr(blk + 3 * mi.writesize, tp[3], mi.writesize, free_spare, 64, MTD_OPS_PLACE_OOB) ||
		    wr(blk + 4 * mi.writesize, NULL, 0, cm, sizeof(cm), MTD_OPS_AUTO_OOB) ||
		    wr(blk + 4 * mi.writesize, tp[4], mi.writesize, free_spare, 64, MTD_OPS_PLACE_OOB))
			return fail("program failed", 1);

		printf("== 3: read back: ECC and raw, per 512-byte sector, then raw spare\n");
		for (pg = 0; pg < 5; pg++) {
			int mode, bad = 0;

			for (mode = 0; mode < 2; mode++) {
				unsigned int sct;

				memset(&st, 0, sizeof(st));
				if (rd(blk + pg * mi.writesize, d2, NULL,
				       mode ? MTD_OPS_RAW : MTD_OPS_PLACE_OOB, &st))
					return fail("read error", 1);
				printf("  p%u %s:", pg, mode ? "raw" : "ecc");
				if (!mode)
					printf(" unc=%u flips=%u", st.uncorrectable_errors, st.corrected_bitflips);
				if (!mode && st.uncorrectable_errors)
					bad = 1;
				for (sct = 0; sct < mi.writesize / 512; sct++) {
					const uint8_t *x = d2 + sct * 512, *w = tp[pg] + sct * 512;
					unsigned int k = 0;

					while (k < 512 && x[k] == w[k])
						k++;
					if (k == 512)
						printf(" s%u=ok", sct);
					else if (all(x, 512, 0xff))
						printf(" s%u=FF", sct), bad = 1;
					else
						printf(" s%u=diff@%u", sct, k), bad = 1;
				}
				printf("\n");
			}
			if (rd(blk + pg * mi.writesize, d, o, MTD_OPS_RAW, NULL))
				return fail("raw read error", 1);
			hex("     raw spare", o, 64);
			verdict[pg] = !bad;
		}
		for (pg = 0; pg < 5; pg++)
			paths_ok &= verdict[pg];
		printf("  verdict: p0 %s, p1 %s, p2 %s, p3 %s, p4 %s\n",
		       verdict[0] ? "OK" : "BAD", verdict[1] ? "OK" : "BAD", verdict[2] ? "OK" : "BAD",
		       verdict[3] ? "OK" : "BAD", verdict[4] ? "OK" : "BAD");
		printf("== 3b: rest of the block must still be erased\n");
		for (pg = 5; pg < npg; pg++)
			if (rd(blk + pg * mi.writesize, d, o, MTD_OPS_RAW, NULL) ||
			    !all(d, mi.writesize, 0xff) || !all(o, 64, 0xff))
				printf("  page %u NOT erased\n", pg);
	}

	printf("== 4: erase\n");
	if (erase_blk())
		return fail("erase failed", 0);
	for (pg = 0; pg < 2; pg++) {
		if (rd(blk + pg * mi.writesize, d, o, MTD_OPS_RAW, NULL) ||
		    !all(d, mi.writesize, 0xff) || !all(o, 64, 0xff))
			return fail("block not blank after erase", 1);
	}
	printf("  ok: blank\n");

	printf("== 5: cleanmarker, spare-only (jffs2's write), must match stock's layout\n");
	if (wr(blk, NULL, 0, cm, sizeof(cm), MTD_OPS_AUTO_OOB))
		return fail("cleanmarker write failed", 1);
	if (rd(blk, d, o, MTD_OPS_RAW, NULL))
		return fail("raw read error", 1);
	hex("page 0 raw spare", o, 64);
	if (!all(d, mi.writesize, 0xff) || memcmp(o, free_spare, 64))
		return fail("cleanmarker page differs from the stock free-block layout", 1);
	memset(&st, 0, sizeof(st));
	if (rd(blk, d, NULL, MTD_OPS_PLACE_OOB, &st) || st.uncorrectable_errors ||
	    !all(d, mi.writesize, 0xff))
		return fail("ECC read of the clean-marked page", 1);
	printf("%s: block is back to stock's free-block layout byte for byte;\n"
	       "      write paths %s\n", paths_ok ? "PASS" : "FAIL",
	       paths_ok ? "all verified" : "NOT all verified (see the verdict line)");
	return paths_ok ? 0 : 1;
}
