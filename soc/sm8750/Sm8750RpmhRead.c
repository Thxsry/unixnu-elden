/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Sm8750RpmhRead.h"
#include "Sm8750AdrenoResources.h"
#include "Sm8750CmdDb.h"
#include <stdbool.h>

/* Qualcomm RSC v3, as reported by the passive Elden readback. */
enum {
    RscId = 0,
    RscConfig = 0x0c,
    EldenRscId = 0x00030800,
    SlotBit = 1u << 1,
    IrqEnable = SM8750_APPS_RSC_TCS_BASE,
    IrqStatus = IrqEnable + 4,
    IrqClear = IrqEnable + 8,
    Tcs1 = SM8750_APPS_RSC_TCS_BASE + SM8750_APPS_RSC_TCS_STRIDE,
    TcsWait = Tcs1 + 0x20,
    TcsControl = Tcs1 + 0x24,
    TcsStatus = Tcs1 + 0x28,
    TcsEnable = Tcs1 + 0x2c,
    CmdMessage = Tcs1 + 0x34,
    CmdAddress = Tcs1 + 0x38,
    CmdData = Tcs1 + 0x3c,
    CmdStatus = Tcs1 + 0x40,
    CmdResponse = Tcs1 + 0x44,
    CmdStride = 0x18,
    ReadResponse = 8 | (1u << 8),
    WriteResponse = ReadResponse | (1u << 16),
    CommandComplete = (1u << 8) | (1u << 16),
    AmcEnable = 1u << 16,
    AmcTrigger = 1u << 24,
};

static uint32_t
read_register(const Sm8750RpmhReadIo *io, uint32_t reg)
{
    return io->read(io->context, reg);
}

static bool
wait_register(const Sm8750RpmhReadIo *io, Sm8750RpmhReadResult *result,
              uint32_t reg, uint32_t mask, uint32_t value)
{
    for (unsigned retry = 0; retry < 100; ++retry) {
        if ((read_register(io, reg) & mask) == value) {
            return true;
        }
        io->delay(io->context, 1);
    }
    result->failed_register = reg;
    return false;
}

static bool
write_checked(const Sm8750RpmhReadIo *io, Sm8750RpmhReadResult *result,
              uint32_t reg, uint32_t value)
{
    io->write(io->context, reg, value);
    return wait_register(io, result, reg, UINT32_MAX, value);
}

static bool
rpmh_io_valid(const Sm8750RpmhReadIo *io)
{
    return io && io->read && io->write && io->delay && io->triggering;
}

static bool
command_complete(uint32_t status)
{
    return status != UINT32_MAX && (status & CommandComplete) == CommandComplete;
}

static Sm8750RpmhReadStatus
qualify_tcs1(const Sm8750RpmhReadIo *io, Sm8750RpmhReadResult *result)
{
    result->hardware = read_register(io, RscId);
    result->config = read_register(io, RscConfig);
    if (result->hardware != EldenRscId || result->config != UINT32_C(0x800c8104)) {
        return Sm8750RpmhReadHardware;
    }
    result->irq_status = read_register(io, IrqStatus);
    if (((read_register(io, IrqEnable) | result->irq_status) & SlotBit) ||
        read_register(io, TcsWait) || read_register(io, TcsControl) ||
        read_register(io, TcsStatus) != 1 || read_register(io, TcsEnable)) {
        return Sm8750RpmhReadBusy;
    }
    return Sm8750RpmhReadOk;
}

