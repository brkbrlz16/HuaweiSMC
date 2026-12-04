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
 *        every 50 ticks (5 s) if "Diagnostics" is true.
 *      - 0.2 "FnLockSync": the EC Fn-lock follows macOS's
 *        "Use F1, F2, etc. keys as standard function keys" (HIDFKeyMode).
 *      - 0.2 "Controls": user space can set HWSMC-MicLED and
 *        HWSMC-KbdTimeout through IORegistryEntrySetCFProperty (hwsmc tool).
 *      - 0.2 "Events": every Huawei event is sent to user-space listeners as
 *        message kHWSMCMessageEvent with the event code as the argument.
 *
 * Needs SSDT-HWSMC.aml (helper methods on \_SB.WMIW).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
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

#ifndef kIOACPIMessageDeviceNotification
#define kIOACPIMessageDeviceNotification iokit_family_msg(sub_iokit_acpi, 0x10)
#endif

#define HWSMC_VERSION "0.2.2"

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

static uint64_t nowNs()
{
    uint64_t t;
    clock_get_uptime(&t);                   /* nanoseconds on x86, as in PWRBNotify */
    return t;                               /* NOTE: does not advance during sleep */
}

/* Wall-clock time: keeps running during sleep, so a gap between ticks shows a wake. */
static uint64_t wallNs()
{
    clock_sec_t  sec;
    clock_nsec_t nsec;
    clock_get_calendar_nanotime(&sec, &nsec);
    return (uint64_t)sec * 1000000000ULL + nsec;
}

/* ===================================================================== */
/*                           HuaweiSMCWMI                                 */
/* ===================================================================== */

class HuaweiSMCWMI : public IOHIDEventService {
    OSDeclareDefaultStructors(HuaweiSMCWMI)

    IOACPIPlatformDevice *dev = nullptr;
    GlobeMode mode = kGlobeFnTap;
    bool diagnostics = true;
    bool fnSync = true;
    bool controls = true;
    bool events = true;
    bool ssdt = false;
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
    uint64_t lastTickNs = 0;
    uint32_t tickCount = 0;

    /* counters */
    uint32_t cntEvents = 0, cntMic = 0, cntAir = 0, cntHuawei = 0,
             cntSlowChg = 0, cntOther = 0, cntGlobe = 0, cntFnFix = 0,
             cntFnResync = 0;
    uint32_t lastEvent = 0;

    bool callInt(const char *name, uint32_t *out, int32_t arg = -1);
    unsigned callPkg(const char *name, uint32_t *vals, unsigned max);
    void kbdFirmwareTest(uint32_t level);
    void callVoid(const char *name, uint32_t arg);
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

