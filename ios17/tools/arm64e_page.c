/*
 * arm64e programs on a core without pointer authentication (ARMv8.2). A pointer is never signed and never checked here, so each of
 * the instructions for it has a plain one in its place. They are rewritten in a page of code when it is paged in, after it passed
 * signature validation: the files, their signatures and their hashes stay as Apple made them. The code of a Mach-O is known from
 * its sections (read when its signature is registered), that of the dyld shared cache from the table /chosen/arm64e-code, made
 * from the cache by ios17/tools/ranges.py. What is not reached here (code made at run time) traps: osfmk/arm64/a64emu.c.
 * The rewriting is that of HakiOS's pacstrip (MIT).
 */
#if !HAS_APPLE_PAC
struct cs_arm64e_file {
	const char      *name;
	const uint32_t  *code;          /* pairs of first and end word, ascending */
	uint32_t        count;          /* pairs */
};
#define CS_ARM64E_FILES 128
static struct cs_arm64e_file cs_arm64e_files[CS_ARM64E_FILES];
static uint32_t cs_arm64e_file_count;
static uint8_t cs_arm64e_top[256];      /* the top bytes of the instructions below */
uint32_t cs_arm64e_pages, cs_arm64e_words;

static inline bool
cs_arm64e_plain(uint32_t x, uint32_t *plain)
{
	uint32_t rn = (x >> 5) & 31, base = x & 0x3ff;

	if ((x & 0xfffffbff) == 0xd65f0bff) {                                   /* RETAA, RETAB */
		*plain = 0xd65f03c0;
	} else if ((x & 0xfffff800) == 0xd71f0800 || (x & 0xfffff81f) == 0xd61f081f) {  /* BRAA, BRAB, BRAAZ, BRABZ */
		*plain = 0xd61f0000 | rn << 5;
	} else if ((x & 0xfffff800) == 0xd73f0800 || (x & 0xfffff81f) == 0xd63f081f) {  /* BLRAA, BLRAB, BLRAAZ, BLRABZ */
		*plain = 0xd63f0000 | rn << 5;
	} else if (((x & 0xffffc000) == 0xdac10000 && ((x & 0x2000) == 0 || rn == 31)) ||
	    (x & 0xfffffbe0) == 0xdac143e0) {                                   /* PAC*, AUT*, XPACI, XPACD */
		*plain = 0xd503201f;
	} else if ((x & 0xffe0fc00) == 0x9ac03000) {                            /* PACGA: EOR */
		*plain = 0xca000000 | (x & 0x001f03ff);
	} else if ((x & 0xff200400) == 0xf8200400) {                            /* LDRAA, LDRAB */
		int32_t offset = ((int32_t)(((x >> 12) & 0x1ff) | ((x >> 13) & 0x200)) << 22 >> 22) * 8;
		if (x & 0x800) {                                                /* with writeback */
			if (offset < -256 || offset > 255) {
				return false;
			}
			*plain = 0xf8400c00 | ((uint32_t)offset & 0x1ff) << 12 | base;
		} else if (offset >= 0) {
			*plain = 0xf9400000 | (uint32_t)offset / 8 << 10 | base;
		} else if (offset >= -256) {
			*plain = 0xf8400000 | ((uint32_t)offset & 0x1ff) << 12 | base;
		} else {
			return false;
		}
	} else if ((x & 0x3f200c00) == 0x19000000 && (x & 0x001ff000) == 0 && (x & 0x00800000) == 0) {  /* LDAPUR, STLUR at offset 0 */
		*plain = (x & 0xc0000000) | ((x & 0x00400000) ? 0x38bfc000 : 0x089ffc00) | base;
	} else {
		return false;
	}
	return true;
}

static uint32_t
cs_arm64e_rewrite(uint32_t *word, uint32_t *end)
{
	uint32_t written = 0, plain;

	for (; word < end; word++) {
		if (cs_arm64e_top[*word >> 24] && cs_arm64e_plain(*word, &plain)) {
			*word = plain;
			written++;
		}
	}
	return written;
}

