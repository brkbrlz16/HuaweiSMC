/*
 * HuaweiSMC - EC shutdown/wake log reader and wake record (0.6.0)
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
        count = c;
        if (n == 0) return true;
        begin(Wake, c, n);
        return true;
    }

    /* The laptop slept in the middle of a fetch: ask for the same one again. */
    void slept() { asked = false; tries = 0; }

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
    uint8_t no = 0, left = 0, tries = 0, recount = 0;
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

/* ---------------- wake record ---------------- */

#define WR_KEEP     8       /* wakes kept */
#define WR_PINS     184     /* GPIO pins of this FCH (63 is the master register) */

/* Bits of a GPIO pin register, as in Linux's pinctrl-amd.h */
#define PIN_LEVEL   (1u << 16)
#define PIN_INT_STS (1u << 28)
#define PIN_WAKE_STS (1u << 29)

/* What the hardware said. The hooks fill this in: they must not allocate,
 * lock or call out, so it is plain memory. */
struct HwState {
    uint32_t button = 0, xhc0 = 0, xhc1 = 0;    /* pin registers 0, 0x3A, 0x3B */
    uint32_t wakeMap[6] = {0, 0, 0, 0, 0, 0};   /* pins with the wake flag */
    uint32_t intMap[6] = {0, 0, 0, 0, 0, 0};    /* pins with the interrupt flag */
    uint16_t pm1 = 0;                           /* ACPI PM1 status */
    uint32_t gpe = 0;                           /* ACPI GPE0 status */
    bool     valid = false;
};

static inline bool mapHas(const uint32_t *map, uint32_t pin) { return (map[pin >> 5] >> (pin & 31)) & 1; }

static inline const char *pinName(uint32_t pin)
{
    switch (pin) {                              /* from the DSDT's GPIO events */
        case 0x00: return "power button";
        case 0x02: return "GPP1";
        case 0x09: return "touchpad";
        case 0x11: return "GPP2";
        case 0x12: return "GPP4";
        case 0x18: return "GPP3";
        case 0x36: return "sensor hub";
        case 0x3A: return "XHC0";
        case 0x3B: return "XHC1";
        case 0x3D: return "AZAL";
        case 0x3E: return "ACP";
        case 0x44: return "GPP0";
        default:   return nullptr;
    }
}

#endif