static Sm8750RpmhReadStatus
transact_arc(const Sm8750RpmhReadIo *io, uint32_t address, const uint32_t *vote,
             bool poll_masked, Sm8750RpmhReadResult *result)
{
    *result = (Sm8750RpmhReadResult){0};
    Sm8750RpmhReadStatus qualified = qualify_tcs1(io, result);
    if (qualified != Sm8750RpmhReadOk) return qualified;
    uint32_t message = read_register(io, CmdMessage);
    uint32_t target = read_register(io, CmdAddress);
    uint32_t data = vote ? read_register(io, CmdData) : 0;
    bool programmed = write_checked(io, result, CmdMessage, vote ? WriteResponse : ReadResponse) &&
        write_checked(io, result, CmdAddress, address) &&
        (!vote || (write_checked(io, result, CmdData, *vote) &&
                   write_checked(io, result, TcsWait, 1))) &&
        write_checked(io, result, TcsEnable, 1) &&
        write_checked(io, result, TcsControl, AmcEnable);
    Sm8750RpmhReadStatus status = Sm8750RpmhReadProgramming;
    if (programmed) {
        result->initial_command_status = read_register(io, CmdStatus);
        bool seen_incomplete = result->initial_command_status != UINT32_MAX &&
            !command_complete(result->initial_command_status);
        io->triggering(io->context);
        result->triggered = 1;
        io->write(io->context, TcsControl, AmcEnable | AmcTrigger);
        unsigned polls;
        for (polls = 0; polls < 1000; ++polls) {
            io->delay(io->context, 100);
            result->irq_status = read_register(io, IrqStatus);
            result->slot_status = read_register(io, TcsStatus);
            result->command_status = read_register(io, CmdStatus);
            /* Root-101 qualified the masked path on an Elden read.
             * Require a fresh completion and an idle slot for polling. */
            bool observed = (result->irq_status & SlotBit) ||
                (poll_masked && seen_incomplete && command_complete(result->command_status));
            if (result->irq_status != UINT32_MAX && result->slot_status == 1 && observed) {
                break;
            }
            seen_incomplete |= result->command_status != UINT32_MAX &&
                !command_complete(result->command_status);
        }
        if (polls == 1000) {
            return Sm8750RpmhReadTimeout;
        }
        if (command_complete(result->command_status)) {
            status = Sm8750RpmhReadOk;
            result->acknowledged = 1;
            if (!vote) result->response = read_register(io, CmdResponse);
        } else {
            status = Sm8750RpmhReadIncomplete;
        }
    }
    if ((programmed && !write_checked(io, result, TcsControl, AmcEnable)) ||
        !write_checked(io, result, TcsControl, 0) ||
        !write_checked(io, result, TcsEnable, 0) ||
        (vote && (!write_checked(io, result, TcsWait, 0) ||
                  !write_checked(io, result, CmdData, data))) ||
        !write_checked(io, result, CmdMessage, message) ||
        !write_checked(io, result, CmdAddress, target)) {
        return Sm8750RpmhReadCleanup;
    }
    if (programmed) {
        uint32_t pending = read_register(io, IrqStatus);
        if (pending == UINT32_MAX) {
            result->failed_register = IrqStatus;
            return Sm8750RpmhReadCleanup;
        }
        if (pending & SlotBit) {
            io->write(io->context, IrqClear, SlotBit);
            if (!wait_register(io, result, IrqStatus, SlotBit, 0)) {
                return Sm8750RpmhReadCleanup;
            }
        }
    }
    return status;
}

Sm8750RpmhReadStatus
Sm8750RpmhReadArc(const Sm8750RpmhReadIo *io, uint32_t address, Sm8750RpmhReadResult *result)
{
    if (!result || !rpmh_io_valid(io) || (address & 3) || address >> 16 != Sm8750CmdDbArc) {
        return Sm8750RpmhReadArgument;
    }
    return transact_arc(io, address, NULL, true, result);
}

static Sm8750RpmhReadStatus
hold_gpu_rails(const Sm8750RpmhReadIo *io, const void *cmd_db, size_t bytes,
               bool poll_masked, Sm8750RpmhGpuRailResult *result)
{
    if (!result || !rpmh_io_valid(io)) return Sm8750RpmhReadArgument;
    *result = (Sm8750RpmhGpuRailResult){0};

    /* Before AP vote aggregation is available, use each rail's highest
     * supported corner. A LOW_SVS write could replace a higher AP vote. */
    enum { LowSvs = 0x40, EldenMxAddress = 0x30010, EldenCxAddress = 0x30000 };
    uint32_t mx_address, cx_address;
    unsigned mx_level, cx_level;
    if (Sm8750CmdDbArcTop(cmd_db, bytes, "mx.lvl", &mx_address, &result->mx_index, &mx_level) ||
        Sm8750CmdDbArcTop(cmd_db, bytes, "cx.lvl", &cx_address, &result->cx_index, &cx_level) ||
        mx_address != EldenMxAddress || cx_address != EldenCxAddress ||
        mx_level < LowSvs || cx_level < LowSvs) {
        return Sm8750RpmhReadArgument;
    }
    uint32_t mx_vote = result->mx_index, cx_vote = result->cx_index;
    Sm8750RpmhReadStatus status = transact_arc(io, mx_address, &mx_vote, poll_masked, &result->mx);
    if (status != Sm8750RpmhReadOk) return status;
    return transact_arc(io, cx_address, &cx_vote, poll_masked, &result->cx);
}

