/* SPDX-License-Identifier: MIT */
#include "A830Dcvs.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#if defined(KERNEL)
#include <pexpert/pexpert.h>
#endif

extern "C" {
/* PaganiInput's touch frame counter. A weak zero definition here keeps the archive linkable without the input driver
 * (the statically linked kernel refuses undefined weak references); PaganiInput's own weak definition coalesces with it
 * into one word. */
__attribute__((weak)) volatile uint32_t pagani_input_touch_events;
/* The display's power as PaganiPanel publishes it from the display's power callback (bit 0: off; the count of changes above
 * it), read by the screen rule of A830PowerState (pagani-screenoff bit 1) only. Weak and zero (on) without the panel driver. */
__attribute__((weak)) volatile uint32_t pagani_screen_state;
void elden_a830_pwr_report(void);
}

namespace {
constexpr uint64_t NsPerMs=1000000,NsPerS=1000000000;
A830Dcvs *gDcvs;
bool gThermalLoop=false;
uint8_t gMinBus=1;
/* Consecutive high-priority commit tracker for proactive boost before a frame crosses 5.2 ms. */
constexpr uint64_t kConsecCommitMinNs=1000000ull;   /* 1 ms debounce between pre/post submit hooks */
constexpr uint64_t kConsecCommitMaxNs=16000000ull;  /* 16 ms window for consecutive commits */
constexpr uint32_t kConsecBoostHoldMs=200u;
constexpr uint8_t kWakeMinBus=5u;
volatile uint64_t gConsecLastNs=0;
volatile uint64_t gProactiveUntilNs=0;
volatile uint32_t gConsecStreak=0;
#if defined(KERNEL)
uint64_t gNextPwrLogNs=0;
uint32_t gLastPwrEntries=0,gLastPwrWakes=0;
bool gLastPwrScreenOff=false,gPwrLoggedOnce=false;
#endif

constexpr uint32_t gmuReg(uint32_t dword) {return A830_GMU_REG_BYTE(dword);}
/* 19.2 MHz XO ticks to ns: 1e9 / 19.2e6 = 625 / 12. */
constexpr uint64_t ticksToNs(uint64_t ticks) {return ticks*625/12;}
static_assert(ticksToNs(A830_XO_HZ)==NsPerS,"XO tick length");

uint64_t ms(uint32_t value) {return uint64_t(value)*NsPerMs;}
uint8_t max8(uint8_t a,uint8_t b) {return a>b?a:b;}
uint8_t min8(uint8_t a,uint8_t b) {return a<b?a:b;}

void threadBody(void *argument) {static_cast<A830Dcvs *>(argument)->run();}
}

/* ---- set-up ------------------------------------------------------------------------------------------------------ */

IOReturn A830Dcvs::init(const A830DcvsConfig &config,const A830DcvsTable &table,const A830PowerIo &io,const A830PowerEnv &env,
                        const A830DcvsOps &ops,A830PowerState *power,A830Recovery *recovery,const Sm8750TsensIo *tsens)
{
    if(!power || !io.read32 || !env.nowNs || !env.wake || !env.lock || !env.unlock || !ops.perfVote)return kIOReturnBadArgument;
    if(!table.levels || !table.count || table.count>Adreno830LevelMax || !table.ddrKbps || !table.ddrLevels)
        return kIOReturnBadArgument;
    for(unsigned i=0;i<table.count;++i) {
        const Adreno830Level &level=table.levels[i];
        if(!level.khz || (i && level.khz<table.levels[i-1].khz) || level.bus>=table.ddrLevels ||
           level.bus_max>=table.ddrLevels || level.bus>level.bus_max)
            return kIOReturnBadArgument;
    }
    if(!config.windowMs || !config.targetBusyPermille || config.initialLevel<1 || config.initialLevel>table.count ||
       config.initialBus>=table.ddrLevels || config.underrunFloorLevel>=table.ddrLevels)
        return kIOReturnBadArgument;
    config_=config;table_=table;io_=io;env_=env;ops_=ops;power_=power;recovery_=recovery;tsens_=tsens;
    stats_={};
    annibale_=adreno830_annibale();hot_=false;stopped_=false;
    gThermalLoop=!annibale_;
    gMinBus=1;
    light120Enabled_=true;
    __atomic_store_n(&light120State_.streak,uint8_t(0u),__ATOMIC_RELAXED);
    light120State_.allowed=false;
    __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&light120RenderEmaUs_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120HiGapUs_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120Backlog_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120SampleNs_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&light120EligibleWin_,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&light120Exits_,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&light120RejBusy_,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&light120RejStale_,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&light120RejInter_,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&light120RejBacklog_,0u,__ATOMIC_RELAXED);
#if defined(KERNEL)
    /* gputherm=1 selects the closed-loop stepped thermalLoop (95 C target, 1-OPP step-down to 525 MHz, 105/100 C emergency -> 389 MHz)
     * while keeping annibale's proven GMU/HFI/SMMU vote encoding. Otherwise annibale's hold defaults to 90/80 C (overridable via gpuhot=60..100). */
    {
        unsigned loopMode=0, xFlags=0, l120=1;
        if(PE_parse_boot_argn("a830x",&xFlags,sizeof(xFlags)) && (xFlags&512u))gThermalLoop=true;
        if(PE_parse_boot_argn("gputherm",&loopMode,sizeof(loopMode)))gThermalLoop=(loopMode==1);
        if(PE_parse_boot_argn("light120",&l120,sizeof(l120)))light120Enabled_=(l120!=0u);
        unsigned hot=90;
        if(PE_parse_boot_argn("gpuhot",&hot,sizeof(hot)) && hot>=60 && hot<=100) {
            config_.annibaleHotDeci=int32_t(hot)*10;config_.annibaleCoolDeci=int32_t(hot)*10-100;
        } else {
            config_.annibaleHotDeci=900;config_.annibaleCoolDeci=800;
        }
        if(config_.governor) {
            config_.windowMs=8u;
            config_.teWindowVsyncs=1u;
            config_.touchBoostKhz=1050000u;
            config_.touchHoldMs=260u;
            /* Non-touch wake boost: 734 MHz (ddr_bus >= 5) for 150 ms with 200 ms idle hold so
             * interactive transitions and frame bursts never drop to 160 MHz mid-animation. */
            config_.wakeBoostKhz=734000u;
            config_.wakeBoostMs=150u;
            config_.sustainKhz=1050000u;
            config_.sustainWindows=1u;
            config_.targetBusyPermille=550u;
            config_.upBusyPermille=720u;
            config_.downMarginPermille=850u;
            config_.downWindows=10u;
            config_.downWindowsAfterUp=14u;
            config_.idleMs=200u;
            config_.lateBusyPermille=400u;
            config_.lateHoldMs=250u;
            if(config_.hostFloorKbps) {
                for(uint8_t b=1;b<table_.ddrLevels;++b) {
                    gMinBus=b;
                    if(table_.ddrKbps[b]>=config_.hostFloorKbps)break;
                }
            }
        }
        printf("ELDEN-A830-THERMAL: annibale=%d tloop=%d min-bus=%u hot-deci=%d cool-deci=%d hold-khz=%u target-deci=%d floor-khz=%u emerg-khz=%u touch-khz=%u hold-ms=%u sustain-khz=%u target-busy=%u win-ms=%u\n",
               annibale_?1:0,gThermalLoop?1:0,unsigned(gMinBus),config_.annibaleHotDeci,config_.annibaleCoolDeci,config_.annibaleHotKhz,
               config_.thermalTargetDeci,config_.thermalFloorKhz,config_.thermalEmergencyKhz,
               config_.touchBoostKhz,config_.touchHoldMs,config_.sustainKhz,unsigned(config_.targetBusyPermille),config_.windowMs);
    }
