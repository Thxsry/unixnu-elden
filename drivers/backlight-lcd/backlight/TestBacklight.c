/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Platform.h"
#include "Backlight.h"
#include "EldenBacklightResources.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned checks;
#define CHECK(x) do {++checks;assert(x);} while(0)
typedef struct {
    uint32_t gcc[0x60000/4],se[0x4000/4],pin[2],enable[2];
    uint8_t chip[32],reg;uint32_t pending,command,tx,rx,irq_cleared;
    unsigned reads,writes,commands,cancels,aborts,chip_writes,lock;
    uint64_t now,waited;
    bool stuck,nack,cancel_ack,freeze_time,drop_pack,drop_enable,nack_after_write;
    unsigned chip_reads[32], first_reg, nack_read_reg, waits, settle_ms, late_rx_command;
    uint32_t read_irq, first_command_irq;
    uint32_t irq_on_restore, irq_after_rx_clear;
    unsigned rx_clear_writes;
    bool clear_on_settle, cancel_settle, nack_on_settle, busy_on_settle, drop_rx_clear, active_on_restore;
    bool allow_level_writes;
} Machine;
static Machine machine;
static uint32_t read(void *context,enum EldenBlSpace space,uint32_t reg){
    Machine *m=context;++m->reads;
    if(space==EldenBlGcc){CHECK(reg<sizeof(m->gcc));return m->gcc[reg/4];}
    if(space==EldenBlPins){CHECK(reg==0||reg==0x1000);return m->pin[reg/0x1000];}
    if(space==EldenBlEnable){CHECK(reg==0||reg==4);return m->enable[reg/4];}
    CHECK(reg<sizeof(m->se));
    if(reg==GENI_M_IRQ_STATUS)return m->pending;
    if(reg==GENI_RX_FIFO_STATUS)return m->rx?1:m->se[reg/4];
    if(reg==GENI_RX_FIFO){
        CHECK(m->rx);m->rx=0;++m->chip_reads[m->reg];
        if(m->commands==m->late_rx_command)m->pending|=1u<<7;
        return m->chip[m->reg];
    }
    return m->se[reg/4];
}
static void write(void *context,enum EldenBlSpace space,uint32_t reg,uint32_t value){
    Machine *m=context;++m->writes;
    CHECK(space!=EldenBlPins&&space!=EldenBlEnable);
    if(space==EldenBlGcc){
        CHECK(reg==ELDEN_BL_GCC_VOTE||reg==ELDEN_BL_GCC_RCG);
        if(reg==ELDEN_BL_GCC_VOTE)CHECK(m->lock);
        m->gcc[reg/4]=value&~(1u<<31);return;
    }
    CHECK(reg<sizeof(m->se));
    if(reg==GENI_M_IRQ_CLEAR){
        m->irq_cleared|=value;
        if(value&(1u<<7)){
            ++m->rx_clear_writes;
            if(m->irq_on_restore&&m->se[GENI_TX_PACK0/4]==0xabc)CHECK(!m->se[GENI_SE_IRQ_EN/4]);
            if(m->drop_rx_clear)value&=~(1u<<7);
            m->pending|=m->irq_after_rx_clear;
        }
        m->pending&=~value;
        return;
    }
    if(reg==GENI_TX_PACK0&&m->drop_pack)return;
    m->se[reg/4]=value;
    if(reg==GENI_TX_PACK0&&value==0xabc){
        m->pending|=m->irq_on_restore;
        if(m->active_on_restore)m->se[0x40/4]|=1;
    }
    if(reg==GENI_M_CMD0){
        ++m->commands;m->command=value;CHECK(((value>>9)&127)==ELDEN_BL_ADDRESS);
        m->se[0x40/4]=1;m->tx=0;
        if(m->stuck){m->pending=0;return;}
        if(m->nack){m->pending=GENI_M_CMD_DONE|(1u<<9)|m->first_command_irq;m->se[0x40/4]=0;return;}
        if((value>>27)==GENI_OP_WRITE)
            m->pending|=m->commands==1&&m->first_command_irq?m->first_command_irq:GENI_M_TX_WATERMARK;
        else {
            CHECK((value>>27)==GENI_OP_READ);
            if(m->reg==m->nack_read_reg)m->pending=GENI_M_CMD_DONE|(1u<<9);
            else {m->rx=1;m->pending=GENI_M_CMD_DONE|m->read_irq;}
            m->se[0x40/4]=0;
        }
    }
    if(reg==GENI_TX_FIFO){
        CHECK((m->command>>27)==GENI_OP_WRITE);CHECK(++m->tx==1);
        m->reg=value&255;CHECK(m->reg<0x1e);
        unsigned len=m->se[GENI_TX_LEN/4];CHECK(len==1||len==2);
        if(m->commands==1)m->first_reg=m->reg;
        if(len==2){
            if(m->allow_level_writes&&(m->reg==4||m->reg==5)){
                m->chip[m->reg]=(value>>8)&255;
                ++m->chip_writes;
            } else {
                CHECK(m->reg==0x0d);
                CHECK((((value>>8)^m->chip[m->reg])&0x7f)==0);
                if(!m->drop_enable)m->chip[m->reg]=(value>>8)&255;
                ++m->chip_writes;
                if(m->nack_after_write)m->nack=true;
            }
        }
        m->pending=GENI_M_CMD_DONE;m->se[0x40/4]=0;
    }
    if(reg==GENI_M_CMD_CTRL){
        if(value==GENI_CMD_CTRL_CANCEL){++m->cancels;if(m->cancel_ack){m->pending=GENI_M_CMD_CANCEL;m->se[0x40/4]=0;}}
        else {CHECK(value==GENI_CMD_CTRL_ABORT);++m->aborts;}
    }
}
static uint64_t now_us(void *c){return ((Machine *)c)->now;}
static void delay_us(void *c,unsigned us)
{
    Machine *m=c;
    m->waited+=us;
    if(!m->freeze_time)m->now+=us;
    if(m->commands==1&&m->first_command_irq){
        m->pending|=GENI_M_TX_WATERMARK;
        m->first_command_irq=0;
    }
}
static int lock(void *c,bool acquire){Machine *m=c;if(acquire){CHECK(!m->lock);m->lock=1;}else{CHECK(m->lock);m->lock=0;}return 0;}
static EldenBlPlatform setup(void){
    Machine *m=&machine;memset(m,0,sizeof(*m));m->nack_read_reg=256;
    m->pin[0]=m->pin[1]=7;m->enable[0]=1u<<9;m->enable[1]=3;
    m->gcc[ELDEN_BL_GCC_RCG/4]=0;m->gcc[ELDEN_BL_GCC_RCG/4+1]=0x601;
    m->gcc[ELDEN_BL_GCC_VOTE/4]=1u<<20;
    m->se[GENI_FW_REVISION/4]=GENI_PROTO_I2C<<8;m->se[GENI_CLK_CFG/4]=1;
    m->se[GENI_SCL_COUNTERS/4]=0x9280;m->se[GENI_TX_PACK0/4]=0xabc;
    m->se[GENI_TX_PACK1/4]=0xdef;m->se[GENI_TX_LEN/4]=2;m->se[GENI_RX_LEN/4]=1;
    /* Clean model: OEM captured FLAG=8 is a separate fault case, not admission. */
    const uint8_t stock[32]={0x65,0x39,0x32,4,0,0x31,0xd9,5,1,0x4b,0x72,1,0x48,0xf8,0,0,0,7};
    memcpy(m->chip,stock,sizeof(stock));
    EldenBlPlatform p={.io={m,read,write,now_us,delay_us,lock}};return p;
}
static void check_released(const EldenBacklight *backlight){
    CHECK(!backlight->platform.acquired&&!backlight->platform.quarantined);
    CHECK(machine.gcc[ELDEN_BL_GCC_VOTE/4]==(1u<<20));
    CHECK(machine.gcc[ELDEN_BL_GCC_RCG/4]==0&&machine.gcc[ELDEN_BL_GCC_RCG/4+1]==0x601);
    CHECK(machine.se[GENI_TX_PACK0/4]==0xabc&&machine.se[GENI_TX_PACK1/4]==0xdef);
    CHECK(machine.se[GENI_TX_LEN/4]==2&&machine.se[GENI_RX_LEN/4]==1);
    CHECK(machine.pin[0]==7&&machine.pin[1]==7&&machine.enable[0]==(1u<<9)&&machine.enable[1]==3);
}
static void power_cycle(void){
    EldenBacklight bl={.platform=setup()};
    EldenBacklightReading reading={0};
    machine.chip[4]=0xa6;machine.chip[5]=0x3d;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRestore,&reading)==EldenBlNotCaptured);
    CHECK(!machine.writes&&!machine.commands);
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightDisable,&reading));
    CHECK(machine.first_reg==0x11&&machine.chip_writes==1&&machine.chip[0x0d]==0x78);
    CHECK(machine.chip_reads[4]>=2&&machine.chip_reads[5]>=2&&machine.chip_reads[0x0d]>=2);
    CHECK(!reading.enabled&&reading.level==1597&&bl.inherited.enabled&&bl.inherited.level==1597);
    check_released(&bl);
    unsigned reads=machine.chip_reads[0x0d];
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightDisable,&reading));
    CHECK(!reading.enabled&&reading.level==1597&&machine.chip_writes==1&&machine.chip_reads[0x0d]>reads);
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightEnable,&reading));
    CHECK(reading.enabled&&reading.level==1597&&machine.chip_writes==2&&machine.chip[0x0d]==0xf8);
    check_released(&bl);
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightDisable,NULL));
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightRestore,&reading));
    CHECK(reading.enabled&&reading.level==1597&&machine.chip_writes==4);
    CHECK(machine.chip[4]==0xa6&&machine.chip[5]==0x3d);
    check_released(&bl);
}
static void initially_disabled(void){
    EldenBacklight bl={.platform=setup()};
    EldenBacklightReading reading={0};
    machine.chip[0x0d]=0x78;
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightRead,&reading));
    CHECK(!reading.enabled&&reading.level==49&&!machine.chip_writes);
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightEnable,&reading));
    CHECK(reading.enabled&&reading.level==49&&machine.chip_writes==1);
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightRestore,&reading));
    CHECK(!reading.enabled&&reading.level==49&&machine.chip[0x0d]==0x78&&machine.chip_writes==2);
    check_released(&bl);
}
static void chip_refusal(void){
    EldenBacklight bl={.platform=setup()};
    EldenBacklightReading reading={.level=123,.enabled=true};
    machine.chip[0x11]=0xaa;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,&reading)==EldenBlIdentity);
    CHECK(bl.diagnostics.initial_attempted&&bl.diagnostics.initial_result==EldenBlIdentity);
    CHECK(bl.diagnostics.initial.valid==EldenBlValidId&&bl.diagnostics.initial.id==0xaa);
    CHECK(!bl.captured&&machine.commands==2&&machine.first_reg==0x11&&!machine.chip_writes);
    CHECK(reading.level==123&&reading.enabled);
    check_released(&bl);
    machine.chip[0x11]=7;machine.chip[0x10]=8;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,NULL)==EldenBlFault);
    CHECK(bl.diagnostics.initial.flags==8&&bl.diagnostics.initial.valid==EldenBlValidAll);
    machine.chip[0x10]=0;machine.chip[0x0d]=0;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,NULL)==EldenBlConfiguration);
    CHECK(!bl.captured&&!machine.chip_writes);
    check_released(&bl);
}
static void verify_failure(void){
    EldenBacklight bl={.platform=setup()};
    EldenBacklightReading reading={0};
    machine.drop_enable=true;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,&reading)==EldenBlVerify);
    CHECK(bl.diagnostics.readback.valid==(EldenBlValidHigh|EldenBlValidLow|EldenBlValidConfig));
    CHECK(bl.diagnostics.readback.config==0xf8);
    CHECK(bl.captured&&bl.inherited.enabled&&bl.inherited.level==49);
    CHECK(machine.chip[0x0d]==0xf8&&machine.chip_writes==1);
    check_released(&bl);
    machine.drop_enable=false;
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightDisable,&reading));
    CHECK(!reading.enabled&&machine.chip_writes==2);
    machine.chip[0x11]=0xaa;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRestore,NULL)==EldenBlIdentity);
    CHECK(machine.chip_writes==2);
    machine.chip[0x11]=7;machine.chip[5]=0x43;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRestore,NULL)==EldenBlVerify);
    CHECK(machine.chip_writes==2&&bl.inherited.level==49);
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightRead,&reading));
    CHECK(!reading.enabled&&reading.level==0x43&&bl.inherited.level==49);
    check_released(&bl);
}
static void lost_readback(void){
    EldenBacklight bl={.platform=setup()};
    EldenBacklightReading reading={.level=123,.enabled=true};
    machine.nack_after_write=true;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,&reading)==EldenBlTransport);
    CHECK(machine.chip[0x0d]==0x78&&machine.chip_writes==1);
    CHECK(reading.level==123&&reading.enabled);
    CHECK(bl.captured&&bl.inherited.enabled&&bl.inherited.level==49);
    check_released(&bl);
    machine.nack_after_write=false;machine.nack=false;
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightRestore,&reading));
    CHECK(reading.enabled&&reading.level==49&&machine.chip_writes==2);
    check_released(&bl);
}
static void quarantined_lease(void){
    EldenBacklight bl={.platform=setup()};
    machine.stuck=true;machine.freeze_time=true;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,NULL)==EldenBlTimedOut);
    CHECK(bl.platform.quarantined&&bl.release_error==EldenBlTimedOut);
    CHECK(!bl.captured&&!machine.chip_writes&&machine.waited<=67000);
    unsigned before=machine.writes;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRead,NULL)==EldenBlTimedOut);
    CHECK(machine.writes==before);
}
static void refusal(void){
    for(unsigned which=0;which<13;which++){
        EldenBlPlatform p=setup();
        switch(which){
        case 0:machine.se[0x40/4]=1;break;
        case 1:machine.se[0xe18/4]=1;break;
        case 2:machine.se[GENI_DMA_MODE/4]=1;break;
        case 3:machine.se[0x800/4]=1;break;
        case 4:machine.pin[0]=0;break;
        case 5:machine.enable[1]=0;break;
        case 6:machine.se[GENI_FW_REVISION/4]=1u<<8;break;
        case 7:machine.se[GENI_SCL_COUNTERS/4]=0;break;
        case 8:machine.se[GENI_IF_DISABLE/4]=1;break;
        case 9:machine.se[GENI_CLK_CFG/4]=UINT32_MAX;break;
        case 10:machine.se[GENI_SCL_COUNTERS/4]=UINT32_MAX;break;
        case 11:machine.enable[1]=UINT32_MAX;break;
        case 12:machine.pending=1u<<27;break;
        }
        CHECK(elden_bl_platform_acquire(&p)!=0);CHECK(!machine.commands&&!machine.chip_writes);
        CHECK(machine.gcc[ELDEN_BL_GCC_VOTE/4]==(1u<<20));CHECK(!p.quarantined);
        CHECK(machine.se[GENI_TX_PACK0/4]==0xabc);
        if(which==12)CHECK(machine.pending==(1u<<27));
    }
}
static void failure(void){
    for(unsigned which=0;which<4;which++){
        EldenBlPlatform p=setup();CHECK(!elden_bl_platform_acquire(&p));
        machine.stuck=which!=0;machine.nack=which==0;machine.cancel_ack=which==1;machine.freeze_time=which==3;
        uint8_t v=0;CHECK(elden_bl_platform_read(&p,0x11,&v)!=0);CHECK(p.failed);
        unsigned before=machine.commands;CHECK(elden_bl_platform_read(&p,0x11,&v)!=0);CHECK(machine.commands==before);
        if(which<2){CHECK(!p.quarantined);CHECK(!elden_bl_platform_release(&p));}
        else{CHECK(p.quarantined);CHECK(elden_bl_platform_release(&p)!=0);CHECK(p.engine_changed&&p.votes_changed);}
        CHECK(!machine.chip_writes);
    }
    EldenBlPlatform p=setup();machine.drop_pack=true;
    CHECK(elden_bl_platform_acquire(&p)!=0&&p.quarantined);CHECK(!machine.commands);
}
static void shared_clock(void){
    const unsigned clients[]={10,17,27,28};
    for(unsigned i=0;i<4;i++){
        EldenBlPlatform p=setup();machine.gcc[0x23298/4]=(1u<<31)|2;
        CHECK(!elden_bl_platform_acquire(&p));
        /* Bluetooth, SE7 or IBI appears after our snapshot. */
        machine.gcc[ELDEN_BL_GCC_VOTE/4]|=1u<<clients[i];
        CHECK(!elden_bl_platform_release(&p));
        CHECK(machine.gcc[ELDEN_BL_GCC_VOTE/4]==((1u<<20)|(1u<<clients[i])|15));
    }
    EldenBlPlatform p=setup();
    machine.gcc[ELDEN_BL_GCC_RCG/4]=2;
    machine.gcc[ELDEN_BL_GCC_VOTE/4]=0x10004f;
    CHECK(!elden_bl_platform_acquire(&p));
    CHECK(!p.root_changed&&!p.votes_changed);
    CHECK(!elden_bl_platform_release(&p));
    CHECK(machine.gcc[ELDEN_BL_GCC_RCG/4]==2&&machine.gcc[ELDEN_BL_GCC_VOTE/4]==0x10004f);
}
static void lost_vote_readback(void){
    EldenBacklight bl={.platform=setup()};
    CHECK(!elden_bl_platform_acquire(&bl.platform));
    machine.gcc[ELDEN_BL_GCC_VOTE/4]=UINT32_MAX;
    CHECK(elden_bl_platform_release(&bl.platform)==EldenBlNotReady);
    CHECK(bl.platform.quarantined&&bl.platform.root_changed&&bl.platform.votes_changed);
    unsigned before=machine.writes;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRead,NULL)==EldenBlNotReady);
    CHECK(machine.writes==before);
}
static void secondary_event(void){
    EldenBlPlatform p=setup();machine.se[0x640/4]=1u<<27;
    CHECK(!elden_bl_platform_acquire(&p));
    uint8_t id=0;CHECK(!elden_bl_platform_read(&p,0x11,&id)&&id==7);
    CHECK(!elden_bl_platform_release(&p));
    CHECK(machine.se[0x640/4]==(1u<<27));
    p=setup();machine.se[0x640/4]=(1u<<27)|(1u<<3);
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy&&!machine.commands);
    p=setup();machine.se[0x640/4]=1u<<27;machine.se[0x40/4]=1u<<12;
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy&&!machine.commands);
    p=setup();machine.se[0x640/4]=1u<<27;machine.rx=1;
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy&&!machine.commands);
}

