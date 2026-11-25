/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Platform.h"
#include "EldenBacklightResources.h"
#define ROOT_ENABLE 2u
#define ROOT_OFF (1u << 31)
#define PRIMARY_ACTIVE (1u << 0)
#define PRIMARY_RX_IRQ (1u << 7) /* M_RX_IRQ */
#define SECONDARY_ACTIVE (1u << 12)
#define STATUS 0x40u
#define GSI_EVENT 0xe18u
#define TX_STATUS 0x800u
#define FIFO_COUNT 0x1ffffffu
#define SECONDARY_IRQ 0x640u
#define SECONDARY_RX_LAST (1u << 27)
static const uint32_t branches[]={0x232a0,0x2329c,0x23298,0x232b4,0x1e27c};
static const uint32_t saved[]={GENI_DMA_MODE,GENI_TX_PACK0,GENI_TX_PACK1,
    GENI_RX_PACK0,GENI_RX_PACK1,GENI_BYTE_GRAN,GENI_TX_WATERMARK,
    GENI_M_IRQ_EN,GENI_SE_IRQ_EN,GENI_TX_LEN,GENI_RX_LEN};
static uint32_t rd(EldenBlPlatform *p,enum EldenBlSpace s,uint32_t r){return p->io.read(p->io.context,s,r);}
static void wr(EldenBlPlatform *p,enum EldenBlSpace s,uint32_t r,uint32_t v){p->io.write(p->io.context,s,r,v);}
static void delay(EldenBlPlatform *p,unsigned us){p->io.delay_us(p->io.context,us);}
static int fail(EldenBlPlatform *p,int error,bool quarantine){
    p->error=error;p->failed=true;p->quarantined|=quarantine;return error;
}
typedef struct {
    uint32_t status, gsi, dma, tx, rx, primary, secondary;
} SeState;

static SeState se_state(EldenBlPlatform *p, bool irq)
{
    SeState state;
    state.status = rd(p, EldenBlSe, STATUS);
    state.gsi = rd(p, EldenBlSe, GSI_EVENT);
    state.dma = rd(p, EldenBlSe, GENI_DMA_MODE);
    state.tx = rd(p, EldenBlSe, TX_STATUS);
    state.rx = rd(p, EldenBlSe, GENI_RX_FIFO_STATUS);
    state.secondary = irq ? rd(p, EldenBlSe, SECONDARY_IRQ) : 0;
    state.primary = irq ? rd(p, EldenBlSe, GENI_M_IRQ_STATUS) : 0;
    return state;
}

static uint32_t test_word(uint32_t value, uint32_t mask, uint32_t reason)
{
    if (value == UINT32_MAX)
        return EldenBlBusyUnreadable;
    return (value & mask) ? reason : 0;
}

static uint32_t busy_reasons(const SeState *s)
{
    return test_word(s->status, PRIMARY_ACTIVE, EldenBlBusyPrimaryActive) |
        test_word(s->status, SECONDARY_ACTIVE, EldenBlBusySecondaryActive) |
        test_word(s->gsi, UINT32_MAX, EldenBlBusyGsi) |
        test_word(s->dma, UINT32_MAX, EldenBlBusyDma) |
        test_word(s->tx, FIFO_COUNT, EldenBlBusyTxFifo) |
        test_word(s->rx, FIFO_COUNT, EldenBlBusyRxFifo);
}

static uint32_t admission_reasons(const SeState *s, uint32_t extra_primary)
{
    return busy_reasons(s) |
        test_word(s->primary, ~(GENI_M_TX_WATERMARK | extra_primary), EldenBlBusyPrimaryIrq) |
        test_word(s->secondary, ~SECONDARY_RX_LAST, EldenBlBusySecondaryIrq);
}

static void record_busy(EldenBlPlatform *p, enum EldenBlBusyPoint point, uint32_t reasons)
{
    p->busy_point = point;
    p->busy_reasons = reasons;
}