#endif
    stats_.annibale=annibale_;
    Sm8750ThermalInit(&thermal_);
    level_=config.initialLevel;bus_=config.initialBus;
    floor_=levelAtLeast(config.minMhz*1000u);
    sustainLevel_=config_.sustainKhz?levelAtMost(config_.sustainKhz):table.count;
    setAcd(config.acd);
    /* Until a sensor reads valid the zone is Unknown: start under its cap; the first reading decides (design: the top at once
     * when it is at least 5 C below the target). The annibale rule starts cool, as the K90 port does; the first window's
     * reading decides (no usable reading: 160 MHz at once). */
    thermalFloor_=levelAtLeast(config.thermalFloorKhz);
    emergencyLevel_=levelAtMost(config.thermalEmergencyKhz);
    unreadableLevel_=levelAtMost(Sm8750ThermalUnreadableCapKhz);
    thermalCeiling_=gThermalLoop?unreadableLevel_:table_.count;
    filtered16_=trendRef16_=0;filterValid_=emergency_=false;trend_=0;trendAt_=coolSince_=recoverAt_=0;
    __atomic_store_n(&published_,0u,__ATOMIC_RELEASE);
    policy_=level_;
    haveSample_=false;down_=saturated_=0;raisedLast_=false;idle_=false;
    wakeUntil_=touchUntil_=touchStart_=lastTouchNs_=lateUntil_=heavyUntil_=retryAt_=0;lateLevel_=0;
    __atomic_store_n(&lastBusyPermille_,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&heavyFlag_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&touchActiveNs_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&touchUntilAtomic_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&touchProtectUntil_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&touchActiveSeen_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&touchBurstEvents_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&orientUntilNs_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gestureUntilNs_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gestureKhz_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gestureBoosts_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&lastTouchWakeNs_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gConsecLastNs,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gProactiveUntilNs,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gConsecStreak,0u,__ATOMIC_RELEASE);
    submits_=seenSubmits_=vsyncs_=windowVsyncs_=late_=seenLate_=underrunTotal_=seenUnderruns_=0;
    lastSubmitNs_=lastVsyncNs_=lastWindow_=0;touchPrimed_=false;touchHook_=touchHookSeen_=0;
    seenSeqno_=power->submittedSeqno();hookedSubmits_=0;
    nextStatus_=nextWatchdog_=0;residencyStart_=statusStart_=lastAccount_=0;statusBusyNs_=statusNs_=0;
    for(auto &ns:residencyNs_)ns=0;
    underrunStreak_=0;underrunAt_=0;busMax_=floorRaised_=false;
    power_->setTarget(level_,bus_);
    updateWakeTargets();
    initialized_=true;started_=false;
    return kIOReturnSuccess;
}

void A830Dcvs::setAcd(bool running)
{
    config_.acd=running;
    /* 4.16: 734 MHz while ACD is off, whatever pagani-gpu-dcvs-max says; with ACD on the knob, or the table top. */
    uint32_t maxKhz=config_.maxGiven || !running?config_.maxMhz*1000u:table_.levels[table_.count-1].khz;
    if(config_.maxLevel) {
        /* pagani-gpu-maxlevel=n: GMU level n (beyond the table: its top) replaces the default maximum and the annibale
         * 342 MHz; an explicit pagani-gpu-dcvs-max still lowers it, the ACD-off ceiling below still applies. */
        const uint32_t levelKhz=table_.levels[min8(config_.maxLevel,table_.count)-1].khz;
        maxKhz=config_.maxGiven && config_.maxMhz*1000u<levelKhz?config_.maxMhz*1000u:levelKhz;
    }
    if(!running && maxKhz>config_.acdOffMaxKhz)maxKhz=config_.acdOffMaxKhz;
    /* annibale: 342 MHz in the first round; only an explicit pagani-gpu-dcvs-max or pagani-gpu-maxlevel lifts it (section 14
     * row 38). */
    if(annibale_ && !config_.maxGiven && !config_.maxLevel && maxKhz>config_.annibaleMaxKhz)maxKhz=config_.annibaleMaxKhz;
    knobCeiling_=levelAtMost(maxKhz);
    if(floor_>knobCeiling_)floor_=knobCeiling_;
}

IOReturn A830Dcvs::start()
{
    if(!initialized_)return kIOReturnNotReady;
    if(started_)return kIOReturnBusy;
    const uint64_t now=env_.nowNs(env_.context);
    lastWindow_=lastAccount_=residencyStart_=statusStart_=now;
    nextStatus_=now+ms(config_.statusMs);
    nextWatchdog_=now+(recovery_?ms(recovery_->config().watchdogPeriodMs):0);
    /* pagani-gpu-dcvs=0: one vote of pagani-gpu-perf now (S10, M7); the thread keeps it under the ceilings. */
    if(!config_.governor)vote(now,fixedLevel(),busOf(fixedLevel()),0);
    __atomic_store_n(&gDcvs,this,__ATOMIC_RELEASE);
    started_=true;
    if(!env_.startThread)return kIOReturnSuccess;   /* host tests drive serviceTick() themselves */
    const IOReturn result=env_.startThread(env_.context,threadBody,this);
    if(result!=kIOReturnSuccess)started_=false;
    return result;
}

void A830Dcvs::run()
{
    for(;;) {
        const uint64_t now=env_.nowNs(env_.context);
        env_.wait(env_.context,serviceTick(now));
    }
}

/* ---- level arithmetic ---------------------------------------------------------------------------------------------- */

uint8_t A830Dcvs::levelAtLeast(uint32_t khz) const
{
    for(uint8_t level=1;level<=table_.count;++level)
        if(table_.levels[level-1].khz>=khz)return level;
    return table_.count;
}

uint8_t A830Dcvs::levelAtMost(uint32_t khz) const
{
    uint8_t found=1;
    for(uint8_t level=1;level<=table_.count;++level)
        if(table_.levels[level-1].khz<=khz)found=level;
    return found;
}

uint8_t A830Dcvs::busOf(uint8_t level) const
{
    if(level<1 || level>table_.count)return 0;
    const Adreno830Level &entry=table_.levels[level-1];
    uint8_t b=busMax_?entry.bus_max:entry.bus;
    if(config_.governor && b<gMinBus && gMinBus<table_.ddrLevels)b=gMinBus;
    return b;
}

uint8_t A830Dcvs::ceiling() const
{
    const uint8_t ceiling=min8(knobCeiling_,thermalCeiling_);
    return ceiling?ceiling:1;
}

uint8_t A830Dcvs::fixedLevel() const
{
    uint8_t level=config_.fixedLevel;
    if(level<1)level=1;
    if(level>table_.count)level=table_.count;
    return min8(level,ceiling());
}

uint32_t A830Dcvs::abQuantize(uint32_t abKbps,uint32_t topKbps)
{
    /* KGSL adreno_gmu_bus_ab_quantize: AB in 1/65536 of the DDR maximum (top level x 4 channels), at least 1 when
     * non-zero, at most 0xFFFE; [15:8] = 1 marks it valid. The caller ORs the IB bus level into [7:0]. */
    if(!topKbps)return A830_HFI_BW_NO_AB;
    const uint64_t maximum=uint64_t(topKbps)*A830_DDR_CHANNELS;
    uint64_t vote=uint64_t(abKbps)*65536u/maximum;
    if(vote>0xfffe)vote=0xfffe;
    if(abKbps && !vote)vote=1;
    return uint32_t(vote)<<16|1u<<8;
}

void A830Dcvs::updateWakeTargets()
{
    const uint8_t top=ceiling();
    const uint8_t submit=min8(max8(levelAtLeast(config_.wakeBoostKhz),floor_),top);
    const uint8_t touch=min8(max8(levelAtLeast(config_.touchBoostKhz),floor_),top);
    uint8_t submitBus=busOf(submit);
    if(config_.governor && config_.wakeBoostKhz>=734000u && table_.ddrLevels>kWakeMinBus && submitBus<kWakeMinBus)
        submitBus=kWakeMinBus;
    power_->setWakeTargets(submit,submitBus,touch,busOf(touch));
}

/* ---- hooks -------------------------------------------------------------------------------------------------------- */

void A830Dcvs::noteSubmit()
{
    __atomic_fetch_add(&submits_,1u,__ATOMIC_RELAXED);
    __atomic_store_n(&lastSubmitNs_,env_.nowNs(env_.context),__ATOMIC_RELEASE);
    /* First work after idle: let the thread apply the wake boost now instead of at the next window. */
    if(__atomic_load_n(&idle_,__ATOMIC_ACQUIRE))env_.wake(env_.context);
}

void A830Dcvs::noteHeavySubmit()
{
    if(!initialized_ || !config_.governor || !env_.wake)return;
    __atomic_store_n(&heavyFlag_,1u,__ATOMIC_RELEASE);
    bool proactive=false;
    if(env_.nowNs) {
        const uint64_t now=env_.nowNs(env_.context);
        const uint64_t prev=__atomic_load_n(&gConsecLastNs,__ATOMIC_ACQUIRE);
        if(!prev || now<prev || (now-prev)>kConsecCommitMaxNs) {
            __atomic_store_n(&gConsecStreak,1u,__ATOMIC_RELEASE);
            __atomic_store_n(&gConsecLastNs,now,__ATOMIC_RELEASE);
        } else if((now-prev)>=kConsecCommitMinNs) {
            const uint32_t streak=__atomic_add_fetch(&gConsecStreak,1u,__ATOMIC_ACQ_REL);
            __atomic_store_n(&gConsecLastNs,now,__ATOMIC_RELEASE);
            if(streak>=2u) {
                const uint64_t until=now+ms(kConsecBoostHoldMs);
                uint64_t curUntil=__atomic_load_n(&gProactiveUntilNs,__ATOMIC_ACQUIRE);
                while(until>curUntil &&
                      !__atomic_compare_exchange_n(&gProactiveUntilNs,&curUntil,until,true,
                                                   __ATOMIC_RELEASE,__ATOMIC_RELAXED)){}
                proactive=true;
            }
        }
    }
    const uint32_t floorKhz=thermalPressure()?734000u:1050000u;
    if(level_<levelAtLeast(floorKhz) || (proactive && table_.ddrLevels>kWakeMinBus && bus_<kWakeMinBus))
        env_.wake(env_.context);
}

