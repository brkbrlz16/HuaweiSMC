/*
 * HuaweiSMC - EC shutdown/wake log reader and wake causes (0.6.0 - 0.7.1)
 * Copyright (c) 2026 brkbrlz16. BSD 3-Clause License, see LICENSE.
 *
 * Nothing in this file touches the hardware or IOKit by itself, so it can be
 * compiled and tested on any machine.
 *
 * The EC keeps its own log of shutdowns and wakes. Huawei reads it with the
 * DSDT method GLOG; the steps for one entry are the same here (write the
 * number to CLAN, wait 100 us, write 1 to CLAR, wait, CLAR reads 0x80, read
 * the rest), but every entry is kept: GLOG drops shutdown codes that aren't on
 * its two lists and stops at four of each kind.
 */
#ifndef HUAWEISMC_WAKELOG_HPP
#define HUAWEISMC_WAKELOG_HPP

#include <stdint.h>

#define EC_LOG_KEEP 16
#define EC_LOG_WAKE 4       /* new entries fetched after a wake, at most */

struct EcEntry {
    uint8_t  no = 0, wake = 0, shut = 0, extra = 0;
    uint32_t ts = 0;        /* the EC's own time, seconds since 1970, see behindS */
    bool     ok = false;    /* false: the EC didn't answer for this one */
    int64_t  when = 0;      /* macOS's time, worked out once when it was read */
    bool same(const EcEntry &o) const {
        return no == o.no && wake == o.wake && shut == o.shut && extra == o.extra && ts == o.ts && ok == o.ok;
    }
};

/* Reads the log a small step per tick (nothing here waits). IO provides:
 *   bool rd(uint8_t reg, uint8_t *v)
 *   bool ask(uint8_t entry)          write CLAN, wait 100 us, write CLAR = 1 */
template <typename IO>
struct EcLogReader {
    enum { CLCN = 0xDE, CLAR = 0xE0, WUCL = 0xE2, SDCL = 0xE3, SDCV = 0xE4, CTS4 = 0xE5 };
    enum Purpose : uint8_t { None, Check1, Check2, Boot, Wake };
    enum Status : uint8_t { NotRead, Reading, Ready, Empty, Changes, NoAnswer };

    EcEntry  log[EC_LOG_KEEP];
    uint8_t  nLog = 0;
    uint8_t  count = 0;     /* CLCN when last read */
    Status   status = NotRead;
    EcEntry  fresh[EC_LOG_WAKE];    /* found by the last wake fetch, newest first */
    uint8_t  nFresh = 0;

    bool busy() const { return purpose != None; }
    bool usable() const { return status == Ready || status == Empty; }

    /* At boot: the newest entry twice (does reading change the log?), then
     * the ones before it. */
    bool startBoot(IO &io) {
        if (busy() || status != NotRead) return false;
        if (!io.rd(CLCN, &count)) return false;
        if (count == 0) { status = Empty; return true; }
        status = Reading;
        begin(Check1, count, 1);
        return true;
    }

    /* After a wake: only entries that weren't there before. */
    bool startWake(IO &io) {
        nFresh = 0;
        if (busy() || !usable()) return false;
        uint8_t c;
        if (!io.rd(CLCN, &c)) return false;
        if (c == count) return true;                    /* nothing new */
        uint8_t n = c > count ? (uint8_t)(c - count) : 1;   /* a smaller number: it started over */
        if (n > EC_LOG_WAKE) n = EC_LOG_WAKE;
        if (n > c) n = c;
        before = count;
        count = c;
        if (n == 0) return true;
        begin(Wake, c, n);
        return true;
    }

    /* The laptop slept in the middle of a fetch: ask for the same one again. */
    void slept() { asked = false; tries = 0; }

    /* The laptop slept while an earlier wake's entries were being fetched:
     * forget them, so that the next startWake finds them again together with
     * the newer ones. An old entry can't be taken for the new wake's then. */
    void dropWake() {
        if (purpose != Wake) { slept(); return; }
        purpose = None;
        nFresh = 0;
        count = before;
    }