static void partial_chip_diagnostics(void)
{
    EldenBacklight bl={.platform=setup()};
    EldenBacklightReading reading={.level=123,.enabled=true};
    machine.chip[4]=0xa6;
    machine.chip[5]=0x3d;
    machine.chip[0x12]=0x3c;
    machine.nack_read_reg=0x13;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRead,&reading)==EldenBlTransport);
    const EldenBacklightRegisters *raw=&bl.diagnostics.initial;
    CHECK(raw->valid==(EldenBlValidId|EldenBlValidMode|EldenBlValidHigh|EldenBlValidLow|
                       EldenBlValidConfig|EldenBlValidOpen));
    CHECK(raw->id==7&&raw->mode==0x65&&raw->hi==0xa6&&raw->lo==0x3d);
    CHECK(raw->config==0xf8&&raw->open==0x3c&&!machine.chip_reads[0x10]);
    CHECK(bl.platform.last_status==(GENI_M_CMD_DONE|(1u<<9)));
    CHECK(bl.platform.entry_valid&&bl.platform.entry_primary==0);
    CHECK(bl.platform.exit_valid&&bl.platform.exit_primary==0&&bl.platform.exit_status==0);
    CHECK(reading.level==123&&reading.enabled&&!bl.captured&&!machine.chip_writes);
    check_released(&bl);

    machine.pending=GENI_M_CMD_DONE;
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightRead,&reading)==EldenBlBusy);
    CHECK(!bl.diagnostics.initial_attempted&&!bl.diagnostics.initial.valid);
    CHECK(!bl.platform.exit_valid&&bl.platform.entry_primary==GENI_M_CMD_DONE);
    CHECK(bl.platform.busy_point==EldenBlBusyAtEntry&&bl.platform.busy_reasons==EldenBlBusyPrimaryIrq);
    CHECK(machine.pending==GENI_M_CMD_DONE);
}

