/*
 * mtdoob - read-only NAND inspection for the TG788 settings partition.
 *
 * Mainline writes one settings file into stock's jffs2 overlay. That is only
 * safe if both kernels' NAND drivers agree on the on-flash layout: where the
 * jffs2 cleanmarker sits in the spare (OOB) area, and that pages read back
 * with clean ECC. This tool answers both, using read ioctls only
 * (MEMGETINFO, MEMGETBADBLOCK, MEMREAD); it never writes or erases.
 *
 *   mtdoob snap /dev/mtdN   page 0 of every block: data empty?, jffs2's
 *                           (AUTO_OOB) view of the cleanmarker, raw spare
 *   mtdoob scan /dev/mtdN   ECC read of every page, per-block error report
 *   mtdoob raw /dev/mtdN B  raw spare of pages 0 and 1 of block B (works on
 *                           blocks marked bad: shows the bad-block marker)
 *   mtdoob verify-free /dev/mtdN
 *                           every block whose page 0 is empty: raw-read ALL
 *                           pages, report any page that is not erased (finds
 *                           stray programming that page-0 snapshots miss)
 *
 * Diff two "snap" outputs (before/after a mainline write) to see exactly
 * which blocks mainline touched and what it left in their spare area.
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

/* jffs2 NAND cleanmarker, big-endian MIPS: magic 0x1985, nodetype 0x2003
 * (CLEANMARKER), totlen 8. fs/jffs2/wbuf.c OOB_CM_SIZE is 8 in both the
 * stock 3.4 and the 6.18 kernel, so jffs2 compares/writes these 8 bytes at
 * the start of the spare's free area. */
static const uint8_t cm[8] = { 0x19, 0x85, 0x20, 0x03, 0, 0, 0, 8 };

static int rd(int fd, uint64_t off, void *d, uint32_t len, void *o, uint32_t olen,
	      int mode, struct mtd_read_req_ecc_stats *st)
{
	struct mtd_read_req r;
	int ret;

	memset(&r, 0, sizeof(r));
	r.start = off;
	r.len = d ? len : 0;
	r.ooblen = o ? olen : 0;
	r.usr_data = (uintptr_t)d;
	r.usr_oob = (uintptr_t)o;
	r.mode = mode;
	ret = ioctl(fd, MEMREAD, &r);
	if (st)
		*st = r.ecc_stats;
	if (ret < 0 && errno != EUCLEAN && errno != EBADMSG)
		return -errno;
	return 0;
}

static int all_ff(const uint8_t *p, size_t n)
{
	while (n--)
		if (*p++ != 0xff)
			return 0;
	return 1;
}

static void hex(const uint8_t *p, size_t n)
{
	while (n--)
		printf("%02x", *p++);
}