void A830Dcvs::noteTouchWake()
{
    __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    __atomic_fetch_add(&touchHook_,1u,__ATOMIC_RELAXED);
    if(env_.nowNs)__atomic_store_n(&touchActiveNs_,env_.nowNs(env_.context),__ATOMIC_RELEASE);
    if(!initialized_ || !config_.governor || !env_.wake)return;
    /* Rate-limit DCVS thread wakeups during 120 Hz continuous drag to <=20 Hz (50 ms)
     * ONLY when GPU is already active and at/above touch boost OPP; slumbering or low-OPP
     * transitions wake immediately to eliminate Frame-1 160 MHz cliffs and slumber stalls. */
    if(power_->phase()==A830PowerActive && env_.nowNs) {
        const uint8_t needLevel=min8(levelAtLeast(config_.touchBoostKhz),ceiling());
        const uint64_t now=env_.nowNs(env_.context);
        if(level_>=needLevel) {
            const uint64_t prev=__atomic_load_n(&lastTouchWakeNs_,__ATOMIC_RELAXED);
            if(prev && now>=prev && (now-prev)<ms(50))return;
        }
        __atomic_store_n(&lastTouchWakeNs_,now,__ATOMIC_RELEASE);
    }
    env_.wake(env_.context);
}

void A830Dcvs::noteGestureBoost(uint32_t kind,uint32_t holdMs)
{
    if(!initialized_ || !env_.nowNs)return;
    if(power_ && power_->config().screenSlumber!=A830SlumberOff && power_->screenOff())return;
    __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    const uint64_t now=env_.nowNs(env_.context);
    uint32_t defaultHold=config_.touchHoldMs?config_.touchHoldMs:260u;
    uint32_t targetKhz=config_.touchBoostKhz?config_.touchBoostKhz:525000u;
    uint32_t minProtMs=300u;
    const bool warmGpu=filterValid_ && filtered16_>=550*16; /* >= 55.0 C GPU: avoid 1050 MHz thermal spikes */
    switch(kind) {
    case A830GestureDrag:
        defaultHold=280u;
        targetKhz=targetKhz>734000u?targetKhz:734000u;
        minProtMs=350u;
        break;
    case A830GestureEdge:
        defaultHold=400u;
        {
            const uint32_t edgeKhz=warmGpu?832000u:1050000u;
            targetKhz=targetKhz>edgeKhz?targetKhz:edgeKhz;
        }
        minProtMs=450u;
        break;
    case A830GestureFling:
        defaultHold=350u;
        targetKhz=targetKhz>734000u?targetKhz:734000u;
        minProtMs=400u;
        break;
    default: /* A830GestureTap */
        break;
    }
    uint32_t effHold=holdMs?holdMs:defaultHold;
    if(effHold<50u)effHold=50u;
    if(effHold>1500u)effHold=1500u;
    const uint64_t until=now+ms(effHold);
    const uint64_t prevUntil=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE);
    const uint32_t prevKhz=__atomic_load_n(&gestureKhz_,__ATOMIC_ACQUIRE);
    const uint32_t nextKhz=(!prevUntil || now>=prevUntil || targetKhz>prevKhz)?targetKhz:prevKhz;
    __atomic_store_n(&gestureKhz_,nextKhz,__ATOMIC_RELEASE);
    uint64_t curUntil=prevUntil;
    while(until>curUntil &&
          !__atomic_compare_exchange_n(&gestureUntilNs_,&curUntil,until,true,
                                       __ATOMIC_RELEASE,__ATOMIC_RELAXED)){}
    __atomic_fetch_add(&gestureBoosts_,1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&touchHook_,1u,__ATOMIC_RELAXED);
    __atomic_store_n(&touchActiveNs_,now,__ATOMIC_RELEASE);
    if(kind!=A830GestureTap) {
        const uint32_t burst=__atomic_load_n(&touchBurstEvents_,__ATOMIC_RELAXED);
        if(burst<8u)__atomic_store_n(&touchBurstEvents_,8u,__ATOMIC_RELAXED);
    }
    const uint64_t protUntil=now+ms(minProtMs);
    uint64_t curProt=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
    while(protUntil>curProt &&
          !__atomic_compare_exchange_n(&touchProtectUntil_,&curProt,protUntil,true,
                                       __ATOMIC_RELEASE,__ATOMIC_RELAXED)){}
    if(!config_.governor || !env_.wake)return;
    const uint32_t effKhz=(thermalPressure() && nextKhz>734000u)?734000u:nextKhz;
    const uint8_t needLevel=min8(levelAtLeast(effKhz),ceiling());
    const bool needImmediate=!power_ || power_->phase()!=A830PowerActive ||
                             level_<needLevel || (table_.ddrLevels>kWakeMinBus && bus_<kWakeMinBus);
    if(!needImmediate) {
        const uint64_t prevWake=__atomic_load_n(&lastTouchWakeNs_,__ATOMIC_RELAXED);
        if(prevWake && now>=prevWake && (now-prevWake)<ms(50))return;
    }
    __atomic_store_n(&lastTouchWakeNs_,now,__ATOMIC_RELEASE);
    env_.wake(env_.context);
}

void A830Dcvs::noteVsync()
{
    __atomic_store_n(&lastVsyncNs_,env_.nowNs(env_.context),__ATOMIC_RELEASE);
    const uint32_t count=__atomic_add_fetch(&vsyncs_,1u,__ATOMIC_ACQ_REL);
    /* A window every teWindowVsyncs TEs (1 TE = 8.33 ms in kernel governor, 2 TEs default), while the GPU is up. */
    const bool wakeDue=(config_.teWindowVsyncs<=1u) || !(count&1u);
    if(wakeDue && power_->phase()==A830PowerActive) {
        /* Round 31: avoid waking DCVS at 120 Hz on completely static idle screen when already at floor. */
        if(!(__atomic_load_n(&idle_,__ATOMIC_ACQUIRE) && !power_->inFlight() && level_<=floor_))
            env_.wake(env_.context);
    }
    /* Refresh ticks again while the GPU sleeps through a dark display (the display ticks only while it is on): the thread looks
     * at the screen at once and wakes the GPU before the first frame (A830PowerState screen rule). */
    else if(power_->screenSlept() && power_->phase()==A830PowerSlumber)env_.wake(env_.context);
}

void A830Dcvs::noteLateFrame(uint32_t lateUs)
{
    __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    __atomic_fetch_add(&late_,1u,__ATOMIC_RELAXED);
    uint32_t prev=__atomic_load_n(&lateMaxUs_,__ATOMIC_RELAXED);
    while(lateUs>prev && !__atomic_compare_exchange_n(&lateMaxUs_,&prev,lateUs,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)){}
    if(lateUs>=5200u && initialized_ && config_.governor && env_.wake)env_.wake(env_.context);
}

void A830Dcvs::noteUnderruns(uint32_t total) {__atomic_store_n(&underrunTotal_,total,__ATOMIC_RELAXED);}

void A830Dcvs::park()
{
    if(!__atomic_exchange_n(&parked_,1u,__ATOMIC_ACQ_REL))env_.wake(env_.context);
}

/* ---- service thread ------------------------------------------------------------------------------------------------ */