static void busy_diagnostics(void)
{
    EldenBlPlatform p=setup();
    machine.se[0x40/4]=1u|(1u<<12);
    machine.se[0xe18/4]=1;
    machine.se[GENI_DMA_MODE/4]=1;
    machine.se[0x800/4]=1;
    machine.se[GENI_RX_FIFO_STATUS/4]=1;
    machine.se[0x640/4]=(1u<<27)|(1u<<3);
    machine.pending=GENI_M_TX_WATERMARK|GENI_M_CMD_DONE;
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy);
    CHECK(p.entry_valid&&p.entry_status==(1u|(1u<<12))&&p.entry_primary==machine.pending);
    CHECK(p.busy_point==EldenBlBusyAtEntry);
    CHECK(p.busy_reasons==(EldenBlBusyPrimaryActive|EldenBlBusySecondaryActive|EldenBlBusyGsi|
                           EldenBlBusyDma|EldenBlBusyTxFifo|EldenBlBusyRxFifo|
                           EldenBlBusyPrimaryIrq|EldenBlBusySecondaryIrq));
    CHECK(!machine.irq_cleared&&!machine.commands);

    p=setup();
    machine.gcc[ELDEN_BL_GCC_RCG/4]=1;
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy);
    CHECK(!p.entry_valid&&!p.exit_valid&&p.busy_point==EldenBlBusyAtRoot);
    CHECK(p.busy_reasons==EldenBlBusyRootUpdate&&!machine.writes);

    p=setup();
    machine.pending=UINT32_MAX;
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy);
    CHECK(p.entry_valid&&p.entry_primary==UINT32_MAX);
    CHECK(p.busy_point==EldenBlBusyAtEntry&&p.busy_reasons==EldenBlBusyUnreadable);
    CHECK(!machine.irq_cleared&&!machine.commands);

    p=setup();
    machine.pending=GENI_M_TX_WATERMARK;
    machine.se[0x640/4]=1u<<27;
    CHECK(!elden_bl_platform_acquire(&p)&&p.busy_reasons==0);
    CHECK(p.entry_primary==GENI_M_TX_WATERMARK&&machine.irq_cleared==0);
    machine.pending=1u<<27;
    CHECK(!elden_bl_platform_release(&p));
    CHECK(p.exit_valid&&p.exit_primary==(1u<<27)&&p.exit_status==0);
    CHECK(machine.pending==(1u<<27)&&!machine.irq_cleared);

    p=setup();
    CHECK(!elden_bl_platform_acquire(&p));
    machine.read_irq=1u<<27; /* Known RX_LAST for our command. */
    uint8_t id=0;
    CHECK(!elden_bl_platform_read(&p,0x11,&id)&&id==7);
    CHECK(machine.irq_cleared&(1u<<27));
    CHECK(!elden_bl_platform_release(&p));

    p=setup();
    CHECK(!elden_bl_platform_acquire(&p));
    machine.read_irq=1u<<31;
    CHECK(elden_bl_platform_read(&p,0x11,&id)==EldenBlTransport);
    CHECK(p.quarantined&&p.exit_valid&&p.exit_primary==(GENI_M_CMD_DONE|(1u<<31)));
    CHECK(p.busy_point==EldenBlBusyDuringPoll&&p.busy_reasons==EldenBlBusyPrimaryIrq);
    CHECK(!(machine.irq_cleared&(1u<<31))&&machine.pending==p.exit_primary);

    p=setup();
    CHECK(!elden_bl_platform_acquire(&p));
    machine.se[0x40/4]=1u<<12;
    machine.pending=GENI_M_CMD_DONE;
    CHECK(elden_bl_platform_release(&p)==EldenBlTransport);
    CHECK(p.quarantined&&p.busy_point==EldenBlBusyAtRelease);
    CHECK(p.busy_reasons==EldenBlBusySecondaryActive&&p.exit_status==(1u<<12));
    CHECK(p.exit_primary==GENI_M_CMD_DONE&&machine.pending==GENI_M_CMD_DONE&&!machine.irq_cleared);
}

