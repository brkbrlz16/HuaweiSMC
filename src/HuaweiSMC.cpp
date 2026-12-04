/*
 * HuaweiSMC 0.1 - Huawei MateBook 16 (Ryzen 7 5800H) companion kext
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
#include <libkern/libkern.h>

#ifndef kIOACPIMessageDeviceNotification
#define kIOACPIMessageDeviceNotification iokit_family_msg(sub_iokit_acpi, 0x10)
#endif

#define HWSMC_VERSION "0.1"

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

enum GlobeMode { kGlobeOff = 0, kGlobeFnTap = 1, kGlobeHuaweiKey = 2 };

class HuaweiSMCWMI;
static HuaweiSMCWMI *volatile gWMI = nullptr;

static uint64_t nowNs()
{
    uint64_t t;
    clock_get_uptime(&t);                   /* nanoseconds on x86, as in PWRBNotify */
    return t;
}

/* ===================================================================== */
/*                           HuaweiSMCWMI                                 */
/* ===================================================================== */

class HuaweiSMCWMI : public IOHIDEventService {
    OSDeclareDefaultStructors(HuaweiSMCWMI)

    IOACPIPlatformDevice *dev = nullptr;
    GlobeMode mode = kGlobeFnTap;
    bool diagnostics = true;
    bool ready = false;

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
    void callVoid(const char *name, uint32_t arg);
    void sendGlobe();
    void publishIdentity();
    void publishCounters();
    void publishDiagnostics();
    void handleEvent(uint32_t code);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn message(UInt32 type, IOService *provider, void *argument = 0) override;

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

bool HuaweiSMCWMI::callInt(const char *name, uint32_t *out, int32_t arg)
{
    if (!dev) return false;
    UInt32 v = 0;
    IOReturn r;
    if (arg >= 0) {
        OSNumber *n = OSNumber::withNumber((unsigned long long)arg, 32);
        if (!n) return false;
        OSObject *params[1] = { n };
        r = dev->evaluateInteger(name, &v, params, 1);
        n->release();
    } else {
        r = dev->evaluateInteger(name, &v);
    }
    if (r != kIOReturnSuccess) return false;
    *out = v;
    return true;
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
}

void HuaweiSMCWMI::publishDiagnostics()
{
    uint32_t v;
    if (callInt("HFAN", &v, 0)) setProperty("fan-left-rpm",  (unsigned long long)v, 32);
    if (callInt("HFAN", &v, 1)) setProperty("fan-right-rpm", (unsigned long long)v, 32);
    if (callInt("HACP", &v))    setProperty("charger-watts", (unsigned long long)v, 32);
    if (callInt("HKBG", &v))    setProperty("kbd-backlight-level", (unsigned long long)v, 32);
    if (callInt("HKTG", &v))    setProperty("kbd-backlight-timeout", (unsigned long long)v, 32);
    if (callInt("HFNG", &v))    setProperty("fnlock-state", (unsigned long long)v, 32);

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

/* Runs every power-button tick (100 ms idle, 20 ms while the button is held). */
void HuaweiSMCWMI::sharedTick()
{
    if (!ready) return;
    tickCount++;
    uint64_t now = nowNs();
    bool resumed = lastTickNs && (now - lastTickNs) > 1500000000ULL;   /* gap > 1.5 s: we slept */
    lastTickNs = now;

    if (mode == kGlobeFnTap) {
        uint32_t fn;
        if (callInt("HFNG", &fn) && fn <= 1) {
            if (fnDesired < 0) {
                fnDesired = (int32_t)fn;              /* adopt the boot state */
                publishCounters();
            } else if ((int32_t)fn != fnDesired) {
                callVoid("HFNS", (uint32_t)fnDesired);
                if (resumed) {
                    cntFnResync++;                    /* EC changed it over sleep: no Globe */
                } else {
                    cntFnFix++;
                    sendGlobe();                      /* a lone Fn tap */
                }
                publishCounters();
            }
        }
    }

    if (diagnostics && (tickCount % 50) == 1)
        publishDiagnostics();
}

bool HuaweiSMCWMI::start(IOService *provider)
{
    dev = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!dev) return false;

    setProperty("build", HWSMC_VERSION);

    OSString *m = OSDynamicCast(OSString, getProperty("GlobeKey"));
    if (m) {
        if (m->isEqualTo("Off"))            mode = kGlobeOff;
        else if (m->isEqualTo("HuaweiKey")) mode = kGlobeHuaweiKey;
        else                                mode = kGlobeFnTap;
    }
    OSBoolean *d = OSDynamicCast(OSBoolean, getProperty("Diagnostics"));
    if (d) diagnostics = d->isTrue();

    /* SSDT present? */
    uint32_t probeVal;
    bool ssdt = callInt("HACP", &probeVal);
    setProperty("ssdt-hwsmc", ssdt);
    if (!ssdt) IOLog("HuaweiSMC: SSDT-HWSMC methods not found, Fn and diagnostics disabled\n");

    if (!ssdt) {                       /* without the SSDT only HuaweiKey mode can work */
        if (mode == kGlobeFnTap) mode = kGlobeOff;
        diagnostics = false;
    }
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
