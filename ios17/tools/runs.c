/*
 * runs check|put|cat DEVICE TABLE [BYTES]: the file that `room` made on the iPadOS Data volume, seen from Android, where that volume cannot be
 * mounted. TABLE is place.py's. check: every block of the device in the table still bears its mark ("ROOM" and its number in the file).
 * put: standard input into the file from its start, each block only after its mark was seen, so nothing but the file can be written.
 * cat: BYTES of the file from its start to standard output. Static, no C library (ios17/tools/fill.sh builds and runs it).
 */
typedef unsigned int u32; typedef unsigned long u64;
#define CHUNK 1024u                                                     /* blocks */
static u32 table[2 * 65536], have[CHUNK * 1024] __attribute__((aligned(4096))), want[CHUNK * 1024] __attribute__((aligned(4096)));
static long
sys(long n, long a, long b, long c, long d)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory", "cc");
	return x0;
}
static void say(const char *s) { u64 n = 0; while (s[n]) n++; sys(64, 2, (long)s, n, 0); }
static void
number(u64 v)
{
	char b[24]; int i = 23; b[i] = 0;
	do { b[--i] = '0' + v % 10; } while (v /= 10);
	say(b + i);
}
static __attribute__((noreturn)) void stop(const char *s, u64 v) { say(s); say(" "); number(v); say("\n"); sys(94, 1, 0, 0, 0); __builtin_unreachable(); }
static u64
fill(int fd, void *to, u64 n)
{
	u64 got = 0;
	while (got < n) { long r = sys(63, fd, (long)to + got, n - got, 0); if (r < 0) stop("read error", -r); if (!r) break; got += r; }
	return got;
}
__attribute__((used)) static void
start(long *sp)
{
	char **v = (char **)(sp + 1);
	if (sp[0] < 4) stop("runs check|put|cat DEVICE TABLE [BYTES]", 0);
	char mode = v[1][1];                                            /* h, u, a */
	u64 left = ~0UL, done = 0;
	if (mode == 'a') { left = 0; for (char *c = v[4]; *c; c++) left = left * 10 + (*c - '0'); }
	int t = sys(56, -100, (long)v[3], 0, 0), dev = sys(56, -100, (long)v[2], (mode == 'u' ? 2 : 0) | 0x10000, 0);    /* O_DIRECT (arm64) */
	if (t < 0 || dev < 0) stop("open error", t < 0 ? -t : -dev);
	u32 runs = fill(t, table, sizeof(table)) / 8, block = 0;
	for (u32 r = 0; r < runs && left; r++) {
		for (u32 i = 0; i < table[2 * r + 1] && left; ) {
			u32 n = table[2 * r + 1] - i; if (n > CHUNK) n = CHUNK;
			u64 at = ((u64)table[2 * r] + i) * 4096, got = n * 4096UL;
			if (mode == 'u') {
				got = fill(0, want, n * 4096UL);
				if (!got) { left = 0; break; }
				while (got % 4096) ((char *)want)[got++] = 0;
				n = got / 4096;
			}
			if (sys(67, dev, (long)have, n * 4096UL, at) != (long)(n * 4096UL)) stop("device read error at block", at / 4096);
			if (mode == 'a') {
				if (got > left) got = left;
				for (u64 o = 0; o < got; ) { long w = sys(64, 1, (long)have + o, got - o, 0); if (w <= 0) stop("write error", -w); o += w; }
				left -= got;
			} else {
				for (u32 b = 0; b < n; b++) {
					u32 k = 0, same = mode == 'u';
					for (u32 j = 0; j < 1024 && same; j++) same = have[b * 1024 + j] == want[b * 1024 + j];     /* a second try */
					for (; k < 1024 && !same; k += 2)
						if (have[b * 1024 + k] != 0x4d4f4f52 || have[b * 1024 + k + 1] != block + b) stop("no mark on block of the file", block + b);
				}
				if (mode == 'u' && sys(68, dev, (long)want, n * 4096UL, at) != (long)(n * 4096UL)) stop("device write error at block", at / 4096);
			}
			i += n; block += n; done += got;
		}
	}
	if (mode == 'u' && fill(0, want, 1)) stop("the file is full at block", block);
	if (sys(82, dev, 0, 0, 0) < 0 && mode == 'u') stop("sync error", 0);
	number(runs); say(" runs, "); number(done); say(mode == 'h' ? " bytes marked\n" : mode == 'u' ? " bytes written\n" : " bytes read\n");
	sys(94, 0, 0, 0, 0);
}
__asm__(".globl _start\n_start: mov x0, sp\n b start\n");