static void primary_rx_irq(void)
{
    const uint32_t rx_irq=1u<<7;
    EldenBlPlatform p=setup();
    machine.se[0x640/4]=1u<<27;
    CHECK(!elden_bl_platform_acquire(&p)&&p.entry_primary==0);
    CHECK(!machine.commands&&!machine.irq_cleared);
    /* Root-89's first poll sees M_RX_IRQ alone, before the TX watermark. */
    machine.first_command_irq=rx_irq;
    uint8_t id=0;
    CHECK(!elden_bl_platform_read(&p,0x11,&id)&&id==7);
    CHECK(p.transfers==1&&machine.commands==2&&!machine.chip_writes);
    CHECK((machine.irq_cleared&rx_irq)&&!machine.cancels&&!machine.aborts);
    CHECK(!elden_bl_platform_release(&p)&&machine.se[0x640/4]==(1u<<27));

    /* Root-95/96/303: lone idle M_RX_IRQ is admitted cleanly across leases; foreign bits still refuse. */
    p=setup();
    machine.pending=rx_irq;
    CHECK(!elden_bl_platform_acquire(&p)&&p.entry_primary==rx_irq);
    CHECK(!elden_bl_platform_release(&p));
    p=setup();
    machine.pending=rx_irq|GENI_M_CMD_DONE;
    CHECK(elden_bl_platform_acquire(&p)==EldenBlBusy&&p.entry_primary==(rx_irq|GENI_M_CMD_DONE));
    CHECK(!p.quarantined&&!machine.commands&&!machine.irq_cleared&&machine.pending==(rx_irq|GENI_M_CMD_DONE));

    p=setup();
    CHECK(!elden_bl_platform_acquire(&p));
    machine.nack=true;
    machine.first_command_irq=rx_irq;
    CHECK(elden_bl_platform_read(&p,0x11,&id)==EldenBlTransport&&!p.quarantined);
    CHECK(p.last_status==(GENI_M_CMD_DONE|(1u<<9)|rx_irq)&&!p.transfers);
    CHECK(!elden_bl_platform_release(&p));

    p=setup();
    CHECK(!elden_bl_platform_acquire(&p));
    machine.first_command_irq=rx_irq|(1u<<31);
    CHECK(elden_bl_platform_read(&p,0x11,&id)==EldenBlTransport&&p.quarantined);
    CHECK(p.busy_point==EldenBlBusyDuringPoll&&p.exit_primary==(rx_irq|(1u<<31)));
    CHECK(!machine.irq_cleared&&machine.pending==p.exit_primary);
}

