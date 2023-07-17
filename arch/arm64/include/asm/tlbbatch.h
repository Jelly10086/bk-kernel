/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ARCH_ARM64_TLBBATCH_H
#define _ARCH_ARM64_TLBBATCH_H

/* Broadcast TLBIs do not need a CPU mask. */
struct arch_tlbflush_unmap_batch { };

#endif
