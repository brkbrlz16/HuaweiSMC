/*
 * HuaweiSMC - Huawei MateBook 16 (Ryzen 7 5800H) companion kext
 * Copyright (c) 2026 brkbrlz16. BSD 3-Clause License, see LICENSE.
 *
 * Two services in one kext:
 *
 *  HuaweiSMCPowerButton  (matches PWRB / PNP0C0C)
 *      PWRBNotify 1.0, unchanged in behaviour: polls GPIO pin 0 and sends
 *      the Power key. Its 100 ms timer is the ONLY timer in this kext; each
 *      tick also gives HuaweiSMCWMI a chance to check the Fn-lock bit.
 *
 *  HuaweiSMCWMI          (matches the Huawei WMI device, _UID "HWMI")
 *      - receives Huawei hotkey events (Notify 0xA0 -> _WED)
 *      - is a keyboard HID service that sends the Globe (fn) key
 *      - Globe source is chosen by the "GlobeKey" property in Info.plist:
 *          "FnTap"     tap Fn on its own = Globe (Fn-lock bit is watched
 *                      on the shared tick and put back after each tap)
 *          "HuaweiKey" Fn+F10 = Globe (no Fn-lock reads at all)
 *          "Off"
 *      - publishes diagnostics in ioreg (fans, temps, charger, backlight)
 *        every 50 ticks (5 s) if "Diagnostics" is true, and once on
 *        request (HWSMC-Refresh) either way.
 *      - 0.2 "FnLockSync": the EC Fn-lock follows macOS's
 *        "Use F1, F2, etc. keys as standard function keys" (HIDFKeyMode).
 *      - 0.2 "Controls": user space can set HWSMC-MicLED and
 *        HWSMC-KbdTimeout; 0.2.5 adds HWSMC-ChargeLimit (0 = off, 50..100) through IORegistryEntrySetCFProperty (hwsmc tool).
 *      - 0.4.7 HWSMC-ChargeToFull (1 = charge to 100% once, 0 = cancel):
 *        lifts the custom limit until the battery is full or the charger is
 *        unplugged, then puts it back (in memory only: a restart ends it).
 *        HWSMC-HelperRequest n is passed to the helper as event 0xC100+n
 *        (1 = uninstall), so the sandboxed settings pane can ask it things.
 *        The keyboard backlight level (F3, handled by the EC) is watched on
 *        the existing tick: a change is event 0xC010 + level (0 off, 1 low,
 *        2 high). The level can't be set: the EC ignores both Huawei's SLIV
 *        (WMI 2/7) and direct writes to 0xE9 (tested in 0.2.2 and 0.4.7).
 *      - 0.4.9 HWSMC-HUD (0/1): the helper's "show on-screen indicators"
 *        setting, kept here so the sandboxed settings pane can read and change
 *        it (shown as hud-enabled; the helper is told with event 0xC020 + v and
 *        gives its saved value back at each login).
 *      - 0.4.10 The EC can hold the charge thresholds without enforcing them
 *        (seen after a restart: right values, battery charged to 100%). The
 *        custom limit is now written even when the EC already has the values:
 *        once at startup, once after every wake and on every change you make.
 *        The 5 s check still writes only when something changed them.
 *        HWSMC-Chime (0/1): the helper's charging sound setting, kept here for
 *        the settings pane like HWSMC-HUD (chime-enabled, event 0xC030 + v).
 *      - 0.4.11 Backlight changes the EC makes around sleep are not sent to the
 *        helper (no indicator): quiet from "will sleep" until 5 s after the
 *        wake is complete; the level is still read and published. The unused
 *        EC 0x9A read is gone (the settings pane shows the VirtualSMC fork's
 *        ECStateOfCharge, EC 0x98).
 *      - 0.4.12 The EC lights the keyboard at high for a moment on every wake,
 *        then goes back to the saved level. That could land after the 5 s
 *        quiet window but before macOS finished waking, so the quiet now
 *        lasts from "will power on" until 5 s after the wake is complete, and
 *        a change seen while quiet keeps it quiet 2 s longer.
 *      - 0.4.13 Fan keys are 'flt ' like on T2 MacBooks (powermetrics read the
 *        old fpe2 values as tiny floats), and F0Tg/F1Tg (target = current
 *        speed) and F0Md/F1Md (0 = auto) are added, all read-only.
 *      - 0.4.14 Keys powermetrics asks for, with the types and idle values of
 *        real T2 MacBooks (VirtualSMC's MacBookPro15,x/16,x dumps): QCLV,
 *        QILV (thermal levels), SPHT, SPH0 (prochot state and count), MSAc,
 *        MSAg, MSAf (average power limits) = 0, and MSXA = "MSAf". No live
 *        source exists for them here; 0 is what a real Mac reports when
 *        nothing is throttling.
 *      - 0.5.0 CPU tuning relay. The settings pane can't talk to the AMD
 *        kext (it runs sandboxed, and the AMD kext takes writes from root
 *        only), so requests go through here to HuaweiSMC's root process
 *        (hwsmc-cpud): HWSMC-CPURequest (a JSON string) is queued in
 *        "cpu-requests" (16 at most) and announced as event 0xC200; the
 *        root process handles them and removes them with
 *        HWSMC-CPURequestDone n. It publishes its state with HWSMC-CPUStatus
 *        (a JSON string) as "cpu-status", for the pane to read. Only root may
 *        set those two; anyone may queue a request (the root process checks
 *        and clamps every value).
 *      - 0.2 "Events": every Huawei event is sent to user-space listeners as
 *        message kHWSMCMessageEvent with the event code as the argument.
 *
 * 0.3: also a VirtualSMC plugin: fans (FNum, F0Ac/F1Ac, Mn, Mx) and two EC
 * temperatures (TM0P DDR, Tm0P mainboard). Needs Lilu + VirtualSMC.
 *
 * Since 0.2.5 no SSDT is needed: EC registers are read and written through
 * macOS's own EC driver (EC0, PNP0C09).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOUserClient.h>         /* clientHasPrivilege (0.5.0) */
#include <IOKit/pwr_mgt/RootDomain.h>      /* registerPrioritySleepWakeInterest */
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/IODeviceTreeSupport.h>   /* gIODTPlane (NVRAM) */
#include <IOKit/hid/IOHIDEventService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <kern/clock.h>

/* 0.3: VirtualSMC plugin (fans + EC temperatures as SMC keys).
 * Needs Lilu and VirtualSMC loaded before this kext. */
#include <Headers/kern_util.hpp>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#include <stdatomic.h>

/* Lilu's logging macros expect these two symbols from every plugin. */
bool ADDPR(debugEnabled) = false;
uint32_t ADDPR(debugPrintDelay) = 0;

#ifndef kIOACPIAddressSpaceIDEmbeddedController
#define kIOACPIAddressSpaceIDEmbeddedController 3
#endif

/* EC register map (from the DSDT, confirmed on the Linux live USB) */
#define EC_FNLOCK   0x04   /* bit 1 = FNLE (Fn-lock + LED) */
#define EC_ACPW     0x0F   /* charger watts */
#define EC_KBLD     0x60   /* 16-bit backlight timeout (s), 0 = never */
#define EC_MUTX     0xAE   /* mic mute LED */
#define EC_LFSV     0xCB   /* 16-bit left fan rpm */
#define EC_RFSV     0xCD   /* 16-bit right fan rpm */
#define EC_KBBL     0xE9   /* backlight level 0/1/2, read only (F3 is handled by the EC) */
#define EC_STAT2    0x51   /* bit 2 BCHG charging, bit 3 BFCG fully charged (not used by the firmware) */
#define EC_SCRS     0xB0   /* charge start threshold % */
#define EC_TCRS     0xB1   /* charge stop threshold % */
/* 0.4: power, power limits, battery details (offsets from the DSDT EC0 field map) */
#define EC_STATUS   0x50   /* bit 0 ACIN, bit 3 DCHG (discharging) */
#define EC_CSPL     0x32   /* STAPM limit the EC asks for (W) */
#define EC_SPPT     0x33   /* slow PPT (W) */
#define EC_FPPT     0x34   /* fast PPT (W) */
#define EC_THST     0x36   /* thermal state used by the limit routines */
#define EC_SNM      0x82   /* 16-bit battery serial */
#define EC_DEC      0x84   /* 16-bit design capacity (mAh) */
#define EC_DEV      0x86   /* 16-bit design voltage (mV) */
#define EC_BTC      0x8C   /* 16-bit battery current (mA) */
#define EC_BTV      0x8E   /* 16-bit battery voltage (mV) */
#define EC_CAP      0x94   /* 16-bit remaining capacity (mAh) */
#define EC_FCC      0x96   /* 16-bit full charge capacity (mAh) */
#define EC_BCT      0x9C   /* 16-bit cycle count */
#define EC_UCPS     0xCF   /* USB-C power source: 0 none, 1 port 1, 2 port 2 */
#define EC_U0VV     0xD0   /* 16-bit port 1 voltage (mV) */
#define EC_U1VV     0xD2   /* 16-bit port 2 voltage (mV) */
#define EC_U0CV     0xD4   /* 16-bit port 1 current (mA) */
#define EC_U1CV     0xD6   /* 16-bit port 2 current (mA) */
#define EC_OKTS     0x63   /* Huawei performance mode: 0 balanced (45 W), 1 performance (54 W, AC only) */

#ifndef kIOACPIMessageDeviceNotification
#define kIOACPIMessageDeviceNotification iokit_family_msg(sub_iokit_acpi, 0x10)
#endif

#define HWSMC_VERSION "0.5.0"

/* ---------------- power button (from PWRBNotify 1.0) ---------------- */

#define GPIO_BASE 0xFED81500ULL
#define GPIO_LEN  0x400
#define IDLE_MS   100           /* poll interval while the button is up  */
#define HELD_MS   20            /* poll interval while the button is down */

/* ---------------- Huawei WMI event codes (from _WED) ---------------- */

#define EV_MICMUTE   0x287      /* Fn+F7 */
#define EV_AIRPLANE  0x289      /* Fn+F9 */
#define EV_HUAWEIKEY 0x28A      /* Fn+F10 */
#define EV_SLOWCHG   0x296      /* probably "slow charger" (seen on Linux) */

/* Apple vendor top-case page: the Globe / fn key */
#define HID_PAGE_APPLE_TOPCASE 0xFF
#define HID_USAGE_FN           0x03

/* Message sent to user-space interest listeners for each Huawei event */
#define kHWSMCMessageEvent iokit_vendor_specific_msg(0x101)

enum GlobeMode { kGlobeOff = 0, kGlobeFnTap = 1, kGlobeHuaweiKey = 2 };

class HuaweiSMCWMI;
static HuaweiSMCWMI *volatile gWMI = nullptr;