static void late_primary_rx_irq(void)
{
    const uint32_t rx_irq=1u<<7;
    EldenBlPlatform p=setup();
    machine.se[0x640/4]=1u<<27;
    CHECK(!elden_bl_platform_acquire(&p)&&p.entry_primary==0);
    uint8_t value=0;
    CHECK(!elden_bl_platform_read(&p,0x11,&value)&&value==7&&p.transfers==1);

    /* Root-91: M_RX_IRQ latches after the ID transfer and before mode read. */
    machine.pending=rx_irq;
    CHECK(!elden_bl_platform_read(&p,0,&value)&&value==0x65&&p.transfers==2);
    CHECK(!p.quarantined&&(machine.irq_cleared&rx_irq)&&!machine.pending);
    CHECK(!elden_bl_platform_release(&p));

    /* Root-95/96/303: a new lease admits lone idle M_RX_IRQ before transfer #1 too. */
    CHECK(!elden_bl_platform_acquire(&p));
    machine.irq_cleared=0;
    machine.pending=rx_irq;
    CHECK(!elden_bl_platform_read(&p,0x11,&value)&&value==7);
    CHECK(!p.quarantined&&(machine.irq_cleared&rx_irq));
    CHECK(!elden_bl_platform_release(&p));

    for (unsigned which=0;which<2;++which) {
        p=setup();
        CHECK(!elden_bl_platform_acquire(&p));
        CHECK(!elden_bl_platform_read(&p,0x11,&value)&&value==7);
        machine.irq_cleared=0;
        machine.pending=rx_irq;
        if(which==0)machine.se[0x40/4]=1u<<12;
        else machine.pending|=GENI_M_CMD_DONE;
        CHECK(elden_bl_platform_read(&p,0,&value)==EldenBlBusy&&p.quarantined);
        CHECK(p.busy_point==EldenBlBusyBeforeTransfer&&p.exit_primary==machine.pending);
        CHECK(p.busy_reasons==(which==0?EldenBlBusySecondaryActive:EldenBlBusyPrimaryIrq));
        CHECK(machine.commands==2&&!machine.irq_cleared&&!machine.chip_writes);
    }
}

static bool wait_for_settle(void *context,unsigned ms)
{
    Machine *m=context;
    ++m->waits;
    m->settle_ms=ms;
    CHECK(!m->lock&&!m->chip_writes);
    CHECK(m->gcc[ELDEN_BL_GCC_RCG/4]==2);
    if(m->clear_on_settle){m->chip[0x12]=0;m->chip[0x10]=0;}
    if(m->nack_on_settle)m->nack_read_reg=0x13;
    if(m->busy_on_settle)m->pending=1u<<31;
    return !m->cancel_settle;
}

static void release_late_rx_irq(void)
{
    const uint32_t rx_irq=1u<<7;
    EldenBacklight bl={.platform=setup()};
    machine.chip[0x12]=0x3c;
    machine.chip[0x10]=8;
    machine.clear_on_settle=true;
    machine.se[0x640/4]=1u<<27;
    /* Root-93: two nine-register reads, with a late IRQ on the last RX. */
    machine.late_rx_command=2*18;
    CHECK(elden_24b156_backlight_diagnose(&bl,wait_for_settle,&machine)==EldenBlFault);
    CHECK(bl.diagnostics.settled_attempted&&bl.diagnostics.settled_result==0);
    CHECK(bl.platform.transfers==18&&bl.platform.exit_primary==rx_irq&&bl.release_error==0);
    CHECK(!bl.captured&&!machine.chip_writes);
    check_released(&bl);

    EldenBacklightReading reading={0};
    CHECK(!elden_24b156_backlight_run(&bl,EldenBacklightRead,&reading));
    CHECK(bl.platform.entry_primary==0&&(machine.irq_cleared&rx_irq));
    CHECK(bl.captured&&reading.enabled&&!machine.chip_writes);
    CHECK(machine.se[0x640/4]==(1u<<27));
    check_released(&bl);
}

static void release_rx_irq_guards(void)
{
    const uint32_t rx_irq=1u<<7;
    EldenBlPlatform p=setup();
    uint8_t id=0;
    CHECK(!elden_bl_platform_acquire(&p));
    CHECK(!elden_bl_platform_read(&p,0x11,&id)&&id==7);
    CHECK(!elden_bl_platform_release(&p));
    CHECK(!elden_bl_platform_acquire(&p));
    machine.irq_cleared=0;
    machine.pending=rx_irq;
    CHECK(!elden_bl_platform_release(&p));
    CHECK(machine.pending==rx_irq&&!machine.irq_cleared);
    CHECK(!elden_bl_platform_acquire(&p)&&p.entry_primary==rx_irq);
    CHECK(!elden_bl_platform_release(&p));

    for(unsigned which=0;which<6;++which){
        p=setup();
        CHECK(!elden_bl_platform_acquire(&p));
        if(which==5)CHECK(!elden_bl_platform_read(&p,0x11,&id));
        machine.nack=which>=4;
        CHECK(elden_bl_platform_read(&p,0x11,&id)==(machine.nack?EldenBlTransport:0));
        machine.irq_cleared=0;
        machine.pending=rx_irq;
        if(which==0)machine.pending|=1u<<31;
        if(which==1)machine.pending|=GENI_M_CMD_DONE;
        if(which==2)machine.se[GENI_RX_FIFO_STATUS/4]=1;
        if(which==3)machine.se[0x640/4]=1u<<3;
        CHECK(elden_bl_platform_release(&p)==(which==2?EldenBlTransport:0));
        CHECK((machine.pending&rx_irq)&&machine.pending==p.exit_primary&&!machine.irq_cleared);
        CHECK(!machine.chip_writes&&p.quarantined==(which==2));
    }

    p=setup();
    CHECK(!elden_bl_platform_acquire(&p));
    CHECK(!elden_bl_platform_read(&p,0x11,&id));
    machine.irq_cleared=0;
    machine.pending=rx_irq|GENI_M_TX_WATERMARK;
    CHECK(!elden_bl_platform_release(&p));
    CHECK(machine.pending==GENI_M_TX_WATERMARK&&(machine.irq_cleared&rx_irq));
}