int main(int argc, char **argv)
{
	struct mtd_info_user mi;
	uint8_t *data, *oob, autoo[64];
	struct mtd_read_req_ecc_stats st;
	unsigned int nblk, b, bad = 0, cnt[4] = { 0 }, eccbad = 0, flips = 0;
	int fd, snap;
	static const char *cls[4] = { "free+CM", "erased-noCM", "data+CM", "data-noCM" };

	if (!(argc == 3 && (!strcmp(argv[1], "snap") || !strcmp(argv[1], "scan") ||
			    !strcmp(argv[1], "verify-free"))) &&
	    !(argc == 4 && !strcmp(argv[1], "raw"))) {
		fprintf(stderr, "usage: %s snap|scan /dev/mtdN | raw /dev/mtdN BLOCK\n", argv[0]);
		return 2;
	}
	snap = !strcmp(argv[1], "snap");
	fd = open(argv[2], O_RDONLY);
	if (fd < 0 || ioctl(fd, MEMGETINFO, &mi) < 0) {
		perror(argv[2]);
		return 1;
	}
	nblk = mi.size / mi.erasesize;
	data = malloc(mi.erasesize);
	oob = malloc(mi.oobsize);
	if (!data || !oob)
		return 1;
	printf("# %s size=0x%x erasesize=0x%x writesize=%u oobsize=%u blocks=%u\n",
	       argv[2], mi.size, mi.erasesize, mi.writesize, mi.oobsize, nblk);

	if (!strcmp(argv[1], "verify-free")) {
		unsigned int nfree = 0, dirty = 0, pg, npg = mi.erasesize / mi.writesize;

		for (b = 0; b < nblk; b++) {
			long long off = (long long)b * mi.erasesize;

			if (ioctl(fd, MEMGETBADBLOCK, &off) > 0)
				continue;
			if (rd(fd, off, data, mi.writesize, oob, mi.oobsize, MTD_OPS_RAW, NULL) ||
			    !all_ff(data, mi.writesize))
				continue;		/* page 0 holds data: not a free block */
			nfree++;
			for (pg = 0; pg < npg; pg++) {
				int bad_pg;

				if (rd(fd, off + pg * mi.writesize, data, mi.writesize, oob,
				       mi.oobsize, MTD_OPS_RAW, NULL)) {
					printf("B%03u page %u: read error\n", b, pg);
					dirty++;
					continue;
				}
				/* page 0 may carry the cleanmarker at spare 1-8 */
				bad_pg = !all_ff(data, mi.writesize) ||
					 (pg ? !all_ff(oob, mi.oobsize)
					     : (oob[0] != 0xff || !all_ff(oob + 9, mi.oobsize - 9)));
				if (bad_pg) {
					printf("B%03u page %u NOT ERASED: data %s spare ", b, pg,
					       all_ff(data, mi.writesize) ? "FF" : "has-data");
					hex(oob, mi.oobsize);
					printf("\n");
					dirty++;
				}
			}
		}
		printf("# verify-free: %u empty blocks checked page by page, %u non-erased pages\n",
		       nfree, dirty);
		return 0;
	}

	if (argc == 4) {
		long long off = strtoll(argv[3], NULL, 0) * (long long)mi.erasesize;
		int pg;

		printf("block %s @0x%llx: MEMGETBADBLOCK=%d\n", argv[3], off,
		       ioctl(fd, MEMGETBADBLOCK, &off));
		for (pg = 0; pg < 2; pg++) {
			if (rd(fd, off + pg * mi.writesize, data, mi.writesize, oob,
			       mi.oobsize, MTD_OPS_RAW, NULL)) {
				printf("page %d: raw read error\n", pg);
				continue;
			}
			printf("page %d: data %s raw spare=", pg,
			       all_ff(data, mi.writesize) ? "all-FF" : "has-data");
			hex(oob, mi.oobsize);
			printf("\n");
		}
		return 0;
	}

	for (b = 0; b < nblk; b++) {
		long long off = (long long)b * mi.erasesize;	/* __kernel_loff_t */
		int c, r;

		if (ioctl(fd, MEMGETBADBLOCK, &off) > 0) {
			bad++;
			printf("B%03u @0x%07llx BAD\n", b, (unsigned long long)off);
			continue;
		}
		if (snap) {
			/* raw page 0 (no ECC correction): data + full spare */
			r = rd(fd, off, data, mi.writesize, oob, mi.oobsize, MTD_OPS_RAW, NULL);
			/* jffs2's view: the start of the spare's free area */
			memset(autoo, 0xee, sizeof(autoo));
			if (!r)
				r = rd(fd, off, NULL, 0, autoo, 12, MTD_OPS_AUTO_OOB, &st);
			if (r) {
				printf("B%03u @0x%07llx READ-ERR %d\n", b, (unsigned long long)off, r);
				continue;
			}
			c = (all_ff(data, mi.writesize) ? 0 : 2) + (memcmp(autoo, cm, sizeof(cm)) ? 1 : 0);
			cnt[c]++;
			printf("B%03u @0x%07llx %-11s auto=", b, (unsigned long long)off, cls[c]);
			hex(autoo, 12);
			printf(" raw=");
			hex(oob, mi.oobsize);
			printf("\n");
		} else {
			r = rd(fd, off, data, mi.erasesize, NULL, 0, MTD_OPS_PLACE_OOB, &st);
			if (r || st.uncorrectable_errors || st.corrected_bitflips) {
				printf("B%03u @0x%07llx r=%d uncorrectable=%u bitflips=%u max=%u\n",
				       b, (unsigned long long)off, r, st.uncorrectable_errors,
				       st.corrected_bitflips, st.max_bitflips);
				eccbad += st.uncorrectable_errors || r;
				flips += st.corrected_bitflips;
			}
		}
	}
	if (snap)
		printf("# summary: %u free+CM, %u erased-noCM, %u data+CM, %u data-noCM, %u bad\n",
		       cnt[0], cnt[1], cnt[2], cnt[3], bad);
	else
		printf("# scan: %u blocks, %u with uncorrectable/read errors, %u corrected bitflips, %u bad\n",
		       nblk, eccbad, flips, bad);
	return 0;
}