/* Per-method call statistics (0.2 diagnostics) */
struct CallStat {
    char     name[12];
    uint32_t ok, fail, lastVal;
    IOReturn lastRet;
    uint64_t lastOkNs;
};
#define MAX_STATS 16

/* ---------------- 0.3: SMC sensor values ----------------
 * VirtualSMC may read keys from inside a spinlock, so readAccess() must not
 * touch ACPI or the EC. The kext refreshes these atomics on its own tick
 * (every 2 s while an app is reading, every 30 s otherwise) and readAccess()
 * only copies the cached value. */
static _Atomic(uint32_t) gFanRpm[2];
static _Atomic(int32_t)  gTempC[2];          /* 0 = DDR (TM0P), 1 = mainboard (Tm0P) */
static _Atomic(uint64_t) gLastSmcRead;       /* uptime of the last SMC read */
static _Atomic(int32_t)  gPowerMw[1];        /* 0.4: PPBR, power drawn from the battery */

static inline void markSmcRead()
{
    uint64_t t;
    clock_get_uptime(&t);
    atomic_store_explicit(&gLastSmcRead, t, memory_order_relaxed);
}

class HWFanKey : public VirtualSMCValue {
    uint8_t index;
protected:
    SMC_RESULT readAccess() override {
        markSmcRead();
        uint32_t rpm = atomic_load_explicit(&gFanRpm[index], memory_order_relaxed);
        *reinterpret_cast<uint32_t *>(data) = VirtualSMCAPI::encodeFlt((float)rpm);   /* 0.4.13: flt */
        return SmcSuccess;
    }
public:
    explicit HWFanKey(uint8_t i) : index(i) {}
};

class HWTempKey : public VirtualSMCValue {
    uint8_t index;
protected:
    SMC_RESULT readAccess() override {
        markSmcRead();
        int32_t c = atomic_load_explicit(&gTempC[index], memory_order_relaxed);
        *reinterpret_cast<uint16_t *>(data) = VirtualSMCAPI::encodeSp(SmcKeyTypeSp78, (double)c);
        return SmcSuccess;
    }
public:
    explicit HWTempKey(uint8_t i) : index(i) {}
};

/* 0.4: power keys, 'flt ' in watts like on real MacBooks */
class HWPowerKey : public VirtualSMCValue {
    uint8_t index;
protected:
    SMC_RESULT readAccess() override {
        markSmcRead();
        int32_t mw = atomic_load_explicit(&gPowerMw[index], memory_order_relaxed);
        *reinterpret_cast<uint32_t *>(data) = VirtualSMCAPI::encodeFlt((float)mw / 1000.0f);
        return SmcSuccess;
    }
public:
    explicit HWPowerKey(uint8_t i) : index(i) {}
};

/* 0.4: one power reading from the EC (the same values Huawei's GPCI/GCVA use) */
struct HWPower {
    uint8_t  src = 0;                 /* UCPS: 0 none, 1 port 1, 2 port 2 */
    uint32_t mv[2] = {0, 0}, ma[2] = {0, 0};
    uint32_t batMv = 0;
    int32_t  batMa = 0;               /* + charging, - discharging */
    int32_t  batMw = 0, sysMw = 0;
    bool     ok = false;
};

static uint64_t nowNs()
{
    uint64_t t;
    clock_get_uptime(&t);                   /* nanoseconds on x86, as in PWRBNotify */
    return t;                               /* NOTE: does not advance during sleep */
}

/* ===================================================================== */
/*                           HuaweiSMCWMI                                 */
/* ===================================================================== */

class HuaweiSMCWMI : public IOHIDEventService {
    OSDeclareDefaultStructors(HuaweiSMCWMI)

    IOACPIPlatformDevice *dev = nullptr;
    IOACPIPlatformDevice *ec  = nullptr;      /* 0.2.3: EC0 (PNP0C09), read directly */
    uint32_t ecFindTries = 0;                 /* 0.2.4: EC0 registers after us; keep looking */
    uint32_t chgStop = 0;                     /* 0.2.5: 0 = charge control off (never writes) */

    /* 0.3: VirtualSMC plugin */
    VirtualSMCAPI::Plugin vsmcPlugin {
        "HuaweiSMC",
        parseModuleVersion("0.5.0"),
        VirtualSMCAPI::Version,
    };
    IONotifier *vsmcNotifier = nullptr;
    bool smcEnabled = true;
    bool smcSubmitted = false;
    uint32_t fanMaxRpm[2] = { 4500, 4400 };   /* measured: ~4480 / ~4320 in performance mode */
    uint32_t cntSensorRefresh = 0;
    void setupSmcKeys();
    void refreshSensors();
    bool readPower(HWPower &p);
    void publishPower();
    void publishBatteryDetails();
    bool wmiCall(uint8_t mfid, uint8_t sfid, uint8_t arg, uint8_t *out, uint32_t outLen, const char *tag);
    static bool vsmcHandler(void *target, void *refCon, IOService *vsmc, IONotifier *notifier);
    uint32_t cntChgApply = 0;
    /* 0.4.3: charge limit kept in NVRAM, so it applies from boot (before login) */
    bool     nvramLoaded = false;
    uint32_t nvramTries = 0;
    int32_t  nvramPending = -1;               /* 0.4.4: limit to save from the tick (kernel context) */
    IORegistryEntry *batteryManager = nullptr;  /* 0.4.6: the fork's SMCBatteryManager (retained) */
    uint64_t bmLastSearchNs = 0;
    void applyChargeLimit(bool force = false);
    bool     chargeArmPending = false;        /* 0.4.10: write once even if unchanged */
    /* 0.4.7: "Charge to Full Now" */
    bool     fullCharge = false;
    uint32_t fullDoneChecks = 0;
    void startFullCharge();
    void endFullCharge(bool full);
    void checkFullCharge();
    int32_t  kbdLevel = -1;                   /* 0.4.7: last backlight level seen */
    uint32_t hudEnabled = 1;                  /* 0.4.9: helper's on-screen indicators setting */
    uint32_t chimeEnabled = 1;                /* 0.4.10: helper's charging sound setting */
    void watchKbdLevel(bool quiet);
    IOReturn setPerfMode(uint32_t on);
    GlobeMode mode = kGlobeFnTap;
    bool diagnostics = false;
    bool fnSync = true;
    bool controls = true;
    bool events = true;
    bool ready = false;

    int32_t  macFKeyMode = -1;        /* last HIDFKeyMode seen from macOS */
    CallStat stats[MAX_STATS] = {};
    IOLock  *statLock = nullptr;
    IOLock  *cpuLock = nullptr;               /* 0.5.0: guards cpuQueue */
    OSArray *cpuQueue = nullptr;              /* 0.5.0: pending CPU tuning requests */
    void publishCpuQueue();
    uint32_t nStats = 0;
    uint32_t cntWakes = 0;
    uint64_t lastWakeNs = 0;
    void record(const char *name, int32_t arg, IOReturn r, uint32_t v);
    void publishCallStats();
    uint32_t cntSyncApply = 0, cntCtl = 0;

    /* Fn-lock tracking */
    int32_t  fnDesired = -1;          /* the state we keep the EC in */
    volatile bool wakePending = false;
    volatile bool wakeEarly = false;
    volatile bool sleepSoon = false;          /* 0.4.11: "will sleep" seen, no wake yet */
    uint32_t sleepSoonTicks = 0;              /*   safety: give up after 30 s awake */
    uint32_t kbdQuietTicks = 0;               /* 0.4.11: no backlight events until 0 */
    volatile bool waking = false;             /* 0.4.12: "will power on" seen, wake not complete */
    uint32_t wakingTicks = 0;                 /*   safety: give up after 60 s */
    uint32_t wakeGraceTicks = 0;
    IONotifier *pmNotifier = nullptr;
    static IOReturn pmHandler(void *target, void *refCon, UInt32 messageType,
                              IOService *provider, void *arg, vm_size_t argSize);
    uint32_t tickCount = 0;

    /* counters */
    uint32_t cntEvents = 0, cntMic = 0, cntAir = 0, cntHuawei = 0,
             cntSlowChg = 0, cntOther = 0, cntGlobe = 0, cntFnFix = 0,
             cntFnResync = 0;
    uint32_t lastEvent = 0;

    bool callInt(const char *name, uint32_t *out, int32_t arg = -1);
    bool ecRead(uint8_t off, uint8_t *v);
    bool ecWrite(uint8_t off, uint8_t v);
    bool ecRead16(uint8_t off, uint32_t *v);
    bool fnGet(uint32_t *state);
    bool fnSet(uint32_t state);
    bool findEC();
    IORegistryEntry *nvramEntry();
    void loadChargeLimitFromNVRAM();
    void saveChargeLimitToNVRAM(uint32_t v);
    void restoreMacOSThresholds();
    void publishMacOSChargeLimit();
    IORegistryEntry *findBatteryManager();
    OSDictionary *macOSChargeLimit();
    void sendGlobe();
    void publishIdentity();
    void publishCounters();
    void publishDiagnostics();
    void handleEvent(uint32_t code);
    int32_t readFKeyMode();
    bool boolProp(const char *key, bool def);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn message(UInt32 type, IOService *provider, void *argument = 0) override;
    IOReturn setProperties(OSObject *properties) override;
    void free() override;

    void sharedTick();                /* called from the power-button timer */

    UInt32 getPrimaryUsagePage() override { return 0x01; }
    UInt32 getPrimaryUsage()     override { return 0x06; }
    UInt32 getReportInterval()   override { return 8000; }
};

#undef super
#define super IOHIDEventService
OSDefineMetaClassAndStructors(HuaweiSMCWMI, IOHIDEventService)

IOService *HuaweiSMCWMI::probe(IOService *provider, SInt32 *score)
{
    IOACPIPlatformDevice *d = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!d) return nullptr;

    /* There are two PNP0C14 devices; only the Huawei one has _UID "HWMI". */
    OSObject *uid = nullptr;
    bool ok = false;
    if (d->evaluateObject("_UID", &uid) == kIOReturnSuccess && uid) {
        OSString *s = OSDynamicCast(OSString, uid);
        ok = s && s->isEqualTo("HWMI");
    }
    if (uid) uid->release();
    if (!ok) return nullptr;

    return super::probe(provider, score);
}

/* 0.2.1: evaluateObject + OSNumber instead of evaluateInteger. After a wake,
 * evaluateInteger returned "success" with 0 even for a method that returns a
 * constant, while evaluateObject (HSEN) kept working. */
