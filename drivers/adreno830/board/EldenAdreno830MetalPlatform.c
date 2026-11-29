/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <mach/vm_param.h>
#include <kern/misc_protos.h>
#include <machine/machine_routines.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <vm/memory_types.h>
#include "Sm8750SocInfo.h"

extern uint64_t elden_zap_metadata_pa;
extern vm_offset_t io_map(vm_map_offset_t, vm_size_t, unsigned int, vm_prot_t, bool);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern void pmap_set_cache_attributes(ppnum_t, unsigned int);
extern unsigned int pmap_cache_attributes(ppnum_t);

bool elden_a830_metal_allowed(void);
uint32_t elden_a830_metal_soc_id(void);
int elden_a830_metal_metadata(void **, uint64_t *);

bool
elden_a830_metal_allowed(void)
{
    unsigned speed_bin = 0;
    if (!PE_parse_boot_argn("elden-a830-metal", &speed_bin, sizeof(speed_bin)) || speed_bin != 0xe8) {
        return false;
    }
    DTEntry root;
    const void *compatible;
    unsigned length;
    const char elden[] = "lenovo,elden";
    if (SecureDTLookupEntry(NULL, "/", &root) != kSuccess ||
        SecureDTGetProperty(root, "compatible", &compatible, &length) != kSuccess) {
        return false;
    }
    const char *entry = compatible;
    while (length) {
        size_t bytes = strnlen(entry, length);
        if (bytes == length) return false;
        if (bytes == sizeof(elden) - 1 && memcmp(entry, elden, bytes) == 0) return true;
        entry += bytes + 1;
        length -= bytes + 1;
    }
    return false;
}

static int
read_smem(void *cookie, uint32_t offset, uint32_t *value)
{
    const volatile uint32_t *bytes = cookie;
    *value = bytes[offset / 4];
    __asm__ volatile("dmb oshld" ::: "memory");
    return 0;
}

uint32_t
elden_a830_metal_soc_id(void)
{
    if (!elden_a830_metal_allowed()) return 0;
    vm_offset_t smem = io_map(0x81d00000, Sm8750SmemBytes, VM_WIMG_IO, VM_PROT_READ, true);
    if (!smem) return 0;
    const Sm8750SocInfoIo io = {(void *)smem, read_smem};
    Sm8750SocInfo info;
    Sm8750SocInfoStatus status = Sm8750SocInfoRead(&io, &info);
    ml_io_unmap(smem, Sm8750SmemBytes);
    if (status != Sm8750SocInfoOk) {
        printf("ELDEN-A830-METAL: SMEM status=%u\n", (unsigned)status);
        return 0;
    }
    printf("ELDEN-A830-METAL: SMEM soc=%u version=%x feature=%x\n", info.id, info.revision, info.feature_code);
    return info.id == 618 || info.id == 639 ? info.id : 0;
}

int
elden_a830_metal_metadata(void **cpu, uint64_t *physical)
{
    static bool claimed;
    const uint64_t pa = elden_zap_metadata_pa;
    if (claimed || PAGE_SIZE != 4096 || !pa || pa >= (UINT64_C(1) << 32) || (pa & (PAGE_SIZE - 1))) {
        return 1;
    }
    vm_offset_t va = ml_static_ptovirt((vm_offset_t)pa);
    if (ml_vtophys(va) != pa) return 1;
    const ppnum_t page = (ppnum_t)(pa >> PAGE_SHIFT);
    pmap_set_cache_attributes(page, VM_WIMG_WCOMB);
    if ((pmap_cache_attributes(page) & VM_WIMG_MASK) != VM_WIMG_WCOMB) return 1;
    memset((void *)va, 0, PAGE_SIZE);
    __asm__ volatile("dsb sy" ::: "memory");
    *cpu = (void *)va;
    *physical = pa;
    claimed = true;
    printf("ELDEN-A830-METAL: low ZAP metadata pa=%llx\n", (unsigned long long)pa);
    return 0;
}
