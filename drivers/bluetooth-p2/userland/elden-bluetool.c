/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal arm64e BlueTool XPC shim for iPadOS 27.2.1 (24B156) WCN7861 Phase 2.
 * Listens on Mach service "com.apple.BlueTool", handles "RunBuiltinScript" for
 * "boot"/"init"/"deepsleep", polls kern.elden_bt_bootstrap up to 25 s while
 * state == Starting, and replies with real hardware-verified manufacturer/firmware. */
#include "elden_bluetool_reply.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_connection_t elden_xpc_create_mach_service(const char *, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static os_log_t gLog;

static void console_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void console_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd >= 0) {
        (void)write(fd, buf, len);
        if (buf[len - 1] != '\n') (void)write(fd, "\n", 1);
        close(fd);
    }
}

static int read_bootstrap_sysctl(void *ctx, EldenBtBootStatus *out, size_t *bytes)
{
    (void)ctx;
    if (sysctlbyname("kern.elden_bt_bootstrap", out, bytes, NULL, 0) != 0)
        return errno ? errno : EIO;
    return 0;
}

static void sleep_ms_cb(void *ctx, unsigned ms)
{
    (void)ctx;
    if (ms) usleep((useconds_t)ms * 1000u);
}

static void handle_message(xpc_object_t message)
{
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply) return;

    const char *msg_id = xpc_dictionary_get_string(message, "kMsgId");
    xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs");
    const bool args_dict = args && xpc_get_type(args) == XPC_TYPE_DICTIONARY;
    const char *script = args_dict ? xpc_dictionary_get_string(args, "script") : NULL;
    xpc_object_t req_addr = args_dict ? xpc_dictionary_get_value(args, "btaddress") : NULL;
    const char *addr_str = (req_addr && xpc_get_type(req_addr) == XPC_TYPE_STRING)
                               ? xpc_string_get_string_ptr(req_addr)
                               : NULL;

    EldenBtBootStatus status = {0};
    EldenBlueToolReply res;
    if (req_addr && !addr_str) {
        res = (EldenBlueToolReply){ EINVAL, false, 0, 0 };
    } else {
        res = elden_bluetool_poll(msg_id, script, addr_str,
                                  read_bootstrap_sysctl, sleep_ms_cb, NULL,
                                  EldenBlueToolPollStepMs, EldenBlueToolPollMaxMs, &status);
    }

    xpc_dictionary_set_int64(reply, "result", res.error ? 1 : 0);
    if (!res.error && res.has_identity) {
        char fw[48];
        if (elden_bluetool_format_firmware(fw, sizeof(fw), res.patch_version) > 0u) {
            xpc_dictionary_set_int64(reply, "manufacturer", (int64_t)res.manufacturer);
            xpc_dictionary_set_string(reply, "firmware", fw);
        }
    }
    if (msg_id && strcmp(msg_id, "RunCommand") == 0) {
        xpc_dictionary_set_string(reply, "output", "Unsupported controller command");
    }

    os_log(gLog, "script=%{public}s state=%u err=%d patch=0x%04x",
           script ? script : "-", (unsigned)status.state, res.error, (unsigned)status.patch_version);
    console_log("ELDEN-BLUETOOL: msg=%s script=%s state=%u err=%d patch=0x%04x",
                msg_id ? msg_id : "-", script ? script : "-",
                (unsigned)status.state, res.error, (unsigned)status.patch_version);

    xpc_connection_t peer = xpc_dictionary_get_remote_connection(message);
    if (peer) xpc_connection_send_message(peer, reply);
    xpc_release(reply);
}

int main(void)
{
    gLog = os_log_create("org.unixnu.elden.bluetooth", "elden-bluetool");
    dispatch_queue_t q = dispatch_queue_create("org.unixnu.elden.bluetool", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = elden_xpc_create_mach_service(
        "com.apple.BlueTool", q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) {
        console_log("ELDEN-BLUETOOL: mach service listener failed");
        return 1;
    }
    console_log("ELDEN-BLUETOOL: listening com.apple.BlueTool pid=%d", (int)getpid());

    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_target_queue(peer, q);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            handle_message(event);
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