bool HuaweiSMCWMI::callInt(const char *name, uint32_t *out, int32_t arg)
{
    if (!dev) return false;
    UInt32 v = 0;
    IOReturn r;
    OSObject *res = nullptr;
    if (arg >= 0) {
        OSNumber *n = OSNumber::withNumber((unsigned long long)arg, 32);
        if (!n) return false;
        OSObject *params[1] = { n };
        r = dev->evaluateObject(name, &res, params, 1);
        n->release();
    } else {
        r = dev->evaluateObject(name, &res);
    }
    if (r == kIOReturnSuccess) {
        OSNumber *num = OSDynamicCast(OSNumber, res);
        if (num) v = num->unsigned32BitValue();
        else     r = kIOReturnBadArgument;         /* not an integer result */
    }
    if (res) res->release();
    record(name, arg, r, v);
    if (r != kIOReturnSuccess) return false;
    *out = v;
    return true;
}

/* ---------------- 0.2.3: direct EC access ----------------
 * After a wake, every value returned by our SSDT methods went bad (plain
 * integers came back 0, later even Packages), while the firmware's own
 * methods kept working. So the kext no longer depends on the SSDT: it reads
 * and writes EC registers through macOS's own EC driver (readAddressSpace /
 * writeAddressSpace on the EC device), the same path ACPI uses. */
bool HuaweiSMCWMI::findEC()
{
    OSDictionary *m = IOService::nameMatching("PNP0C09");
    if (!m) return false;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return false;
    OSObject *o;
    while ((o = it->getNextObject())) {
        IOACPIPlatformDevice *d = OSDynamicCast(IOACPIPlatformDevice, o);
        if (d) { ec = d; ec->retain(); break; }
    }
    it->release();
    if (ec) {
        char path[256];
        int len = sizeof(path);
        if (ec->getPath(path, &len, gIOServicePlane)) setProperty("ec-path", path);
        setProperty("ec-found-after-tries", (unsigned long long)ecFindTries, 32);
        uint8_t tb;
        setProperty("ec-direct", ecRead(EC_ACPW, &tb));
        IOLog("HuaweiSMC: EC found after %u tries\n", ecFindTries);
    }
    return ec != nullptr;
}

bool HuaweiSMCWMI::ecRead(uint8_t off, uint8_t *v)
{
    if (!ec) return false;
    UInt64 val = 0;
    IOACPIAddress a;
    a.addr64 = off;
    IOReturn r = ec->readAddressSpace(&val, kIOACPIAddressSpaceIDEmbeddedController, a, 8, 0, 0);
    record("ECread", -1, r, (uint32_t)(val & 0xFF));
    if (r != kIOReturnSuccess) return false;
    *v = (uint8_t)(val & 0xFF);
    return true;
}

bool HuaweiSMCWMI::ecWrite(uint8_t off, uint8_t v)
{
    if (!ec) return false;
    IOACPIAddress a;
    a.addr64 = off;
    IOReturn r = ec->writeAddressSpace((UInt64)v, kIOACPIAddressSpaceIDEmbeddedController, a, 8, 0, 0);
    record("ECwrite", -1, r, v);
    return r == kIOReturnSuccess;
}

bool HuaweiSMCWMI::ecRead16(uint8_t off, uint32_t *v)
{
    uint8_t lo, hi;
    if (!ecRead(off, &lo) || !ecRead(off + 1, &hi)) return false;
    *v = (uint32_t)lo | ((uint32_t)hi << 8);
    return true;
}

bool HuaweiSMCWMI::fnGet(uint32_t *state)
{
    uint8_t b;
    if (!ecRead(EC_FNLOCK, &b)) return false;
    *state = (b >> 1) & 1;
    return true;
}

bool HuaweiSMCWMI::fnSet(uint32_t state)
{
    uint8_t b;
    if (!ecRead(EC_FNLOCK, &b)) return false;           /* keep the other bits */
    uint8_t nb = state ? (uint8_t)(b | 0x02) : (uint8_t)(b & ~0x02);
    if (nb == b) return true;
    return ecWrite(EC_FNLOCK, nb);
}

void HuaweiSMCWMI::record(const char *name, int32_t arg, IOReturn r, uint32_t v)
{
    char key[12];
    if (arg >= 0) snprintf(key, sizeof(key), "%s%d", name, (int)arg);
    else          snprintf(key, sizeof(key), "%s", name);

    if (!statLock) return;
    IOLockLock(statLock);
    CallStat *st = nullptr;
    for (uint32_t i = 0; i < nStats; i++)
        if (!strncmp(stats[i].name, key, sizeof(key))) { st = &stats[i]; break; }
    if (!st && nStats < MAX_STATS) {
        st = &stats[nStats++];
        strlcpy(st->name, key, sizeof(st->name));
    }
    if (st) {
        st->lastRet = r;
        if (r == kIOReturnSuccess) { st->ok++; st->lastVal = v; st->lastOkNs = nowNs(); }
        else st->fail++;
    }
    IOLockUnlock(statLock);
}

/* "acpi-calls" = { HFNG = "ok=.. fail=.. ret=0x.. val=.. age=..s", ... } */
void HuaweiSMCWMI::publishCallStats()
{
    if (!statLock) return;
    OSDictionary *d = OSDictionary::withCapacity(MAX_STATS);
    if (!d) return;
    uint64_t now = nowNs();
    IOLockLock(statLock);
    for (uint32_t i = 0; i < nStats; i++) {
        char buf[96];
        uint32_t age = stats[i].lastOkNs ? (uint32_t)((now - stats[i].lastOkNs) / 1000000000ULL) : 0xFFFFFFFF;
        snprintf(buf, sizeof(buf), "ok=%u fail=%u ret=0x%x val=%u age=%us",
                 stats[i].ok, stats[i].fail, (unsigned)stats[i].lastRet, stats[i].lastVal, age);
        OSString *str = OSString::withCString(buf);
        if (str) { d->setObject(stats[i].name, str); str->release(); }
    }
    IOLockUnlock(statLock);
    setProperty("acpi-calls", d);
    d->release();
    setProperty("wakes", (unsigned long long)cntWakes, 32);
    setProperty("seconds-since-wake",
                (unsigned long long)(lastWakeNs ? (now - lastWakeNs) / 1000000000ULL : 0), 32);
}


void HuaweiSMCWMI::publishIdentity()
{
    setProperty("PrimaryUsagePage", 0x01, 32);
    setProperty("PrimaryUsage", 0x06, 32);
    setProperty("Built-In", true);
    setProperty("SupportsGlobeKey", true);
    setProperty("Product", "HuaweiSMC Keyboard");

    OSArray *pairs = OSArray::withCapacity(2);
    const uint32_t up[2][2] = { { 0x01, 0x06 }, { HID_PAGE_APPLE_TOPCASE, HID_USAGE_FN } };
    for (int i = 0; pairs && i < 2; i++) {
        OSDictionary *pair = OSDictionary::withCapacity(2);
        OSNumber *page = OSNumber::withNumber(up[i][0], 32);
        OSNumber *usage = OSNumber::withNumber(up[i][1], 32);
        if (pair && page && usage) {
            pair->setObject("DeviceUsagePage", page);
            pair->setObject("DeviceUsage", usage);
            pairs->setObject(pair);
        }
        if (page) page->release();
        if (usage) usage->release();
        if (pair) pair->release();
    }
    if (pairs) {
        setProperty("DeviceUsagePairs", pairs);
        pairs->release();
    }
}

void HuaweiSMCWMI::publishCounters()
{
    setProperty("events-total",      (unsigned long long)cntEvents, 32);
    setProperty("event-last",        (unsigned long long)lastEvent, 32);
    setProperty("events-micmute",    (unsigned long long)cntMic, 32);
    setProperty("events-airplane",   (unsigned long long)cntAir, 32);
    setProperty("events-huaweikey",  (unsigned long long)cntHuawei, 32);
    setProperty("events-slowcharger",(unsigned long long)cntSlowChg, 32);
    setProperty("events-other",      (unsigned long long)cntOther, 32);
    setProperty("globe-sent",        (unsigned long long)cntGlobe, 32);
    setProperty("fnlock-restored",   (unsigned long long)cntFnFix, 32);
    setProperty("fnlock-wake-resync",(unsigned long long)cntFnResync, 32);
    setProperty("fnlock-desired",    (unsigned long long)(fnDesired < 0 ? 0xFF : fnDesired), 32);
    setProperty("fkeymode-macos",    (unsigned long long)(macFKeyMode < 0 ? 0xFF : macFKeyMode), 32);
    setProperty("fnlock-sync-applied",(unsigned long long)cntSyncApply, 32);
    setProperty("controls-applied",  (unsigned long long)cntCtl, 32);
}

void HuaweiSMCWMI::publishDiagnostics()
{
    uint8_t b;
    uint32_t w;
    if (ecRead(EC_FNLOCK, &b)) { setProperty("fnlock-state", (unsigned long long)((b >> 1) & 1), 32);
                                 /* 0.4: FNMD = PC Manager's Fn key priority, shared with Windows */
                                 setProperty("fn-priority", (b & 1) ? "functions" : "hotkeys"); }
    if (ecRead(EC_ACPW, &b))   setProperty("charger-watts", (unsigned long long)b, 32);
    if (ecRead16(EC_LFSV, &w)) setProperty("fan-left-rpm",  (unsigned long long)w, 32);
    if (ecRead16(EC_RFSV, &w)) setProperty("fan-right-rpm", (unsigned long long)w, 32);
    if (ecRead16(EC_KBLD, &w)) setProperty("kbd-backlight-timeout", (unsigned long long)w, 32);
    /* Charge thresholds as the EC holds them (written by the VirtualSMC fork,
     * by PC Manager, or by HWSMC-ChargeLimit when charge control is on). */
    if (ecRead(EC_SCRS, &b))   setProperty("charge-start-pct", (unsigned long long)b, 32);
    if (ecRead(EC_TCRS, &b))   setProperty("charge-stop-pct",  (unsigned long long)b, 32);
    if (ecRead(EC_OKTS, &b))   setProperty("perf-mode", (unsigned long long)b, 32);

    static const struct { const char *name; uint8_t off; } temps[9] = {
        { "cpu", 0x10 }, { "typec1", 0x12 }, { "tcnc", 0x13 }, { "tcgn", 0x15 }, { "tcvn", 0x16 },
        { "ddr", 0x17 }, { "typec2", 0x18 }, { "mainboard", 0x19 }, { "battery", 0xAA } };
    OSDictionary *t = OSDictionary::withCapacity(9);
    for (unsigned i = 0; t && i < 9; i++) {
        if (ecRead(temps[i].off, &b)) {
            OSNumber *c = OSNumber::withNumber((unsigned long long)b, 32);
            if (c) { t->setObject(temps[i].name, c); c->release(); }
        }
    }
    if (t) { setProperty("temperatures-c", t); t->release(); }

    publishPower();
    publishMacOSChargeLimit();
    publishCallStats();
}

