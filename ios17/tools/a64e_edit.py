"""the edits that make this kernel run arm64e programs on cores without pointer authentication, over /tmp/a64e/b (a copy of the files)"""
import shutil; from pathlib import Path
B=Path('/tmp/a64e/b'); shutil.rmtree(B); shutil.copytree('/tmp/a64e/a',B)
def sub(f,*pairs):
    p=B/f; s=p.read_text()
    for a,b,n in pairs:
        assert s.count(a)==n,(f,a[:70],s.count(a)); s=s.replace(a,b)
    p.write_text(s)

sub('bsd/dev/arm/kern_machdep.c',("""			case CPU_SUBTYPE_ARM64_ALL:
				return 9;
			}
			break;

		case CPU_SUBTYPE_ARM64E:""","""			case CPU_SUBTYPE_ARM64_ALL:
				return 9;
#if !HAS_APPLE_PAC
			/*
			 * No pointer authentication here: arm64e programs run with it left out (bsd/kern/ubc_subr.c rewrites
			 * their code as it is paged in, osfmk/arm64/a64emu.c does the rest). After any arm64 slice.
			 */
			case CPU_SUBTYPE_ARM64E:
				return grade_arm64e_binary(execfeatures) ? 8 : 0;
#endif /* !HAS_APPLE_PAC */
			}
			break;

		case CPU_SUBTYPE_ARM64E:""",1))

sub('bsd/kern/kern_exec.c',('#if __has_feature(ptrauth_calls)\n#define PTRAUTH_DISABLED_FLAG "ptrauth_disabled=1"\n#define DYLD_ARM64E_ABI_KEY "arm64e_abi="\n#endif /* __has_feature(ptrauth_calls) */\n','#define PTRAUTH_DISABLED_FLAG "ptrauth_disabled=1"\n#define DYLD_ARM64E_ABI_KEY "arm64e_abi="\n',1),("""#if __has_feature(ptrauth_calls)
static inline bool
is_arm64e_running_as_arm64(const struct image_params *imgp)
{
	return (imgp->ip_origcpusubtype & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E &&
	       (imgp->ip_flags & IMGPF_NOJOP);
}
#endif /* __has_feature(ptrauth_calls) */""","""/* Without pointer authentication every arm64e program is one: dyld then takes arm64 libraries for it too. */
static inline bool
is_arm64e_running_as_arm64(const struct image_params *imgp)
{
	return (imgp->ip_origcpusubtype & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E
#if __has_feature(ptrauth_calls)
	       && (imgp->ip_flags & IMGPF_NOJOP)
#endif
	;
}""",1),("""#if __has_feature(ptrauth_calls)
	if (is_arm64e_running_as_arm64(imgp)) {""","""	if (is_arm64e_running_as_arm64(imgp)) {""",1),("""		imgp->ip_applec++;
	}
#endif /* __has_feature(ptrauth_calls) */""","""		imgp->ip_applec++;
	}""",1))

p='#if defined(HAS_APPLE_PAC)\n'; e='#endif /* defined(HAS_APPLE_PAC) */'
sub('osfmk/vm/vm_dyld_pager.c',(p+'#include <ptrauth.h>\n#include <arm/misc_protos.h>\n'+e,"""#if defined(__arm64__)
#include <ptrauth.h>            /* ptrauth_key: arm64e's fixups are applied without pointer authentication too, unsigned */
#endif
#if defined(HAS_APPLE_PAC)
#include <arm/misc_protos.h>
"""+e,1),
 (p+"""/*
 * Sign a pointer needed for fixups.
 */""","""#if defined(__arm64__)
/*
 * Sign a pointer needed for fixups.
 */""",1),
 ("""	uint64_t         *signedAddr)
{
	// don't sign NULL""","""	uint64_t         *signedAddr)
{
#if !defined(HAS_APPLE_PAC)
#pragma unused(loc, addrDiv, diversity, key, pager)
	*signedAddr = unsignedAddr;
	return KERN_SUCCESS;
#else
	// don't sign NULL""",1),
 ("""		printf("%s(): Invalid ptr auth key %d\\n", __func__, key);
		return KERN_FAILURE;
	}
	return KERN_SUCCESS;
}""","""		printf("%s(): Invalid ptr auth key %d\\n", __func__, key);
		return KERN_FAILURE;
	}
	return KERN_SUCCESS;
#endif
}""",1),
 ("""	} while (delta != 0);
	return KERN_SUCCESS;
}
"""+e,"""	} while (delta != 0);
	return KERN_SUCCESS;
}
#endif /* defined(__arm64__) */""",1),
 (p+"	case DYLD_CHAINED_PTR_ARM64E:","#if defined(__arm64__)\n	case DYLD_CHAINED_PTR_ARM64E:",1),
 ("		fixupCachePageAuth64(userVA, contents, end_contents, pager, segInfo, pageIndex);\n		break;\n"+e,"		fixupCachePageAuth64(userVA, contents, end_contents, pager, segInfo, pageIndex);\n		break;\n#endif /* defined(__arm64__) */",1))

