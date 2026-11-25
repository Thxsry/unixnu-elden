/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure testable bootstrap state evaluation & polling logic for elden-bluetool (24B156). */
#ifndef ELDEN_BLUETOOL_REPLY_H
#define ELDEN_BLUETOOL_REPLY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "EldenBtBootstrapAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    EldenBlueToolPollStepMs = 100u,
    EldenBlueToolPollMaxMs  = 25000u,
};

typedef struct {
    int      error;        /* 0 on success (reply result=0), positive errno on error (result=1) */
    bool     has_identity; /* true when manufacturer + firmware should be attached */
    uint16_t manufacturer;
    uint16_t patch_version;
} EldenBlueToolReply;

typedef int (*EldenBlueToolReadFn)(void *ctx, EldenBtBootStatus *out, size_t *bytes);
typedef void (*EldenBlueToolSleepFn)(void *ctx, unsigned ms);

EldenBlueToolReply elden_bluetool_eval(const char *msg_id,
                                       const char *script,
                                       const char *requested_addr,
                                       const EldenBtBootStatus *status,
                                       size_t bytes,
                                       int read_errno);

/* Polls read_fn up to max_wait_ms (default 25000 ms) while status.state == EldenBtBootStarting. */
EldenBlueToolReply elden_bluetool_poll(const char *msg_id,
                                       const char *script,
                                       const char *requested_addr,
                                       EldenBlueToolReadFn read_fn,
                                       EldenBlueToolSleepFn sleep_fn,
                                       void *ctx,
                                       unsigned step_ms,
                                       unsigned max_wait_ms,
                                       EldenBtBootStatus *last_status);

/* Formats "WCN7861 patch 0xXXXX" into dst. Returns length written or 0 on error. */
size_t elden_bluetool_format_firmware(char *dst, size_t cap, uint16_t patch_version);

#ifdef __cplusplus
}
#endif

#endif /* ELDEN_BLUETOOL_REPLY_H */