/* 0.4.5: pass on the VirtualSMC fork's charge-limit state (SMCBatteryManager
 * "ChargeLimit": what macOS last asked for). The settings pane runs in System
 * Settings' sandboxed pane loader, which may read this kext but not the fork. */
void HuaweiSMCWMI::publishMacOSChargeLimit()
{
    OSDictionary *cl = macOSChargeLimit();
    if (cl) {
        setProperty("macos-charge-limit", cl);
        cl->release();
    }
}

/* 0.4.6: SMCBatteryManager never registers itself as a service, so IOKit
 * matching (which only finds registered services) can't see it, although
 * ioreg lists it. Walk the service plane by class name instead, once, and
 * keep it. If it isn't there, search again at most every 30 s. */
IORegistryEntry *HuaweiSMCWMI::findBatteryManager()
{
    if (batteryManager) return batteryManager;
    uint64_t now = nowNs();
    if (bmLastSearchNs && now - bmLastSearchNs < 30000000000ULL) return nullptr;
    bmLastSearchNs = now;
    IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively);
    if (!it) return nullptr;
    IORegistryEntry *e;
    while ((e = it->getNextObject())) {
        const OSMetaClass *mc = e->getMetaClass();
        if (mc && mc->getClassName() && !strcmp(mc->getClassName(), "SMCBatteryManager")) {
            e->retain();
            batteryManager = e;
            break;
        }
    }
    it->release();
    setProperty("macos-charge-limit-source", batteryManager ? "SMCBatteryManager" : "not found");
    return batteryManager;
}

/* A copy of the fork's "ChargeLimit" dictionary (caller releases), or nullptr. */
OSDictionary *HuaweiSMCWMI::macOSChargeLimit()
{
    IORegistryEntry *bm = findBatteryManager();
    if (!bm) return nullptr;
    OSObject *obj = bm->copyProperty("ChargeLimit");
    OSDictionary *cl = OSDynamicCast(OSDictionary, obj);
    OSDictionary *copy = cl ? OSDictionary::withDictionary(cl) : nullptr;
    if (obj) obj->release();
    return copy;
}

/* 0.4: input / battery / system power. Input = V x I of the USB-C port the
 * EC reports as the power source; battery = V x I, sign from the EC's
 * discharging bit; system = input - power into the battery. */
bool HuaweiSMCWMI::readPower(HWPower &p)
{
    uint8_t b, st = 0;
    uint32_t w;
    if (!ecRead(EC_UCPS, &b)) return false;
    p.src = b;
    if (ecRead16(EC_U0VV, &w)) p.mv[0] = w;
    if (ecRead16(EC_U1VV, &w)) p.mv[1] = w;
    if (ecRead16(EC_U0CV, &w)) p.ma[0] = w;
    if (ecRead16(EC_U1CV, &w)) p.ma[1] = w;
    if (ecRead16(EC_BTV, &w))  p.batMv = w;
    ecRead(EC_STATUS, &st);
    if (ecRead16(EC_BTC, &w)) {
        if (w & 0x8000) p.batMa = (int32_t)w - 0x10000;     /* already signed */
        else            p.batMa = (st & 0x08) ? -(int32_t)w : (int32_t)w;
    }
    /* 0.4.1: UCPS stays 0 while charging, so take the port that has voltage.
     * The port current does not follow the load (128 mA at 20 V under a 40 W
     * load), so it is not used for input power. */
    if (p.src == 0) p.src = p.mv[1] ? 2 : p.mv[0] ? 1 : 0;
    p.batMw = (int32_t)((int64_t)p.batMv * p.batMa / 1000);
    p.sysMw = p.batMw < 0 ? -p.batMw : 0;     /* known on battery only */
    p.ok = true;
    return true;
}

static void dictSetNum(OSDictionary *d, const char *k, long long v)
{
    OSNumber *n = OSNumber::withNumber((unsigned long long)v, 64);
    if (n) { d->setObject(k, n); n->release(); }
}

static void dictSetStr(OSDictionary *d, const char *k, const char *v)
{
    OSString *s = OSString::withCString(v);
    if (s) { d->setObject(k, s); s->release(); }
}

void HuaweiSMCWMI::publishPower()
{
    HWPower p;
    if (readPower(p)) {
        OSDictionary *d = OSDictionary::withCapacity(10);
        if (d) {
            /* The EC's second port (U1) is the upper one on the left side */
            dictSetStr(d, "charger-port", p.src == 2 ? "upper" : p.src == 1 ? "lower" : "none");
            dictSetNum(d, "upper-port-mv", p.mv[1]);
            dictSetNum(d, "lower-port-mv", p.mv[0]);
            dictSetNum(d, "battery-mw", p.batMw);          /* + charging, - discharging */
            if (p.sysMw) dictSetNum(d, "system-mw", p.sysMw);
            dictSetNum(d, "battery-mv", p.batMv);
            dictSetNum(d, "battery-ma", p.batMa);
            setProperty("power", d);
            d->release();
        }
    }
    uint8_t b;
    OSDictionary *l = OSDictionary::withCapacity(4);
    if (l) {
        if (ecRead(EC_CSPL, &b)) dictSetNum(l, "stapm", b);
        if (ecRead(EC_SPPT, &b)) dictSetNum(l, "slow", b);
        if (ecRead(EC_FPPT, &b)) dictSetNum(l, "fast", b);
        if (ecRead(EC_THST, &b)) dictSetNum(l, "thermal-state", b);
        setProperty("fw-power-limits-w", l);
        l->release();
    }
}

/* 0.4: WME1 call with Buffer { MFID, SFID, arg }; copies the returned buffer. */
bool HuaweiSMCWMI::wmiCall(uint8_t mfid, uint8_t sfid, uint8_t arg, uint8_t *out, uint32_t outLen, const char *tag)
{
    uint8_t buf[8] = { mfid, sfid, arg, 0, 0, 0, 0, 0 };
    OSNumber *a0 = OSNumber::withNumber(0ULL, 32);
    OSNumber *a1 = OSNumber::withNumber(0ULL, 32);
    OSData   *a2 = OSData::withBytes(buf, sizeof(buf));
    IOReturn r = kIOReturnNoMemory;
    bool ok = false;
    uint32_t stat = 0xFFFFFFFF;
    if (a0 && a1 && a2 && dev) {
        OSObject *params[3] = { a0, a1, a2 };
        OSObject *res = nullptr;
        r = dev->evaluateObject("WME1", &res, params, 3);
        OSArray *pkg = OSDynamicCast(OSArray, res);
        OSData *data = pkg && pkg->getCount() >= 2 ? OSDynamicCast(OSData, pkg->getObject(1)) : nullptr;
        if (data && data->getLength() >= 1) {
            const uint8_t *src = (const uint8_t *)data->getBytesNoCopy();
            stat = src[0];
            uint32_t n = data->getLength() < outLen ? data->getLength() : outLen;
            bzero(out, outLen);
            memcpy(out, src, n);
            ok = (stat == 0);
        }
        if (res) res->release();
    }
    if (a0) a0->release();
    if (a1) a1->release();
    if (a2) a2->release();
    record(tag, -1, r, stat);
    return ok;
}

/* 0.4: battery details. Basic values from the EC; cell voltages, state of
 * health and the name through Huawei's GBAI (WMI 2/0x0C), as PC Manager reads
 * them. Only on request (HWSMC-Refresh), never on a timer. */
void HuaweiSMCWMI::publishBatteryDetails()
{
    OSDictionary *d = OSDictionary::withCapacity(16);
    if (!d) return;
    uint32_t w;
    uint32_t design = 0, full = 0;
    if (ecRead16(EC_DEC, &w)) { design = w; dictSetNum(d, "design-mah", w); }
    if (ecRead16(EC_FCC, &w)) { full = w;   dictSetNum(d, "full-charge-mah", w); }
    if (ecRead16(EC_CAP, &w)) dictSetNum(d, "remaining-mah", w);
    if (design && full) dictSetNum(d, "health-pct", (long long)full * 100 / design);
    if (ecRead16(EC_BCT, &w)) dictSetNum(d, "cycles", w);
    if (ecRead16(EC_DEV, &w)) dictSetNum(d, "design-mv", w);
    if (ecRead16(EC_SNM, &w)) dictSetNum(d, "serial", w);
    uint8_t out[48];
    /* 0.4.2: manufacture date from Huawei's GBAI (SBS format); EC 0x88 was not it.
     * Shown only if it decodes to a plausible date. */
    if (wmiCall(0x02, 0x0C, 0x04, out, sizeof(out), "GBAIdate")) {
        uint32_t v = (uint32_t)out[1] | ((uint32_t)out[2] << 8);
        uint32_t y = 1980 + (v >> 9), m = (v >> 5) & 0x0F, dd = v & 0x1F;
        if (y >= 2015 && y <= 2035 && m >= 1 && m <= 12 && dd >= 1) {
            char date[16];
            snprintf(date, sizeof(date), "%04u-%02u-%02u", y, m, dd);
            dictSetStr(d, "manufactured", date);
        } else {
            dictSetNum(d, "manufactured-raw", v);      /* to decode by hand if needed */
        }
    }
    if (wmiCall(0x02, 0x0C, 0x0A, out, sizeof(out), "GBAIcells")) {
        OSArray *cells = OSArray::withCapacity(4);
        for (unsigned i = 0; cells && i < 4; i++) {
            uint32_t mv = (uint32_t)out[1 + 2 * i] | ((uint32_t)out[2 + 2 * i] << 8);
            if (!mv) continue;                            /* 3-cell pack: slot 4 is empty */
            OSNumber *n = OSNumber::withNumber((unsigned long long)mv, 32);
            if (n) { cells->setObject(n); n->release(); }
        }
        if (cells) { d->setObject("cells-mv", cells); cells->release(); }
    }
    if (wmiCall(0x02, 0x0C, 0x0B, out, sizeof(out), "GBAIsoh"))
        dictSetNum(d, "health-fw", (uint32_t)out[1] | ((uint32_t)out[2] << 8));
    if (wmiCall(0x02, 0x0C, 0x06, out, sizeof(out), "GBAIname")) {
        char name[33];
        unsigned n = 0;
        for (unsigned i = 0; i < 32; i++) {
            uint8_t c = out[1 + i];
            if (!c) break;
            if (c >= 0x20 && c < 0x7F) name[n++] = (char)c;
        }
        name[n] = 0;
        if (n) dictSetStr(d, "name", name);
    }
    setProperty("battery-details", d);
    d->release();
}

void HuaweiSMCWMI::sendGlobe()
{
    AbsoluteTime ts;
    clock_get_uptime(reinterpret_cast<uint64_t *>(&ts));
    dispatchKeyboardEvent(ts, HID_PAGE_APPLE_TOPCASE, HID_USAGE_FN, 1, 0);
    IOSleep(15);
    clock_get_uptime(reinterpret_cast<uint64_t *>(&ts));
    dispatchKeyboardEvent(ts, HID_PAGE_APPLE_TOPCASE, HID_USAGE_FN, 0, 0);
    cntGlobe++;
}