static void record_exit(EldenBlPlatform *p, uint32_t status, uint32_t primary)
{
    p->exit_status = status;
    p->exit_primary = primary;
    p->exit_valid = true;
}
static bool hwen_high(uint32_t config, uint32_t io)
{
    return (config & ((15u << 2) | (1u << 9))) == (1u << 9) &&
           io != UINT32_MAX && (io & 2);
}
static int root_wait(EldenBlPlatform *p){
    for(unsigned n=0;n<1000;n++){
        uint32_t root=rd(p,EldenBlGcc,ELDEN_BL_GCC_RCG);
        if((root&(ROOT_ENABLE|ROOT_OFF))==ROOT_ENABLE)return 0;
        delay(p,1);
    }
    return fail(p,EldenBlTimedOut,true);
}
static int vote(EldenBlPlatform *p,bool restore){
    if(p->io.gcc_lock(p->io.context,true)){
        record_busy(p,EldenBlBusyAtVote,EldenBlBusyVoteLock);
        return fail(p,EldenBlBusy,restore);
    }
    uint32_t live=rd(p,EldenBlGcc,ELDEN_BL_GCC_VOTE),value;
    if(live==UINT32_MAX){
        int unlock=p->io.gcc_lock(p->io.context,false);
        return fail(p,EldenBlNotReady,restore||unlock);
    }
    if(restore){
        /* Bluetooth SE6 shares these core/AHB gates. Never clear an added
         * common vote while any sibling SE still has an AP vote. */
        uint32_t mask=p->added_votes;
        if(live&ELDEN_BL_GCC_SIBLINGS)mask&=~ELDEN_BL_GCC_COMMON;
        value=live&~mask;
    }else{
        p->vote=live;
        uint32_t mask=ELDEN_BL_GCC_COMMON|ELDEN_BL_GCC_SE_VOTE;
        p->added_votes=mask&~live;value=live|mask;
    }
    if(value!=live)wr(p,EldenBlGcc,ELDEN_BL_GCC_VOTE,value);
    bool good=rd(p,EldenBlGcc,ELDEN_BL_GCC_VOTE)==value;
    int unlock=p->io.gcc_lock(p->io.context,false);
    if(!good||unlock)return fail(p,EldenBlTransport,true);
    p->votes_changed=!restore&&p->added_votes!=0;return 0;
}
static uint32_t se_read(void *c,uint32_t r){return rd(c,EldenBlSe,r);}
static void se_write(void *c,uint32_t r,uint32_t v){
    /* This adapter polls. Keep the physical IRQ output masked; status bits
     * still feed the canonical state machine. No unhandled level interrupt. */
    wr(c,EldenBlSe,r,r==GENI_SE_IRQ_EN?0:v);
}

static int require_release_idle(EldenBlPlatform *p, const SeState *state)
{
    uint32_t reasons = busy_reasons(state);
    if (state->primary == UINT32_MAX)
        reasons |= EldenBlBusyUnreadable;
    if (geni_i2c_busy(&p->bus))
        reasons |= EldenBlBusySoftware;
    if (!reasons)
        return 0;
    record_busy(p, EldenBlBusyAtRelease, reasons);
    return fail(p, EldenBlTransport, true);
}