uint64_t A830Dcvs::serviceTick(uint64_t now)
{
    if(!initialized_)return now+ms(1000);
    /* 1. A pending recovery first: nothing else may touch the GPU meanwhile. */
    if(recovery_ && recovery_->pending()) {
        recovery_->runPending();
        haveSample_=false;   /* the GMU busy counter restarted with the GMU */
        now=env_.nowNs(env_.context);
    }
    if(recovery_ && recovery_->lost()) {
        publishThermal(false);
        if(now>=nextStatus_)nextStatus_=now+ms(config_.statusMs);
        return nextStatus_;
    }
    /* A reset is coming (park()): the knob ceiling and the floor go to the lowest level for the rest of the boot. */
    if(__atomic_load_n(&parked_,__ATOMIC_ACQUIRE) && (knobCeiling_!=1 || floor_!=1)) {
        knobCeiling_=1;floor_=1;
        updateWakeTargets();
    }
    /* 2. The display's power (the screen rule, pagani-screenoff bit 1), then touches: boost, and the slumber pre-wake. */
    if(power_->config().screenSlumber!=A830SlumberOff) {
        const bool off=(__atomic_load_n(&pagani_screen_state,__ATOMIC_ACQUIRE)&1u)!=0;
        /* The display back: its first frames get the touch boost (a GPU woken for them starts at that level and keeps it). */
        if(!off && power_->screenOff())touchUntil_=now+ms(config_.touchHoldMs);
        power_->setScreenOff(off,now);
    }
    sampleTouch(now);
    /* 3. Slumber, pre-wake, IFPC switch. */
    uint64_t next=power_->tick(now);
    const bool active=power_->phase()==A830PowerActive;
    if(active) {
        /* A seqno written since the last look is a submission even without the adreno830_dcvs_submit() hook. */
        const uint32_t seqno=power_->submittedSeqno();
        if(seqno!=seenSeqno_) {
            seenSeqno_=seqno;
            if(__atomic_load_n(&submits_,__ATOMIC_RELAXED)==hookedSubmits_) {
                __atomic_fetch_add(&submits_,1u,__ATOMIC_RELAXED);
                __atomic_store_n(&lastSubmitNs_,now,__ATOMIC_RELEASE);
            }
            hookedSubmits_=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
        }
        /* After a wake or a recovery the GMU runs what it was started with. */
        if(power_->votedLevel()!=level_ || power_->votedBus()!=bus_) {
            account(now);
            level_=power_->votedLevel();bus_=power_->votedBus();
        }
        /* 4. Window: teWindowVsyncs TEs when the display reports them, else the timer. */
        const bool teMode=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE) &&
                          now-__atomic_load_n(&lastVsyncNs_,__ATOMIC_ACQUIRE)<ms(config_.teTimeoutMs);
        const uint32_t vsyncs=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE);
        const uint32_t teStep=config_.teWindowVsyncs?uint32_t(config_.teWindowVsyncs):1u;
        const bool due=teMode?vsyncs-windowVsyncs_>=teStep || now-lastWindow_>=ms(config_.teTimeoutMs)
                             :now-lastWindow_>=ms(config_.windowMs);
        if(due || !haveSample_)window(now);
        /* Boosts can start between windows (first submission after idle, a touch): apply them right away. */
        steer(now);
        const uint64_t windowNext=lastWindow_+ms(teMode?config_.teTimeoutMs:config_.windowMs);
        if(windowNext<next)next=windowNext;
    } else {
        /* Asleep (or being recovered): no register, no vote. The GPU is idle, so the governor sits at the floor and
         * the next GMU start (HFI M9) gets the floor or a boost still running (A830PowerState adds its wake boosts). */
        haveSample_=false;
        account(now);
        policy_=floor_;down_=saturated_=0;raisedLast_=false;
        __atomic_store_n(&light120State_.streak,uint8_t(0u),__ATOMIC_RELAXED);
        light120State_.allowed=false;
        __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
        publishThermal(false);   /* no sensor read while asleep: the CPU governor sees no GPU limit */
        __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
        const uint8_t level=wanted(now);
        power_->setTarget(level,busOf(level));
        /* Asleep: look at the touch counter every window so the pre-wake hides the wake in the finger's movement (not while the
         * display is off under the screen rule: touches do not wake the GPU then, and the display's ticks wake this thread). */
        if(power_->phase()==A830PowerSlumber && power_->config().touchPrewake && !power_->screenOff()) {
            const uint64_t touchNext=now+ms(config_.windowMs);
            if(touchNext<next)next=touchNext;
        }
    }
    /* 5. Hang watchdog every 500 ms while work is in flight. */
    if(recovery_) {
        const uint64_t period=ms(recovery_->config().watchdogPeriodMs);
        if(now>=nextWatchdog_) {recovery_->watchdogTick(now);nextWatchdog_=now+period;}
        if(power_->inFlight() && nextWatchdog_<next)next=nextWatchdog_;
    }
    /* 6. Once a second while active (or every 5 s while sleeping with display off): status rows, memory row, unwired fault lines, underruns. */
    const bool darkSlumber=!active && power_->phase()==A830PowerSlumber && power_->screenOff();
    const uint32_t statusStep=(darkSlumber && config_.statusMs<5000u)?5000u:config_.statusMs;
    if(!darkSlumber && nextStatus_>now+ms(config_.statusMs))nextStatus_=now+ms(config_.statusMs);
    if(now>=nextStatus_) {periodic(now);nextStatus_=now+ms(statusStep);}
    if(nextStatus_<next)next=nextStatus_;
    return next>now?next:now+ms(1);
}

void A830Dcvs::sampleTouch(uint64_t now)
{
    const uint32_t touches=pagani_input_touch_events;
    const uint32_t hooks=__atomic_load_n(&touchHook_,__ATOMIC_RELAXED);
    if(!touchPrimed_) {touchSeen_=touches;touchHookSeen_=hooks;touchPrimed_=true;return;}
    if(touches==touchSeen_ && hooks==touchHookSeen_)return;
    touchSeen_=touches;
    touchHookSeen_=hooks;
    /* The screen rule: touches on the dark display neither boost nor pre-wake (A830PowerState::noteTouch ignores them too). */
    if(power_->config().screenSlumber!=A830SlumberOff && power_->screenOff())return;
    __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    ++stats_.touches;
    if(now>=touchUntil_) {
        ++stats_.touchBoosts;
        touchStart_=now;
    }
    const uint64_t prevTouch=lastTouchNs_;
    if(prevTouch && now>=prevTouch && (now-prevTouch)<ms(160)) {
        if(touchBurstEvents_<64u)++touchBurstEvents_;
    } else {
        touchBurstEvents_=1u;
    }
    lastTouchNs_=now;
    __atomic_store_n(&touchActiveNs_,now,__ATOMIC_RELEASE);
    touchUntil_=now+ms(config_.touchHoldMs);   /* DCVS clock hold after last touch */
    __atomic_store_n(&touchUntilAtomic_,touchUntil_,__ATOMIC_RELEASE);
    /* Decouple scheduler touch-protect from DCVS clock boost: a short tap (<=6 events)
     * gets 450 ms (covers app-open / spotlight / CC transitions without locking Settings 1.2 s),
     * while sustained drags/swipes (>6 events) keep 650 ms (extended up to 1600 ms spring tail). */
    const uint64_t protUntil=now+ms(touchBurstEvents_>6u?650u:450u);
    const uint64_t curProt=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
    if(protUntil>curProt)__atomic_store_n(&touchProtectUntil_,protUntil,__ATOMIC_RELEASE);
    power_->noteTouch();
}

bool A830Dcvs::touchActiveNow()
{
    if(!initialized_ || !env_.nowNs)return false;
    const uint64_t now=env_.nowNs(env_.context);
    const uint32_t cur=pagani_input_touch_events;
    const uint32_t prev=__atomic_load_n(&touchActiveSeen_,__ATOMIC_RELAXED);
    if(cur!=prev) {
        const uint32_t delta=cur-prev;
        __atomic_store_n(&touchActiveSeen_,cur,__ATOMIC_RELAXED);
        if(prev!=0u || touchPrimed_) {
            const uint64_t prevTs=__atomic_load_n(&touchActiveNs_,__ATOMIC_ACQUIRE);
            uint32_t burst=__atomic_load_n(&touchBurstEvents_,__ATOMIC_RELAXED);
            if(prevTs && now>=prevTs && (now-prevTs)<ms(160)) {
                burst=(burst+delta<64u)?(burst+delta):64u;
            } else {
                burst=delta<64u?delta:64u;
            }
            __atomic_store_n(&touchBurstEvents_,burst,__ATOMIC_RELAXED);
            __atomic_store_n(&touchActiveNs_,now,__ATOMIC_RELEASE);
            const uint64_t protUntil=now+ms(burst>6u?650u:450u);
            const uint64_t curProt=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
            if(protUntil>curProt)__atomic_store_n(&touchProtectUntil_,protUntil,__ATOMIC_RELEASE);
        }
    }
    const uint64_t prot=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
    return prot && now<prot;
}

void A830Dcvs::noteOrientChange()
{
    if(!initialized_ || !env_.nowNs)return;
    if(power_ && power_->screenOff())return;
    __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    const uint64_t now=env_.nowNs(env_.context);
    __atomic_store_n(&orientUntilNs_,now+ms(2500),__ATOMIC_RELEASE);
    /* Pre-boost GPU on physical rotation before Frame 1 submits so cold gyro wakes never run at 389 MHz. */
    if(config_.governor && env_.wake) {
        __atomic_store_n(&heavyFlag_,1u,__ATOMIC_RELEASE);
        env_.wake(env_.context);
    }
}