void HuaweiSMCWMI::handleEvent(uint32_t code)
{
    cntEvents++;
    lastEvent = code;
    switch (code) {
        case EV_MICMUTE:  cntMic++; break;
        case EV_AIRPLANE: cntAir++; break;
        case EV_SLOWCHG:  cntSlowChg++; break;
        case EV_HUAWEIKEY:
            cntHuawei++;
            if (mode == kGlobeHuaweiKey) sendGlobe();
            break;
        default: cntOther++; break;
    }
    IOLog("HuaweiSMC: event 0x%x\n", code);
    publishCounters();
    if (events)
        messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)code, 0);
}

IOReturn HuaweiSMCWMI::message(UInt32 type, IOService *provider, void *argument)
{
    if (type == kIOACPIMessageDeviceNotification && ready) {
        uint32_t notifyVal = argument ? *(UInt32 *)argument : 0;
        if (notifyVal == 0xA0) {
            uint32_t code = 0;
            if (callInt("_WED", &code, 0xA0))
                handleEvent(code);
        }
        return kIOReturnSuccess;
    }
    return super::message(type, provider, argument);
}

/* macOS writes its keyboard settings into our "HIDEventServiceProperties".
 * HIDFKeyMode 1 = "Use F1, F2, etc. as standard function keys" (EC Fn-lock 0),
 * HIDFKeyMode 0 = media keys first (EC Fn-lock 1). Returns -1 if unknown. */
int32_t HuaweiSMCWMI::readFKeyMode()
{
    int32_t v = -1;
    OSObject *o = copyProperty("HIDEventServiceProperties");
    OSDictionary *d = OSDynamicCast(OSDictionary, o);
    if (d) {
        OSNumber *n = OSDynamicCast(OSNumber, d->getObject("HIDFKeyMode"));
        if (n) v = n->unsigned32BitValue() ? 1 : 0;
    }
    if (o) o->release();
    if (v < 0) {
        o = copyProperty("HIDFKeyMode");
        OSNumber *n = OSDynamicCast(OSNumber, o);
        if (n) v = n->unsigned32BitValue() ? 1 : 0;
        if (o) o->release();
    }
    return v;
}

/* Runs every power-button tick (100 ms idle, 20 ms while the button is held). */
void HuaweiSMCWMI::sharedTick()
{
    if (!ready) return;
    tickCount++;

    if (!ec && (tickCount % 10) == 0 && ecFindTries < 600) {   /* every 1 s for up to 10 min */
        ecFindTries++;
        if (findEC() && diagnostics) publishDiagnostics();
    }
    if (nvramPending >= 0 && (nvramLoaded || nvramTries >= 60)) {
        uint32_t v = (uint32_t)nvramPending;
        nvramPending = -1;
        saveChargeLimitToNVRAM(v);
    }
    if (!nvramLoaded && (tickCount % 10) == 3 && nvramTries < 60) {   /* every 1 s for up to 60 s */
        nvramTries++;
        loadChargeLimitFromNVRAM();
    }
    uint64_t now = nowNs();
    bool changed = false;

    /* 0.2.5: wakes come from macOS power notifications (the old clock-gap
     * check also fired when the clock was set after boot). For 2 s after a
     * wake, an Fn-lock change is restored quietly (no Globe). */
    if (wakeEarly) {
        wakeEarly = false;
        wakeGraceTicks = 20;
        sleepSoon = false;
        waking = true;                           /* 0.4.12: quiet until the wake is complete */
        wakingTicks = 0;
        kbdQuietTicks = 50;
    }
    if (wakePending) {
        wakePending = false;
        wakeGraceTicks = 20;
        sleepSoon = false;
        waking = false;
        kbdQuietTicks = 50;                      /* 0.4.11: 5 s after the wake is complete */
        cntWakes++;
        lastWakeNs = now;
        chargeArmPending = true;                 /* 0.4.10: re-arm the EC after every wake */
        IOLog("HuaweiSMC: wake (#%u)\n", cntWakes);
        if (diagnostics) publishDiagnostics();   /* snapshot right after wake */
        changed = true;
    }
    bool resumed = wakeGraceTicks > 0;
    if (wakeGraceTicks) wakeGraceTicks--;

    /* 1. Follow macOS's function-key setting (no EC access unless it changes). */
    if (fnSync) {
        int32_t fk = readFKeyMode();
        if (fk >= 0 && fk != macFKeyMode) {
            macFKeyMode = fk;
            int32_t want = fk ? 0 : 1;
            if (want != fnDesired) {
                fnDesired = want;
                fnSet((uint32_t)fnDesired);               /* write now, so FnTap won't see a "tap" */
                cntSyncApply++;
            }
            changed = true;
        }
        /* Without FnTap nobody reads the bit, so re-apply once after sleep. */
        if (resumed && mode != kGlobeFnTap && fnDesired >= 0) {
            fnSet((uint32_t)fnDesired);
            cntFnResync++;
            changed = true;
        }
    }

    /* 2. Fn tap = Globe: watch the Fn-lock bit and put it back. */
    if (mode == kGlobeFnTap) {
        uint32_t fn = 0xFF;
        if (fnGet(&fn)) {
            if (fnDesired < 0) {
                fnDesired = (int32_t)fn;              /* adopt the boot state */
                changed = true;
            } else if ((int32_t)fn != fnDesired) {
                fnSet((uint32_t)fnDesired);
                if (resumed) {
                    cntFnResync++;                    /* EC changed it over sleep: no Globe */
                } else {
                    cntFnFix++;
                    sendGlobe();                      /* a lone Fn tap */
                }
                changed = true;
            }
        }
    }

    if (changed) publishCounters();

    /* 0.4.7: F3 changes the backlight inside the EC with no event: look every
     * 500 ms (one EC byte, on this tick that runs anyway) */
    if (sleepSoon && ++sleepSoonTicks > 1200) sleepSoon = false;  /* sleep didn't happen (2 min) */
    if (waking && ++wakingTicks > 600) waking = false;            /* wake never completed (60 s) */
    if (kbdQuietTicks) kbdQuietTicks--;
    if (ec && (tickCount % 5) == 2) watchKbdLevel(sleepSoon || waking || kbdQuietTicks > 0 || resumed);

    if (diagnostics && (tickCount % 50) == 1)
        publishDiagnostics();

    /* 0.3: SMC sensors. Every 2 s while an app read a key in the last 10 s,
     * otherwise every 30 s (so a fresh value is ready when an app opens). */
    if (smcSubmitted && ec) {
        uint64_t last = atomic_load_explicit(&gLastSmcRead, memory_order_relaxed);
        bool active = last && (now - last) < 10000000000ULL;
        uint32_t period = active ? 20 : 300;
        if (cntSensorRefresh == 0 || (tickCount % period) == 7) refreshSensors();
    }

    /* Optional charge control: re-apply every 5 s if something else changed it */
    if (chgStop && (tickCount % 50) == 25) {
        if (fullCharge) checkFullCharge();
        if (ec) {
            applyChargeLimit(chargeArmPending);  /* forced once at startup and after each wake */
            chargeArmPending = false;
        }
    }
}

/* 0.5.0: publishes a copy of the CPU request queue (call with cpuLock held) */
void HuaweiSMCWMI::publishCpuQueue()
{
    OSArray *copy = cpuQueue ? OSArray::withArray(cpuQueue) : OSArray::withCapacity(1);
    if (copy) { setProperty("cpu-requests", copy); copy->release(); }
}

