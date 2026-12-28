/*
 * FastRPC with the audio DSP's sensors domain, as Android's sscrpcd does it: the hub reads its registry, its chips' configuration
 * and calibration from files, and asks the application processor for them. From hakiOS's drivers/board/fastrpc.c, which runs so on
 * another SM7325 phone; that one's comment describes the protocol.
 *
 * The files are those of the phone's own Android, one pack at firmware/adsp/sensors.pack (work-sensors/make-pack.py), held in memory.
 * What the hub writes (it keeps its registry up to date) stays in that memory too and is gone with the next start: no partition is
 * written.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/board/audio.h>
#include <sys/board/motion.h>
#include <vm/vm_kern.h>
#include "cache.h"
#include "smmu.h"

extern kern_return_t thread_terminate(thread_t thread);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern lck_mtx_t hakios_smmu_lock;

static LCK_GRP_DECLARE(rpc_group, "zijin-sensors-rpc");
static LCK_MTX_DECLARE(rpc_lock, &rpc_group);

/* ---- the DSP's view of our memory: stream 0x1803 of the SMMU, a context of its own (as sound.c's for the sound) ---- */

#define SMMU_BASE               0x15000000u
#define SCTLR_ON                (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define PTE                     (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)
#define STREAM                  0x1803u         /* dt: qcom,msm_fastrpc_compute_cb10 */
#define STREAM_BITS             (3ull << 32)    /* the stream's low bits, where the DSP takes them from */
#define ADDRESSES               0x40000000ull   /* where our memory is in the stream's space */
#define POOL_PAGES              1024u           /* 4 MB: the calls' arguments, and what the DSP asks for */
#define CALL_BYTES              (512u * 1024)   /* the first of it: one call's arguments at a time */

static struct {
	vm_offset_t global, second, bank, tables;
	uint32_t match, context, old_smr, old_s2cr;
	bool on;
} space;
static vm_offset_t pool;
static uint32_t pool_used = CALL_BYTES;