sub('osfmk/conf/files.arm64',("osfmk/arm64/sleh.c			standard\n","osfmk/arm64/sleh.c			standard\nosfmk/arm64/a64emu.c		standard\n",1))
sub('osfmk/arm64/sleh.c',("static void handle_uncategorized(arm_saved_state_t *);\n","static void handle_uncategorized(arm_saved_state_t *);\nextern bool a64emu(arm_context_t *context);\n",1),
 ("#endif /* CONFIG_XNUPOST */\n		handle_uncategorized(&context->ss);","#endif /* CONFIG_XNUPOST */\n		if (is_user && a64emu(context)) {      /* arm64e's instructions on a core without them */\n			break;\n		}\n		handle_uncategorized(&context->ss);",1))
for f,n in (('osfmk/kern/host.c','master_id'),('osfmk/kern/processor.c','cpu_id')):
    s=(B/f).read_text(); a='cpu_subtype = slot_subtype(%s);'%n; k=s.count(a); print(f,k)
    sub(f,(a,'cpu_subtype = user_cpu_subtype(slot_subtype(%s));'%n,k))
s=(B/'osfmk/kern/processor.c').read_text(); i=s.index('kern_return_t\nprocessor_info(')
s=s[:i]+"""/*
 * What user space is told of the processor. Its arm64e programs run here without pointer authentication; the system of an arm64e
 * device filters by this what the device can do (all of Control Center's modules ask for "arm64e"). Boot argument arm64e-user=1.
 */
static TUNABLE(bool, arm64e_user, "arm64e-user", false);

cpu_subtype_t
user_cpu_subtype(cpu_subtype_t subtype)
{
	return arm64e_user ? CPU_SUBTYPE_ARM64E : subtype;
}

"""+s[i:]; (B/'osfmk/kern/processor.c').write_text(s)
s=(B/'osfmk/kern/host.c').read_text(); i=s.index('kern_return_t\nhost_info(host_t'); (B/'osfmk/kern/host.c').write_text(s[:i]+"extern cpu_subtype_t user_cpu_subtype(cpu_subtype_t subtype);\n\n"+s[i:])

sub('bsd/sys/ubc_internal.h',("	vm_size_t       csb_native4k_hash_count;\n};","""	vm_size_t       csb_native4k_hash_count;

	/* The code of an arm64e Mach-O, offsets in the file: rewritten as it is paged in on a core without pointer authentication. */
#define CS_ARM64E_CODE_MAX 8
	uint32_t        csb_arm64e_count;
	struct cs_arm64e_code {
		uint64_t        start, end;
	} csb_arm64e_code[CS_ARM64E_CODE_MAX];
};""",1))
sub('osfmk/vm/vm_fault.c',("""	/* Boot-argument fixups of signed text land after validation, through the physical aperture, before any mapping. */
	if (validated == VMP_CS_ALL_TRUE && tainted == VMP_CS_ALL_FALSE &&
	    cs_text_fixup_page(vnode, mo_offset, (void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT)) != 0) {""","""	/* Boot-argument fixups of signed text land after validation, through the physical aperture, before any mapping. */
	uint32_t written = 0;
	if (validated == VMP_CS_ALL_TRUE && tainted == VMP_CS_ALL_FALSE) {
		void *content = (void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT);
		written = cs_text_fixup_page(vnode, mo_offset, content) + cs_arm64e_page(vnode, mo_offset, content);
	}
	if (written != 0) {""",1))