/* User space (hwsmc tool / helper) sets controls through setProperties. */
IOReturn HuaweiSMCWMI::setProperties(OSObject *properties)
{
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (d && ready && controls && ec) {
        bool handled = false;
        IOReturn ret = kIOReturnSuccess;
        OSObject *o;

        if ((o = d->getObject("HWSMC-MicLED"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            OSBoolean *b = OSDynamicCast(OSBoolean, o);
            if (n || b) {
                uint32_t on = n ? (n->unsigned32BitValue() ? 1 : 0) : (b->isTrue() ? 1 : 0);
                ecWrite(EC_MUTX, (uint8_t)on);
                setProperty("mic-led", (unsigned long long)on, 32);
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-Perf"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n && n->unsigned32BitValue() <= 1) {
                IOReturn pr = setPerfMode(n->unsigned32BitValue());
                if (pr != kIOReturnSuccess) ret = pr;
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-ChargeLimit"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            uint32_t v = n ? n->unsigned32BitValue() : 0xFFFFFFFF;
            if (v == 0 || (v >= 50 && v <= 100)) {
                bool changedLimit = (v != chgStop);
                if (fullCharge && changedLimit) {          /* a new limit replaces "charge to full" */
                    fullCharge = false;
                    setProperty("charge-to-full", (unsigned long long)0, 32);
                    setProperty("charge-to-full-status", "ended: charge limit changed");
                    if (events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)0xC004, 0);
                }
                chgStop = v;                    /* 0 = off: stop enforcing, write nothing */
                setProperty("charge-control", (unsigned long long)v, 32);
                if (v) applyChargeLimit(true);              /* 0.4.10: always a real write */
                else if (changedLimit) restoreMacOSThresholds();   /* writes unconditionally */
                if (changedLimit) {
                    /* 0.4.4: NVRAM writes are refused in the caller's context
                     * (System Settings' pane loader isn't privileged): the
                     * tick saves it, running as the kernel. */
                    nvramPending = (int32_t)v;
                    setProperty("charge-limit-store", "saving");
                    /* 0.4.3: tell the helper, so its fallback copy follows
                     * changes made from System Settings */
                    if (events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)0xC001, 0);
                }
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-ChargeToFull"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            uint32_t v = n ? n->unsigned32BitValue() : 0xFFFFFFFF;
            if (v == 1) {
                if (chgStop >= 50 && chgStop < 100) startFullCharge();
                else ret = kIOReturnNotPermitted;     /* no custom limit to lift */
                cntCtl++;
            } else if (v == 0) {
                if (fullCharge) endFullCharge(false);
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-HUD"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n && n->unsigned32BitValue() <= 1) {
                uint32_t v = n->unsigned32BitValue();
                bool changed = (v != hudEnabled);
                hudEnabled = v;
                setProperty("hud-enabled", (unsigned long long)v, 32);
                if (changed && events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)(0xC020 + v), 0);
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-Chime"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n && n->unsigned32BitValue() <= 1) {
                uint32_t v = n->unsigned32BitValue();
                bool changed = (v != chimeEnabled);
                chimeEnabled = v;
                setProperty("chime-enabled", (unsigned long long)v, 32);
                if (changed && events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)(0xC030 + v), 0);
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-HelperRequest"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n && n->unsigned32BitValue() >= 1 && n->unsigned32BitValue() <= 0xFF) {
                if (events) messageClients(kHWSMCMessageEvent,
                                           (void *)(uintptr_t)(0xC100 + n->unsigned32BitValue()), 0);
                else ret = kIOReturnNotReady;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-CPURequest"))) {
            /* 0.5.0: queued for the root process (hwsmc-cpud) */
            handled = true;
            OSString *str = OSDynamicCast(OSString, o);
            if (!str || str->getLength() == 0 || str->getLength() > 16384 || !cpuQueue || !cpuLock) {
                ret = kIOReturnBadArgument;
            } else {
                bool queued = false;
                IOLockLock(cpuLock);
                if (cpuQueue->getCount() < 16) {
                    OSString *copy = OSString::withString(str);
                    if (copy) { queued = cpuQueue->setObject(copy); copy->release(); }
                    publishCpuQueue();
                }
                IOLockUnlock(cpuLock);
                if (!queued) ret = kIOReturnNoSpace;
                else if (events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)0xC200, 0);
            }
        }
        if ((o = d->getObject("HWSMC-CPURequestDone"))) {
            /* 0.5.0: the root process removes the requests it has handled */
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (!IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator)) {
                ret = kIOReturnNotPrivileged;
            } else if (!n || !cpuQueue || !cpuLock) {
                ret = kIOReturnBadArgument;
            } else {
                IOLockLock(cpuLock);
                uint32_t k = n->unsigned32BitValue();
                while (k-- > 0 && cpuQueue->getCount() > 0) cpuQueue->removeObject(0);
                publishCpuQueue();
                IOLockUnlock(cpuLock);
            }
        }
        if ((o = d->getObject("HWSMC-CPUStatus"))) {
            /* 0.5.0: the root process's state, for the settings pane */
            handled = true;
            OSString *str = OSDynamicCast(OSString, o);
            if (!IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator)) {
                ret = kIOReturnNotPrivileged;
            } else if (!str || str->getLength() > 65536) {
                ret = kIOReturnBadArgument;
            } else {
                setProperty("cpu-status", str);
            }
        }
        if ((o = d->getObject("HWSMC-FnPriority"))) {
            /* 0.4: PC Manager's "Prioritise functions / hotkeys" (FNMD, EC 0x04
             * bit 0), through Huawei's own SFRS (WMI 4/7: 1 hotkeys, 2 functions).
             * The EC keeps it, and PC Manager reads it back in Windows. */
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            uint8_t out[8];
            if (n && n->unsigned32BitValue() <= 1) {
                if (!wmiCall(0x04, 0x07, (uint8_t)(n->unsigned32BitValue() ? 2 : 1), out, sizeof(out), "SFRS"))
                    ret = kIOReturnError;
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if (d->getObject("HWSMC-ECDump")) {
            /* 0.4.1: read-only dump of all 256 EC bytes, on request only */
            handled = true;
            uint8_t dump[256];
            for (unsigned i = 0; i < 256; i++)
                if (!ecRead((uint8_t)i, &dump[i])) dump[i] = 0;
            OSData *od = OSData::withBytes(dump, sizeof(dump));
            if (od) { setProperty("ec-dump", od); od->release(); }
        }
        if ((o = d->getObject("HWSMC-Refresh"))) {
            /* One-shot snapshot (works with Diagnostics off; publishDiagnostics()
             * runs below because handled is set). 0.4.3: value 2 also reads the
             * battery details (3 WMI calls); value 1 only the EC values, for the
             * settings pane's 2 s refresh. */
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (!n || n->unsigned32BitValue() >= 2) publishBatteryDetails();
        }
        if ((o = d->getObject("HWSMC-HelperPID"))) {
            /* 0.4.3: the helper announces itself; the settings pane shows its state */
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n) setProperty("helper-pid", (unsigned long long)n->unsigned32BitValue(), 32);
        }
        if ((o = d->getObject("HWSMC-KbdTimeout"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            uint32_t v = n ? n->unsigned32BitValue() : 0xFFFFFFFF;
            /* only the values PC Manager itself uses */
            if (v == 0 || v == 5 || v == 10 || v == 15 || v == 30 || v == 60 || v == 300) {
                ecWrite(EC_KBLD, (uint8_t)(v & 0xFF));
                ecWrite(EC_KBLD + 1, (uint8_t)(v >> 8));
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if (handled) {
            publishCounters();
            publishDiagnostics();
            return ret;
        }
    }
    return super::setProperties(properties);
}

/* SMC keys (sorted afterwards, as VirtualSMC requires):
 *   FNum  ui8   2
 *   F0Ac  flt   left fan rpm     F1Ac  flt   right fan rpm
 *   F0Mn  flt   0                F1Mn  flt   0      (the fans can stop)
 *   F0Mx  flt   FanMaxRPMLeft    F1Mx  flt   FanMaxRPMRight
 *   F0Tg  flt   = F0Ac           F1Tg  flt   = F1Ac (the EC sets the speed)
 *   F0Md  ui8   0 (auto)         F1Md  ui8   0
 *   TM0P  sp78  DDR (EC 0x17)    Tm0P  sp78  mainboard (EC 0x19)
 *   PPBR  flt  battery power (W, 0.4)
 *   QCLV, QILV  ui8   0     SPHT, SPH0  ui16  0     (0.4.14, real-Mac idle values)
 *   MSAc, MSAg  fp88  0     MSAf  fp6a  0     MSXA  ch8*  "MSAf"
 * CPU (TC*), battery (TB*) and GPU temperatures are left to the plugins
 * that already publish them (AMDRyzenCPUPowerManagement, SMCBatteryManager,
 * SMCRadeonSensors). */
void HuaweiSMCWMI::setupSmcKeys()
{
    using namespace VirtualSMCAPI;
    addKey(SMC_MAKE_IDENTIFIER('F','N','u','m'), vsmcPlugin.data,
           valueWithUint8(2, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    for (uint8_t i = 0; i < 2; i++) {
        char d = (char)('0' + i);
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'A', 'c'), vsmcPlugin.data,
               valueWithFlt(0, new HWFanKey(i)));
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'M', 'd'), vsmcPlugin.data,
               valueWithUint8(0, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'M', 'n'), vsmcPlugin.data,
               valueWithFlt(0, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'M', 'x'), vsmcPlugin.data,
               valueWithFlt((float)fanMaxRpm[i], nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'T', 'g'), vsmcPlugin.data,
               valueWithFlt(0, new HWFanKey(i)));
    }
    /* 0.4: PPBR battery power in W (+ = drawn from the battery). 0.4.1: PDTR
     * and PSTR removed until a real charger input reading is found. */
    addKey(SMC_MAKE_IDENTIFIER('P','P','B','R'), vsmcPlugin.data, valueWithFlt(0, new HWPowerKey(0)));
    addKey(SMC_MAKE_IDENTIFIER('T','M','0','P'), vsmcPlugin.data,
           valueWithSp(0, SmcKeyTypeSp78, new HWTempKey(0)));
    addKey(SMC_MAKE_IDENTIFIER('T','m','0','P'), vsmcPlugin.data,
           valueWithSp(0, SmcKeyTypeSp78, new HWTempKey(1)));
    /* 0.4.14: keys powermetrics asks for, as on real T2 MacBooks (read-only) */
    const SMC_KEY_ATTRIBUTES ro = SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ;
    addKey(SMC_MAKE_IDENTIFIER('Q','C','L','V'), vsmcPlugin.data, valueWithUint8(0, nullptr, ro));
    addKey(SMC_MAKE_IDENTIFIER('Q','I','L','V'), vsmcPlugin.data, valueWithUint8(0, nullptr, ro));
    addKey(SMC_MAKE_IDENTIFIER('S','P','H','T'), vsmcPlugin.data, valueWithUint16(0, nullptr, ro));
    addKey(SMC_MAKE_IDENTIFIER('S','P','H','0'), vsmcPlugin.data, valueWithUint16(0, nullptr, ro));
    addKey(SMC_MAKE_IDENTIFIER('M','S','A','c'), vsmcPlugin.data, valueWithFp(0, SmcKeyTypeFp88, nullptr, ro));
    addKey(SMC_MAKE_IDENTIFIER('M','S','A','g'), vsmcPlugin.data, valueWithFp(0, SmcKeyTypeFp88, nullptr, ro));
    addKey(SMC_MAKE_IDENTIFIER('M','S','A','f'), vsmcPlugin.data, valueWithFp(0, SmcKeyTypeFp6a, nullptr, ro));
    static const SMC_DATA msxa[4] = { 'M', 'S', 'A', 'f' };
    addKey(SMC_MAKE_IDENTIFIER('M','S','X','A'), vsmcPlugin.data,
           valueWithData(msxa, sizeof(msxa), SmcKeyTypeCh8s, nullptr, ro));
    qsort(const_cast<VirtualSMCKeyValue *>(vsmcPlugin.data.data()), vsmcPlugin.data.size(),
          sizeof(VirtualSMCKeyValue), VirtualSMCKeyValue::compare);
    setProperty("smc-keys", (unsigned long long)vsmcPlugin.data.size(), 32);
}

bool HuaweiSMCWMI::vsmcHandler(void *target, void *refCon, IOService *vsmc, IONotifier *notifier)
{
    HuaweiSMCWMI *self = static_cast<HuaweiSMCWMI *>(target);
    if (!self || !vsmc) return false;
    IOReturn r = vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin, true, self, &self->vsmcPlugin, nullptr, nullptr);
    self->smcSubmitted = (r == kIOReturnSuccess);
    self->setProperty("smc-submitted", self->smcSubmitted);
    self->setProperty("smc-submit-ret", (unsigned long long)(uint32_t)r, 32);
    IOLog("HuaweiSMC: VirtualSMC plugin submit -> 0x%x\n", r);
    return self->smcSubmitted;
}

/* Fans + the two SMC temperatures (6 EC byte reads) + power (0.4, 14 more). */
void HuaweiSMCWMI::refreshSensors()
{
    uint32_t w;
    uint8_t b;
    if (ecRead16(EC_LFSV, &w)) atomic_store_explicit(&gFanRpm[0], w, memory_order_relaxed);
    if (ecRead16(EC_RFSV, &w)) atomic_store_explicit(&gFanRpm[1], w, memory_order_relaxed);
    if (ecRead(0x17, &b))      atomic_store_explicit(&gTempC[0], (int32_t)b, memory_order_relaxed);
    if (ecRead(0x19, &b))      atomic_store_explicit(&gTempC[1], (int32_t)b, memory_order_relaxed);
    HWPower p;
    if (readPower(p)) {
        /* 0.4.2: like a real Mac, only power drawn from the battery; 0 while charging */
        atomic_store_explicit(&gPowerMw[0], p.batMw < 0 ? -p.batMw : 0, memory_order_relaxed);
    }
    cntSensorRefresh++;
}