static uint32_t
get(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
put(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile ("dsb sy");
}

/* With hakios_smmu_lock held. */
static bool
space_on(void)
{
	bool used[256] = { false };
	uint32_t idr1, matches, contexts, page, pages, thirds = POOL_PAGES / 512;
	uint64_t *root, *second, table_root;

	space.global = ml_io_map(SMMU_BASE, 0x2000);
	idr1 = get(space.global, SMMU_IDR1);
	matches = get(space.global, SMMU_IDR0) & 0xff;
	contexts = idr1 & 0xff;
	page = idr1 >> 31 ? 0x10000 : 0x1000;
	pages = 2u << (idr1 >> 28 & 7);
	if ((get(space.global, SMMU_SCR0) & 1u << 3) || 2 * pages * page != 0x100000) {
		printf("sensors: rpc: this SMMU's layout is not known\n");
		return false;
	}
	space.match = ~0u;
	for (uint32_t n = 0; n < matches; n++) {
		uint32_t smr = get(space.global, SMMU_SMR(n)), s2cr = get(space.global, SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if (((smr ^ STREAM) & 0x7fff & ~(smr >> 16)) == 0) {
				printf("sensors: rpc: match register %u has stream %#x already (%#x, %#x): left alone\n", n, STREAM, smr, s2cr);
				return false;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		}
	}
	for (space.context = 0; space.context < contexts && used[space.context]; space.context++) {
	}
	if (space.match == ~0u || space.context >= contexts) {
		printf("sensors: rpc: the SMMU has no match register or context left\n");
		return false;
	}
	space.second = ml_io_map(SMMU_BASE + page, 0x1000);
	space.bank = ml_io_map(SMMU_BASE + (pages + space.context) * page, 0x1000);
	if (get(space.bank, SMMU_CB_SCTLR) & 1) {
		printf("sensors: rpc: context %u is on although no stream goes through it: left alone\n", space.context);
		return false;
	}
	if (kmem_alloc(kernel_map, &pool, POOL_PAGES * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &space.tables, (2 + thirds) * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	root[ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		uint64_t *third = (uint64_t *)(space.tables + (2 + t) * 4096);

		second[(ADDRESSES >> 21 & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (unsigned n = 0; n < 512; n++) {
			third[n] = kvtophys(pool + 4096 * (512 * t + n)) | PTE;
		}
	}
	hakios_cache_flush(space.tables, space.tables + (2 + thirds) * 4096);
	hakios_cache_flush(pool, pool + POOL_PAGES * 4096);
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	put(space.second, SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	put(space.second, SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	put(space.bank, SMMU_CB_TCR2, SMMU_TCR2);
	put(space.bank, SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(space.bank, SMMU_CB_TTBR0, (uint32_t)table_root);
	put(space.bank, SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(space.bank, SMMU_CB_TTBR1, 0);
	put(space.bank, SMMU_CB_TTBR1 + 4, 0);
	put(space.bank, SMMU_CB_MAIR0, SMMU_MAIR0);
	put(space.bank, SMMU_CB_MAIR1, 0);
	put(space.bank, SMMU_CB_FSR, SMMU_FSR_ALL);
	put(space.bank, SMMU_CB_TLBIASID, space.context);
	put(space.bank, SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; get(space.bank, SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			printf("sensors: rpc: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	put(space.bank, SMMU_CB_SCTLR, SCTLR_ON);
	put(space.global, SMMU_S2CR(space.match), space.context);
	put(space.global, SMMU_SMR(space.match), 1u << 31 | STREAM);
	space.on = true;
	printf("sensors: rpc: stream %#x goes through context %u of the SMMU (match register %u)\n", STREAM, space.context, space.match);
	return true;
}

static void
space_faults(const char *when)
{
	uint32_t status = space.on ? get(space.bank, SMMU_CB_FSR) & SMMU_FSR_ALL : 0;

	if (status != 0) {
		printf("sensors: rpc: %s: THE SMMU REFUSED THE DSP: fsr %#x, far %#x%08x, fsynr0 %#x\n", when, status,
		    get(space.bank, SMMU_CB_FAR + 4), get(space.bank, SMMU_CB_FAR), get(space.bank, SMMU_CB_FSYNR0));
		put(space.bank, SMMU_CB_FSR, status);
	}
}

static uint64_t
dsp_address(vm_offset_t at)
{
	return STREAM_BITS | (ADDRESSES + (at - pool));
}

/* ---- calls into the DSP --------------------------------------------------------------------------------- */

#define SCALARS(method, in, out)        ((uint32_t)(method) << 24 | (uint32_t)(in) << 16 | (uint32_t)(out) << 8)
#define SCALARS_METHOD(sc)              ((sc) >> 24 & 0x1f)
#define SCALARS_IN(sc)                  ((sc) >> 16 & 0xff)
#define SCALARS_OUT(sc)                 ((sc) >> 8 & 0xff)
#define SCALARS_HANDLES(sc)             ((sc) & 0xff)

#define HANDLE_REMOTECTL        0
#define HANDLE_PROCESS          1
#define HANDLE_LISTENER         3
#define SENSORS_PD              2
#define OUR_PROCESS             0x5a5a          /* the process number the DSP knows our calls by */
#define MAX_ARGS                8

#define AEE_EFAILED             1
#define AEE_ENOMEMORY           2
#define AEE_EBADPARM            14
#define AEE_EUNSUPPORTED        20

struct rpc_message {
	int32_t process, thread;
	uint64_t context;
	uint32_t handle, scalars;
	uint64_t address, size;
};

struct rpc_arg {
	void *data;
	uint32_t length;
};

static struct {
	volatile bool wanted, runs, answered;
	int32_t answer;
	uint64_t context;               /* the call outstanding */
	uint32_t sequence, strays;
} rpc;

/* An answer from the DSP {context, value}. From the DSP link's thread. */
void
hakios_fastrpc_input(const uint8_t *data, uint32_t length)
{
	uint64_t context;
	int32_t value;

	if (length < 12) {
		return;
	}
	memcpy(&context, data, 8);
	memcpy(&value, data + 8, 4);
	lck_mtx_lock(&rpc_lock);
	if (context == rpc.context && !rpc.answered) {
		rpc.answer = value;
		rpc.answered = true;
		wakeup(&rpc);
	} else if (rpc.strays++ < 8) {
		printf("sensors: rpc: an answer for context %#llx (value %d) while %#llx is outstanding\n", context, value, rpc.context);
	}
	lck_mtx_unlock(&rpc_lock);
}

/* One call: HANDLE's method by SCALARS, its input buffers then its output buffers in ARGS. KERNEL: a call of the process itself. */
static int
rpc_call(uint32_t handle, uint32_t scalars, struct rpc_arg *args, bool kernel, int32_t *value)
{
	uint32_t n = SCALARS_IN(scalars) + SCALARS_OUT(scalars);
	size_t at = ((16 + 8 + 16) * (size_t)n + 8 * 16 + 4 * 64 + 4 + 127) & ~(size_t)127;
	uint8_t *base = (uint8_t *)pool;
	struct rpc_message message;
	int error;

	if (n > MAX_ARGS) {
		return EINVAL;
	}
	bzero(base, at);
	for (uint32_t i = 0; i < n; i++) {
		uint64_t *remote = (uint64_t *)(base + 16 * i);
		uint32_t *list = (uint32_t *)(base + 16 * n + 8 * i);
		uint64_t *page = (uint64_t *)(base + 24 * n + 16 * i);
		uint64_t address;

		list[1] = i;
		if (args[i].length == 0) {
			continue;
		}
		at = (at + 127) & ~(size_t)127;
		if (at + args[i].length > CALL_BYTES) {
			return EMSGSIZE;
		}
		address = dsp_address((vm_offset_t)(base + at));
		remote[0] = address;
		remote[1] = args[i].length;
		list[0] = 1;
		page[0] = address & ~0xfffull;
		page[1] = (((address + args[i].length - 1) & ~0xfffull) - page[0]) + 4096;
		if (i < SCALARS_IN(scalars)) {
			memcpy(base + at, args[i].data, args[i].length);
		} else {
			bzero(base + at, args[i].length);
		}
		at += args[i].length;
	}
	hakios_cache_flush(pool, pool + at);
	lck_mtx_lock(&rpc_lock);
	rpc.sequence = rpc.sequence >= 255 ? 1 : rpc.sequence + 1;
	rpc.context = (uint64_t)rpc.sequence << 4 | SENSORS_PD;
	rpc.answered = false;
	lck_mtx_unlock(&rpc_lock);
	message = (struct rpc_message){
		.process = kernel ? 0 : OUR_PROCESS, .thread = OUR_PROCESS + 1, .context = rpc.context, .handle = handle,
		.scalars = scalars, .address = dsp_address(pool), .size = (at + 4095) & ~(size_t)4095,
	};
	error = hakios_adsp_fastrpc_send(&message, sizeof(message));
	if (error != 0) {
		return error;
	}
	/* (the call that waits for the DSP's next one is out all the time: the thread sleeps in it) */
	lck_mtx_lock(&rpc_lock);
	while (!rpc.answered && rpc.wanted) {
		msleep(&rpc, &rpc_lock, PZERO, "sensors-rpc", NULL);
	}
	error = rpc.answered ? 0 : ECANCELED;
	*value = rpc.answer;
	lck_mtx_unlock(&rpc_lock);
	if (error != 0) {
		return error;
	}
	hakios_cache_flush(pool, pool + at);
	for (uint32_t i = SCALARS_IN(scalars); i < n; i++) {
		uint64_t remote = args[i].length != 0 ? *(uint64_t *)(base + 16 * i) : 0;

		/* (the table is the DSP's to write to as well: only an address in the calls' part is read from) */
		if (remote >= dsp_address(pool) && remote - dsp_address(pool) + args[i].length <= CALL_BYTES) {
			memcpy(args[i].data, base + (remote - dsp_address(pool)), args[i].length);
		}
	}
	return 0;
}

/* ---- the files ------------------------------------------------------------------------------------------ */

#define NODES                   512
#define FILES                   32
#define FILE_MOST               (1024u * 1024)

struct node {
	char path[128];                 /* without the first slash */
	uint8_t *data;
	uint32_t size, room, mtime;     /* room: of memory of ours; 0: the bytes lie in the pack */
	bool there, dir;
};
static struct node *nodes;
static uint32_t nodes_used;

static struct {
	struct node *node;              /* NULL: a free slot */
	uint64_t at;                    /* a file's place; a directory's: the next node to look at */
	bool write, append;
} files[FILES];

static struct {
	uint32_t opens, reads, writes, missing, refused;
} count;

/* The DSP's path as ours: no first slash, single slashes, Android's names for the same places taken to one. */
static bool
our_path(const char *theirs, char *ours, size_t room)
{
	char clean[200];
	size_t n = 0;

	for (const char *c = theirs; *c != 0 && n < sizeof(clean) - 1; c++) {
		if (*c != '/' || (n != 0 && clean[n - 1] != '/')) {
			clean[n++] = *c;
		}
	}
	if (n != 0 && clean[n - 1] == '/') {
		n--;
	}
	clean[n] = 0;
	if (strncmp(clean, "persist/", 8) == 0) {
		n = (size_t)snprintf(ours, room, "mnt/vendor/%s", clean);
	} else {
		n = (size_t)snprintf(ours, room, "%s", strncmp(clean, "system/vendor/", 14) == 0 ? clean + 7 : clean);
	}
	return n < room && strnstr(ours, "..", room) == NULL;
}

static struct node *
node_find(const char *path)
{
	for (uint32_t i = 0; i < nodes_used; i++) {
		if (nodes[i].there && strcmp(nodes[i].path, path) == 0) {
			return &nodes[i];
		}
	}
	return NULL;
}

static uint32_t
seconds(void)
{
	struct timeval now;

	microtime(&now);
	return (uint32_t)now.tv_sec;
}

static struct node *
node_new(const char *path, bool dir)
{
	struct node *node = NULL;

	for (uint32_t i = 0; i < nodes_used && node == NULL; i++) {
		if (!nodes[i].there) {
			node = &nodes[i];
			for (unsigned f = 0; f < FILES; f++) {
				node = files[f].node == &nodes[i] ? NULL : node;
			}
		}
	}
	if (node == NULL && nodes_used < NODES) {
		node = &nodes[nodes_used++];
	}
	if (node != NULL) {
		if (node->room != 0) {
			kfree_data(node->data, node->room);
		}
		bzero(node, sizeof(*node));
		strlcpy(node->path, path, sizeof(node->path));
		node->mtime = seconds();
		node->dir = dir;
		node->there = true;
	}
	return node;
}

/* Memory of ours for SIZE bytes of the file, with what it has. */
static bool
node_room(struct node *node, uint32_t size)
{
	uint32_t room;
	uint8_t *data;

	size = MAX(size, node->size);
	room = (size + 4096) & ~4095u;
	if (node->room != 0 && size <= node->room) {
		return true;
	}
	if (size > FILE_MOST || (data = kalloc_data(room, Z_WAITOK | Z_ZERO)) == NULL) {
		return false;
	}
	memcpy(data, node->data, node->size);
	if (node->room != 0) {
		kfree_data(node->data, node->room);
	}
	node->data = data;
	node->room = room;
	return true;
}

/* The pack: "ZJSNS001", the count, then for each {path's bytes, size (~0: a directory), mtime}, the path, the bytes padded to 4. */
static bool
pack_open(void)
{
	uint64_t length = 0;
	const uint8_t *pack = hakios_adsp_fw_file("sensors.pack", &length);
	uint32_t entries, at = 12;

	nodes = kalloc_data(NODES * sizeof(*nodes), Z_WAITOK | Z_ZERO);
	if (pack == NULL || nodes == NULL || length < 12 || length > 16 * 1024 * 1024 || memcmp(pack, "ZJSNS001", 8) != 0) {
		return false;
	}
	memcpy(&entries, pack + 8, 4);
	for (uint32_t i = 0; i < entries; i++) {
		uint32_t head[3];
		struct node *node = &nodes[nodes_used];

		if (nodes_used == NODES || at + sizeof(head) > length) {
			return false;
		}
		memcpy(head, pack + at, sizeof(head));
		at += sizeof(head);
		if (head[0] == 0 || head[0] > sizeof(node->path) || at + head[0] > length || pack[at + head[0] - 1] != 0) {
			return false;
		}
		strlcpy(node->path, (const char *)pack + at, sizeof(node->path));
		at += head[0];
		node->dir = head[1] == ~0u;
		node->size = node->dir ? 0 : head[1];
		node->mtime = head[2];
		if (node->size > FILE_MOST || at + ((node->size + 3) & ~3u) > length) {
			return false;
		}
		node->data = __DECONST(uint8_t *, pack + at);
		at += (node->size + 3) & ~3u;
		node->there = true;
		nodes_used++;
	}
	printf("sensors: rpc: %u files and directories for the hub, %llu KB\n", nodes_used, length / 1024);
	return true;
}

/* ---- the DSP's calls into us -------------------------------------------------------------------------------- */

struct buffers {
	uint32_t n;
	struct {
		const uint8_t *data;
		uint32_t length;
	} b[MAX_ARGS];
	uint32_t sizes[MAX_ARGS];       /* the output buffers the DSP has for the answer */
	uint32_t sized;                 /* how many of them it said */
};

static uint32_t
word(const struct buffers *in, uint32_t at)
{
	uint32_t w = 0;

	if (in->n > 0 && at + 4 <= in->b[0].length) {
		memcpy(&w, in->b[0].data + at, 4);
	}
	return w;
}

/* A string argument (input buffer N). */
static const char *
string_arg(const struct buffers *in, uint32_t n)
{
	return n < in->n && in->b[n].length != 0 && in->b[n].data[in->b[n].length - 1] == 0 ? (const char *)in->b[n].data : NULL;
}

static void
say_missing(const char *what, const char *path)
{
	if (count.missing++ < 24) {
		printf("sensors: rpc: the hub %s \"%s\": not here\n", what, path);
	}
}

/* remotectl: open (method 0) a local interface by name, close (1). */
static uint32_t
remotectl(uint32_t method, const struct buffers *in, uint8_t **out, const uint32_t *room)
{
	const char *name = string_arg(in, 1);
	uint32_t handle = 0;
	int32_t error = 0;

	if (method == 1) {
		return 0;
	}
	if (method != 0 || name == NULL || room[0] < 8) {
		return AEE_EBADPARM;
	}
	if (strcmp(name, "apps_std") == 0) {
		handle = 1;
	} else if (strcmp(name, "apps_mem") == 0) {
		handle = 2;
	} else {
		error = -5;
	}
	memcpy(out[0], &handle, 4);
	memcpy(out[0] + 4, &error, 4);
	printf("sensors: rpc: the DSP opens our \"%s\": %s\n", name, error == 0 ? "given" : "NO SUCH INTERFACE");
	return (uint32_t)error;
}

static uint32_t
file_open(const char *path, const char *mode, uint32_t *fd)
{
	char ours[128];
	struct node *node;
	bool write = mode[0] != 'r' || strchr(mode, '+') != NULL;

	for (*fd = 0; *fd < FILES && files[*fd].node != NULL; (*fd)++) {
	}
	if (*fd == FILES || !our_path(path, ours, sizeof(ours))) {
		return AEE_EFAILED;
	}
	count.opens++;
	node = node_find(ours);
	if (node == NULL && mode[0] != 'r') {
		node = node_new(ours, false);
	}
	if (node == NULL || node->dir) {
		say_missing("opens", path);
		return AEE_EFAILED;
	}
	if (write) {
		if (count.writes < 12) {
			printf("sensors: rpc: the hub writes \"%s\" (\"%s\"): kept in memory\n", path, mode);
		}
		node->mtime = seconds();
		if (mode[0] == 'w') {
			node->size = 0;
		}
	}
	files[*fd].node = node;
	files[*fd].at = 0;
	files[*fd].write = write;
	files[*fd].append = mode[0] == 'a';
	return 0;
}

static uint32_t
apps_std(uint32_t method, const struct buffers *in, uint8_t **out, const uint32_t *room)
{
	uint32_t fd = word(in, 0), length = word(in, 4), n = 0;
	const char *name = string_arg(in, 1);
	struct node *node = fd < FILES ? files[fd].node : NULL;
	char ours[128];

	switch (method) {
	case 0:         /* fopen: the name, the mode -> fd */
	case 19: {      /* fopen_with_env: the variable, the delimiter, the name, the mode -> fd */
		const char *mode = string_arg(in, method == 0 ? 2 : 4);
		char joined[200];
		uint32_t error;

		name = string_arg(in, method == 0 ? 1 : 3);
		if (name == NULL || mode == NULL || room[0] < 4) {
			return AEE_EBADPARM;
		}
		/* (a name on the DSP's search path: its libraries, of which there are none here) */
		snprintf(joined, sizeof(joined), "%s%s", name[0] == '/' ? "" : "vendor/lib/rfsa/adsp/", name);
		error = file_open(joined, mode, &n);
		if (error == 0) {
			memcpy(out[0], &n, 4);
		}
		return error;
	}
	case 2:         /* fflush */
	case 14:        /* clearerr */
	case 23:        /* fsync */
		return 0;
	case 3:         /* fclose */
		if (node != NULL) {
			files[fd].node = NULL;
		}
		return 0;
	case 4:         /* fread: {fd, size} -> {read, eof}, the bytes */
		if (node == NULL || node->dir || room[0] < 8 || room[1] < length) {
			return AEE_EBADPARM;
		}
		n = files[fd].at >= node->size ? 0 : (uint32_t)MIN((uint64_t)length, node->size - files[fd].at);
		memcpy(out[1], node->data + files[fd].at, n);
		files[fd].at += n;
		memcpy(out[0], &n, 4);
		n = n < length;
		memcpy(out[0] + 4, &n, 4);
		count.reads++;
		return 0;
	case 5: {       /* fwrite: {fd, size}, the bytes -> {written, eof} */
		uint64_t at;

		if (node == NULL || !files[fd].write || in->n < 2 || in->b[1].length < length || room[0] < 8) {
			return AEE_EBADPARM;
		}
		at = files[fd].append ? node->size : files[fd].at;
		if (at + length > FILE_MOST || !node_room(node, (uint32_t)at + length)) {
			return AEE_ENOMEMORY;
		}
		if (at > node->size) {
			bzero(node->data + node->size, at - node->size);
		}
		memcpy(node->data + at, in->b[1].data, length);
		files[fd].at = at + length;
		node->size = MAX(node->size, (uint32_t)files[fd].at);
		memcpy(out[0], &length, 4);
		count.writes++;
		return 0;
	}
	case 8:         /* ftell */
	case 10:        /* flen */
	case 12: {      /* feof */
		uint64_t value;

		if (node == NULL || room[0] < 4) {
			return AEE_EBADPARM;
		}
		value = method == 8 ? files[fd].at : method == 10 ? node->size : files[fd].at >= node->size;
		memcpy(out[0], &value, MIN(room[0], 8));
		return 0;
	}
	case 9: {       /* fseek: {fd, offset, whence} */
		uint32_t whence = word(in, 8);
		int64_t to;

		if (node == NULL || whence > 2) {
			return AEE_EBADPARM;
		}
		to = (whence == 0 ? 0 : whence == 1 ? (int64_t)files[fd].at : (int64_t)node->size) + (int32_t)length;
		if (to < 0) {
			return AEE_EBADPARM;
		}
		files[fd].at = (uint64_t)to;
		return 0;
	}
	case 11:        /* rewind */
		if (node != NULL) {
			files[fd].at = 0;
		}
		return 0;
	case 22:        /* fileExists: the name -> a boolean */
		if (name == NULL || room[0] < 1 || !our_path(name, ours, sizeof(ours))) {
			return AEE_EBADPARM;
		}
		out[0][0] = node_find(ours) != NULL;
		return 0;
	case 24:        /* fremove */
	case 30:        /* rmdir */
		node = name != NULL && our_path(name, ours, sizeof(ours)) ? node_find(ours) : NULL;
		if (node == NULL || node->dir != (method == 30)) {
			return AEE_EFAILED;
		}
		node->there = false;
		return 0;
	case 26: {      /* opendir: the name -> a directory (u64) */
		uint64_t dir;

		if (name == NULL || room[0] < 8 || !our_path(name, ours, sizeof(ours))) {
			return AEE_EBADPARM;
		}
		node = node_find(ours);
		for (n = 0; n < FILES && files[n].node != NULL; n++) {
		}
		if (node == NULL || !node->dir || n == FILES) {
			say_missing("lists", name);
			return AEE_EFAILED;
		}
		files[n].node = node;
		files[n].at = 0;
		files[n].write = false;
		dir = n;
		memcpy(out[0], &dir, 8);
		printf("sensors: rpc: the hub lists \"%s\"\n", name);
		return 0;
	}
	case 27:        /* closedir (u64: its low word) */
		if (node != NULL) {
			files[fd].node = NULL;
		}
		return 0;
	case 28: {      /* readdir: a directory -> {inode, name[256], eof} */
		size_t prefix;

		if (node == NULL || !node->dir || room[0] < 264) {
			return AEE_EBADPARM;
		}
		prefix = strlen(node->path);
		for (n = 1; files[fd].at < nodes_used && n != 0;) {
			struct node *child = &nodes[files[fd].at++];

			if (child->there && strncmp(child->path, node->path, prefix) == 0 && child->path[prefix] == '/' &&
			    strchr(child->path + prefix + 1, '/') == NULL) {
				strlcpy((char *)out[0] + 4, child->path + prefix + 1, 255);
				n = 0;
			}
		}
		memcpy(out[0] + 260, &n, 4);
		return 0;
	}
	case 29:        /* mkdir */
		if (name == NULL || !our_path(name, ours, sizeof(ours))) {
			return AEE_EBADPARM;
		}
		node = node_find(ours);
		return node != NULL ? (node->dir ? 0 : AEE_EFAILED) : node_new(ours, true) != NULL ? 0 : AEE_ENOMEMORY;
	case 31: {      /* stat: the name -> {-, device, inode, mode, links, -, size, atime, -, mtime, -, ctime, -} */
		uint64_t wide;

		if (name == NULL || room[0] < 96 || !our_path(name, ours, sizeof(ours))) {
			return AEE_EBADPARM;
		}
		if ((node = node_find(ours)) == NULL) {
			say_missing("asks after", name);
			return AEE_EFAILED;
		}
		wide = (uint64_t)(node - nodes) + 1;
		memcpy(out[0] + 16, &wide, 8);
		n = node->dir ? 040775 : 0100664;
		memcpy(out[0] + 24, &n, 4);
		n = 1;
		memcpy(out[0] + 28, &n, 4);
		wide = node->size;
		memcpy(out[0] + 40, &wide, 8);
		wide = node->mtime;
		memcpy(out[0] + 48, &wide, 8);
		memcpy(out[0] + 64, &wide, 8);
		memcpy(out[0] + 80, &wide, 8);
		return 0;
	}
	case 32:        /* ftrunc: {fd, size} */
		if (node == NULL || !files[fd].write || !node_room(node, length)) {
			return AEE_EFAILED;
		}
		if (length > node->size) {
			bzero(node->data + node->size, length - node->size);
		}
		node->size = length;
		return 0;
	case 33: {      /* frename: the old name, the new */
		const char *name_to = string_arg(in, 2);
		struct node *old;
		char to[128];

		if (name == NULL || name_to == NULL || !our_path(name, ours, sizeof(ours)) || !our_path(name_to, to, sizeof(to))) {
			return AEE_EBADPARM;
		}
		if ((node = node_find(ours)) == NULL || node->dir) {
			return AEE_EFAILED;
		}
		if ((old = node_find(to)) != NULL && old != node) {
			old->there = false;
		}
		strlcpy(node->path, to, sizeof(node->path));
		return 0;
	}
	default:
		if (count.refused++ < 16) {
			printf("sensors: rpc: the hub asks apps_std for method %u: not served\n", method);
		}
		return AEE_EUNSUPPORTED;
	}
}

/* apps_mem: request_map64 (2): {heap, local flags, remote flags, -, vin, length} -> {vapps, vadsp} */
static uint32_t
apps_mem(uint32_t method, const struct buffers *in, uint8_t **out, const uint32_t *room)
{
	struct {
		int32_t process;
		uint32_t flags;
		uint64_t vaddr;
		int32_t num;
		int32_t pad;
	} request;
	struct {
		uint64_t address, size;
	} pages;
	uint64_t answer = 0, length = 0;
	struct rpc_arg args[3];
	int32_t value = -1;
	int error;

	if (method != 2 || room[0] < 16) {
		if (count.refused++ < 16) {
			printf("sensors: rpc: the DSP asks apps_mem for method %u: not served\n", method);
		}
		return AEE_EUNSUPPORTED;
	}
	if (in->n > 0 && in->b[0].length >= 32) {
		memcpy(&length, in->b[0].data + 24, 8);
	}
	if (!(word(in, 8) & 0x1000) || length == 0 || length > POOL_PAGES * 4096ull ||
	    pool_used + (length = (length + 4095) & ~4095ull) > POOL_PAGES * 4096ull) {
		printf("sensors: rpc: the DSP asks for %llu bytes (flags %#x): not given\n", length, word(in, 8));
		return AEE_ENOMEMORY;
	}
	bzero(&request, sizeof(request));
	request.process = OUR_PROCESS;
	request.flags = 0x1000;
	request.num = sizeof(pages);
	pages.address = dsp_address(pool + pool_used);
	pages.size = length;
	args[0] = (struct rpc_arg){ &request, sizeof(request) };
	args[1] = (struct rpc_arg){ &pages, sizeof(pages) };
	args[2] = (struct rpc_arg){ &answer, sizeof(answer) };
	error = rpc_call(HANDLE_PROCESS, SCALARS(4, 2, 1), args, true, &value);
	if (error != 0 || value != 0) {
		printf("sensors: rpc: %llu bytes for the DSP: the mapping failed (%d, the DSP's %d)\n", length, error, value);
		return AEE_EFAILED;
	}
	pool_used += (uint32_t)length;
	answer &= 0xffffffffull;
	memcpy(out[0] + 8, &answer, 8);
	return 0;
}

/* The DSP's call as next2 packed it: each input buffer {length, to 8, the bytes}, then the length of each output buffer. */
static bool
unpack(const uint8_t *data, uint32_t length, uint32_t inputs, uint32_t outputs, struct buffers *in)
{
	uint32_t at = 0;

	bzero(in, sizeof(*in));
	if (inputs > MAX_ARGS || outputs > MAX_ARGS) {
		return false;
	}
	for (uint32_t i = 0; i < inputs; i++) {
		uint32_t n;

		if (at + 4 > length) {
			return false;
		}
		memcpy(&n, data + at, 4);
		at += 4;
		if (n != 0) {
			at = (at + 7) & ~7u;
		}
		if (at > length || n > length - at) {
			return false;
		}
		in->b[i].data = data + at;
		in->b[i].length = n;
		at += n;
		in->n++;
	}
	if (at + 4 * outputs <= length) {
		memcpy(in->sizes, data + at, 4 * outputs);
		in->sized = outputs;
	}
	return true;
}

/* Our answer's output buffers, packed the same way into TO (ROOM bytes); its length. */
static uint32_t
pack(uint8_t *to, uint32_t room, uint8_t **out, const uint32_t *length, uint32_t outputs)
{
	uint32_t at = 0;

	for (uint32_t i = 0; i < outputs; i++) {
		if (at + 4 + 8 + length[i] > room) {
			return 0;
		}
		memcpy(to + at, &length[i], 4);
		at += 4;
		if (length[i] != 0) {
			uint32_t aligned = (at + 7) & ~7u;

			bzero(to + at, aligned - at);
			at = aligned;
			memcpy(to + at, out[i], length[i]);
			at += length[i];
		}
	}
	return at;
}

#define OUT_MOST                (64u * 1024)

/* The sizes of the output buffers: by the method (as proven on the other phone), or as the DSP said them. */
static bool
out_sizes(uint32_t handle, uint32_t method, const struct buffers *in, uint32_t outputs, uint32_t *sizes)
{
	bzero(sizes, sizeof(uint32_t) * MAX_ARGS);
	if (handle == 0 && outputs == 2) {                      /* remotectl: {handle, error} or {error}, the error text */
		sizes[0] = method == 0 ? 8 : 4;
		sizes[1] = word(in, 4);
	} else if (handle == 1 && method == 4 && outputs == 2) {
		sizes[0] = 8;
		sizes[1] = word(in, 4);
	} else if (handle == 1 && (method == 0 || method == 19) && outputs == 1) {
		sizes[0] = 4;
	} else if (handle == 1 && (method == 5 || method == 26) && outputs == 1) {
		sizes[0] = 8;
	} else if (handle == 1 && method == 28 && outputs == 1) {
		sizes[0] = 264;
	} else if (handle == 1 && method == 31 && outputs == 1) {
		sizes[0] = 96;
	} else if (handle == 2 && method == 2 && outputs == 1) {
		sizes[0] = 16;
	} else if (in->sized == outputs) {
		memcpy(sizes, in->sizes, sizeof(uint32_t) * outputs);
	} else {
		return false;
	}
	for (uint32_t i = 0; i < outputs; i++) {
		if (sizes[i] > OUT_MOST) {
			return false;
		}
	}
	return true;
}

#define NEXT_IN                 (64u * 1024)     /* the most of the DSP's input buffers one call of its brings */
#define NEXT_OUT                (68u * 1024)     /* the most our answer's output buffers take, packed */

static bool
step(const char *what, int error, int32_t value)
{
	if (error != 0 || value != 0) {
		printf("sensors: rpc: %s: FAILED (%d, the DSP's %d): the hub's domain is not served\n", what, error, value);
		space_faults(what);
		return false;
	}
	return true;
}

/* Attached, our listener registered: the DSP can call us. */
static bool
listen(void)
{
	static const char name[] = "adsp_default_listener";
	int32_t process = OUR_PROCESS, value = 0;
	char error_text[256] = "";
	uint32_t prim_in[2] = { sizeof(name), sizeof(error_text) }, prim_out[2] = { 0, 0 };
	struct rpc_arg args[4] = { { &process, sizeof(process) } };
	int error;

	error = rpc_call(HANDLE_PROCESS, SCALARS(0, 1, 0), args, true, &value);
	if (!step("the attach to the sensors' domain", error, value)) {
		return false;
	}
	args[0] = (struct rpc_arg){ prim_in, sizeof(prim_in) };
	args[1] = (struct rpc_arg){ __DECONST(char *, name), sizeof(name) };
	args[2] = (struct rpc_arg){ prim_out, sizeof(prim_out) };
	args[3] = (struct rpc_arg){ error_text, sizeof(error_text) };
	error = rpc_call(HANDLE_REMOTECTL, SCALARS(0, 2, 2), args, false, &value);
	if (!step("the listener's opening", error, value != 0 ? value : (int32_t)prim_out[1])) {
		return false;
	}
	error = rpc_call(prim_out[0], SCALARS(0, 0, 0), args, false, &value);
	if (!step("the listener's registering", error, value)) {
		return false;
	}
	error = rpc_call(HANDLE_LISTENER, SCALARS(3, 0, 0), args, false, &value);
	return step("the listener's init2", error, value);
}

static void
rpc_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t *in_packed = NULL, *out_packed = NULL, *out[MAX_ARGS] = { NULL };
	uint32_t packed = 0, context = 0, answer = 0xffffffffu, calls = 0;
	bool on;

	for (unsigned waited = 0; waited < 15000 && rpc.wanted && !hakios_adsp_fastrpc_open(); waited += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	if (!hakios_adsp_fastrpc_open()) {
		printf("sensors: rpc: the DSP's channel is not open: the hub's domain is not served\n");
		goto out;
	}
	if (!pack_open()) {
		printf("sensors: rpc: firmware/adsp/sensors.pack IS MISSING OR DAMAGED: the hub will find no sensor\n");
		goto out;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	on = space_on();
	lck_mtx_unlock(&hakios_smmu_lock);
	in_packed = kalloc_data(NEXT_IN, Z_WAITOK | Z_ZERO);
	out_packed = kalloc_data(NEXT_OUT, Z_WAITOK | Z_ZERO);
	for (unsigned i = 0; i < MAX_ARGS; i++) {
		out[i] = kalloc_data(OUT_MOST, Z_WAITOK | Z_ZERO);
		on = on && out[i] != NULL;
	}
	if (!on || in_packed == NULL || out_packed == NULL || !listen()) {
		goto out;
	}
	printf("sensors: rpc: now serving the hub's domain\n");
	while (rpc.wanted) {
		uint32_t prim_in[4] = { context, answer, packed, NEXT_IN }, prim_out[4] = { 0, 0, 0, 0 };
		uint32_t handle, sc, method, outputs, sizes[MAX_ARGS];
		struct rpc_arg args[4] = {
			{ prim_in, sizeof(prim_in) }, { out_packed, packed }, { prim_out, sizeof(prim_out) }, { in_packed, NEXT_IN },
		};
		struct buffers in;
		int32_t value = 0;
		int error = rpc_call(HANDLE_LISTENER, SCALARS(4, 2, 2), args, false, &value);

		if (!step("the wait for the hub's next call", error, value)) {
			break;
		}
		context = prim_out[0];
		handle = prim_out[1];
		sc = prim_out[2];
		method = SCALARS_METHOD(sc);
		outputs = SCALARS_OUT(sc);
		packed = 0;
		calls++;
		if (prim_out[3] > NEXT_IN || SCALARS_HANDLES(sc) != 0 || !unpack(in_packed, prim_out[3], SCALARS_IN(sc), outputs, &in)) {
			answer = AEE_EBADPARM;
			continue;
		}
		if (method == 31 && in.n > 0 && in.b[0].length >= 4) {
			memcpy(&method, in.b[0].data, 4);
			in.b[0].data += 4;              /* (the method's own words after its number) */
			in.b[0].length -= 4;
		}
		if (!out_sizes(handle, method, &in, outputs, sizes)) {
			if (count.refused++ < 16) {
				printf("sensors: rpc: the DSP calls our handle %u method %u (scalars %#x): not served\n", handle, method, sc);
			}
			answer = AEE_EUNSUPPORTED;
			continue;
		}
		for (uint32_t i = 0; i < outputs; i++) {
			bzero(out[i], sizes[i]);
		}
		answer = handle == 0 ? remotectl(method, &in, out, sizes) : handle == 1 ? apps_std(method, &in, out, sizes) :
		    handle == 2 ? apps_mem(method, &in, out, sizes) : AEE_EUNSUPPORTED;
		packed = pack(out_packed, NEXT_OUT, out, sizes, outputs);
		if (calls == 1 || calls % 1000 == 0) {
			printf("sensors: rpc: %u calls served: %u files opened, %u reads, %u writes, %u not here, %u refused\n", calls, count.opens,
			    count.reads, count.writes, count.missing, count.refused);
		}
	}
out:
	for (unsigned i = 0; i < MAX_ARGS; i++) {
		if (out[i] != NULL) {
			kfree_data(out[i], OUT_MOST);
		}
	}
	if (in_packed != NULL) {
		kfree_data(in_packed, NEXT_IN);
	}
	if (out_packed != NULL) {
		kfree_data(out_packed, NEXT_OUT);
	}
	rpc.runs = false;
	thread_terminate(current_thread());
}

/* One word on the files for the hub's own (SensorsHub.c). */
void
zijin_sensors_rpc_state(char *text, size_t room)
{
	snprintf(text, room, "%s, %u files opened, %u reads, %u writes, %u not here, %u refused", rpc.runs ? "served" : "NOT SERVED",
	    count.opens, count.reads, count.writes, count.missing, count.refused);
}

void
hakios_fastrpc_dsp_up(void)
{
	static bool begun;              /* (once: the pack and the SMMU's context stay) */
	uint32_t stage = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sensors", &stage, sizeof(stage)) || stage == 0 || begun) {
		return;
	}
	begun = rpc.wanted = rpc.runs = true;
	if (kernel_thread_start(rpc_thread, NULL, &thread) != KERN_SUCCESS) {
		rpc.runs = false;
		return;
	}
	thread_deallocate(thread);
}

/* The DSP is about to be shut down. */
void
hakios_fastrpc_dsp_down(void)
{
	lck_mtx_lock(&rpc_lock);
	rpc.wanted = false;
	wakeup(&rpc);
	lck_mtx_unlock(&rpc_lock);
	for (unsigned ms = 0; ms < 2000 && rpc.runs; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (space.on) {
		put(space.global, SMMU_SMR(space.match), space.old_smr);
		put(space.global, SMMU_S2CR(space.match), space.old_s2cr);
		put(space.bank, SMMU_CB_SCTLR, 0);
		space.on = false;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
}
