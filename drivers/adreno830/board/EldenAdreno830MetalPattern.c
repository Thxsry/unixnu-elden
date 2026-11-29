/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "EldenAdreno830MetalPattern.h"
#include "EldenAdreno830MetalPanelTrust.h"
#include <kern/misc_protos.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>

extern bool elden_a830_metal_allowed(void);

static uint32_t pixels[EldenPatternPixels];
static uint32_t before;
static bool armed;
static bool consumed;
static bool busy;

static bool
matches_pattern(void)
{
    static const uint32_t expected[2][3] = {
        {0xffff0000, 0xff00ff00, 0xff0000ff},
        {0xff00ffff, 0xffff00ff, 0xffffff00},
    };
    for (unsigned y = 0; y < EldenPatternHeight; y++) {
        for (unsigned x = 0; x < EldenPatternWidth; x++) {
            if (pixels[y * EldenPatternWidth + x] != expected[y / 32][x / 64]) {
                return false;
            }
        }
    }
    return true;
}

static int
pattern_request(struct sysctl_req *req)
{
    uint32_t submitted = 0, retired = 0;
    if (!elden_a830_metal_fence_range(&submitted, &retired)) {
        return EAGAIN;
    }
    if (req->newlen == sizeof(uint32_t)) {
        uint32_t mark = 0;
        int error = SYSCTL_IN(req, &mark, sizeof(mark));
        if (error) return error;
        if (mark != 1 || armed || consumed) return EINVAL;
        before = submitted;
        armed = true;
        printf("ELDEN-A830-METAL: pattern begin issued=%u retired=%u\n", submitted, retired);
        return 0;
    }
    if (req->newlen != sizeof(pixels) || !armed || consumed) {
        return EINVAL;
    }
    int error = SYSCTL_IN(req, pixels, sizeof(pixels));
    if (error) return error;
    if (!matches_pattern()) return EBADMSG;
    if (submitted <= before || retired < submitted) return EAGAIN;
    consumed = true;
    error = elden_a830_metal_present_pattern(pixels);
    printf("ELDEN-A830-METAL: pattern result=%d bytes=%u begin=%u issued=%u retired=%u\n",
        error, (unsigned)sizeof(pixels), before, submitted, retired);
    return error;
}

static int
elden_metal_pattern SYSCTL_HANDLER_ARGS
{
    unsigned smoke = 0, ephemeral = 0, persist = 0;
    if (!req->p || !req->newptr || req->oldptr || proc_selfpid() != 1 ||
        !elden_a830_metal_allowed() ||
        !PE_parse_boot_argn("elden-a830-smoke", &smoke, sizeof(smoke)) || smoke != 1 ||
        !PE_parse_boot_argn("ephemeral-storage", &ephemeral, sizeof(ephemeral)) || ephemeral != 1) {
        return EPERM;
    }
    (void)PE_parse_boot_argn("data-persist", &persist, sizeof(persist));
    const uint8_t *identity = cs_get_cdhash(req->p);
    if (persist || !identity || memcmp(identity, eldenMetalPanelCDHash, sizeof(eldenMetalPanelCDHash))) {
        return EPERM;
    }
    if (__atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE)) {
        return EBUSY;
    }
    int error = pattern_request(req);
    __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
    return error;
}

SYSCTL_PROC(_kern, OID_AUTO, elden_metal_pattern, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED,
    NULL, 0, elden_metal_pattern, "S,elden_metal_pattern", "Present one verified Elden Metal test frame");