    virtual UInt32 getPrimaryUsagePage() { return 0x01; }
    virtual UInt32 getPrimaryUsage()     { return 0x06; }
    virtual UInt32 getReportInterval()   { return 8000; }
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

/* 0.2.2: read a method that returns a Package of integers. After a wake,
 * integer-returning methods came back as 0 (both evaluateInteger and
 * evaluateObject) while HSEN's Package stayed correct.
 * Returns the number of values read (0 on failure). */
unsigned HuaweiSMCWMI::callPkg(const char *name, uint32_t *vals, unsigned max)
{
    if (!dev) return 0;
    OSObject *res = nullptr;
    IOReturn r = dev->evaluateObject(name, &res);
    unsigned n = 0;
    if (r == kIOReturnSuccess) {
        OSArray *a = OSDynamicCast(OSArray, res);
        if (a) {
            for (unsigned i = 0; i < max && i < a->getCount(); i++) {
                OSNumber *num = OSDynamicCast(OSNumber, a->getObject(i));
                vals[i] = num ? num->unsigned32BitValue() : 0xFFFFFFFF;
            }
            n = a->getCount() < max ? a->getCount() : max;
        } else {
            r = kIOReturnBadArgument;
        }
    }
    if (res) res->release();
    record(name, -1, r, n ? vals[0] : 0);
    return n;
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

void HuaweiSMCWMI::callVoid(const char *name, uint32_t arg)
{
    if (!dev) return;
    OSNumber *n = OSNumber::withNumber((unsigned long long)arg, 32);
    if (!n) return;
    OSObject *params[1] = { n };
    dev->evaluateObject(name, nullptr, params, 1);
    n->release();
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
    uint32_t st[12];
    if (callPkg("HSTA", st, 12) == 12) {
        setProperty("probe-ping",            (unsigned long long)st[0], 32);   /* expect 23130 */
        setProperty("probe-ec-ready",        (unsigned long long)st[1], 32);   /* expect 17 */
        setProperty("fnlock-state",          (unsigned long long)st[2], 32);
        setProperty("charger-watts",         (unsigned long long)st[3], 32);
        setProperty("fan-left-rpm",          (unsigned long long)st[4], 32);
        setProperty("fan-right-rpm",         (unsigned long long)st[5], 32);
        setProperty("kbd-backlight-level",   (unsigned long long)st[6], 32);
        setProperty("kbd-backlight-timeout", (unsigned long long)st[7], 32);
        setProperty("probe-raw-04",          (unsigned long long)st[8], 32);
        setProperty("probe-raw-0f",          (unsigned long long)st[9], 32);
        setProperty("probe-raw-e9",          (unsigned long long)st[10], 32);
        setProperty("probe-battery-mv",      (unsigned long long)st[11], 32);
    }

    /* Keep watching the integer-return problem (should read 0 after a wake) */
    uint32_t v;
    if (callInt("HPNG", &v)) setProperty("probe-ping-int", (unsigned long long)v, 32);
    {
        UInt32 iv = 0;
        IOReturn ir = dev->evaluateInteger("HPNG", &iv);
        record("HPNGi", -1, ir, iv);
        setProperty("probe-ping-evalint", (unsigned long long)iv, 32);
    }

    OSObject *res = nullptr;
    if (dev && dev->evaluateObject("HSEN", &res) == kIOReturnSuccess && res) {
        OSArray *a = OSDynamicCast(OSArray, res);
        static const char *names[9] = { "cpu", "typec1", "tcnc", "tcgn", "tcvn",
                                        "ddr", "typec2", "mainboard", "battery" };
        if (a) {
            OSDictionary *t = OSDictionary::withCapacity(9);
            for (unsigned i = 0; t && i < 9 && i < a->getCount(); i++) {
                OSNumber *n = OSDynamicCast(OSNumber, a->getObject(i));
                if (n) {
                    OSNumber *c = OSNumber::withNumber(n->unsigned32BitValue(), 32);
                    if (c) { t->setObject(names[i], c); c->release(); }
                }
            }
            if (t) { setProperty("temperatures-c", t); t->release(); }
        }
    }
    if (res) res->release();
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
    uint64_t now = nowNs();
    uint64_t wall = wallNs();
    bool resumed = lastTickNs && wall > lastTickNs && (wall - lastTickNs) > 1500000000ULL; /* gap > 1.5 s: we slept */
    lastTickNs = wall;
    bool changed = false;
    if (resumed) {
        cntWakes++;
        lastWakeNs = now;
        IOLog("HuaweiSMC: wake detected (#%u)\n", cntWakes);
        if (diagnostics) publishDiagnostics();   /* snapshot right after wake */
    }

    /* 1. Follow macOS's function-key setting (no EC access unless it changes). */
    if (fnSync) {
        int32_t fk = readFKeyMode();
        if (fk >= 0 && fk != macFKeyMode) {
            macFKeyMode = fk;
            int32_t want = fk ? 0 : 1;
            if (want != fnDesired) {
                fnDesired = want;
                callVoid("HFNS", (uint32_t)fnDesired);   /* write now, so FnTap won't see a "tap" */
                cntSyncApply++;
            }
            changed = true;
        }
        /* Without FnTap nobody reads the bit, so re-apply once after sleep. */
        if (resumed && mode != kGlobeFnTap && fnDesired >= 0) {
            callVoid("HFNS", (uint32_t)fnDesired);
            cntFnResync++;
            changed = true;
        }
    }

    /* 2. Fn tap = Globe: watch the Fn-lock bit and put it back. */
    if (mode == kGlobeFnTap) {
        uint32_t fn = 0xFF;
        if (callPkg("HFNP", &fn, 1) == 1 && fn <= 1) {
            if (fnDesired < 0) {
                fnDesired = (int32_t)fn;              /* adopt the boot state */
                changed = true;
            } else if ((int32_t)fn != fnDesired) {
                callVoid("HFNS", (uint32_t)fnDesired);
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

    if (diagnostics && (tickCount % 50) == 1)
        publishDiagnostics();
}

/* User space (hwsmc tool / helper) sets controls through setProperties. */
IOReturn HuaweiSMCWMI::setProperties(OSObject *properties)
{
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (d && ready && controls && ssdt) {
        bool handled = false;
        IOReturn ret = kIOReturnSuccess;
        OSObject *o;

        if ((o = d->getObject("HWSMC-MicLED"))) {
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            OSBoolean *b = OSDynamicCast(OSBoolean, o);
            if (n || b) {
                uint32_t on = n ? (n->unsigned32BitValue() ? 1 : 0) : (b->isTrue() ? 1 : 0);
                callVoid("HMUS", on);
                setProperty("mic-led", (unsigned long long)on, 32);
                cntCtl++;
            } else ret = kIOReturnBadArgument;
        }
        if ((o = d->getObject("HWSMC-KbdFW"))) {
            /* Test: Huawei's own WMI path (WME1 -> SLIV), same register. */
            handled = true;
            OSNumber *n = OSDynamicCast(OSNumber, o);
            if (n && n->unsigned32BitValue() <= 2) {
                kbdFirmwareTest(n->unsigned32BitValue());
                cntCtl++;
            } else ret = kIOReturnBadArgument;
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
                callVoid("HKTS", v);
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

/* WME1(instance 0, method 0, Buffer { MFID 2, SFID 7, KBLV }) -> SLIV.
 * SLIV rejects KBLV > 4 and writes KBBL = KBLV / 2, so level 0/1/2 -> 0/2/4. */
void HuaweiSMCWMI::kbdFirmwareTest(uint32_t level)
{
    uint8_t buf[8] = { 0x02, 0x07, (uint8_t)(level * 2), 0, 0, 0, 0, 0 };
    OSNumber *a0 = OSNumber::withNumber(0ULL, 32);
    OSNumber *a1 = OSNumber::withNumber(0ULL, 32);
    OSData   *a2 = OSData::withBytes(buf, sizeof(buf));
    uint32_t stat = 0xFFFFFFFF;
    IOReturn r = kIOReturnNoMemory;
    if (a0 && a1 && a2) {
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
    record("WME1-SLIV", -1, r, stat);
    setProperty("kbdfw-requested", (unsigned long long)level, 32);
    setProperty("kbdfw-stat", (unsigned long long)stat, 32);     /* 0 = firmware accepted */
    IOLog("HuaweiSMC: SLIV test level %u -> ret 0x%x stat %u\n", level, r, stat);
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
    controls    = boolProp("Controls", true);
    events      = boolProp("Events", true);

    /* SSDT present? */
    uint32_t probeVals[12];
    ssdt = callPkg("HSTA", probeVals, 12) == 12;
    setProperty("ssdt-hwsmc", ssdt);
    if (!ssdt) IOLog("HuaweiSMC: SSDT-HWSMC methods not found, Fn and diagnostics disabled\n");

    if (!ssdt) {                       /* without the SSDT only HuaweiKey mode can work */
        if (mode == kGlobeFnTap) mode = kGlobeOff;
        diagnostics = false;
        fnSync = false;
    }
    setProperty("event-message-type", (unsigned long long)kHWSMCMessageEvent, 32);
    setProperty("globe-mode", mode == kGlobeOff ? "Off" : mode == kGlobeHuaweiKey ? "HuaweiKey" : "FnTap");

    publishIdentity();
    if (!super::start(provider)) return false;
    publishIdentity();

    publishCounters();
    if (ssdt) publishDiagnostics();
    ready = true;
    gWMI = this;
    IOLog("HuaweiSMC %s: WMI service started (globe=%d)\n", HWSMC_VERSION, mode);
    return true;
}

void HuaweiSMCWMI::stop(IOService *provider)
{
    ready = false;
    if (gWMI == this) gWMI = nullptr;
    super::stop(provider);
    /* statLock is freed in free(): a tick may still be finishing */
}

void HuaweiSMCWMI::free()
{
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

    virtual UInt32 getPrimaryUsagePage() { return 0x0C; }
    virtual UInt32 getPrimaryUsage()     { return 0x01; }
    virtual UInt32 getReportInterval()   { return 18000; }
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