int elden_bl_platform_release(EldenBlPlatform *p){
    if(!p||!p->io.read||!p->io.write||!p->io.gcc_lock)return EldenBlBadArgument;
    if(p->quarantined)return p->error?p->error:EldenBlTransport;
    if(p->engine_changed){
        SeState state=se_state(p,true);
        record_exit(p,state.status,state.primary);
        if(require_release_idle(p,&state))return p->error;
        wr(p,EldenBlSe,GENI_SE_IRQ_EN,0);
        for(unsigned i=0;i<sizeof(saved)/sizeof(saved[0]);i++)
            if(saved[i]!=GENI_SE_IRQ_EN)wr(p,EldenBlSe,saved[i],p->engine[i]);
        for(unsigned i=0;i<sizeof(saved)/sizeof(saved[0]);i++)
            if(saved[i]!=GENI_SE_IRQ_EN&&rd(p,EldenBlSe,saved[i])!=p->engine[i])return fail(p,EldenBlTransport,true);

        /* Root-93: M_RX_IRQ can latch after the last command. Sample again
         * after restoring the engine fields while forwarding is still masked.
         * An event arriving after this check goes through the next lease's
         * admission checks. */
        state=se_state(p,true);
        record_exit(p,state.status,state.primary);
        if(require_release_idle(p,&state))return p->error;
        if(p->acquired&&!p->failed&&p->bus.done&&(state.primary&PRIMARY_RX_IRQ)&&
           !admission_reasons(&state,PRIMARY_RX_IRQ)){
            wr(p,EldenBlSe,GENI_M_IRQ_CLEAR,PRIMARY_RX_IRQ|GENI_M_RX_WATERMARK|GENI_M_RX_LAST);
            const uint32_t primary=rd(p,EldenBlSe,GENI_M_IRQ_STATUS);
            /* Root-96 & Root-303 hardware proof: on SM8750 QUP2 SE2, M_RX_IRQ (0x80)
             * stays latched after an idle FIFO read even after M_IRQ_CLEAR while the
             * engine is hardware-idle with empty FIFOs. Only fail on unreadable or
             * foreign primary bits. */
            if(primary==UINT32_MAX||(primary&~(PRIMARY_RX_IRQ|GENI_M_TX_WATERMARK))){
                record_exit(p,state.status,primary);
                record_busy(p,EldenBlBusyAtRelease,
                            primary==UINT32_MAX?EldenBlBusyUnreadable:EldenBlBusyPrimaryIrq);
                return fail(p,EldenBlTransport,true);
            }
        }

        wr(p,EldenBlSe,GENI_SE_IRQ_EN,p->engine[8]);
        if(rd(p,EldenBlSe,GENI_SE_IRQ_EN)!=p->engine[8])return fail(p,EldenBlTransport,true);
        p->engine_changed=false;
    }
    if(p->votes_changed&&vote(p,true))return p->error;
    if(p->root_changed){
        uint32_t live=rd(p,EldenBlGcc,ELDEN_BL_GCC_RCG);
        if(live==UINT32_MAX)return fail(p,EldenBlTransport,true);
        wr(p,EldenBlGcc,ELDEN_BL_GCC_RCG,(live&~ROOT_ENABLE)|(p->rcg&ROOT_ENABLE));
        uint32_t restored=rd(p,EldenBlGcc,ELDEN_BL_GCC_RCG);
        if(restored==UINT32_MAX||(restored&ROOT_ENABLE)!=(p->rcg&ROOT_ENABLE))return fail(p,EldenBlTransport,true);
        p->root_changed=false;
    }
    p->acquired=false;return 0;
}
static int abandon(EldenBlPlatform *p,int error){
    fail(p,error,false);int released=elden_bl_platform_release(p);
    return released?released:error;
}
int elden_bl_platform_acquire(EldenBlPlatform *p){
    if(!p||!p->io.read||!p->io.write||!p->io.now_us||!p->io.delay_us||!p->io.gcc_lock||
       p->acquired||p->failed||p->quarantined||p->root_changed||p->votes_changed)return EldenBlBadArgument;
    p->stage=1;
    p->rcg=rd(p,EldenBlGcc,ELDEN_BL_GCC_RCG);p->rcg_cfg=rd(p,EldenBlGcc,ELDEN_BL_GCC_RCG+4);
    if(p->rcg==UINT32_MAX||p->rcg_cfg==UINT32_MAX||(p->rcg&1)){
        uint32_t reasons=test_word(p->rcg,1,EldenBlBusyRootUpdate);
        if(p->rcg_cfg==UINT32_MAX)reasons|=EldenBlBusyUnreadable;
        record_busy(p,EldenBlBusyAtRoot,reasons);
        return fail(p,EldenBlBusy,false);
    }
    /* Preserve the boot loader's exact source/divider and SCL timings. */
    p->root_changed=!(p->rcg&ROOT_ENABLE);
    if(p->root_changed)wr(p,EldenBlGcc,ELDEN_BL_GCC_RCG,p->rcg|ROOT_ENABLE);
    if(root_wait(p))return p->error;
    if(vote(p,false))return p->quarantined?p->error:abandon(p,p->error);
    for(unsigned i=0;i<sizeof(branches)/sizeof(branches[0]);i++){
        bool good=false;
        for(unsigned n=0;n<1000;n++){
            uint32_t v=rd(p,EldenBlGcc,branches[i]);
            /* AHB hardware clock gating can report HALT while idle. */
            if(v!=0xffffffffu&&(!(v&ROOT_OFF)||(v&2))){good=true;break;}
            delay(p,1);
        }
        if(!good)return abandon(p,EldenBlNotReady);
    }
    p->stage=2;
    for(unsigned i=0;i<2;i++){
        p->pins[i]=rd(p,EldenBlPins,i*ELDEN_BL_GPIO_STRIDE);
        if(((p->pins[i]>>2)&15)!=ELDEN_BL_PIN_FUNCTION||(p->pins[i]&(1u<<9)))return abandon(p,EldenBlNotReady);
    }
    p->pins[2]=rd(p,EldenBlEnable,0);p->hwen=rd(p,EldenBlEnable,4);
    if(!hwen_high(p->pins[2],p->hwen))return abandon(p,EldenBlNotReady);
    p->stage=3;
    p->entry_interface=rd(p,EldenBlSe,GENI_IF_DISABLE);p->entry_revision=rd(p,EldenBlSe,GENI_FW_REVISION);
    p->entry_clock=rd(p,EldenBlSe,GENI_CLK_CFG);p->entry_scl=rd(p,EldenBlSe,GENI_SCL_COUNTERS);
    SeState state=se_state(p,true);
    p->entry_status=state.status;p->entry_gsi=state.gsi;p->entry_dma=state.dma;
    p->entry_tx=state.tx;p->entry_rx=state.rx;p->entry_secondary=state.secondary;
    p->entry_primary=state.primary;p->entry_valid=true;p->last_status=state.primary;
    /* S_RX_FIFO_LAST and SM8750's sticky idle M_RX_IRQ (0x80, observed on
     * Root-95/96/303) can remain latched after an idle FIFO read. The hardware
     * active bits, empty FIFOs and disabled DMA/GSI establish idleness. */
    uint32_t reasons=admission_reasons(&state,PRIMARY_RX_IRQ);
    if(reasons){
        record_busy(p,EldenBlBusyAtEntry,reasons);
        return abandon(p,EldenBlBusy);
    }
    if(((p->entry_revision>>8)&255)!=GENI_PROTO_I2C||
       (p->entry_interface&1)||!(p->entry_clock&1)||p->entry_clock==UINT32_MAX||
       !p->entry_scl||p->entry_scl==UINT32_MAX)return abandon(p,EldenBlNotReady);
    for(unsigned i=0;i<sizeof(saved)/sizeof(saved[0]);i++)p->engine[i]=rd(p,EldenBlSe,saved[i]);
    p->stage=4;p->engine_changed=true;wr(p,EldenBlSe,GENI_SE_IRQ_EN,0);
    GeniIo io={se_read,se_write,p};
    if(geni_i2c_prepare(&p->bus,&io,ELDEN_BL_ADDRESS,&p->config))return abandon(p,EldenBlNotReady);
    if(rd(p,EldenBlSe,GENI_SE_IRQ_EN)||rd(p,EldenBlSe,GENI_M_IRQ_EN)!=GENI_M_IRQ_WANTED||
       rd(p,EldenBlSe,GENI_BYTE_GRAN)||rd(p,EldenBlSe,GENI_TX_WATERMARK)||
       rd(p,EldenBlSe,GENI_TX_PACK0)!=0x7f8fe||rd(p,EldenBlSe,GENI_TX_PACK1)!=0xffefe||
       rd(p,EldenBlSe,GENI_RX_PACK0)!=0x7f8fe||rd(p,EldenBlSe,GENI_RX_PACK1)!=0xffefe)
        return fail(p,EldenBlTransport,true);
    p->stage=5;p->acquired=true;return 0;
}
static int transfer(EldenBlPlatform *p,uint8_t reg,uint8_t *value,bool writing){
    if(!p||!value||!p->acquired||p->failed||p->quarantined)return EldenBlBadArgument;
    if(writing ? (reg!=0x04&&reg!=0x05&&reg!=0x0d) :
        (reg!=0&&reg!=4&&reg!=5&&reg!=7&&reg!=0x0d&&reg!=0x10&&reg!=0x11&&reg!=0x12&&reg!=0x13))return EldenBlBadArgument;
    uint32_t hwen_config=rd(p,EldenBlEnable,0),hwen_io=rd(p,EldenBlEnable,4);
    if(!hwen_high(hwen_config,hwen_io))return fail(p,EldenBlNotReady,false);
    SeState state=se_state(p,true);
    /* Root-91/95/96/303: M_RX_IRQ (0x80) stays latched across idle reads on
     * SM8750 QUP2 SE2. Leave acknowledgment to the in-flight poll after every
     * other admission check passes. */
    uint32_t extra_primary=PRIMARY_RX_IRQ;
    uint32_t reasons=admission_reasons(&state,extra_primary);
    if(geni_i2c_busy(&p->bus))reasons|=EldenBlBusySoftware;
    if(reasons){
        record_busy(p,EldenBlBusyBeforeTransfer,reasons);
        record_exit(p,state.status,state.primary);
        return fail(p,EldenBlBusy,true);
    }
    int rc=writing?geni_i2c_start_write(&p->bus,reg,*value):geni_i2c_start_read(&p->bus,reg);
    if(rc){
        record_busy(p,EldenBlBusyBeforeTransfer,EldenBlBusySoftware);
        record_exit(p,state.status,state.primary);
        return fail(p,EldenBlBusy,true);
    }
    uint64_t start=p->io.now_us(p->io.context);unsigned last_phase=p->bus.phase;
    for(unsigned n=0;n<6000;n++){
        rc=geni_i2c_poll(&p->bus);
        if(rc==GeniUncertainIrq){
            uint32_t primary=p->bus.error_status;
            p->last_status=primary;
            record_busy(p,EldenBlBusyDuringPoll,
                        primary==UINT32_MAX?EldenBlBusyUnreadable:EldenBlBusyPrimaryIrq);
            record_exit(p,rd(p,EldenBlSe,STATUS),primary);
            return fail(p,EldenBlTransport,true);
        }
        uint64_t now=p->io.now_us(p->io.context);
        if(rc!=GeniPending)break;
        if(last_phase!=p->bus.phase){start=now;last_phase=p->bus.phase;}
        if(now-start>=10000){rc=geni_i2c_timeout(&p->bus);start=now;last_phase=p->bus.phase;}
        if(rc!=GeniPending)break;
        delay(p,10);
    }
    p->last_status=p->bus.error_status;
    /* Software Idle after an unacknowledged abort is not hardware Idle. */
    for(unsigned n=0;n<1000;n++){
        state=se_state(p,false);
        reasons=busy_reasons(&state);
        if(!reasons)break;
        delay(p,1);
    }
    if(geni_i2c_busy(&p->bus))reasons|=EldenBlBusySoftware;
    if(reasons){
        record_busy(p,EldenBlBusyAfterTransfer,reasons);
        record_exit(p,state.status,rd(p,EldenBlSe,GENI_M_IRQ_STATUS));
    }
    if(rc!=GeniDone||reasons)
        return fail(p,rc==GeniPending||p->bus.error==GeniErrTimeout?EldenBlTimedOut:EldenBlTransport,reasons!=0);
    ++p->transfers;if(!writing)*value=p->bus.data;return 0;
}
int elden_bl_platform_read(void *p,uint8_t reg,uint8_t *value){return transfer(p,reg,value,false);}
int elden_bl_platform_write(void *p,uint8_t reg,uint8_t value){return transfer(p,reg,&value,true);}