sub('osfmk/vm/vm_protos.h',("extern uint32_t cs_text_fixup_page(","extern uint32_t cs_arm64e_page(struct vnode *vp, memory_object_offset_t page_offset, void *kva);\nextern uint32_t cs_text_fixup_page(",1))
T=Path(__file__).resolve().parent
s=(B/'bsd/kern/ubc_subr.c').read_text(); mark='/*\n * Applies the fixups that fall in this validated page of vp.'; assert s.count(mark)==1
s=s.replace(mark,(T/'arm64e_page.c').read_text()+mark)
a="	error = accelerate_entitlement_queries(&tmp_blob);\n	if (error != 0) {\n		goto out;\n	}\n\n	/*\n	 * Parse and set the Team ID"; assert s.count(a)==1
s=s.replace(a,"	error = accelerate_entitlement_queries(&tmp_blob);\n	if (error != 0) {\n		goto out;\n	}\n\n#if !HAS_APPLE_PAC\n	cs_arm64e_sections(vp, &tmp_blob);\n#endif\n\n	/*\n	 * Parse and set the Team ID")
a='\nint\nubc_cs_blob_add(\n'; assert s.count(a)==1
s=s.replace(a,"\n#if !HAS_APPLE_PAC\nstatic void cs_arm64e_sections(struct vnode *vp, struct cs_blob *blob);\n#endif\n"+a); (B/'bsd/kern/ubc_subr.c').write_text(s)
e=(T.parents[1]/'refs/hakios-common/arch/arm64/kernel/a64emu.c').read_text()
import re
i=e.index('/*\n * The setters of a saved state'); j=e.index('#include <mach/mach_types.h>'); e=e[:i]+e[j:]
e=e.replace('hakios_a64emu','a64emu').replace("""Darwin 26 user space is arm64e only. arch/arm64/tools/pacstrip rewrites the code sections of the dyld
 * shared cache and of the programs we ship so that pointer authentication is the identity: a""","""An iPhone's user space is arm64e only. bsd/kern/ubc_subr.c (cs_arm64e_page) rewrites the code of the dyld
 * shared cache and of programs as it is paged in, so that pointer authentication is the identity: a""").replace('What it could not rewrite, or does not know about (code outside the sections\n * it walks, code generated at run time)','What it could not rewrite, or does not know about (code outside the sections\n * it knows, code generated at run time)')
e=e.replace('/*\n * The instructions of arm64e','/*\n * From HakiOS (arch/arm64/kernel/a64emu.c, APSL-2.0).\n *\n * The instructions of arm64e',1)
# JavaScript's compiled code is made with these instructions too, at run time: each is replaced where it stands the first time it traps
def once(a,b):
    global e
    assert e.count(a)==1,a; e=e.replace(a,b)