static void release_rx_irq_readback(void)
{
    const uint32_t rx_irq = 1u << 7;
    const uint32_t foreign_irq = 1u << 31;
    for (unsigned which = 0; which < 5; ++which) {
        EldenBacklight bl = {.platform = setup()};
        EldenBacklightReading reading = {.level = 123, .enabled = false};
        machine.se[GENI_SE_IRQ_EN / 4] = GENI_SE_M_IRQ_EN;
        machine.se[0x640 / 4] = 1u << 27;
        machine.irq_on_restore = rx_irq | (which == 1 ? foreign_irq : 0);
        machine.irq_after_rx_clear = which == 2 ? foreign_irq : 0;
        machine.drop_rx_clear = which == 3;
        machine.active_on_restore = which == 4;

        /* which==2: foreign IRQ appears after rx clear -> quarantine;
         * which==3: sticky M_RX_IRQ alone (SM8750 Root-96/303) -> succeeds cleanly;
         * which==4: engine active on restore -> quarantine. */
        int expected = (which == 2 || which == 4) ? EldenBlTransport : 0;
        CHECK(elden_24b156_backlight_run(&bl, EldenBacklightRead, &reading) == expected);
        CHECK(!machine.chip_writes && bl.release_error == expected);
        CHECK(machine.rx_clear_writes == (which == 1 || which == 4 ? 0u : 1u));
        CHECK(machine.se[0x640 / 4] == (1u << 27));

        if (which == 2 || which == 4) {
            CHECK(!machine.se[GENI_SE_IRQ_EN / 4]);
            CHECK(bl.platform.quarantined && bl.platform.acquired);
            CHECK(bl.platform.busy_point == EldenBlBusyAtRelease);
            CHECK(bl.platform.busy_reasons == (which == 2 ? EldenBlBusyPrimaryIrq : EldenBlBusyPrimaryActive));
            CHECK(bl.platform.votes_changed && bl.platform.root_changed);
            CHECK(reading.level == 123 && !reading.enabled);
            unsigned reads = machine.reads, writes = machine.writes;
            CHECK(elden_24b156_backlight_run(&bl, EldenBacklightRead, &reading) == expected);
            CHECK(machine.reads == reads && machine.writes == writes);
        } else {
            uint32_t remaining = which == 1 ? rx_irq | foreign_irq : (which == 3 ? rx_irq : 0);
            CHECK(machine.pending == remaining);
            CHECK(machine.se[GENI_SE_IRQ_EN / 4] == GENI_SE_M_IRQ_EN);
            CHECK(reading.level == 49 && reading.enabled);
            check_released(&bl);
        }
        if (which == 0) {
            machine.irq_on_restore = 0;
            CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightRead, &reading));
            CHECK(bl.platform.entry_primary == 0 && machine.rx_clear_writes == 1);
        }
    }
}

static void settled_diagnostics(void)
{
    for(unsigned which=0;which<6;++which){
        EldenBacklight bl={.platform=setup()};
        machine.chip[0x12]=0x3c;
        machine.chip[0x10]=8;
        machine.clear_on_settle=which==0;
        machine.cancel_settle=which==2;
        if(which==3)machine.chip[0x13]=1;
        if(which==4)machine.chip[0x10]=0;
        if(which==5)machine.chip[0x0d]=0;
        int expected=which==5?EldenBlConfiguration:EldenBlFault;
        CHECK(elden_24b156_backlight_diagnose(&bl,wait_for_settle,&machine)==expected);
        const EldenBacklightDiagnostics *d=&bl.diagnostics;
        CHECK(d->initial_attempted&&d->initial_result==expected&&d->initial.valid==EldenBlValidAll);
        CHECK(d->initial.open==0x3c&&d->initial.config==machine.chip[0x0d]);
        CHECK(!bl.captured&&!machine.chip_writes);
        CHECK(machine.waits==(which<3?1u:0u));
        CHECK(d->settled_attempted==(which<2));
        if(which<2){
            CHECK(machine.settle_ms==100&&machine.chip_reads[0x11]==2);
            CHECK(d->settled.valid==EldenBlValidAll&&d->settled.lo==0x31);
            CHECK(d->settled_result==(which==0?0:EldenBlFault));
            CHECK(d->settled.open==(which==0?0:0x3c)&&d->settled.flags==(which==0?0:8));
        }else{
            CHECK(!d->settled.valid&&machine.chip_reads[0x11]==1);
        }
        check_released(&bl);
    }
}

static void settled_operation(void)
{
    for (unsigned which = 0; which < 5; ++which) {
        EldenBacklight bl = {.platform = setup()};
        EldenBacklightReading reading = {.level = 123, .enabled = true};
        machine.chip[4] = 0x06;
        machine.chip[5] = 0x3d;
        machine.chip[0x12] = 0x3c;
        machine.chip[0x10] = 8;
        machine.se[0x640/4] = 1u << 27;
        /* Last RX of the first inspection, before the settling wait. */
        machine.late_rx_command = 2 * 9;
        machine.clear_on_settle = which == 0 || which == 1;
        machine.cancel_settle = which == 3;
        machine.busy_on_settle = which == 4;
        EldenBacklightOperation op = which == 0 ? EldenBacklightRead : EldenBacklightDisable;
        int expected = which < 2 ? 0 : (which == 4 ? EldenBlBusy : EldenBlFault);
        CHECK(elden_24b156_backlight_run_settled(&bl, op, &reading, wait_for_settle, &machine) == expected);
        CHECK(machine.waits == 1 && machine.settle_ms == 100);
        CHECK(bl.diagnostics.initial_result == EldenBlFault);
        CHECK(bl.diagnostics.settled_attempted == (which != 3));
        CHECK(machine.chip_writes == (which == 1 ? 1u : 0u));
        CHECK(bl.captured == (which < 2));
        CHECK(reading.level == (which < 2 ? 1597u : 123u));
        CHECK(reading.enabled == (which != 1));
        CHECK(machine.chip[4] == 0x06 && machine.chip[5] == 0x3d);
        CHECK(machine.chip[0x0d] == (which == 1 ? 0x78 : 0xf8));
        CHECK(machine.se[0x640/4] == (1u << 27));

        if (which == 4) {
            CHECK(bl.platform.quarantined && machine.commands == 18);
            CHECK(machine.pending == (1u << 31));
        } else {
            check_released(&bl);
            CHECK(!(machine.pending & (1u << 7)));
        }
        if (which == 0) {
            CHECK(bl.platform.transfers == 18 && bl.diagnostics.settled_result == 0);
            CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightDisable, &reading));
            CHECK(!reading.enabled && reading.level == 1597 && machine.chip_writes == 1);
            CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightEnable, &reading));
            CHECK(reading.enabled && reading.level == 1597 && machine.chip_writes == 2);
            check_released(&bl);
        }
    }
}