bool A830Dcvs::orientActiveNow() const
{
    if(!initialized_ || !env_.nowNs)return false;
    const uint64_t until=__atomic_load_n(&orientUntilNs_,__ATOMIC_ACQUIRE);
    return until && env_.nowNs(env_.context)<until;
}

A830Dcvs::Light120State A830Dcvs::nextLight120State(Light120State prev,const Light120Sample &sample)
{
    if(!sample.valid || sample.backlog || sample.interactiveOrLate)return {0u,false};
    if(prev.allowed) {
        const bool keep=(sample.busyPermille<680u &&
                         sample.renderHwEmaUs>0u && sample.renderHwEmaUs<3500u &&
                         sample.hiGapUs>=6000u && sample.hiGapUs<=12500u);
        return keep?Light120State{8u,true}:Light120State{0u,false};
    }
    const bool qualify=(sample.busyPermille<=450u &&
                        sample.renderHwEmaUs>0u && sample.renderHwEmaUs<=2500u &&
                        sample.hiGapUs>=6500u && sample.hiGapUs<=10500u);
    if(!qualify)return {0u,false};
    const uint8_t streak=prev.streak<8u?uint8_t(prev.streak+1u):8u;
    return {streak,streak>=8u};
}

void A830Dcvs::noteRenderHw(uint32_t renderHwEmaUs,uint32_t hiGapUs,bool backlog)
{
    if(!initialized_ || !env_.nowNs)return;
    if(backlog) {
        __atomic_store_n(&light120Backlog_,1u,__ATOMIC_RELEASE);
        __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
        return;
    }
    const uint64_t now=env_.nowNs(env_.context);
    __atomic_store_n(&light120RenderEmaUs_,renderHwEmaUs,__ATOMIC_RELEASE);
    __atomic_store_n(&light120HiGapUs_,hiGapUs,__ATOMIC_RELEASE);
    __atomic_store_n(&light120SampleNs_,now,__ATOMIC_RELEASE);
    if(renderHwEmaUs>=3500u) {
        __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
    }
}

bool A830Dcvs::light120Allowed() const
{
    if(!initialized_ || !config_.governor || !light120Enabled_ || !env_.nowNs)return false;
    if(!__atomic_load_n(&light120Allowed_,__ATOMIC_ACQUIRE))return false;
    const uint64_t now=env_.nowNs(env_.context);
    const uint64_t until=__atomic_load_n(&light120UntilNs_,__ATOMIC_ACQUIRE);
    if(!until || now>=until)return false;
    const uint64_t touchProt=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
    if(touchProt && now<touchProt)return false;
    const uint64_t gest=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE);
    if(gest && now<gest)return false;
    const uint64_t orient=__atomic_load_n(&orientUntilNs_,__ATOMIC_ACQUIRE);
    if(orient && now<orient)return false;
    return true;
}

void A830Dcvs::light120Report(uint32_t out[12]) const
{
    if(!out)return;
    out[0]=light120Enabled_?1u:0u;
    out[1]=__atomic_load_n(&light120Allowed_,__ATOMIC_ACQUIRE);
    out[2]=__atomic_load_n(&light120State_.streak,__ATOMIC_RELAXED);
    out[3]=__atomic_load_n(&light120EligibleWin_,__ATOMIC_RELAXED);
    out[4]=__atomic_load_n(&light120Exits_,__ATOMIC_RELAXED);
    out[5]=__atomic_load_n(&lastBusyPermille_,__ATOMIC_RELAXED);
    out[6]=__atomic_load_n(&light120RenderEmaUs_,__ATOMIC_ACQUIRE);
    out[7]=__atomic_load_n(&light120HiGapUs_,__ATOMIC_ACQUIRE);
    out[8]=__atomic_load_n(&light120RejBusy_,__ATOMIC_RELAXED);
    out[9]=__atomic_load_n(&light120RejStale_,__ATOMIC_RELAXED);
    out[10]=__atomic_load_n(&light120RejInter_,__ATOMIC_RELAXED);
    out[11]=__atomic_load_n(&light120RejBacklog_,__ATOMIC_RELAXED);
}

bool A830Dcvs::readBusy(uint64_t *ticks)
{
    /* High, low, high: a carry between the two halves shows as a changed high word; then the low word is re-read. */
    const uint32_t high=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    uint32_t low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    const uint32_t high2=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    if(high2!=high)low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    *ticks=uint64_t(high2)<<32|low;
    return true;
}

void A830Dcvs::account(uint64_t now)
{
    if(now<=lastAccount_) {lastAccount_=now;return;}
    const uint8_t at=power_->phase()==A830PowerActive?level_:0;
    residencyNs_[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    lastAccount_=now;
}

void A830Dcvs::window(uint64_t now)
{
    uint64_t ticks=0;
    if(!power_->accessBegin(false)) {haveSample_=false;return;}
    readBusy(&ticks);
    power_->accessEnd(false);
    const uint32_t vsyncs=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE);
    if(!haveSample_ || now<=lastSample_) {
        lastTicks_=ticks;lastSample_=lastWindow_=now;windowVsyncs_=vsyncs;haveSample_=true;
        return;
    }
    const uint64_t span=now-lastSample_;
    uint64_t busyNs=ticksToNs(ticks-lastTicks_);
    if(busyNs>span)busyNs=span;
    const uint32_t busy=uint32_t(busyNs*1000/span);
    lastTicks_=ticks;lastSample_=lastWindow_=now;windowVsyncs_=vsyncs;
    statusBusyNs_+=busyNs;statusNs_+=span;
    __atomic_store_n(&lastBusyPermille_,busy,__ATOMIC_RELAXED);
    ++stats_.windows;
    account(now);
    sampleThermal(now);
    /* Late frame: use lateMaxUs_ severity (v31) so a missed 120 Hz frame (>=8ms) jumps straight to touchBoost/high OPP. */
    const uint32_t late=__atomic_load_n(&late_,__ATOMIC_RELAXED);
    const bool sawLate=(late!=seenLate_);
    if(sawLate) {
        stats_.lateFrames+=late-seenLate_;
        seenLate_=late;
        const uint32_t lateUs=__atomic_exchange_n(&lateMaxUs_,0u,__ATOMIC_ACQ_REL);
        if(busy>250u || lateUs>=5200u) {
            const uint8_t base=max8(policy_,level_);
            const uint8_t step=(lateUs>=5200u || busy>config_.lateBusyPermille)?2u:1u;
            uint8_t target=min8(uint8_t(base+step),ceiling());
            if(lateUs>=5200u)target=min8(max8(target,levelAtLeast(config_.sustainKhz?config_.sustainKhz:config_.touchBoostKhz)),ceiling());
            lateLevel_=target;
            lateUntil_=now+ms(config_.lateHoldMs);
            ++stats_.lateBoosts;
        }
    }
    const bool submitted=__atomic_load_n(&submits_,__ATOMIC_RELAXED)!=windowSubmits_;
    windowSubmits_=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
    /* Keep interactive animation tails boosted while actively submitting, anchored to lastTouchNs_
     * (so a 350-400 ms drag gets a full 1200 ms of spring deceleration protection after finger-lift,
     * while stopping within 140 ms / idleMs=80 ms as soon as GPU submissions settle). */
    const uint64_t touchAnchor=lastTouchNs_?lastTouchNs_:touchStart_;
    if((submitted || power_->inFlight()) && now<touchUntil_ && touchAnchor && now<touchAnchor+ms(1200)) {
        const uint64_t ext=now+ms(140);
        const uint64_t cap=touchAnchor+ms(1200);
        const uint64_t nextTouch=ext<cap?ext:cap;
        if(nextTouch>touchUntil_) {
            touchUntil_=nextTouch;
            __atomic_store_n(&touchUntilAtomic_,touchUntil_,__ATOMIC_RELEASE);
        }
        /* Extend spring-tail scheduler touch-protect ONLY after a multi-event swipe/drag (>6 events),
         * never after a single button tap, so taps in Wallpaper Settings/Editor never stay locked 1.2 s. */
        if(__atomic_load_n(&touchBurstEvents_,__ATOMIC_RELAXED)>6u) {
            const uint64_t protCap=touchAnchor+ms(1600);
            const uint64_t nextProt=ext<protCap?ext:protCap;
            const uint64_t curProt=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
            if(nextProt>curProt)__atomic_store_n(&touchProtectUntil_,nextProt,__ATOMIC_RELEASE);
        }
    }
    if(config_.governor && light120Enabled_) {
        const bool backlog=__atomic_exchange_n(&light120Backlog_,0u,__ATOMIC_ACQ_REL)!=0u;
        const uint64_t sampleNs=__atomic_load_n(&light120SampleNs_,__ATOMIC_ACQUIRE);
        const bool freshSample=sampleNs && now>=sampleNs && (now-sampleNs)<=ms(100);
        const uint64_t touchProt=__atomic_load_n(&touchProtectUntil_,__ATOMIC_ACQUIRE);
        const uint64_t gestUntil=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE);
        const uint64_t orientUntil=__atomic_load_n(&orientUntilNs_,__ATOMIC_ACQUIRE);
        const bool interactiveOrLate=sawLate || (now<touchUntil_) || (now<lateUntil_) ||
                                     (touchProt && now<touchProt) ||
                                     (gestUntil && now<gestUntil) ||
                                     (orientUntil && now<orientUntil);
        const Light120Sample sample{
            freshSample && (submitted || power_->inFlight()),
            busy,
            __atomic_load_n(&light120RenderEmaUs_,__ATOMIC_ACQUIRE),
            __atomic_load_n(&light120HiGapUs_,__ATOMIC_ACQUIRE),
            backlog,
            interactiveOrLate
        };
        const bool wasAllowed=light120State_.allowed;
        const Light120State nextL120=nextLight120State(light120State_,sample);
        __atomic_store_n(&light120State_.streak,nextL120.streak,__ATOMIC_RELAXED);
        light120State_.allowed=nextL120.allowed;
        if(nextL120.allowed) {
            __atomic_store_n(&light120EligibleWin_,light120EligibleWin_+1u,__ATOMIC_RELAXED);
            __atomic_store_n(&light120UntilNs_,now+ms(120),__ATOMIC_RELEASE);
            __atomic_store_n(&light120Allowed_,1u,__ATOMIC_RELEASE);
        } else {
            if(wasAllowed)__atomic_store_n(&light120Exits_,light120Exits_+1u,__ATOMIC_RELAXED);
            if(sample.backlog)__atomic_store_n(&light120RejBacklog_,light120RejBacklog_+1u,__ATOMIC_RELAXED);
            else if(sample.interactiveOrLate)__atomic_store_n(&light120RejInter_,light120RejInter_+1u,__ATOMIC_RELAXED);
            else if(!sample.valid || !sample.renderHwEmaUs || sample.renderHwEmaUs>(wasAllowed?3499u:2500u) ||
                    sample.hiGapUs<(wasAllowed?6000u:6500u) || sample.hiGapUs>(wasAllowed?12500u:10500u))
                __atomic_store_n(&light120RejStale_,light120RejStale_+1u,__ATOMIC_RELAXED);
            else if(sample.busyPermille>(wasAllowed?679u:450u))
                __atomic_store_n(&light120RejBusy_,light120RejBusy_+1u,__ATOMIC_RELAXED);
            __atomic_store_n(&light120Allowed_,0u,__ATOMIC_RELEASE);
            __atomic_store_n(&light120UntilNs_,0ull,__ATOMIC_RELEASE);
        }
    }
    policy_=decide(now,busy,submitted || power_->inFlight());
}

