/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan tests for elden-bluetool bootstrap state parsing, 25s polling & reply formatting. */
#include "elden_bluetool_reply.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef struct {
    unsigned          reads;
    unsigned          slept_ms;
    unsigned          ready_after;
    unsigned          fail_after;
    int               read_errno;
    EldenBtBootStatus ready_st;
    EldenBtBootStatus fail_st;
} PollMock;

static int mock_read(void *ctx, EldenBtBootStatus *out, size_t *bytes)
{
    PollMock *m = (PollMock *)ctx;
    m->reads++;
    if (m->read_errno) return m->read_errno;
    *bytes = sizeof(*out);
    if (m->fail_after && m->reads >= m->fail_after) {
        *out = m->fail_st;
    } else if (m->ready_after && m->reads >= m->ready_after) {
        *out = m->ready_st;
    } else {
        *out = (EldenBtBootStatus){ ELDEN_BT_BOOT_ABI_VERSION, EldenBtBootStarting, 0, 0, 0, 0, {0}, 0 };
    }
    return 0;
}

static void mock_sleep(void *ctx, unsigned ms)
{
    ((PollMock *)ctx)->slept_ms += ms;
}

int main(void)
{
    EldenBtBootStatus ready = {
        .version = ELDEN_BT_BOOT_ABI_VERSION,
        .state = EldenBtBootReady,
        .manufacturer = ELDEN_BT_QCA_MANUFACTURER,
        .patch_version = 0x80ab,
        .error = 0,
        .epoch = 1,
        .bdaddr = { 0xc2, 0x05, 0x04, 0x03, 0x02, 0x01 },
        .reserved = 0,
    };

    /* 1. Direct state evaluations */
    {
        EldenBlueToolReply r = elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &ready, sizeof(ready), 0);
        CHECK(r.error == 0 && r.has_identity && r.manufacturer == 0x001d && r.patch_version == 0x80ab);

        r = elden_bluetool_eval("RunBuiltinScript", "init", "C2:05:04:03:02:01", &ready, sizeof(ready), 0);
        CHECK(r.error == 0 && r.has_identity);

        r = elden_bluetool_eval("RunBuiltinScript", "init", "c2:05:04:03:02:01", &ready, sizeof(ready), 0);
        CHECK(r.error == 0 && r.has_identity);

        r = elden_bluetool_eval("RunBuiltinScript", "boot", "C2:05:04:03:02:00", &ready, sizeof(ready), 0);
        CHECK(r.error == EADDRNOTAVAIL && !r.has_identity);

        r = elden_bluetool_eval("RunBuiltinScript", "boot", "bad-mac", &ready, sizeof(ready), 0);
        CHECK(r.error == EINVAL && !r.has_identity);

        r = elden_bluetool_eval("RunBuiltinScript", "deepsleep", NULL, &ready, sizeof(ready), 0);
        CHECK(r.error == ENOTSUP && !r.has_identity);

        EldenBtBootStatus off = { ELDEN_BT_BOOT_ABI_VERSION, EldenBtBootOff, 0, 0, 0, 0, {0}, 0 };
        r = elden_bluetool_eval("RunBuiltinScript", "deepsleep", NULL, &off, sizeof(off), 0);
        CHECK(r.error == 0 && !r.has_identity);
        r = elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &off, sizeof(off), 0);
        CHECK(r.error == ENETDOWN);

        EldenBtBootStatus failed = { ELDEN_BT_BOOT_ABI_VERSION, EldenBtBootFailed, 0, 0, -19, 1, {0}, 0 };
        r = elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &failed, sizeof(failed), 0);
        CHECK(r.error == EIO && !r.has_identity);

        /* Bad message / script / ABI / manufacturer / patch / bdaddr */
        CHECK(elden_bluetool_eval("RunCommand", "boot", NULL, &ready, sizeof(ready), 0).error == ENOTSUP);
        CHECK(elden_bluetool_eval(NULL, "boot", NULL, &ready, sizeof(ready), 0).error == ENOTSUP);
        CHECK(elden_bluetool_eval("RunBuiltinScript", "unknown", NULL, &ready, sizeof(ready), 0).error == EINVAL);
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &ready, sizeof(ready) - 1, 0).error == EPROTO);
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &ready, sizeof(ready), ENOENT).error == ENOENT);

        EldenBtBootStatus bad = ready;
        bad.version = 2;
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &bad, sizeof(bad), 0).error == EPROTO);
        bad = ready; bad.manufacturer = 0x000f;
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &bad, sizeof(bad), 0).error == EPROTO);
        bad = ready; bad.patch_version = 0;
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &bad, sizeof(bad), 0).error == EPROTO);
        bad = ready; memset(bad.bdaddr, 0, 6);
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &bad, sizeof(bad), 0).error == EPROTO);
        bad = ready; memset(bad.bdaddr, 0xff, 6);
        CHECK(elden_bluetool_eval("RunBuiltinScript", "boot", NULL, &bad, sizeof(bad), 0).error == EPROTO);
    }

    /* 2. Polling while Starting -> Ready after 5 ticks (500 ms) */
    {
        PollMock m = { .ready_after = 6, .ready_st = ready };
        EldenBtBootStatus last = {0};
        EldenBlueToolReply r = elden_bluetool_poll(
            "RunBuiltinScript", "boot", "C2:05:04:03:02:01",
            mock_read, mock_sleep, &m,
            EldenBlueToolPollStepMs, EldenBlueToolPollMaxMs, &last);
        CHECK(r.error == 0 && r.has_identity && r.manufacturer == 0x001d && r.patch_version == 0x80ab);
        CHECK(m.reads == 6 && m.slept_ms == 500 && last.state == EldenBtBootReady);
    }

    /* 3. Polling while Starting -> Failed mid-poll */
    {
        EldenBtBootStatus fail_st = { ELDEN_BT_BOOT_ABI_VERSION, EldenBtBootFailed, 0, 0, -110, 1, {0}, 0 };
        PollMock m = { .fail_after = 4, .fail_st = fail_st };
        EldenBtBootStatus last = {0};
        EldenBlueToolReply r = elden_bluetool_poll(
            "RunBuiltinScript", "init", NULL,
            mock_read, mock_sleep, &m,
            EldenBlueToolPollStepMs, EldenBlueToolPollMaxMs, &last);
        CHECK(r.error == EIO && !r.has_identity && m.reads == 4 && m.slept_ms == 300 && last.error == -110);
    }

    /* 4. Polling while Starting -> full 25s timeout */
    {
        PollMock m = {0};
        EldenBtBootStatus last = {0};
        EldenBlueToolReply r = elden_bluetool_poll(
            "RunBuiltinScript", "boot", NULL,
            mock_read, mock_sleep, &m,
            EldenBlueToolPollStepMs, EldenBlueToolPollMaxMs, &last);
        CHECK(r.error == ETIMEDOUT && !r.has_identity && m.slept_ms == 25000 && m.reads == 251);
    }

    /* 5. Firmware string formatting */
    {
        char fw[48];
        CHECK(elden_bluetool_format_firmware(fw, sizeof(fw), 0x80ab) == 20);
        CHECK(strcmp(fw, "WCN7861 patch 0x80ab") == 0);
        CHECK(elden_bluetool_format_firmware(fw, sizeof(fw), 0x0042) == 20);
        CHECK(strcmp(fw, "WCN7861 patch 0x0042") == 0);
        CHECK(elden_bluetool_format_firmware(fw, 8, 0x80ab) == 0);
    }

    printf("PASS elden-bluetool ABI/poll/reply tests (%u assertions)\n", checks);
    return 0;
}
