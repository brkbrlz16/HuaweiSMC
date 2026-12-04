/*
 * SSDT-HWSMC: small helper methods for HuaweiSMC.kext
 * Huawei MateBook 16 (Ryzen 7 5800H)
 *
 * The kext calls these on \_SB.WMIW (the Huawei WMI device, _UID "HWMI").
 * They only read or write EC fields the DSDT already defines.
 * Nothing calls them on Windows, so the table is harmless there.
 */
DefinitionBlock ("", "SSDT", 2, "HACK", "HWSMC", 0x00000000)
{
    External (_SB_.WMIW, DeviceObj)
    External (_SB_.PCI0.LPC0.ECOK, MethodObj)        // 0 Arguments
    External (_SB_.PCI0.LPC0.EC0_, DeviceObj)
    External (_SB_.PCI0.LPC0.EC0_.OKEC, IntObj)
    External (_SB_.BATT._BST, MethodObj)              // 0 Arguments
    External (_SB_.PCI0.LPC0.EC0_.FNLE, FieldUnitObj) // Fn-lock state + LED (byte 0x04 bit 1)
    External (_SB_.PCI0.LPC0.EC0_.ACPW, FieldUnitObj) // charger watts (0x0F)
    External (_SB_.PCI0.LPC0.EC0_.LFSV, FieldUnitObj) // left fan rpm (0xCB)
    External (_SB_.PCI0.LPC0.EC0_.RFSV, FieldUnitObj) // right fan rpm (0xCD)
    External (_SB_.PCI0.LPC0.EC0_.KBBL, FieldUnitObj) // kbd backlight 0/1/2 (0xE9)
    External (_SB_.PCI0.LPC0.EC0_.KBLD, FieldUnitObj) // kbd backlight timeout s (0x60)
    External (_SB_.PCI0.LPC0.EC0_.MUTX, FieldUnitObj) // mic mute LED (0xAE)
    External (_SB_.PCI0.LPC0.EC0_.TCPU, FieldUnitObj) // 0x10 CPU
    External (_SB_.PCI0.LPC0.EC0_.TTC1, FieldUnitObj) // 0x12 Type-C 1
    External (_SB_.PCI0.LPC0.EC0_.TCNC, FieldUnitObj) // 0x13
    External (_SB_.PCI0.LPC0.EC0_.TCGN, FieldUnitObj) // 0x15
    External (_SB_.PCI0.LPC0.EC0_.TCVN, FieldUnitObj) // 0x16
    External (_SB_.PCI0.LPC0.EC0_.DDRN, FieldUnitObj) // 0x17 DDR
    External (_SB_.PCI0.LPC0.EC0_.TTC2, FieldUnitObj) // 0x18 Type-C 2
    External (_SB_.PCI0.LPC0.EC0_.MBNT, FieldUnitObj) // 0x19 mainboard
    External (_SB_.PCI0.LPC0.EC0_.BTMP, FieldUnitObj) // 0xAA battery

    /* Our own small view of the EC, used only to test EC access after wake */
    Scope (\_SB.PCI0.LPC0.EC0)
    {
        OperationRegion (HWER, EmbeddedControl, Zero, 0xFF)
        Field (HWER, ByteAcc, NoLock, Preserve)
        {
            Offset (0x04),
            HR04,   8,
            Offset (0x0F),
            HR0F,   8,
            Offset (0xE9),
            HRE9,   8
        }
    }

    Scope (\_SB.WMIW)
    {
        /* ---- diagnostics (0.2) ---- */

        /* Returns 0x5A5A without touching the EC: proves the method call works */
        Method (HPNG, 0, NotSerialized)
        {
            Return (0x5A5A)
        }

        /* EC ready flag as the firmware sees it: (ECOK << 4) | OKEC */
        Method (HECK, 0, NotSerialized)
        {
            Return (((\_SB.PCI0.LPC0.ECOK () << 0x04) | \_SB.PCI0.LPC0.EC0.OKEC))
        }

        /* Raw EC byte through our own region: Arg0 0 = 0x04, 1 = 0x0F, 2 = 0xE9 */
        Method (HRAW, 1, NotSerialized)
        {
            If ((Arg0 == Zero))
            {
                Return (\_SB.PCI0.LPC0.EC0.HR04)
            }
            If ((Arg0 == One))
            {
                Return (\_SB.PCI0.LPC0.EC0.HR0F)
            }
            Return (\_SB.PCI0.LPC0.EC0.HRE9)
        }

        /* Battery voltage through the firmware's own _BST (mV) */
        Method (HBVL, 0, NotSerialized)
        {
            Local0 = \_SB.BATT._BST ()
            Return (DerefOf (Local0 [0x03]))
        }

        /* Fn-lock: get (0/1), set (0/1). Returns 0xFF if the EC isn't ready. */
        Method (HFNG, 0, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                Return (\_SB.PCI0.LPC0.EC0.FNLE)
            }
            Return (0xFF)
        }

        Method (HFNS, 1, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                \_SB.PCI0.LPC0.EC0.FNLE = (Arg0 & One)
            }
        }

        /* Charger watts (0 = none / rejected) */
        Method (HACP, 0, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                Return (\_SB.PCI0.LPC0.EC0.ACPW)
            }
            Return (Zero)
        }

        /* Fan rpm: Arg0 = 0 left, 1 right */
        Method (HFAN, 1, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                If ((Arg0 == Zero))
                {
                    Return (\_SB.PCI0.LPC0.EC0.LFSV)
                }
                Return (\_SB.PCI0.LPC0.EC0.RFSV)
            }
            Return (Zero)
        }

        /* Temperatures (C): CPU, TC1, TCNC, TCGN, TCVN, DDR, TC2, MB, BATT */
        Method (HSEN, 0, NotSerialized)
        {
            Local0 = Package (0x09) {0, 0, 0, 0, 0, 0, 0, 0, 0}
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                Local0 [Zero] = \_SB.PCI0.LPC0.EC0.TCPU
                Local0 [One]  = \_SB.PCI0.LPC0.EC0.TTC1
                Local0 [0x02] = \_SB.PCI0.LPC0.EC0.TCNC
                Local0 [0x03] = \_SB.PCI0.LPC0.EC0.TCGN
                Local0 [0x04] = \_SB.PCI0.LPC0.EC0.TCVN
                Local0 [0x05] = \_SB.PCI0.LPC0.EC0.DDRN
                Local0 [0x06] = \_SB.PCI0.LPC0.EC0.TTC2
                Local0 [0x07] = \_SB.PCI0.LPC0.EC0.MBNT
                Local0 [0x08] = \_SB.PCI0.LPC0.EC0.BTMP
            }
            Return (Local0)
        }

        /* Keyboard backlight level 0/1/2 (0xFF = EC not ready) */
        Method (HKBG, 0, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                Return (\_SB.PCI0.LPC0.EC0.KBBL)
            }
            Return (0xFF)
        }

        Method (HKBS, 1, NotSerialized)
        {
            If ((\_SB.PCI0.LPC0.ECOK () && (Arg0 <= 0x02)))
            {
                \_SB.PCI0.LPC0.EC0.KBBL = Arg0
            }
        }

        /* Keyboard backlight timeout (seconds, as set by Huawei PC Manager) */
        Method (HKTG, 0, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                Return (\_SB.PCI0.LPC0.EC0.KBLD)
            }
            Return (0xFFFF)
        }

        /* Set keyboard backlight timeout in seconds (0 = never), as PC Manager does */
        Method (HKTS, 1, NotSerialized)
        {
            If ((\_SB.PCI0.LPC0.ECOK () && (Arg0 <= 0xFFFF)))
            {
                \_SB.PCI0.LPC0.EC0.KBLD = Arg0
            }
        }

        /* Mic mute LED: 0 off, 1 on (for the later helper) */
        Method (HMUS, 1, NotSerialized)
        {
            If (\_SB.PCI0.LPC0.ECOK ())
            {
                \_SB.PCI0.LPC0.EC0.MUTX = (Arg0 & One)
            }
        }
    }
}