uint8_t A830Dcvs::decide(uint64_t now,uint32_t busyPermille,bool active)
{
    if(!config_.governor)return fixedLevel();
    /* Demand: the frequency that would have kept this window at the target busy (75 %). */
    const uint64_t current=khz(level_);
    const uint64_t demand=current*busyPermille/config_.targetBusyPermille;
    uint8_t policy=policy_;
    bool raised=false;
    /* Under thermal pressure (design: the filtered temperature within 5 C of the target or above it) the up rules step one
     * level per window at most: fewer bursts to levels the thermal loop then has to take back. */
    const uint8_t oneUp=min8(uint8_t(level_+1),table_.count);
    const bool pressure=thermalPressure();
    if(busyPermille>=config_.upBusyPermille) {
        const uint8_t jump=min8(uint8_t(level_+config_.upJump),table_.count);
        const uint8_t needed=levelAtLeast(uint32_t(demand*config_.upBoostPermille/1000));
        uint8_t up=max8(jump,needed);
        if(pressure && up>oneUp) {up=oneUp;++stats_.pressureSteps;}
        policy=max8(up,policy);
        raised=true;
    } else if(demand>current) {
        uint8_t needed=levelAtLeast(uint32_t(demand*config_.upMarginPermille/1000));
        if(pressure && needed>oneUp) {needed=oneUp;++stats_.pressureSteps;}
        if(needed>policy) {policy=needed;raised=true;}
    } else if(policy<level_ && now>=touchUntil_ && now>=wakeUntil_ && now>=lateUntil_ &&
              now>=__atomic_load_n(&gProactiveUntilNs,__ATOMIC_ACQUIRE) &&
              now>=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE) && demand>khz(policy)) {
        /* Only track demand upward once temporary boosts expire (prevents boost-clock ratcheting). */
        policy=levelAtLeast(uint32_t(demand));down_=0;
    } else if(policy>floor_ && demand*1000<=uint64_t(khz(uint8_t(policy-1)))*((policy>sustainLevel_ && now>=touchUntil_ && now>=heavyUntil_ && now>=__atomic_load_n(&gProactiveUntilNs,__ATOMIC_ACQUIRE) && now>=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE))?1000u:config_.downMarginPermille)) {
        /* Past the sustain level no margin: a level the load no longer needs goes as soon as the next one holds it at the target, or
         * 470 MHz of work, which 734 MHz holds at 64 %, would stay at 832 MHz after every burst (demand 627 > 0.85 x 734). */
        if(++down_>=(raisedLast_?config_.downWindowsAfterUp:config_.downWindows)) {
            --policy;down_=0;raisedLast_=false;
        }
    } else {
        down_=0;
    }
    if(raised) {raisedLast_=true;down_=0;}
    /* Sustain: a burst stops at sustainLevel_; beyond it, or beyond the level reached so far, one level per sustainWindows windows
     * saturated in a row. What is already reached stays for the down rule to take back. */
    if(busyPermille>=config_.upBusyPermille && level_>=sustainLevel_)++saturated_;
    else saturated_=0;
    uint8_t limit=max8(sustainLevel_,policy_);
    if(saturated_>=config_.sustainWindows) {limit=min8(uint8_t(limit+1),table_.count);saturated_=0;}
    if(policy>limit) {policy=limit;++stats_.sustainHolds;}
    /* Idle: 64 ms without a submission and nothing in flight -> the floor. */
    const uint64_t lastSubmit=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
    if(!active && now-lastSubmit>=ms(config_.idleMs)) {
        policy=floor_;down_=saturated_=0;raisedLast_=false;
        __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
    }
    if(policy<floor_)policy=floor_;
    if(policy>ceiling())policy=ceiling();
    return policy;
}

void A830Dcvs::steer(uint64_t now)
{
    /* Wake boost: the first submission after idle -> >= 525 MHz for 50 ms. */
    const uint32_t submits=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
    if(submits!=seenSubmits_) {
        seenSubmits_=submits;
        if(__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
            wakeUntil_=now+ms(config_.wakeBoostMs);
            ++stats_.wakeBoosts;
        }
    }
    if(__atomic_exchange_n(&heavyFlag_,0u,__ATOMIC_ACQ_REL)) {
        if(now+ms(250)>heavyUntil_)heavyUntil_=now+ms(250);
    }
    const uint8_t level=wanted(now);
    uint8_t bus=busOf(level);
    const uint64_t proactiveUntil=__atomic_load_n(&gProactiveUntilNs,__ATOMIC_ACQUIRE);
    const uint64_t gestureUntil=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE);
    const bool busFloor=((now<wakeUntil_ && config_.wakeBoostKhz>=734000u) ||
                         (proactiveUntil && now<proactiveUntil) ||
                         (gestureUntil && now<gestureUntil && __atomic_load_n(&gestureKhz_,__ATOMIC_ACQUIRE)>=832000u));
    if(config_.governor && busFloor && table_.ddrLevels>kWakeMinBus && bus<kWakeMinBus)bus=kWakeMinBus;
    vote(now,level,bus,lastBusyPermille_);
}

uint8_t A830Dcvs::wanted(uint64_t now) const
{
    if(!config_.governor)return fixedLevel();
    uint8_t level=policy_;
    if(now<wakeUntil_)level=max8(level,levelAtLeast(config_.wakeBoostKhz));
    if(now<heavyUntil_)level=max8(level,levelAtLeast(thermalPressure()?734000u:1050000u));
    const uint64_t proactiveUntil=__atomic_load_n(&gProactiveUntilNs,__ATOMIC_ACQUIRE);
    if(proactiveUntil && now<proactiveUntil)
        level=max8(level,levelAtLeast(thermalPressure()?734000u:1050000u));
    const uint64_t orientUntil=__atomic_load_n(&orientUntilNs_,__ATOMIC_ACQUIRE);
    if(orientUntil && now<orientUntil &&
       ((orientUntil-now)>ms(1000) || !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE))) {
        level=max8(level,levelAtLeast(thermalPressure()?734000u:1050000u));
    }
    const uint64_t gestureUntil=__atomic_load_n(&gestureUntilNs_,__ATOMIC_ACQUIRE);
    if(gestureUntil && now<gestureUntil) {
        const uint32_t gKhz=__atomic_load_n(&gestureKhz_,__ATOMIC_ACQUIRE);
        const uint32_t effKhz=(thermalPressure() && gKhz>734000u)?734000u:gKhz;
        if(effKhz)level=max8(level,levelAtLeast(effKhz));
    }
    if(now<touchUntil_)level=max8(level,levelAtLeast(config_.touchBoostKhz));
    if(now<lateUntil_)level=max8(level,lateLevel_);
    level=max8(level,floor_);
    /* The ceilings win over every boost. */
    return level>ceiling()?ceiling():level;
}

