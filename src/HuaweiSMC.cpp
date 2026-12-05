/*
 * HuaweiSMC 0.2 - Huawei MateBook 16 (Ryzen 7 5800H) companion kext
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
#include <IOKit/pwr_mgt/RootDomain.h>      /* registerPrioritySleepWakeInterest */
#include <IOKit/acpi/IOACPIPlatformDevice.h>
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
#define EC_KBBL     0xE9   /* backlight level 0/1/2 (status only) */
#define EC_SCRS     0xB0   /* charge start threshold % */
#define EC_TCRS     0xB1   /* charge stop threshold % */
#define EC_OKTS     0x63   /* Huawei performance mode: 0 balanced (45 W), 1 performance (54 W, AC only) */

#ifndef kIOACPIMessageDeviceNotification
#define kIOACPIMessageDeviceNotification iokit_family_msg(sub_iokit_acpi, 0x10)
#endif

#define HWSMC_VERSION "0.3.7"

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
        *reinterpret_cast<uint16_t *>(data) = VirtualSMCAPI::encodeIntFp(SmcKeyTypeFpe2, (uint16_t)rpm);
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
        parseModuleVersion("0.3.7"),
        VirtualSMCAPI::Version,
    };
    IONotifier *vsmcNotifier = nullptr;
    bool smcEnabled = true;
    bool smcSubmitted = false;
    uint32_t fanMaxRpm[2] = { 4500, 4400 };   /* measured: ~4480 / ~4320 in performance mode */
    uint32_t cntSensorRefresh = 0;
    void setupSmcKeys();
    void refreshSensors();
    static bool vsmcHandler(void *target, void *refCon, IOService *vsmc, IONotifier *notifier);
    uint32_t cntChgApply = 0;
    void applyChargeLimit();
    IOReturn setPerfMode(uint32_t on);
    GlobeMode mode = kGlobeFnTap;
    bool diagnostics = true;
    bool fnSync = true;
    bool controls = true;
    bool events = true;
    bool ready = false;

    int32_t  macFKeyMode = -1;        /* last HIDFKeyMode seen from macOS */
    CallStat stats[MAX_STATS] = {};
    IOLock  *statLock = nullptr;
    uint32_t nStats = 0;
    uint32_t cntWakes = 0;
    uint64_t lastWakeNs = 0;
    void record(const char *name, int32_t arg, IOReturn r, uint32_t v);
    void publishCallStats();
    uint32_t cntSyncApply = 0, cntCtl = 0;

    /* Fn-lock tracking */
    int32_t  fnDesired = -1;          /* the state we keep the EC in */
    /* 0.3.7 experiment: how a Fn tap is undone (HWSMC-FnFix / "FnFix").
     *   0 restore FNLE at once (0.1-0.3.5)
     *   1 restore FNLE 500 ms later (EC may still be busy with the tap)
     *   2 leave FNLE, flip FNMD instead (LED then follows each tap)
     *   3 restore FNLE at once, then flip FNMD and back (nudge the EC)
     *   4 (0.3.7) manual: send Globe, write nothing; HWSMC-FnBits sets bits */
    uint32_t fnFix = 0;
    uint32_t fnPendingTicks = 0;
    uint8_t  fnPendingAction = 0;
    uint32_t fnmdSaved = 0;           /* FNMD to restore (modes 2 and 3) */
    int32_t  fnleBase = -1;           /* mode 2: FNLE as last seen */
    volatile bool wakePending = false;
    volatile bool wakeEarly = false;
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
    bool fnmdGet(uint32_t *state);
    bool fnmdSet(uint32_t state);
    void setFnFix(uint32_t m);
    bool findEC();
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

bool HuaweiSMCWMI::fnmdGet(uint32_t *state)
{
    uint8_t b;
    if (!ecRead(EC_FNLOCK, &b)) return false;
    *state = b & 1;
    return true;
}

bool HuaweiSMCWMI::fnmdSet(uint32_t state)
{
    uint8_t b;
    if (!ecRead(EC_FNLOCK, &b)) return false;
    uint8_t nb = state ? (uint8_t)(b | 0x01) : (uint8_t)(b & ~0x01);
    if (nb == b) return true;
    return ecWrite(EC_FNLOCK, nb);
}

