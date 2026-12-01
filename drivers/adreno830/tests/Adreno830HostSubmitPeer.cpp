/* SPDX-License-Identifier: MIT */
/* The original execbuf host fixture uses one software CP ring, not a GPU
 * with hardware preemption. Its native Submit implementation now references
 * the optional preemption coordinator and meter, even on this configuration.
 * Model only the coordinator's documented inactive state. If it ever tries
 * to access inactive ring tables, fail the host test rather than returning a
 * fabricated physical result. */
#include "A830Preempt.h"
#include "Adreno830Status.h"
#include <cstdlib>

extern "C" {
bool host_preempt_active=false;
uint32_t host_preempt_level=0;
bool a830_preempt_active(void) {return host_preempt_active;}
uint32_t a830_preempt_level(void) {return host_preempt_level;}
Adreno830Status adreno830_status={.magic=Adreno830StatusMagic,.version=Adreno830StatusVersion,
                                  .bytes=uint16_t(sizeof(Adreno830Status))};
}
A830Preempt *A830Preempt::instance() {return nullptr;}
void A830Preempt::resetRingTable(uint32_t,uint64_t) {std::abort();}
uint64_t A830Preempt::ringMemptrsTtbr0(uint32_t) const {std::abort();}