    /* One step. True when a fetch has just finished. */
    bool step(IO &io) {
        if (!busy()) return false;
        if (!asked) {
            asked = io.ask(no);
            if (!asked && ++tries >= 10) return finish(EcEntry());
            return false;
        }
        uint8_t v = 0;
        if (!io.rd(CLAR, &v) || v != 0x80) {
            if (++tries < 10) return false;
            EcEntry bad;
            bad.no = no;
            return finish(bad);
        }
        EcEntry e;
        uint8_t t[4] = {0, 0, 0, 0};
        e.no = no;
        e.ok = io.rd(WUCL, &e.wake) && io.rd(SDCL, &e.shut) && io.rd(SDCV, &e.extra);
        for (uint8_t i = 0; i < 4; i++) e.ok = io.rd((uint8_t)(CTS4 + i), &t[i]) && e.ok;
        e.ts = (uint32_t)t[0] | ((uint32_t)t[1] << 8) | ((uint32_t)t[2] << 16) | ((uint32_t)t[3] << 24);
        if (purpose == Check2) {
            uint8_t c = 0;
            if (!io.rd(CLCN, &c)) c = count;
            recount = c;
        }
        return finish(e);
    }

private:
    Purpose purpose = None;
    uint8_t no = 0, left = 0, tries = 0, recount = 0, before = 0;
    bool    asked = false;
    EcEntry first;

    void begin(Purpose p, uint8_t n, uint8_t many) {
        purpose = p; no = n; left = many; tries = 0; asked = false;
    }

    void stop(Status s) { status = s; purpose = None; }

    bool finish(EcEntry e) {
        switch (purpose) {
        case Check1:
            if (!e.ok) { stop(NoAnswer); return true; }
            first = e;
            begin(Check2, no, 1);
            return false;
        case Check2: {
            log[0] = first;
            nLog = 1;
            if (!e.ok || !e.same(first) || recount != count) { stop(Changes); return true; }
            uint8_t more = count - 1 < EC_LOG_KEEP - 1 ? (uint8_t)(count - 1) : (uint8_t)(EC_LOG_KEEP - 1);
            if (more == 0) { stop(Ready); return true; }
            begin(Boot, (uint8_t)(count - 1), more);
            return false;
        }
        case Boot:
            e.no = no;
            log[nLog++] = e;
            if (--left == 0 || nLog >= EC_LOG_KEEP) { stop(Ready); return true; }
            begin(Boot, (uint8_t)(no - 1), left);
            return false;
        case Wake:
            e.no = no;
            fresh[nFresh++] = e;
            if (--left == 0) {
                addFresh();
                stop(Ready);
                return true;
            }
            begin(Wake, (uint8_t)(no - 1), left);
            return false;
        default:
            purpose = None;
            return true;
        }
    }

    void addFresh() {
        uint8_t keep = nLog;
        if (keep + nFresh > EC_LOG_KEEP) keep = (uint8_t)(EC_LOG_KEEP - nFresh);
        for (int i = keep - 1; i >= 0; i--) log[i + nFresh] = log[i];
        for (uint8_t i = 0; i < nFresh; i++) log[i] = fresh[i];
        nLog = (uint8_t)(keep + nFresh);
    }
};

/* Days since 1970-01-01 to a calendar date (proleptic Gregorian). */
static inline void civilDate(int64_t days, int32_t *y, uint32_t *m, uint32_t *d)
{
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    uint32_t doe = (uint32_t)(days - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int32_t)((int64_t)yoe + era * 400) + (*m <= 2 ? 1 : 0);
}

/* ---------------- 0.7.0: what woke the laptop ---------------- */

#define WR_KEEP      8          /* wakes kept */
#define PIN_XHC0     0x3A       /* the USB controllers' wake pins (DSDT GPIO events) */
#define PIN_XHC1     0x3B
/* Bits of a GPIO pin register, as in Linux's pinctrl-amd.h */
#define PIN_INT_STS  (1u << 28)
#define PIN_WAKE_STS (1u << 29)

/* The EC's wake codes, from 0.6.0's records on the MateBook 16 */
#define EC_WAKE_BUTTON 0x03
#define EC_WAKE_USB    0x04
#define EC_WAKE_LID    0x20

enum WakeCause : uint8_t {
    WakePending,        /* still looking */
    WakeUnclear,
    WakeButton,
    WakeLid,
    WakeReader,         /* fingerprint reader: XHC1, and nothing else was on it */
    WakeXhc0,           /* Bluetooth or a device in a top port */
    WakeXhc1            /* a device in a bottom port, or the reader next to one */
};

/* A pin raised its flag during this sleep: set now and not set before. */
static inline bool pinRaised(uint32_t before, uint32_t after)
{
    if (after == 0xFFFFFFFFu || before == 0xFFFFFFFFu) return false;
    return (after & ~before & (PIN_INT_STS | PIN_WAKE_STS)) != 0;
}