/* Switch the Fn-tap undo method; leave the EC as it was before the experiment. */
void HuaweiSMCWMI::setFnFix(uint32_t m)
{
    if (fnFix == 2 || fnFix == 4 || fnPendingAction == 3) fnmdSet(fnmdSaved);
    fnPendingTicks = 0;
    fnPendingAction = 0;
    if (fnDesired >= 0) fnSet((uint32_t)fnDesired);
    if (m == 2 || m == 4) {
        uint32_t v = 0;
        if (fnmdGet(&v)) fnmdSaved = v;
        fnleBase = fnDesired;
    }
    fnFix = m;
    setProperty("fn-fix", (unsigned long long)m, 32);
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
                                 setProperty("probe-raw-04", (unsigned long long)b, 32); }
    if (ecRead(EC_ACPW, &b))   setProperty("charger-watts", (unsigned long long)b, 32);
    if (ecRead16(EC_LFSV, &w)) setProperty("fan-left-rpm",  (unsigned long long)w, 32);
    if (ecRead16(EC_RFSV, &w)) setProperty("fan-right-rpm", (unsigned long long)w, 32);
    if (ecRead(EC_KBBL, &b))   setProperty("kbd-backlight-level", (unsigned long long)b, 32);
    if (ecRead16(EC_KBLD, &w)) setProperty("kbd-backlight-timeout", (unsigned long long)w, 32);
    if (ecRead(EC_MUTX, &b))   setProperty("mic-led-ec", (unsigned long long)b, 32);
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

    publishCallStats();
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
    uint64_t now = nowNs();
    bool changed = false;

    /* 0.2.5: wakes come from macOS power notifications (the old clock-gap
     * check also fired when the clock was set after boot). For 2 s after a
     * wake, an Fn-lock change is restored quietly (no Globe). */
    if (wakeEarly) {
        wakeEarly = false;
        wakeGraceTicks = 20;
    }
    if (wakePending) {
        wakePending = false;
        wakeGraceTicks = 20;
        cntWakes++;
        lastWakeNs = now;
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
                fnleBase = fnDesired;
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
    if (mode == kGlobeFnTap && fnPendingTicks) {
        /* a delayed step of the 0.3.7 experiment; no tap detection meanwhile */
        if (--fnPendingTicks == 0) {
            if (fnPendingAction == 1) fnSet((uint32_t)fnDesired);
            else if (fnPendingAction == 3) fnmdSet(fnmdSaved);
            fnPendingAction = 0;
        }
    } else if (mode == kGlobeFnTap) {
        uint32_t fn = 0xFF;
        if (fnGet(&fn)) {
            if (fnDesired < 0) {
                fnDesired = (int32_t)fn;              /* adopt the boot state */
                fnleBase = fnDesired;
                changed = true;
            } else if (fnFix == 2 || fnFix == 4) {
                if ((int32_t)fn != fnleBase) {
                    fnleBase = (int32_t)fn;
                    if (resumed) {
                        cntFnResync++;
                    } else {
                        uint32_t m = 0;
                        if (fnFix == 2 && fnmdGet(&m)) fnmdSet(m ^ 1);   /* cancel the tap's effect */
                        cntFnFix++;
                        sendGlobe();
                    }
                    changed = true;
                }
            } else if ((int32_t)fn != fnDesired) {
                if (resumed) {
                    fnSet((uint32_t)fnDesired);
                    cntFnResync++;                    /* EC changed it over sleep: no Globe */
                } else {
                    cntFnFix++;
                    sendGlobe();                      /* a lone Fn tap */
                    if (fnFix == 1) {
                        fnPendingAction = 1;
                        fnPendingTicks = 5;           /* 500 ms */
                    } else {
                        fnSet((uint32_t)fnDesired);
                        uint32_t m = 0;
                        if (fnFix == 3 && fnmdGet(&m)) {
                            fnmdSaved = m;
                            fnmdSet(m ^ 1);
                            fnPendingAction = 3;
                            fnPendingTicks = 2;       /* flip back 200 ms later */
                        }
                    }
                }
                changed = true;
            }
        }
    }

    if (changed) publishCounters();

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
    if (chgStop && (tickCount % 50) == 25)
        applyChargeLimit();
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
            if (v == 0) {                       /* off: stop enforcing, write nothing */
                chgStop = 0;
                setProperty("charge-control", (unsigned long long)0, 32);
                cntCtl++;
            } else if (v >= 50 && v <= 100) {
                chgStop = v;
                setProperty("charge-control", (unsigned long long)v, 32);
                applyChargeLimit();
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-FnFix"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n && n->unsigned32BitValue() <= 4) {
                setFnFix(n->unsigned32BitValue());
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-FnBits"))) {
            /* 0.3.7 experiment, fnfix 4 only: bit 0 = FNMD, bit 1 = FNLE */
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            uint8_t b;
            if (fnFix == 4 && n && n->unsigned32BitValue() <= 3 && ecRead(EC_FNLOCK, &b)) {
                uint32_t v = n->unsigned32BitValue();
                ecWrite(EC_FNLOCK, (uint8_t)((b & ~0x03) | v));
                fnleBase = (int32_t)((v >> 1) & 1);
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if (d->getObject("HWSMC-Refresh")) {
            /* One-shot snapshot for the helper (Huawei key, slow-charger check,
             * hwsmc status). Works with Diagnostics off; publishDiagnostics()
             * runs below because handled is set. */
            handled = true;
        }
        if (d->getObject("HWSMC-KbdFW")) {
            /* SLIV test done in 0.2.2: firmware accepted (stat 0), nothing changed. */
            handled = true;
            ret = kIOReturnUnsupported;
        }
        if (d->getObject("HWSMC-KbdLevel")) {
            /* The EC ignores level writes (tested in 0.2): status only. */
            handled = true;
            ret = kIOReturnUnsupported;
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
 *   F0Ac  fpe2  left fan rpm     F1Ac  fpe2  right fan rpm
 *   F0Mn  fpe2  0                F1Mn  fpe2  0      (the fans can stop)
 *   F0Mx  fpe2  FanMaxRPMLeft    F1Mx  fpe2  FanMaxRPMRight
 *   TM0P  sp78  DDR (EC 0x17)    Tm0P  sp78  mainboard (EC 0x19)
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
               valueWithFp(0, SmcKeyTypeFpe2, new HWFanKey(i)));
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'M', 'n'), vsmcPlugin.data,
               valueWithFp(0, SmcKeyTypeFpe2, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
        addKey(SMC_MAKE_IDENTIFIER('F', d, 'M', 'x'), vsmcPlugin.data,
               valueWithFp(fanMaxRpm[i], SmcKeyTypeFpe2, nullptr, SMC_KEY_ATTRIBUTE_CONST | SMC_KEY_ATTRIBUTE_READ));
    }
    addKey(SMC_MAKE_IDENTIFIER('T','M','0','P'), vsmcPlugin.data,
           valueWithSp(0, SmcKeyTypeSp78, new HWTempKey(0)));
    addKey(SMC_MAKE_IDENTIFIER('T','m','0','P'), vsmcPlugin.data,
           valueWithSp(0, SmcKeyTypeSp78, new HWTempKey(1)));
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

/* Fans + the two SMC temperatures: 6 EC byte reads. */
void HuaweiSMCWMI::refreshSensors()
{
    uint32_t w;
    uint8_t b;
    if (ecRead16(EC_LFSV, &w)) atomic_store_explicit(&gFanRpm[0], w, memory_order_relaxed);
    if (ecRead16(EC_RFSV, &w)) atomic_store_explicit(&gFanRpm[1], w, memory_order_relaxed);
    if (ecRead(0x17, &b))      atomic_store_explicit(&gTempC[0], (int32_t)b, memory_order_relaxed);
    if (ecRead(0x19, &b))      atomic_store_explicit(&gTempC[1], (int32_t)b, memory_order_relaxed);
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
void HuaweiSMCWMI::applyChargeLimit()
{
    if (!ec || chgStop < 50 || chgStop > 100) return;
    uint8_t wantStop = (uint8_t)chgStop;
    uint8_t wantStart = (uint8_t)(chgStop - 5);
    uint8_t curStart, curStop;
    if (!ecRead(EC_SCRS, &curStart) || !ecRead(EC_TCRS, &curStop)) return;
    if (curStart == wantStart && curStop == wantStop) return;
    if (ecWrite(EC_SCRS, wantStart) && ecWrite(EC_TCRS, wantStop)) {
        cntChgApply++;
        setProperty("charge-reapplied", (unsigned long long)cntChgApply, 32);
        setProperty("charge-start-pct", (unsigned long long)wantStart, 32);
        setProperty("charge-stop-pct",  (unsigned long long)wantStop, 32);
        IOLog("HuaweiSMC: charge limit %u/%u applied (was %u/%u)\n",
              wantStart, wantStop, curStart, curStop);
    }
}

IOReturn HuaweiSMCWMI::pmHandler(void *target, void *refCon, UInt32 messageType,
                                 IOService *provider, void *arg, vm_size_t argSize)
{
    HuaweiSMCWMI *self = static_cast<HuaweiSMCWMI *>(target);
    if (!self) return kIOReturnSuccess;
    if (messageType == kIOMessageSystemWillPowerOn)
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

    setProperty("build", HWSMC_VERSION);

    OSString *m = OSDynamicCast(OSString, getProperty("GlobeKey"));
    if (m) {
        if (m->isEqualTo("Off"))            mode = kGlobeOff;
        else if (m->isEqualTo("HuaweiKey")) mode = kGlobeHuaweiKey;
        else                                mode = kGlobeFnTap;
    }
    diagnostics = boolProp("Diagnostics", true);
    fnSync      = boolProp("FnLockSync", true);
    if (OSNumber *ff = OSDynamicCast(OSNumber, getProperty("FnFix")))
        if (ff->unsigned32BitValue() <= 3) fnFix = ff->unsigned32BitValue();
    setProperty("fn-fix", (unsigned long long)fnFix, 32);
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
    if (ec) { ec->release(); ec = nullptr; }
    if (statLock) { IOLockFree(statLock); statLock = nullptr; }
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