once("#include <machine/atomic.h>\n","#include <machine/atomic.h>\n#include <vm/pmap.h>\n#include <vm/vm_map.h>\n")
once("bool\na64emu(arm_context_t *context)\n{","""/* What an instruction of code made at run time becomes: the same without a signature. 0: it stays. */
static uint32_t
plain_form(uint32_t instr, unsigned kind)
{
	switch (kind) {
	case EMU_RET:
		return 0xd65f03c0U;
	case EMU_BR:
		return 0xd61f0000U | (instr & 0x3e0U);
	case EMU_BLR:
		return 0xd63f0000U | (instr & 0x3e0U);
	case EMU_PAC:
		return 0xd503201fU;
	default:
		return 0;
	}
}

static bool
is_plain_form(uint32_t instr)
{
	return instr == 0xd503201fU || (instr & 0xfffffc1fU) == 0xd65f0000U || (instr & 0xfffffc1fU) == 0xd61f0000U ||
	       (instr & 0xfffffc1fU) == 0xd63f0000U;
}

/*
 * JavaScript's compiler writes arm64e's branches and returns into its code, where a trap for each would come millions of times: the
 * instruction is replaced through the physical aperture, once, in memory mapped for a JIT only. The map's lock keeps the
 * mapping; the exchange leaves alone what was written meanwhile.
 */
static void
rewrite_jit(uint64_t pc, uint32_t instr, uint32_t plain)
{
	static uint64_t rewritten;
	vm_map_t map = current_map();
	vm_map_entry_t entry;
	ppnum_t page;

	vm_map_lock_read(map);
	if (vm_map_lookup_entry(map, vm_map_trunc_page(pc, vm_map_page_mask(map)), &entry) && entry->used_for_jit &&
	    (page = pmap_find_phys(map->pmap, pc)) != 0) {
		uint32_t *kva = (uint32_t *)phystokv(((pmap_paddr_t)page << PAGE_SHIFT) | (pc & PAGE_MASK));

		if (os_atomic_cmpxchg(kva, instr, plain, relaxed)) {
			uint64_t n = os_atomic_inc_orig(&rewritten, relaxed);

			__asm__ volatile ("dc cvau, %0\\n dsb ish\\n ic ivau, %0\\n dsb ish\\n isb" :: "r"(kva) : "memory");
			if (n == 0 || n == 1000 || n == 100000) {
				printf("a64emu: pid %d: %llu instructions of JIT code replaced\\n", task_pid(current_task()),
				    (unsigned long long)n + 1);
			}
		}
	}
	vm_map_unlock_read(map);
}

bool
a64emu(arm_context_t *context)
{""")
once("""	if (copyin((user_addr_t)pc, &instr, sizeof(instr)) != 0 || !emulate(context, instr, &kind)) {
		return false;
	}
""","""	if (copyin((user_addr_t)pc, &instr, sizeof(instr)) != 0) {
		return false;
	}
	if (is_plain_form(instr)) {             /* replaced by another thread since it trapped: run what is there now */
		__asm__ volatile ("ic iallu\\n dsb nsh\\n isb");
		return true;
	}
	if (!emulate(context, instr, &kind)) {
		return false;
	}
	if (plain_form(instr, kind) != 0) {
		rewrite_jit(pc, instr, plain_form(instr, kind));
	}
""")
(B/'osfmk/arm64/a64emu.c').write_text(e)

# which system: its volumes are those of the profile, unless /chosen/os-volumes names others (OS, then SystemOS)
sub('bsd/kern/kern_exec.c',("""	const char *volume = XNU_OWNER_CACHE_VOLUME_UUID;
""","""	const char *volume = XNU_OWNER_CACHE_VOLUME_UUID, *root_volume = "04769D26-2CA0-4825-B443-E2E5F88300F2";
	DTEntry chosen;
	void const *volumes;
	unsigned int volumes_size;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "os-volumes", &volumes, &volumes_size) == kSuccess && volumes_size == 74 &&
	    ((const char *)volumes)[36] == 0 && ((const char *)volumes)[73] == 0) {
		root_volume = volumes;
		volume = root_volume + 37;
	}
""",1),("""native_owner_publish_boot_manifest(root_device, "04769D26-2CA0-4825-B443-E2E5F88300F2",""","native_owner_publish_boot_manifest(root_device, root_volume,",1),("#include <pexpert/pexpert.h>\n","#include <pexpert/pexpert.h>\n#include <pexpert/device_tree.h>\n",1))
sub('bsd/kern/mach_loader.c',("""						valid = cs_validate_range(vp,
						    NULL,
						    file_offset + off,
						    (const void *)((uintptr_t)addr + off),
						    MIN(PAGE_SIZE, cmds_size),
						    &tainted);
""","""						/* What is not checked here is when it is paged in. */
						vm_size_t checkable = cs_arm64e_checkable(vp, file_offset + off, MIN(PAGE_SIZE, cmds_size));
						if (checkable == 0) {
							off += PAGE_SIZE;
							continue;
						}
						valid = cs_validate_range(vp,
						    NULL,
						    file_offset + off,
						    (const void *)((uintptr_t)addr + off),
						    checkable,
						    &tainted);
""",1))
sub('bsd/kern/mach_loader.c',('#include <sys/ubc_internal.h>\n','#include <sys/ubc_internal.h>\nextern vm_size_t cs_arm64e_checkable(struct vnode *vp, memory_object_offset_t offset, vm_size_t size);\n',1))