static void interrupted_diagnostics(void)
{
    EldenBacklight bl={.platform=setup()};
    CHECK(!elden_24b156_backlight_diagnose(&bl,wait_for_settle,&machine));
    CHECK(bl.diagnostics.initial.valid==EldenBlValidAll);
    CHECK(!bl.captured&&!machine.waits&&!machine.chip_writes);
    check_released(&bl);

    bl=(EldenBacklight){.platform=setup()};
    machine.chip[0x12]=0x3c;
    machine.chip[0x10]=8;
    machine.nack_on_settle=true;
    CHECK(elden_24b156_backlight_diagnose(&bl,wait_for_settle,&machine)==EldenBlFault);
    CHECK(bl.diagnostics.initial_result==EldenBlFault&&bl.diagnostics.initial.valid==EldenBlValidAll);
    CHECK(bl.diagnostics.settled_attempted&&bl.diagnostics.settled_result==EldenBlTransport);
    CHECK(bl.diagnostics.settled.valid==(EldenBlValidId|EldenBlValidMode|EldenBlValidHigh|
                                         EldenBlValidLow|EldenBlValidConfig|EldenBlValidOpen));
    CHECK(!bl.captured&&machine.waits==1&&!machine.chip_writes&&machine.chip_reads[0x10]==1);
    check_released(&bl);

    bl=(EldenBacklight){.platform=setup()};
    machine.chip[0x12]=0x3c;
    machine.chip[0x10]=8;
    machine.busy_on_settle=true;
    CHECK(elden_24b156_backlight_diagnose(&bl,wait_for_settle,&machine)==EldenBlBusy);
    CHECK(bl.diagnostics.initial_result==EldenBlFault&&bl.diagnostics.initial.valid==EldenBlValidAll);
    CHECK(bl.diagnostics.settled_attempted&&bl.diagnostics.settled_result==EldenBlBusy);
    CHECK(!bl.diagnostics.settled.valid&&bl.release_error==EldenBlBusy);
    CHECK(bl.platform.quarantined&&bl.platform.exit_primary==(1u<<31));
    CHECK(bl.platform.busy_point==EldenBlBusyBeforeTransfer);
    CHECK(bl.platform.busy_reasons==EldenBlBusyPrimaryIrq&&machine.chip_reads[0x11]==1);
    CHECK(machine.pending==(1u<<31)&&!(machine.irq_cleared&(1u<<31)));
    unsigned reads=machine.reads,writes=machine.writes;
    CHECK(elden_24b156_backlight_diagnose(&bl,wait_for_settle,&machine)==EldenBlBusy);
    CHECK(elden_24b156_backlight_run(&bl,EldenBacklightDisable,NULL)==EldenBlBusy);
    CHECK(bl.diagnostics.initial_result==EldenBlFault&&bl.diagnostics.settled_result==EldenBlBusy);
    CHECK(machine.reads==reads&&machine.writes==writes&&machine.waits==1&&!machine.chip_writes);
}

static void set_level_and_pm_race(void)
{
    EldenBacklight bl = {.platform = setup()};
    EldenBacklightReading reading = {0};
    machine.allow_level_writes = true;
    machine.chip[4] = 0x06;
    machine.chip[5] = 0x3d; /* 1597 */
    CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightRead, &reading));
    CHECK(reading.level == 1597 && reading.enabled && bl.inherited.level == 1597);

    /* CoreBrightness updates level to 2048 (0x800), then fades to 0 right before powerstate 0. */
    CHECK(!elden_24b156_backlight_set_level(&bl, 2048u, &reading, wait_for_settle, &machine));
    CHECK(reading.level == 2048u && reading.enabled && bl.inherited.level == 2048u);
    CHECK(!elden_24b156_backlight_set_level(&bl, 0u, &reading, wait_for_settle, &machine));
    CHECK(reading.level == 0u && !reading.enabled && bl.inherited.level == 2048u);

    /* op=off after brightness change must NOT fail EldenBlVerify. */
    CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightDisable, &reading));
    CHECK(!reading.enabled && machine.chip[0x0d] == 0x78);
    check_released(&bl);

    /* op=on restores the last positive level (2048) + LED enable (0xf8) in one lease. */
    CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightEnable, &reading));
    CHECK(reading.enabled && reading.level == 2048u && machine.chip[0x0d] == 0xf8);
    check_released(&bl);

    /* External level drift before Disable still disables cleanly without EldenBlVerify. */
    machine.chip[4] = 0x01;
    machine.chip[5] = 0x20;
    CHECK(!elden_24b156_backlight_run(&bl, EldenBacklightDisable, &reading));
    CHECK(!reading.enabled && reading.level == 0x120u && machine.chip[0x0d] == 0x78);
    check_released(&bl);
}