/* 0.3.3: Huawei performance mode, through the firmware's own STUB method
 * (WME1 with Buffer { MFID 4, SFID 0x0F, on/off }), the same call PC Manager
 * makes. Firmware methods keep working after a wake (only OpenCore-injected
 * SSDT methods broke). The firmware then applies its own APU power limit:
 * 45 W balanced, 54 W performance. It refuses on battery (event 0x2A6). */
IOReturn HuaweiSMCWMI::setPerfMode(uint32_t on)
{
    uint8_t buf[8] = { 0x04, 0x0F, (uint8_t)(on ? 1 : 0), 0, 0, 0, 0, 0 };
    OSNumber *a0 = OSNumber::withNumber(0ULL, 32);
    OSNumber *a1 = OSNumber::withNumber(0ULL, 32);
    OSData   *a2 = OSData::withBytes(buf, sizeof(buf));
    IOReturn r = kIOReturnNoMemory;
    uint32_t stat = 0xFFFFFFFF;
    if (a0 && a1 && a2 && dev) {
        OSObject *params[3] = { a0, a1, a2 };
        OSObject *res = nullptr;
        r = dev->evaluateObject("WME1", &res, params, 3);
        OSArray *pkg = OSDynamicCast(OSArray, res);
        if (pkg && pkg->getCount() >= 2) {
            OSData *out = OSDynamicCast(OSData, pkg->getObject(1));
            if (out && out->getLength() >= 1)
                stat = ((const uint8_t *)out->getBytesNoCopy())[0];
        }
        if (res) res->release();
    }
    if (a0) a0->release();
    if (a1) a1->release();
    if (a2) a2->release();
    record("STUB", -1, r, stat);
    uint8_t b;
    if (ecRead(EC_OKTS, &b)) setProperty("perf-mode", (unsigned long long)b, 32);
    IOLog("HuaweiSMC: performance mode %s -> ret 0x%x stat %u\n", on ? "on" : "off", r, stat);
    return r;
}

/* Optional charge control (off unless the user sets a limit with hwsmc).
 * Rules (same as the CHLS v7.2 logic): stop 50..100, start = stop - 5,
 * stop 100 -> 95/100 (Huawei fixed-100 mode). Never 0/0: that switches the
 * EC to Huawei's smart mode (40/70). Writes start first, then stop, like SBTT. */
/* 0.4.3: the optional charge limit is stored in an NVRAM variable of our own
 * GUID, so it is applied from boot, before anyone logs in, and survives
 * restarts. If the firmware or OpenCore does not keep NVRAM, the helper still
 * re-applies its saved copy at login (fallback). */
#define HWSMC_NVRAM_LIMIT "8C3F5E2A-4B1D-4E7A-9F60-48574D534D43:hwsmc-charge-limit"

IORegistryEntry *HuaweiSMCWMI::nvramEntry()
{
    return IORegistryEntry::fromPath("/options", gIODTPlane);   /* retained, or nullptr */
}

void HuaweiSMCWMI::loadChargeLimitFromNVRAM()
{
    IORegistryEntry *nv = nvramEntry();
    if (!nv) return;                                   /* not published yet: retried on the tick */
    nvramLoaded = true;
    const OSSymbol *key = OSSymbol::withCString(HWSMC_NVRAM_LIMIT);
    OSObject *obj = key ? nv->copyProperty(key) : nullptr;
    OSData *data = OSDynamicCast(OSData, obj);
    uint32_t v = 0;
    if (data && data->getLength() >= 1) v = ((const uint8_t *)data->getBytesNoCopy())[0];
    if (v >= 50 && v <= 100) {
        chgStop = v;
        setProperty("charge-control", (unsigned long long)v, 32);
        setProperty("charge-limit-store", "nvram (restored at boot)");
        chargeArmPending = true;                       /* 0.4.10: the tick writes it once, forced */
        IOLog("HuaweiSMC: charge limit %u%% restored from NVRAM\n", v);
    } else {
        setProperty("charge-limit-store", "none");
    }
    if (obj) obj->release();
    if (key) key->release();
    nv->release();
}

void HuaweiSMCWMI::saveChargeLimitToNVRAM(uint32_t v)
{
    IORegistryEntry *nv = nvramEntry();
    const OSSymbol *key = OSSymbol::withCString(HWSMC_NVRAM_LIMIT);
    bool ok = false;
    if (nv && key) {
        if (v == 0) {
            nv->removeProperty(key);
            OSObject *chk = nv->copyProperty(key);
            ok = (chk == nullptr);
            if (chk) chk->release();
        } else {
            uint8_t b = (uint8_t)v;
            OSData *data = OSData::withBytes(&b, 1);
            ok = data && nv->setProperty(key, data);
            if (data) data->release();
        }
    }
    setProperty("charge-limit-store", ok ? (v ? "nvram" : "none") : "nvram write failed (helper keeps it)");
    IOLog("HuaweiSMC: charge limit %u%% -> NVRAM %s\n", v, ok ? "ok" : "failed");
    if (key) key->release();
    if (nv) nv->release();
}

/* 0.4.4: when the custom limit is turned off, put back what macOS wants
 * instead of leaving the EC at the custom thresholds: the VirtualSMC fork
 * publishes macOS's last request (SMCBatteryManager "ChargeLimit"
 * LastRequestLimit). A held limit L means L-5 / L, anything else 95/100 (the
 * fork's "no limit" setting). Never 0/0 (that would select Huawei's smart mode). */
void HuaweiSMCWMI::restoreMacOSThresholds()
{
    uint32_t limit = 0;
    OSDictionary *cl = macOSChargeLimit();
    OSNumber *req = cl ? OSDynamicCast(OSNumber, cl->getObject("LastRequestLimit")) : nullptr;
    if (req) limit = req->unsigned32BitValue();
    if (cl) cl->release();
    uint8_t start = 95, stop = 100;
    if (limit >= 50 && limit < 100) { start = (uint8_t)(limit - 5); stop = (uint8_t)limit; }
    if (ecWrite(EC_SCRS, start) && ecWrite(EC_TCRS, stop)) {
        setProperty("charge-start-pct", (unsigned long long)start, 32);
        setProperty("charge-stop-pct",  (unsigned long long)stop, 32);
    }
    IOLog("HuaweiSMC: custom limit off, thresholds back to %u/%u (macOS request %u)\n", start, stop, limit);
}

/* 0.4.7: "Charge to Full Now". The custom limit stays set (charge-control
 * and NVRAM are untouched); only the EC thresholds go to 95/100 until the
 * battery is full or the charger is unplugged. Events to the helper:
 * 0xC002 started, 0xC003 ended full, 0xC004 ended otherwise. */
void HuaweiSMCWMI::startFullCharge()
{
    bool was = fullCharge;
    fullCharge = true;
    fullDoneChecks = 0;
    setProperty("charge-to-full", (unsigned long long)1, 32);
    applyChargeLimit(true);
    IOLog("HuaweiSMC: charging to full once (limit %u%% resumes afterwards)\n", chgStop);
    if (!was && events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)0xC002, 0);
}

void HuaweiSMCWMI::endFullCharge(bool full)
{
    fullCharge = false;
    fullDoneChecks = 0;
    setProperty("charge-to-full", (unsigned long long)0, 32);
    setProperty("charge-to-full-status", full ? "done: battery full" : "ended: unplugged or cancelled");
    applyChargeLimit(true);
    IOLog("HuaweiSMC: charge to full %s, limit %u%% back on\n", full ? "done" : "ended", chgStop);
    if (events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)(full ? 0xC003 : 0xC004), 0);
}

/* Every 5 s while charging to full: stop on unplug, or once the battery is
 * full. "Full" is any of: the EC's fully-charged bit (0x51 bit 3), remaining
 * = full charge capacity, or 95% or more (where the VirtualSMC fork tells
 * macOS "fully charged") with no charge current for a minute: the charger
 * often finishes a little short of the nominal capacity. */
void HuaweiSMCWMI::checkFullCharge()
{
    uint8_t st = 0, st2 = 0;
    if (ecRead(EC_STATUS, &st) && !(st & 0x01)) { endFullCharge(false); return; }
    uint32_t cap = 0, fcc = 0;
    if (!ecRead16(EC_CAP, &cap) || !ecRead16(EC_FCC, &fcc) || fcc == 0) return;
    bool bfcg = ecRead(EC_STAT2, &st2) && (st2 & 0x08);
    HWPower p;
    bool idle = readPower(p) && p.batMa <= 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%u%%, %d mA, ec-full %u, idle %u/12",
             cap * 100 / fcc, p.batMa, bfcg ? 1 : 0, fullDoneChecks);
    setProperty("charge-to-full-status", buf);
    if (bfcg || cap >= fcc) { endFullCharge(true); return; }
    if (cap * 100 >= fcc * 95 && idle) {
        if (++fullDoneChecks >= 12) endFullCharge(true);
    } else {
        fullDoneChecks = 0;
    }
}

/* 0.4.7: keyboard backlight level, as the EC keeps it (0 off, 1 low, 2 high) */
void HuaweiSMCWMI::watchKbdLevel(bool quiet)
{
    uint8_t b;
    if (!ecRead(EC_KBBL, &b) || b > 2) return;
    if ((int32_t)b == kbdLevel) return;
    bool first = kbdLevel < 0;
    kbdLevel = b;
    setProperty("kbd-backlight-level", (unsigned long long)b, 32);
    if (quiet && !first && kbdQuietTicks < 20) kbdQuietTicks = 20;   /* 0.4.12: let it settle */
    if (!first && !quiet && events) messageClients(kHWSMCMessageEvent, (void *)(uintptr_t)(0xC010 + b), 0);
}

void HuaweiSMCWMI::applyChargeLimit(bool force)
{
    if (!ec || chgStop < 50 || chgStop > 100) return;
    uint8_t wantStop = (uint8_t)chgStop;
    uint8_t wantStart = (uint8_t)(chgStop - 5);
    if (fullCharge) { wantStart = 95; wantStop = 100; }   /* 0.4.7: Huawei's fixed-full setting */
    uint8_t curStart, curStop;
    if (!ecRead(EC_SCRS, &curStart) || !ecRead(EC_TCRS, &curStop)) return;
    if (!force && curStart == wantStart && curStop == wantStop) return;
    if (ecWrite(EC_SCRS, wantStart) && ecWrite(EC_TCRS, wantStop)) {
        cntChgApply++;
        setProperty("charge-reapplied", (unsigned long long)cntChgApply, 32);
        setProperty("charge-start-pct", (unsigned long long)wantStart, 32);
        setProperty("charge-stop-pct",  (unsigned long long)wantStop, 32);
        IOLog("HuaweiSMC: charge limit %u/%u %s (was %u/%u)\n", wantStart, wantStop,
              force ? "written (re-armed)" : "applied", curStart, curStop);
    }
}