/* The entry has to belong to this wake. Both times are the EC's own, so it
 * doesn't matter that its clock runs behind. */
static inline bool entryIsNow(uint32_t entryTs, uint32_t ecNow)
{
    int64_t age = (int64_t)ecNow - (int64_t)entryTs;
    return age >= -3 && age <= 15;
}

struct WakeEvidence {
    uint8_t code = 0;                   /* the EC's code for this wake, 0 = none (yet) */
    bool    xhc0 = false, xhc1 = false; /* the controller raised a wake signal */
    bool    usbKnown = false;           /* macOS has reported both controllers */
    bool    readerOnly = false;         /* at sleep: the reader and nothing else on XHC1 */
    bool    last = false;               /* no more time to wait */
};

/* Only positive evidence counts; anything else is "unclear". */
static inline WakeCause wakeCause(const WakeEvidence &e)
{
    switch (e.code) {
        case 0:              return e.last ? WakeUnclear : WakePending;
        case EC_WAKE_BUTTON: return WakeButton;
        case EC_WAKE_LID:    return WakeLid;
        case EC_WAKE_USB:
            if (e.xhc1 && e.readerOnly) return WakeReader;
            if (!e.usbKnown && !e.last) return WakePending;
            if (e.xhc0 == e.xhc1) return WakeUnclear;       /* both or neither */
            return e.xhc1 ? WakeXhc1 : WakeXhc0;
        default:             return WakeUnclear;
    }
}

static inline bool wakeLightsScreen(WakeCause c) { return c == WakeButton || c == WakeReader; }

/* The name for macOS's log, nullptr = leave it blank */
static inline const char *wakeName(WakeCause c)
{
    switch (c) {
        case WakeButton: return "EC.PowerButton";     /* as on Intel MacBooks */
        case WakeLid:    return "EC.LidOpen";
        case WakeXhc0:   return "XHC0";
        case WakeReader:
        case WakeXhc1:   return "XHC1";
        default:         return nullptr;
    }
}

static inline const char *wakeText(WakeCause c)
{
    switch (c) {
        case WakePending: return "not worked out yet";
        case WakeButton:  return "power button";
        case WakeLid:     return "lid opened";
        case WakeReader:  return "fingerprint reader";
        case WakeXhc0:    return "Bluetooth or a device in a top USB port";
        case WakeXhc1:    return "a device in a bottom USB port, or the fingerprint reader";
        default:          return "unclear";
    }
}

/* ---------------- 0.7.1: how the last session ended ---------------- */

/* The EC's shutdown codes, from tests on the MateBook 16. A restart leaves no
 * entry at all. */
#define EC_SHUT_NORMAL 0x01
#define EC_SHUT_SLEEP  0x03
#define EC_SHUT_FORCED 0x06         /* power button held until it was off */
#define EC_WAKE_START  0x01

/* macOS's "previous shutdown cause" (SMC key MSSD) */
#define MSSD_GOOD   5
#define MSSD_FORCED 3

struct LastShutdown {
    enum Kind : uint8_t { NotRead, NoAnswer, NoEntry, Code } kind = NotRead;
    uint8_t code = 0;
};

/* newest, before: the EC's two newest entries. bootTs: the time of Huawei's
 * latest boot code, written at every cold start and at wakes but not at a
 * restart. The entries' own times can't be used for that: the EC stamps the
 * startup before the firmware has set its slow clock right. */
static inline LastShutdown lastShutdown(const EcEntry &newest, const EcEntry &before, uint32_t bootTs, uint32_t ecNow)
{
    LastShutdown r;
    if (!newest.ok) { r.kind = LastShutdown::NoAnswer; return r; }
    int64_t age = (int64_t)ecNow - (int64_t)bootTs;
    r.kind = LastShutdown::NoEntry;
    if (age < -3 || age > 180) return r;                        /* not a cold start: a restart */
    if (newest.shut) r.code = newest.shut;                      /* the startup wasn't logged */
    else if (newest.wake == EC_WAKE_START && before.ok) r.code = before.shut;
    if (r.code == EC_SHUT_SLEEP) r.code = 0;                    /* that was a sleep, not a shutdown */
    if (r.code) r.kind = LastShutdown::Code;
    return r;
}

/* Only the forced power-off is known for certain to be a bad one. */
static inline int8_t shutdownForMacOS(const LastShutdown &l)
{
    return l.kind == LastShutdown::Code && l.code == EC_SHUT_FORCED ? MSSD_FORCED : MSSD_GOOD;
}

#endif