void A830Dcvs::vote(uint64_t now,uint8_t level,uint8_t bus,uint32_t busyPermille)
{
    if(!level || level>table_.count)return;
    if(stopped_)return;              /* annibale: an unacknowledged vote ended the changes (the target stays level_) */
    power_->setTarget(level,bus);    /* sent as HFI M9 if the GMU starts before this vote goes out */
    /* bw: the bus level under KGSL's no-AB mark 0xFFFF0000 (design), or alone (annibale, section 14 row 24); the AB vote
     * replaces the mark when the GMU takes one. */
    uint32_t bw=annibale_?uint32_t(bus):bus|A830_HFI_BW_NO_AB;
    if(config_.abVote) {
        const uint32_t ddr=bus<table_.ddrLevels?table_.ddrKbps[bus]:0;
        bw=abQuantize(uint32_t(uint64_t(ddr)*A830_DDR_CHANNELS*busyPermille/1000),table_.ddrKbps[table_.ddrLevels-1])|bus;
    }
    if(level==level_ && bus==bus_ && (!config_.abVote || bw==lastBw_))return;
    if(now<retryAt_)return;
    power_->lock();
    IOReturn result=A830ReturnNotResponding;
    /* Under the mutex no power transition runs; only an Active GMU takes a vote (asleep: target recorded above). */
    const bool active=power_->phase()==A830PowerActive;
    if(active)result=ops_.perfVote(ops_.context,level,bw);
    if(active && result==kIOReturnSuccess){power_->noteVoted(level,bus);lastBw_=bw;}
    power_->unlock();
    if(!active)return;
    if(result!=kIOReturnSuccess) {
        ++stats_.voteFailures;
        adreno830_status_add32(&adreno830_status.vote_failures,1);
        /* Never permanently halt DCVS on a transient HFI hiccup; keep current level and back off before retrying. */
        power_->setTarget(level_,bus_);
        retryAt_=now+ms(config_.voteRetryMs);
        return;
    }
    account(now);
    level_=level;bus_=bus;
    ++stats_.votes;
    __atomic_store_n(&adreno830_status.mhz,khz(level_)/1000,__ATOMIC_RELAXED);
    __atomic_store_n(&adreno830_status.gmu_level,level_,__ATOMIC_RELAXED);
    __atomic_store_n(&adreno830_status.bus_level,bus_,__ATOMIC_RELAXED);
    adreno830_status_add32(&adreno830_status.votes,1);
}

void A830Dcvs::sampleThermal(uint64_t now)
{
    Sm8750TsensSample sample;
    const int read=Sm8750TsensReadGpu(tsens_,&sample);
    Sm8750ThermalUpdate(&thermal_,read,&sample);   /* the zone (Unknown, Critical) and the last usable reading */
    if(thermal_.ever_valid)stats_.tempDeci=thermal_.last_deci;
    stats_.zone=uint8_t(thermal_.zone);
    const bool wasLimiting=thermalCeiling_<knobCeiling_;
    if(!gThermalLoop) {
        /* annibale (kernel-sequences 13, K90's processor rule applied to the GPU): hot at 70 C or without a usable reading
         * (the zone keeps the last valid one through short VALID gaps), cool again only below 60 C; hot holds 160 MHz, down
         * at once and back at once, as its speed rule does. */
        const bool wasHot=hot_;
        if(thermal_.zone==Sm8750ThermalUnknown || thermal_.last_deci>=config_.annibaleHotDeci)hot_=true;
        else if(thermal_.last_deci<config_.annibaleCoolDeci)hot_=false;
#if defined(KERNEL)
        if(hot_!=wasHot)printf("ELDEN-A830-THERMAL: %s deci=%d zone=%u at-ns=%llu\n",hot_?"hot: held at 160 MHz":"cool: released",
                               int(thermal_.last_deci),unsigned(thermal_.zone),(unsigned long long)now);
#else
        (void)wasHot;
#endif
        stats_.thermalHot=hot_;
        thermalCeiling_=hot_?levelAtMost(config_.annibaleHotKhz):table_.count;
    } else {
        thermalLoop(now);
    }
    if(!wasLimiting && thermalCeiling_<knobCeiling_)++stats_.thermalCaps;
    stats_.filteredDeci=filterValid_?filtered16_/16:0;stats_.trend=trend_;stats_.emergency=emergency_;
    stats_.limiting=thermal_.zone!=Sm8750ThermalUnknown && thermalCeiling_<knobCeiling_;
    updateWakeTargets();
    publishThermal(true);
}

void A830Dcvs::thermalLoop(uint64_t now)
{
    if(thermal_.zone==Sm8750ThermalUnknown) {
        /* No usable reading (never, or Sm8750ThermalInvalidLimit windows in a row): 607 MHz for as long as that lasts (down at
         * once, back up from an emergency one level per 500 ms); the loop starts over from the next reading. */
        if(thermalCeiling_>unreadableLevel_)thermalCeiling_=unreadableLevel_;
        else if(thermalCeiling_<unreadableLevel_ && now>=recoverAt_) {
            ++thermalCeiling_;recoverAt_=now+ms(config_.thermalRecoverMs);
        }
        filterValid_=emergency_=false;trend_=0;coolSince_=0;
        return;
    }
    const int32_t deci=thermal_.last_deci,target=config_.thermalTargetDeci,cool=target-config_.thermalBandDeci;
    if(!filterValid_) {
        filtered16_=trendRef16_=deci*16;trendAt_=now;trend_=0;filterValid_=true;coolSince_=0;
        /* First reading: well below the target nothing has to be held back (the top at once); otherwise the loop works from
         * the ceiling in effect. */
        if(deci<=cool && thermal_.zone!=Sm8750ThermalCritical)thermalCeiling_=table_.count;
    } else {
        filtered16_+=(deci*16-filtered16_)/4;
    }
    const int32_t filtered16=filtered16_;
    bool decide=false;
    if(now-trendAt_>=ms(config_.thermalTrendMs)) {
        /* The trend of the filtered reading over the window that ends now; one down decision per window. */
        const int32_t delta=filtered16-trendRef16_,dead=config_.thermalTrendDeci*16;
        trend_=int8_t(delta>dead?1:delta<-dead?-1:0);
        trendRef16_=filtered16;trendAt_=now;
        decide=true;
    }
    /* Emergency: the critical zone (105 C on the hottest reading, left below 100 C) drops at once and holds. */
    if(thermal_.zone==Sm8750ThermalCritical) {
        if(!emergency_) {emergency_=true;++stats_.emergencies;}
        if(thermalCeiling_>emergencyLevel_)thermalCeiling_=emergencyLevel_;
        coolSince_=0;recoverAt_=now+ms(config_.thermalRecoverMs);
        return;
    }
    emergency_=false;
    if(thermalCeiling_<thermalFloor_) {
        /* Back from an emergency: up to the floor one level per 500 ms; below it the desktop is not fluid. */
        if(now>=recoverAt_) {++thermalCeiling_;recoverAt_=now+ms(config_.thermalRecoverMs);++stats_.thermalUps;}
        coolSince_=0;
        return;
    }
    if(filtered16<=cool*16) {
        /* At least 5 C below the target: up one level per 2 s of it (beyond the knob/ACD ceiling the steps change nothing). */
        if(!coolSince_)coolSince_=now;
        else if(now-coolSince_>=ms(config_.thermalUpMs) && thermalCeiling_<table_.count) {
            ++thermalCeiling_;coolSince_=now;++stats_.thermalUps;
        }
        return;
    }
    coolSince_=0;
    if(decide && filtered16>target*16 && trend_>=0) {
        /* Above the target and not falling: one level down from the ceiling in effect, never below the floor. */
        const uint8_t ceiling=min8(thermalCeiling_,knobCeiling_);
        if(ceiling>thermalFloor_) {thermalCeiling_=uint8_t(ceiling-1);++stats_.thermalDowns;}
    }
}