IOReturn HuaweiSMCWMI::pmHandler(void *target, void *refCon, UInt32 messageType,
                                 IOService *provider, void *arg, vm_size_t argSize)
{
    HuaweiSMCWMI *self = static_cast<HuaweiSMCWMI *>(target);
    if (!self) return kIOReturnSuccess;
    if (messageType == kIOMessageSystemWillSleep) {
        self->sleepSoonTicks = 0;
        self->sleepSoon = true;                    /* 0.4.11: no backlight events into sleep */
    } else if (messageType == kIOMessageSystemWillNotSleep)
        self->sleepSoon = false;
    else if (messageType == kIOMessageSystemWillPowerOn)
        self->wakeEarly = true;                    /* start the quiet window early */
    else if (messageType == kIOMessageSystemHasPoweredOn)
        self->wakePending = true;                  /* count the wake once */
    return kIOReturnSuccess;
}

bool HuaweiSMCWMI::boolProp(const char *key, bool def)
{
    OSBoolean *b = OSDynamicCast(OSBoolean, getProperty(key));
    return b ? b->isTrue() : def;
}

bool HuaweiSMCWMI::start(IOService *provider)
{
    dev = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!dev) return false;
    statLock = IOLockAlloc();
    cpuLock = IOLockAlloc();
    cpuQueue = OSArray::withCapacity(16);
    publishCpuQueue();                         /* an empty queue tells the pane 0.5.0 is here */

    setProperty("build", HWSMC_VERSION);

    OSString *m = OSDynamicCast(OSString, getProperty("GlobeKey"));
    if (m) {
        if (m->isEqualTo("Off"))            mode = kGlobeOff;
        else if (m->isEqualTo("HuaweiKey")) mode = kGlobeHuaweiKey;
        else                                mode = kGlobeFnTap;
    }
    diagnostics = boolProp("Diagnostics", false);
    fnSync      = boolProp("FnLockSync", true);
    controls    = boolProp("Controls", true);
    events      = boolProp("Events", true);
    smcEnabled  = boolProp("SMCKeys", true);
    /* FanMaxRPMLeft / FanMaxRPMRight, or FanMaxRPM for both */
    static const char *fanKeys[2] = { "FanMaxRPMLeft", "FanMaxRPMRight" };
    OSNumber *both = OSDynamicCast(OSNumber, getProperty("FanMaxRPM"));
    for (int i = 0; i < 2; i++) {
        OSNumber *fm = OSDynamicCast(OSNumber, getProperty(fanKeys[i]));
        if (!fm) fm = both;
        if (fm && fm->unsigned32BitValue() >= 1000 && fm->unsigned32BitValue() <= 10000)
            fanMaxRpm[i] = fm->unsigned32BitValue();
    }

    /* EC0 sits under PCI0/LPC0 and is usually registered after us, so it is
     * looked up again on the tick until found (0.2.4). */
    if (!findEC()) setProperty("ec-direct", false);
    setProperty("event-message-type", (unsigned long long)kHWSMCMessageEvent, 32);
    setProperty("globe-mode", mode == kGlobeOff ? "Off" : mode == kGlobeHuaweiKey ? "HuaweiKey" : "FnTap");

    publishIdentity();
    if (!super::start(provider)) return false;
    publishIdentity();

    publishCounters();
    if (diagnostics) publishDiagnostics();
    setProperty("charge-control", (unsigned long long)0, 32);
    setProperty("charge-to-full", (unsigned long long)0, 32);
    setProperty("hud-enabled", (unsigned long long)1, 32);
    setProperty("chime-enabled", (unsigned long long)1, 32);
    loadChargeLimitFromNVRAM();
    if (smcEnabled) {
        setupSmcKeys();
        vsmcNotifier = VirtualSMCAPI::registerHandler(&HuaweiSMCWMI::vsmcHandler, this);
        setProperty("smc-handler", vsmcNotifier != nullptr);
    }
    pmNotifier = registerPrioritySleepWakeInterest(&HuaweiSMCWMI::pmHandler, this, nullptr);
    setProperty("wake-notifier", pmNotifier != nullptr);
    ready = true;
    gWMI = this;
    IOLog("HuaweiSMC %s: WMI service started (globe=%d)\n", HWSMC_VERSION, mode);
    return true;
}

void HuaweiSMCWMI::stop(IOService *provider)
{
    ready = false;
    if (gWMI == this) gWMI = nullptr;
    if (pmNotifier) { pmNotifier->remove(); pmNotifier = nullptr; }
    if (vsmcNotifier) { vsmcNotifier->remove(); vsmcNotifier = nullptr; }
    super::stop(provider);
    /* statLock is freed in free(): a tick may still be finishing */
}

void HuaweiSMCWMI::free()
{
    if (batteryManager) { batteryManager->release(); batteryManager = nullptr; }
    if (ec) { ec->release(); ec = nullptr; }
    if (statLock) { IOLockFree(statLock); statLock = nullptr; }
    if (cpuQueue) { cpuQueue->release(); cpuQueue = nullptr; }
    if (cpuLock) { IOLockFree(cpuLock); cpuLock = nullptr; }
    super::free();
}

/* ===================================================================== */
/*                       HuaweiSMCPowerButton                             */
/* ===================================================================== */

class HuaweiSMCPowerButton : public IOHIDEventService {
    OSDeclareDefaultStructors(HuaweiSMCPowerButton)

    IOWorkLoop           *wl    = nullptr;
    IOTimerEventSource   *timer = nullptr;
    IOACPIPlatformDevice *dev   = nullptr;
    IOMemoryDescriptor   *md    = nullptr;
    IOMemoryMap          *mm    = nullptr;
    volatile uint32_t    *regs  = nullptr;
    uint32_t ticks = 0, state = 1;
    uint64_t pressNs = 0;
    uint32_t presses = 0, releases = 0, lastHoldMs = 0;

    static void tick(OSObject *owner, IOTimerEventSource *sender);
    void onTick(IOTimerEventSource *sender);
    void edge(bool pressed);
    void publishIdentity();

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    UInt32 getPrimaryUsagePage() override { return 0x0C; }
    UInt32 getPrimaryUsage()     override { return 0x01; }
    UInt32 getReportInterval()   override { return 18000; }
};

#undef super
#define super IOHIDEventService
OSDefineMetaClassAndStructors(HuaweiSMCPowerButton, IOHIDEventService)

void HuaweiSMCPowerButton::tick(OSObject *owner, IOTimerEventSource *sender)
{
    static_cast<HuaweiSMCPowerButton *>(owner)->onTick(sender);
}

void HuaweiSMCPowerButton::publishIdentity()
{
    setProperty("PrimaryUsagePage", 0x0C, 32);
    setProperty("PrimaryUsage", 0x01, 32);
    setProperty("ReportInterval", 18000, 32);
    setProperty("HIDServiceGlobalModifiersUsage", 2, 32);
    setProperty("PressCountTrackingEnabled", true);
    setProperty("PressCountDoublePressTimeout", 300000, 32);
    setProperty("PressCountTriplePressTimeout", 600000, 32);
    setProperty("power-button-usagepage", 0x0C, 32);
    setProperty("power-button-usage", 0x30, 32);
    setProperty("Built-In", true);

    OSArray *pairs = OSArray::withCapacity(1);
    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSNumber *page = OSNumber::withNumber(0x0C, 32);
    OSNumber *usage = OSNumber::withNumber(1, 32);
    if (pairs && pair && page && usage) {
        pair->setObject("DeviceUsagePage", page);
        pair->setObject("DeviceUsage", usage);
        pairs->setObject(pair);
        setProperty("DeviceUsagePairs", pairs);
    }
    if (page) page->release();
    if (usage) usage->release();
    if (pair) pair->release();
    if (pairs) pairs->release();
}

void HuaweiSMCPowerButton::edge(bool pressed)
{
    uint64_t now;
    clock_get_uptime(&now);                 /* nanoseconds on x86 */

    if (pressed) {
        presses++;
        pressNs = now;
    } else {
        releases++;
        lastHoldMs = (uint32_t)((now - pressNs) / 1000000ULL);
    }

    AbsoluteTime ts;
    clock_get_uptime(reinterpret_cast<uint64_t *>(&ts));
    dispatchKeyboardEvent(ts, 0x0C, 0x30, pressed ? 1 : 0, 0);

    setProperty("presses", (unsigned long long)presses, 32);
    setProperty("releases", (unsigned long long)releases, 32);
    setProperty("last-hold-ms", (unsigned long long)lastHoldMs, 32);
}

void HuaweiSMCPowerButton::onTick(IOTimerEventSource *sender)
{
    ticks++;
    if (ticks == 1 || ticks == 25) publishIdentity();

    if (regs) {
        uint32_t lvl = (regs[0] >> 16) & 1;      /* 1 = idle, 0 = pressed */
        if (lvl != state) {
            state = lvl;
            edge(lvl == 0);
        }
    }

    /* Shared tick for the WMI service (Fn-lock watch + diagnostics). */
    HuaweiSMCWMI *w = gWMI;
    if (w) {
        w->retain();
        w->sharedTick();
        w->release();
    }

    sender->setTimeoutMS(state == 0 ? HELD_MS : IDLE_MS);
}

bool HuaweiSMCPowerButton::start(IOService *provider)
{
    dev = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!dev) return false;

    setProperty("build", HWSMC_VERSION);
    publishIdentity();

    md = IOMemoryDescriptor::withPhysicalAddress(GPIO_BASE, GPIO_LEN, kIODirectionOutIn);
    if (md) mm = md->map(kIOMapInhibitCache);
    if (mm) regs = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    setProperty("gpio-mapped", (unsigned long long)(regs ? 1 : 0), 32);
    if (regs) state = (regs[0] >> 16) & 1;

    if (!super::start(provider))
        return false;

    publishIdentity();

    wl = IOWorkLoop::workLoop();
    timer = IOTimerEventSource::timerEventSource(this, &HuaweiSMCPowerButton::tick);
    if (!wl || !timer || wl->addEventSource(timer) != kIOReturnSuccess)
        return false;

    timer->setTimeoutMS(IDLE_MS);
    return true;
}

void HuaweiSMCPowerButton::stop(IOService *provider)
{
    if (timer) {
        timer->cancelTimeout();
        if (wl) wl->removeEventSource(timer);
        timer->release();
        timer = nullptr;
    }
    if (wl) { wl->release(); wl = nullptr; }
    if (mm) { mm->release(); mm = nullptr; }
    if (md) { md->release(); md = nullptr; }
    super::stop(provider);
}