/* /chosen/arm64e-code: a word of files, for each a name of 48 bytes and a word of pairs; then the pairs, file after file. */
static void
cs_arm64e_init(void)
{
	static const uint8_t top[] = { 0xd6, 0xd7, 0xda, 0x9a, 0xf8, 0x19, 0x59, 0x99, 0xd9 };
	DTEntry chosen;
	void const *table;
	unsigned int size;

	for (unsigned i = 0; i < sizeof(top); i++) {
		cs_arm64e_top[top[i]] = 1;
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "arm64e-code", &table, &size) != kSuccess || size < 4) {
		return;
	}
	const uint8_t *at = table, *end = at + size;
	uint32_t files = *(const uint32_t *)table;
	if (files > CS_ARM64E_FILES || 4 + files * 52ULL > size) {
		printf("arm64e-code: %u files in %u bytes, ignored\n", files, size);
		return;
	}
	const uint32_t *code = (const uint32_t *)(at + 4 + files * 52);
	for (uint32_t i = 0; i < files; i++) {
		const uint8_t *file = at + 4 + i * 52;
		uint32_t count = *(const uint32_t *)(file + 48);
		if (file[47] != 0 || count > (uint32_t)(end - (const uint8_t *)code) / 8) {
			printf("arm64e-code: file %u malformed, the rest ignored\n", i);
			return;
		}
		cs_arm64e_files[i] = (struct cs_arm64e_file){ (const char *)file, code, count };
		cs_arm64e_file_count = i + 1;
		code += 2 * count;
	}
	printf("arm64e-code: %u files, %u bytes\n", files, size);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, cs_arm64e_init);

/* The code sections of the Mach-O at blob's base in vp, if it is arm64e. In the context of the process that registers the signature. */
static void
cs_arm64e_sections(struct vnode *vp, struct cs_blob *blob)
{
	const uint32_t most = 32768;
	uint8_t *header = kalloc_data(most, Z_WAITOK);
	int left = 0;

	if (header == NULL) {
		return;
	}
	if (vn_rdwr(UIO_READ, vp, (caddr_t)header, (int)most, blob->csb_base_offset, UIO_SYSSPACE, 0,
	    vfs_context_ucred(vfs_context_kernel()), &left, current_proc()) != 0 || left < 0 || most - (uint32_t)left < sizeof(struct mach_header_64)) {
		goto out;
	}
	uint32_t have = most - (uint32_t)left;
	const struct mach_header_64 *mh = (const void *)header;
	if (mh->magic != MH_MAGIC_64 || mh->cputype != CPU_TYPE_ARM64 || (mh->cpusubtype & ~CPU_SUBTYPE_MASK) != CPU_SUBTYPE_ARM64E) {
		goto out;
	}
	uint32_t at = sizeof(*mh), n = 0;
	for (uint32_t i = 0; i < mh->ncmds && at + sizeof(struct load_command) <= have; i++) {
		const struct load_command *lc = (const void *)(header + at);
		if (lc->cmdsize < sizeof(*lc) || lc->cmdsize > have - at) {
			printf("arm64e: the load commands of %s do not fit in %u bytes\n", vp->v_name ?: "?", most);
			break;
		}
		if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
			const struct segment_command_64 *segment = (const void *)lc;
			const struct section_64 *section = (const void *)(segment + 1);
			for (uint32_t j = 0; j < segment->nsects && (const uint8_t *)(section + 1) <= header + at + lc->cmdsize; j++, section++) {
				if ((section->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) == 0 || section->size == 0) {
					continue;
				}
				uint64_t start = ((uint64_t)blob->csb_base_offset + section->offset) & ~3ULL, end = start + section->size;
				if (n > 0 && (n == CS_ARM64E_CODE_MAX || (start >= blob->csb_arm64e_code[n - 1].end && start - blob->csb_arm64e_code[n - 1].end < 64))) {
					blob->csb_arm64e_code[n - 1].end = MAX(end, blob->csb_arm64e_code[n - 1].end);
				} else {
					blob->csb_arm64e_code[n++] = (struct cs_arm64e_code){ start, end };
				}
			}
		}
		at += lc->cmdsize;
	}
	blob->csb_arm64e_count = n;