Sm8750RpmhReadStatus
Sm8750RpmhHoldGpuRails(const Sm8750RpmhReadIo *io, const void *cmd_db, size_t bytes,
                      Sm8750RpmhGpuRailResult *result)
{
    return hold_gpu_rails(io, cmd_db, bytes, false, result);
}

Sm8750RpmhReadStatus
Sm8750RpmhHoldGpuRailsPolled(const Sm8750RpmhReadIo *io, const void *cmd_db, size_t bytes,
                           Sm8750RpmhGpuRailResult *result)
{
    return hold_gpu_rails(io, cmd_db, bytes, true, result);
}

static bool
prepare_boot_bcm(const void *cmd_db, size_t bytes, Sm8750RpmhGpuBcmResult *result)
{
    /* Highest supported GPU OPP peak on Elden. These are HLOS votes, so
     * ACV uses bit 0 and CN0 keeps both keepalive votes asserted. */
    enum { EldenPeakKbps = 18597656, BcmValid = 1u << 29, BcmCommit = 1u << 30, BcmMask = 0x3fff };
    static const struct { const char *name; uint32_t address, bus_width, x; } inputs[] = {
        {"CN0", 0x50030, 0, 1}, {"SH0", 0x50004, 16, 0},
        {"MC0", 0x50000, 4, 0}, {"ACV", 0x50068, 0, 0},
    };
    uint8_t vcd[Sm8750RpmhGpuBcmCount];
    for (unsigned i = 0; i < Sm8750RpmhGpuBcmCount; ++i) {
        Sm8750CmdDbResource resource;
        if (Sm8750CmdDbRead(cmd_db, bytes, inputs[i].name, Sm8750CmdDbBcm, &resource) != Sm8750CmdDbOk ||
            resource.address != inputs[i].address || resource.aux_bytes < 8) {
            return false;
        }
        const uint8_t *aux = resource.aux;
        uint32_t x = inputs[i].x, y = 1;
        if (inputs[i].bus_width) {
            const uint32_t unit = (uint32_t)aux[0] | (uint32_t)aux[1] << 8 |
                (uint32_t)aux[2] << 16 | (uint32_t)aux[3] << 24;
            const uint32_t width = (uint32_t)aux[4] | (uint32_t)aux[5] << 8;
            if (!unit || !width) return false;
            const uint64_t vote = (uint64_t)EldenPeakKbps * width / inputs[i].bus_width * 1000 / unit;
            x = y = vote > BcmMask ? BcmMask : (vote ? (uint32_t)vote : 1);
        }
        /* Program adjacent VCD groups in ascending order, like Linux. */
        unsigned slot = i;
        while (slot && vcd[slot - 1] > aux[6]) {
            vcd[slot] = vcd[slot - 1];
            result->address[slot] = result->address[slot - 1];
            result->data[slot] = result->data[slot - 1];
            --slot;
        }
        vcd[slot] = aux[6];
        result->address[slot] = resource.address;
        result->data[slot] = BcmValid | x << 14 | y;
    }
    for (unsigned i = 0; i < Sm8750RpmhGpuBcmCount; ++i) {
        if (i + 1 == Sm8750RpmhGpuBcmCount || vcd[i] != vcd[i + 1]) {
            result->wait_mask |= 1u << i;
            result->data[i] |= BcmCommit;
        }
    }
    return true;
}