static void set_level_post_wake_cor_fault(void)
{
    /* Transient post-wake COR flag (flags=0x01, open=0, short=0) clears after 20ms re-inspect. */
    EldenBacklight bl = {.platform = setup()};
    EldenBacklightReading reading = {0};
    machine.allow_level_writes = true;
    machine.chip[0x10] = 0x01;
    machine.clear_on_settle = true;
    CHECK(!elden_24b156_backlight_set_level(&bl, 3069u, &reading, wait_for_settle, &machine));
    CHECK(machine.waits == 1 && machine.settle_ms == 20u);
    CHECK(bl.diagnostics.initial_result == EldenBlFault && bl.diagnostics.initial.flags == 0x01);
    CHECK(bl.diagnostics.settled_attempted && bl.diagnostics.settled_result == 0);
    CHECK(reading.level == 3069u && reading.enabled && bl.inherited.level == 3069u);
    check_released(&bl);

    /* Persistent non-short fault must still fail with zero chip writes. */
    bl = (EldenBacklight){.platform = setup()};
    reading = (EldenBacklightReading){.level = 123u, .enabled = true};
    machine.allow_level_writes = true;
    machine.chip[0x10] = 0x04;
    machine.clear_on_settle = false;
    CHECK(elden_24b156_backlight_set_level(&bl, 2000u, &reading, wait_for_settle, &machine) == EldenBlFault);
    CHECK(machine.waits == 1 && machine.settle_ms == 20u);
    CHECK(bl.diagnostics.settled_attempted && bl.diagnostics.settled_result == EldenBlFault);
    CHECK(machine.chip_writes == 0 && reading.level == 123u);
    check_released(&bl);

    /* LED short (0x13 != 0) must NEVER retry or write brightness. */
    bl = (EldenBacklight){.platform = setup()};
    reading = (EldenBacklightReading){.level = 123u, .enabled = true};
    machine.allow_level_writes = true;
    machine.chip[0x13] = 0x04;
    machine.clear_on_settle = true;
    CHECK(elden_24b156_backlight_set_level(&bl, 2000u, &reading, wait_for_settle, &machine) == EldenBlFault);
    CHECK(machine.waits == 0 && !bl.diagnostics.settled_attempted && machine.chip_writes == 0);
    check_released(&bl);

    /* run_settled (pm op=off) also recovers from a transient post-wake COR flag. */
    bl = (EldenBacklight){.platform = setup()};
    reading = (EldenBacklightReading){0};
    machine.chip[0x10] = 0x01;
    machine.clear_on_settle = true;
    CHECK(!elden_24b156_backlight_run_settled(&bl, EldenBacklightDisable, &reading, wait_for_settle, &machine));
    CHECK(machine.waits == 1 && machine.settle_ms == 20u);
    CHECK(bl.diagnostics.settled_attempted && bl.diagnostics.settled_result == 0);
    CHECK(!reading.enabled && machine.chip[0x0d] == 0x78 && machine.chip_writes == 1);
    check_released(&bl);
}

static bool wait_clear_on_second(void *context, unsigned ms)
{
    Machine *m = context;
    ++m->waits;
    m->settle_ms = ms;
    CHECK(!m->lock);
    if (m->waits >= 2u) {
        m->chip[0x10] = 0;
        m->chip[0x12] = 0;
    }
    return true;
}

static void set_level_post_enable_ovl_softstart(void)
{
    /* Bright pm-wake (0x78 -> 0xf8) followed immediately by set_level while boost soft-start
     * still re-latches OVL (flags=0x08, open=0, short=0): waits 80ms, clears COR, then waits
     * 20ms for final confirmation (0/0/0) and succeeds. */
    EldenBacklight bl = {.platform = setup()};
    EldenBacklightReading reading = {0};
    machine.allow_level_writes = true;
    machine.chip[0x0d] = 0x78; /* disabled during panel sleep */
    CHECK(!elden_24b156_backlight_set_level(&bl, 148u, &reading, wait_for_settle, &machine));
    CHECK(reading.enabled && reading.level == 148u && bl.post_enable_ovl_pending);
    check_released(&bl);

    /* Next set_level sees flags=0x08 on inspect #1 and #2, clears on #3. */
    machine.waits = 0;
    machine.chip[0x10] = 0x08;
    machine.chip[0x12] = 0x00;
    machine.chip[0x13] = 0x00;
    CHECK(!elden_24b156_backlight_set_level(&bl, 247u, &reading, wait_clear_on_second, &machine));
    CHECK(machine.waits == 2u && machine.settle_ms == 20u);
    CHECK(bl.diagnostics.initial_result == EldenBlFault && bl.diagnostics.initial.flags == 0x08);
    CHECK(bl.diagnostics.settled_attempted && bl.diagnostics.settled_result == 0);
    CHECK(reading.enabled && reading.level == 247u && !bl.post_enable_ovl_pending);
    check_released(&bl);

    /* Genuine persistent OVL across both 80ms and 20ms must still fail with EldenBlFault. */
    bl = (EldenBacklight){.platform = setup()};
    machine.allow_level_writes = true;
    machine.chip[0x0d] = 0x78;
    CHECK(!elden_24b156_backlight_set_level(&bl, 148u, &reading, wait_for_settle, &machine));
    CHECK(bl.post_enable_ovl_pending);
    machine.waits = 0;
    machine.chip_writes = 0;
    machine.chip[0x10] = 0x08;
    machine.clear_on_settle = false;
    reading = (EldenBacklightReading){.level = 99u, .enabled = true};
    CHECK(elden_24b156_backlight_set_level(&bl, 247u, &reading, wait_for_settle, &machine) == EldenBlFault);
    CHECK(machine.waits == 2u && machine.settle_ms == 20u);
    CHECK(machine.chip_writes == 0 && !bl.post_enable_ovl_pending && reading.level == 99u);
    check_released(&bl);

    /* LED short right after enable must fail immediately with 0 waits and 0 writes. */
    bl = (EldenBacklight){.platform = setup()};
    machine.allow_level_writes = true;
    machine.chip[0x0d] = 0x78;
    CHECK(!elden_24b156_backlight_set_level(&bl, 148u, &reading, wait_for_settle, &machine));
    machine.waits = 0;
    machine.chip_writes = 0;
    machine.chip[0x10] = 0x08;
    machine.chip[0x13] = 0x04;
    CHECK(elden_24b156_backlight_set_level(&bl, 247u, &reading, wait_clear_on_second, &machine) == EldenBlFault);
    CHECK(machine.waits == 0u && machine.chip_writes == 0);
    check_released(&bl);
}

int main(void){
    power_cycle();initially_disabled();chip_refusal();verify_failure();lost_readback();quarantined_lease();
    refusal();failure();shared_clock();lost_vote_readback();secondary_event();
    partial_chip_diagnostics();busy_diagnostics();primary_rx_irq();late_primary_rx_irq();
    release_late_rx_irq();release_rx_irq_guards();release_rx_irq_readback();
    settled_diagnostics();settled_operation();interrupted_diagnostics();
    set_level_and_pm_race();set_level_post_wake_cor_fault();set_level_post_enable_ovl_softstart();
    printf("Elden 24B156 backlight and GENI host model: %u checks passed\n",checks);
}