out:
	kfree_data(header, most);
}

/* Rewrites the arm64e code in this validated page of vp; kva is a writable kernel address of it. The number of words changed. */
uint32_t
cs_arm64e_page(struct vnode *vp, memory_object_offset_t page_offset, void *kva)
{
	uint32_t written = 0, *page = kva;
	uint64_t page_end = page_offset + PAGE_SIZE;

	if (vp == NULLVP) {
		return 0;
	}
	for (const struct cs_blob *blob = ubc_get_cs_blobs(vp); blob != NULL; blob = blob->csb_next) {
		for (uint32_t i = 0; i < blob->csb_arm64e_count; i++) {
			uint64_t start = MAX(blob->csb_arm64e_code[i].start, page_offset), end = MIN(blob->csb_arm64e_code[i].end, page_end);
			if (start < end) {
				written += cs_arm64e_rewrite(page + (start - page_offset) / 4, page + (end - page_offset) / 4);
			}
		}
	}
	const char *name = vp->v_name;
	if (cs_arm64e_file_count != 0 && name != NULL && strncmp(name, "dyld_shared_cache", 17) == 0) {
		for (uint32_t i = 0; i < cs_arm64e_file_count; i++) {
			const struct cs_arm64e_file *f = &cs_arm64e_files[i];
			if (strcmp(name, f->name) != 0) {
				continue;
			}
			uint32_t first = (uint32_t)(page_offset / 4), last = (uint32_t)(page_end / 4), low = 0, high = f->count;
			while (low < high) {                    /* the first pair that ends in this page or after it */
				uint32_t middle = (low + high) / 2;
				if (f->code[2 * middle + 1] <= first) {
					low = middle + 1;
				} else {
					high = middle;
				}
			}
			for (; low < f->count && f->code[2 * low] < last; low++) {
				uint32_t start = MAX(f->code[2 * low], first), end = MIN(f->code[2 * low + 1], last);
				written += cs_arm64e_rewrite(page + (start - first), page + (end - first));
			}
			break;
		}
	}
	if (written != 0) {
		os_atomic_inc(&cs_arm64e_pages, relaxed);
		os_atomic_add(&cs_arm64e_words, written, relaxed);
	}
	return written;
}
/*
 * How much of size bytes at offset can still be checked against the signature: the code in it may have been rewritten since
 * it was paged in. exec checks the pages of the load commands each time a program starts, and the code often begins in the last.
 */
vm_size_t
cs_arm64e_checkable(struct vnode *vp, memory_object_offset_t offset, vm_size_t size)
{
	for (const struct cs_blob *blob = ubc_get_cs_blobs(vp); blob != NULL; blob = blob->csb_next) {
		for (uint32_t i = 0; i < blob->csb_arm64e_count; i++) {
			const struct cs_arm64e_code *code = &blob->csb_arm64e_code[i];
			uint64_t hashed = 1ULL << blob->csb_hash_pageshift, end = offset + ((size + hashed - 1) & ~(hashed - 1));
			if (code->start < end && code->end > offset) {
				uint64_t good = code->start & ~(hashed - 1);
				size = good > offset ? MIN(size, (vm_size_t)(good - offset)) : 0;
			}
		}
	}
	return size;
}
#else
uint32_t
cs_arm64e_page(__unused struct vnode *vp, __unused memory_object_offset_t page_offset, __unused void *kva)
{
	return 0;
}

vm_size_t
cs_arm64e_checkable(__unused struct vnode *vp, __unused memory_object_offset_t offset, vm_size_t size)
{
	return size;
}
#endif /* !HAS_APPLE_PAC */