Sm8750RpmhReadStatus
Sm8750RpmhHoldGpuBootInterconnect(const Sm8750RpmhReadIo *io, const void *cmd_db, size_t bytes,
                                 Sm8750RpmhGpuBcmResult *result)
{
    if (!result || !rpmh_io_valid(io)) return Sm8750RpmhReadArgument;
    *result = (Sm8750RpmhGpuBcmResult){0};
    if (!prepare_boot_bcm(cmd_db, bytes, result)) return Sm8750RpmhReadArgument;

    Sm8750RpmhReadResult *transport = &result->transport;
    Sm8750RpmhReadStatus status = qualify_tcs1(io, transport);
    if (status != Sm8750RpmhReadOk) return status;

    const unsigned enabled = (1u << Sm8750RpmhGpuBcmCount) - 1;
    uint32_t prior[Sm8750RpmhGpuBcmCount][3];
    const uint32_t reg[3] = {CmdMessage, CmdAddress, CmdData};
    for (unsigned i = 0; i < Sm8750RpmhGpuBcmCount; ++i) {
        for (unsigned j = 0; j < 3; ++j) prior[i][j] = read_register(io, reg[j] + i * CmdStride);
    }
    bool programmed = true;
    for (unsigned i = 0; programmed && i < Sm8750RpmhGpuBcmCount; ++i) {
        const uint32_t offset = i * CmdStride;
        programmed = write_checked(io, transport, CmdMessage + offset, WriteResponse) &&
            write_checked(io, transport, CmdAddress + offset, result->address[i]) &&
            write_checked(io, transport, CmdData + offset, result->data[i]);
    }
    programmed = programmed && write_checked(io, transport, TcsWait, result->wait_mask) &&
        write_checked(io, transport, TcsEnable, enabled) && write_checked(io, transport, TcsControl, AmcEnable);
    status = Sm8750RpmhReadProgramming;
    if (programmed) {
        unsigned fresh = 0;
        for (unsigned i = 0; i < Sm8750RpmhGpuBcmCount; ++i) {
            result->before[i] = read_register(io, CmdStatus + i * CmdStride);
            if (result->before[i] != UINT32_MAX && !command_complete(result->before[i])) fresh |= 1u << i;
        }
        io->triggering(io->context);
        transport->triggered = 1;
        io->write(io->context, TcsControl, AmcEnable | AmcTrigger);
        for (unsigned poll = 0; poll < 1000; ++poll) {
            io->delay(io->context, 100);
            transport->slot_status = read_register(io, TcsStatus);
            transport->irq_status = read_register(io, IrqStatus);
            unsigned completed = 0;
            for (unsigned i = 0; i < Sm8750RpmhGpuBcmCount; ++i) {
                uint32_t sample = read_register(io, CmdStatus + i * CmdStride);
                result->after[i] = sample;
                if (command_complete(sample)) completed |= 1u << i;
                else if (sample != UINT32_MAX) fresh |= 1u << i;
            }
            if (transport->slot_status == 1 && transport->irq_status != UINT32_MAX && completed == enabled &&
                ((transport->irq_status & SlotBit) || fresh == enabled)) {
                transport->acknowledged = 1;
                status = Sm8750RpmhReadOk;
                break;
            }
        }
        if (status != Sm8750RpmhReadOk) return Sm8750RpmhReadTimeout;
    }

    if ((programmed && !write_checked(io, transport, TcsControl, AmcEnable)) ||
        !write_checked(io, transport, TcsControl, 0) || !write_checked(io, transport, TcsEnable, 0) ||
        !write_checked(io, transport, TcsWait, 0)) return Sm8750RpmhReadCleanup;
    for (unsigned i = 0; i < Sm8750RpmhGpuBcmCount; ++i) {
        for (unsigned j = 0; j < 3; ++j) {
            if (!write_checked(io, transport, reg[j] + i * CmdStride, prior[i][j])) return Sm8750RpmhReadCleanup;
        }
    }
    const uint32_t pending = read_register(io, IrqStatus);
    if (pending == UINT32_MAX) return Sm8750RpmhReadCleanup;
    if (pending & SlotBit) {
        io->write(io->context, IrqClear, SlotBit);
        if (!wait_register(io, transport, IrqStatus, SlotBit, 0)) return Sm8750RpmhReadCleanup;
    }
    return status;
}