bool A830Dcvs::thermalPressure() const
{
    return gThermalLoop && filterValid_ && filtered16_>=(config_.thermalTargetDeci-config_.thermalBandDeci)*16;
}

void A830Dcvs::publishThermal(bool active)
{
    uint32_t flags=0;
    if(active && thermal_.zone!=Sm8750ThermalUnknown) {
        flags|=A830ThermalValid;
        if(thermalCeiling_<knobCeiling_)flags|=A830ThermalLimiting;
        if(thermal_.zone==Sm8750ThermalCritical)flags|=A830ThermalEmergency;
    }
    const int32_t deci=thermal_.ever_valid?thermal_.last_deci:0;
    __atomic_store_n(&published_,uint32_t(uint16_t(int16_t(deci)))|flags<<16,__ATOMIC_RELEASE);
}

int32_t A830Dcvs::thermalState(uint32_t *flags) const
{
    const uint32_t word=__atomic_load_n(&published_,__ATOMIC_ACQUIRE);
    if(flags)*flags=word>>16;
    return int16_t(uint16_t(word));
}

void A830Dcvs::periodic(uint64_t now)
{
    const bool active=power_->phase()==A830PowerActive;
    /* Residency of the last window (10 s) in permille, by GMU level. */
    account(now);
    if(now-residencyStart_>=ms(config_.residencyMs)) {
        uint64_t total=0;
        for(const uint64_t ns:residencyNs_)total+=ns;
        for(unsigned i=0;i<=Adreno830LevelMax;++i) {
            stats_.residency[i]=total?uint32_t(residencyNs_[i]*1000/total):0;
            residencyNs_[i]=0;
        }
        residencyStart_=now;
    }
    stats_.busyPermille=uint16_t(statusNs_?statusBusyNs_*1000/statusNs_:0);
    statusBusyNs_=statusNs_=0;
    stats_.level=level_;stats_.bus=bus_;stats_.floor=floor_;stats_.ceiling=ceiling();stats_.thermalCeiling=thermalCeiling_;
    /* Underruns (5.3.6): growth -> host DDR floor up to level 6 (when it is lower) and, when it keeps growing, bus-max. */
    const uint32_t total=__atomic_load_n(&underrunTotal_,__ATOMIC_RELAXED);
    if(total!=seenUnderruns_) {
        stats_.underruns=total;
        __atomic_store_n(&adreno830_status.underruns,total,__ATOMIC_RELAXED);
        seenUnderruns_=total;
        underrunAt_=now;
        ++underrunStreak_;
        const uint32_t raised=table_.ddrKbps[config_.underrunFloorLevel];
        if(ops_.hostDdr && !floorRaised_ && config_.hostFloorKbps<raised &&
           ops_.hostDdr(ops_.context,raised)==kIOReturnSuccess) {
            floorRaised_=true;
            ++stats_.floorRaises;
        }
        if(underrunStreak_>=2 && !busMax_) {busMax_=true;++stats_.busMaxEntries;}
    } else {
        underrunStreak_=0;
        if(underrunAt_ && now-underrunAt_>=ms(config_.underrunHoldMs)) {
            underrunAt_=0;
            busMax_=false;
            if(floorRaised_ && ops_.hostDdr && ops_.hostDdr(ops_.context,config_.hostFloorKbps)==kIOReturnSuccess)
                floorRaised_=false;
        }
    }
    if(ops_.memoryRow) {
        uint32_t pool=0,used=0,imports=0,coherent=0;
        ops_.memoryRow(ops_.context,&pool,&used,&imports,&coherent);
        adreno830_status_memory(pool,used,imports,coherent);
    }
    /* The ring's queue over this period (4.13.5): stored only, the DCVS row below (asleep: the next publish) shows it. */
    if(ops_.queueRow)ops_.queueRow(ops_.context);
#if defined(KERNEL)
    /* Periodic ELDEN-A830-PWR telemetry: log immediately on any screen-off/slumber state change,
     * and every 60 s while unchanged (present-stats always prints on demand). */
    if(power_->config().ifpc || power_->config().slumber!=A830SlumberOff || power_->config().screenSlumber!=A830SlumberOff) {
        const A830PowerStats &pst=power_->stats();
        const bool off=power_->screenOff();
        const bool changed=!gPwrLoggedOnce || off!=gLastPwrScreenOff || pst.entries!=gLastPwrEntries || pst.wakes!=gLastPwrWakes;
        if(!gNextPwrLogNs)gNextPwrLogNs=now+ms(10000);
        else if(changed || now>=gNextPwrLogNs) {
            gNextPwrLogNs=now+ms(60000);
            gLastPwrScreenOff=off;
            gLastPwrEntries=pst.entries;
            gLastPwrWakes=pst.wakes;
            gPwrLoggedOnce=true;
            elden_a830_pwr_report();
        }
    }
#endif
    if(!active)return;   /* asleep: the SLP row is A830PowerState's; no CX register may be read */
    if(ops_.pollFaults && power_->accessBegin(false)) {
        ops_.pollFaults(ops_.context);
        power_->accessEnd(false);
    }
    uint16_t residency[Adreno830LevelMax];
    for(unsigned i=0;i<table_.count;++i)residency[i]=uint16_t(stats_.residency[i+1]);
    if(thermal_.ever_valid)adreno830_status_temperature(stats_.tempDeci);   /* " <t>C" at the end of the RUN row */
    if(!annibale_) {   /* the design loop on the DCVS row: " T<target><trend>", "!" in an emergency */
        const uint32_t trend=!filterValid_?A830StatusTrendNone:trend_>0?A830StatusTrendRising:trend_<0?A830StatusTrendFalling
                                                                                                      :A830StatusTrendSteady;
        adreno830_status_thermal(config_.thermalTargetDeci,trend,emergency_?A830StatusThermalEmergency:0u);
    }
    adreno830_status_dcvs(khz(level_)/1000,stats_.busyPermille,level_,bus_,khz(floor_)/1000,khz(ceiling())/1000,1,table_.count,
                          residency);
}

/* ---- C hooks ------------------------------------------------------------------------------------------------------ */

extern "C" void adreno830_dcvs_vsync(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteVsync();
}

extern "C" void adreno830_dcvs_late_frame(uint32_t late_us)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteLateFrame(late_us);
}

extern "C" void adreno830_dcvs_underruns(uint32_t total)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteUnderruns(total);
}

extern "C" void adreno830_dcvs_submit(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteSubmit();
}

extern "C" void adreno830_dcvs_heavy_submit(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteHeavySubmit();
}

extern "C" void adreno830_dcvs_touch(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteTouchWake();
}

extern "C" void elden_a830_gesture_boost(uint32_t kind, uint32_t hold_ms)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteGestureBoost(kind,hold_ms);
}

extern "C" uint32_t adreno830_dcvs_touch_active(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->touchActiveNow()?1u:0u;
    return 0u;
}

extern "C" void adreno830_dcvs_orient_change(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteOrientChange();
}

extern "C" uint32_t adreno830_dcvs_orient_active(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->orientActiveNow()?1u:0u;
    return 0u;
}

extern "C" void adreno830_dcvs_note_render_hw(uint32_t render_hw_ema_us,uint32_t hi_gap_us,uint32_t backlog)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteRenderHw(render_hw_ema_us,hi_gap_us,backlog!=0u);
}

extern "C" uint32_t adreno830_dcvs_light120_allowed(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->light120Allowed()?1u:0u;
    return 0u;
}

extern "C" void adreno830_dcvs_light120_report(uint32_t out[12])
{
    if(!out)return;
    for(unsigned i=0;i<12;++i)out[i]=0u;
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->light120Report(out);
}

extern "C" void adreno830_dcvs_park(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->park();
}

/* PaganiArmCpu's governor (pagani-cpufreq=2) reads these from its own thread every 20 ms; ArmCpu.cpp has weak defaults. */
extern "C" int32_t adreno830_thermal_state(uint32_t *flags)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->thermalState(flags);
    if(flags)*flags=0;
    return 0;
}

extern "C" uint32_t adreno830_cpu_hint(void)
{
    return uint32_t(__atomic_load_n(&adreno830_status.submits,__ATOMIC_RELAXED));
}

extern "C" uint32_t adreno830_screen_off(void)
{
    A830PowerState *power=adreno830_power_state();
    return (power && power->screenOff())?1u:0u;
}

extern "C" void pagani_display_vsync(uint64_t,uint64_t)
{
    adreno830_dcvs_vsync();
}

extern "C" void pagani_display_late(uint64_t late_ns)
{
    const uint64_t late_us=late_ns/1000;
    adreno830_dcvs_late_frame(late_us>0xFFFFFFFFull?0xFFFFFFFFu:uint32_t(late_us));
}

extern "C" void pagani_display_underrun(uint32_t total)
{
    adreno830_dcvs_underruns(total);
}
