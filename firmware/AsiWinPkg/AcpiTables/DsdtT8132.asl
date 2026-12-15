/* Auto-generated dynamic DSDT for Apple M4 (T8132, 10-core 6E+4P) */
DefinitionBlock ("DSDT.aml", "DSDT", 2, "APPLE", "T813210C", 0x8132)
{
    Scope (\_SB)
    {
        Name (AWFL, 0xA5000000)
        OperationRegion (SENR, SystemMemory, 0x00000000F4008000, 0x00000100)
        Field (SENR, DWordAcc, NoLock, Preserve)
        {
            BLDP,   32,
            BLKB,   32,
            ALSL,   32,
            SCAP,   32,
            LIDC,   32,
            HANG,   32,
            TMPC,   32,
            TMPG,   32,
            TMPB,   32,
            ACON,   32,
            EVTS,   32,
            Offset (0x30),
            AMIC,   32,
            ASTS,   32,
            Offset (0x40),
            FLGL,   32,
            FLGH,   32
        }

        Name (CPPF, 0x43505031)
        Method (_OSC, 4, Serialized)
        {
            If (SizeOf (Arg3) < 8)
            {
                Return (Arg3)
            }
            CreateDWordField (Arg3, 0, CDW1)
            CreateDWordField (Arg3, 4, CDW2)
            If (Arg0 == ToUUID ("0811B06E-4A27-44F9-8D60-3CBBC22E7B48"))
            {
                CDW1 &= 0xFFFFFFE1
                If (Arg1 != 1)
                {
                    CDW1 |= 0x08
                }
                Else
                {
                    Local0 = CDW2
                    CDW2 &= 0xFFFFFEFF
                    If (CPPF != 0x43505031)
                    {
                        CDW2 &= 0xFFFFAF9F
                    }
                    If (Local0 != CDW2)
                    {
                        CDW1 |= 0x10
                    }
                    If (SizeOf (Arg3) >= 12)
                    {
                        CreateDWordField (Arg3, 8, CDW3)
                        If (CDW3 != 0)
                        {
                            CDW1 |= 0x10
                            CDW3 = 0
                        }
                    }
                }
            }
            Else
            {
                CDW1 |= 0x04
            }
            Return (Arg3)
        }

        Device (DIE0)
        {
            Name (_HID, "ACPI0010")
            Name (_UID, 0)

            Device (CLU0)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 1)
                Device (CPU0)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 0)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        2808,
                        2808,
                        1476,
                        900,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009000, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009028, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400902C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009008, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009010, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009034, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009030, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        900,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            6
                        }
                    })
                }
                Device (CPU1)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 1)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        2808,
                        2808,
                        1476,
                        900,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009040, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009068, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400906C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009048, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009050, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009074, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009070, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        900,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            6
                        }
                    })
                }
                Device (CPU2)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 2)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        2808,
                        2808,
                        1476,
                        900,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009080, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090A8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090AC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009088, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009090, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090B4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090B0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        900,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            6
                        }
                    })
                }
                Device (CPU3)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 3)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        2808,
                        2808,
                        1476,
                        900,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090C0, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090E8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090EC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40090C8, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40090D0, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090F4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40090F0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        900,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            6
                        }
                    })
                }
                Device (CPU4)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 4)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        2808,
                        2808,
                        1476,
                        900,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009100, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009128, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400912C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009108, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009110, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009134, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009130, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        900,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            6
                        }
                    })
                }
                Device (CPU5)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 5)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        2808,
                        2808,
                        1476,
                        900,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009140, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009168, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400916C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009148, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009150, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009174, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009170, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        900,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            6
                        }
                    })
                }
            }
            Device (CLU1)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 2)
                Device (CPU6)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 6)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        4104,
                        2808,
                        1800,
                        912,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009180, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091A8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091AC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009188, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009190, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091B4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091B0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        912,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            1,
                            0xFE,
                            4
                        }
                    })
                }
                Device (CPU7)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 7)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        4104,
                        2808,
                        1800,
                        912,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091C0, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091E8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091EC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40091C8, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40091D0, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091F4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40091F0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        912,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            1,
                            0xFE,
                            4
                        }
                    })
                }
                Device (CPU8)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 8)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        4104,
                        2808,
                        1800,
                        912,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009200, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009228, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400922C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009208, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009210, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009234, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009230, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        912,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            1,
                            0xFE,
                            4
                        }
                    })
                }
                Device (CPU9)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 9)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                    Name (_LPI, Package ()
                    {
                        0,
                        0,
                        2,
                        Package ()
                        {
                            1,
                            1,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000001, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "WFI Standby"
                        },
                        Package ()
                        {
                            100,
                            40,
                            1,
                            0,
                            0,
                            0,
                            ResourceTemplate () { Register (FFixedHW, 0x20, 0x00, 0x0000000000000002, 0x03) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                            "Core Retention"
                        }
                    })
                    Name (_CPC, Package ()
                    {
                        23,
                        3,
                        4104,
                        2808,
                        1800,
                        912,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009240, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009268, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400926C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009248, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009250, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009274, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009270, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2808,
                        912,
                        2808
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            1,
                            0xFE,
                            4
                        }
                    })
                }
            }
        }

        Device (COM0)
        {
            Name (_HID, "APPL8900")
            Name (_UID, 0)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003AD200000,
                    0x00000003AD203FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 713 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x00) }
        }

        Device (PCI0)
        {
            Name (_HID, "PNP0A08")
            Name (_CID, "PNP0A03")
            Name (_SEG, 0)
            Name (_BBN, 0)
            Name (_UID, "PCI0")
            Name (_CCA, 1)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Method (_CBA, 0, NotSerialized) { Return (0x0000001CB0000000) }
            Method (_OSC, 4, Serialized)
            {
                CreateDWordField (Arg3, 0, CDW1)
                If (Arg0 == ToUUID ("33DB4D5B-1FF7-401C-9657-7441C03DD766"))
                {
                    CreateDWordField (Arg3, 8, CDW3)
                    If (Arg1 != 1)
                    {
                        CDW1 |= 0x08
                    }
                    Local0 = CDW3
                    CDW3 &= 0x3C
                    If (Local0 != CDW3)
                    {
                        CDW1 |= 0x10
                    }
                }
                Else
                {
                    CDW1 |= 0x04
                }
                Return (Arg3)
            }
            Name (_CRS, ResourceTemplate ()
            {
                WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,
                    0x0000,
                    0x0000,
                    0x0008,
                    0x0000,
                    0x0009)
                QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000080000000,
                    0x00000000BFFFFFFF,
                    0x0000000B00000000,
                    0x0000000040000000)
                QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000BC0000000,
                    0x0000000BDFFFFFFF,
                    0x0000000000000000,
                    0x0000000020000000)
            })
            Device (RES0)
            {
                Name (_HID, "PNP0C02")
                Name (_UID, 0)
                Name (_CRS, ResourceTemplate ()
                {
                    QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                        0x0000000000000000,
                        0x0000001CB0000000,
                        0x0000001CBFFFFFFF,
                        0x0000000000000000,
                        0x0000000010000000)
                })
                Method (_STA, 0, NotSerialized) { Return (0x0F) }
            }
        }

        Device (XHC0)
        {
            Name (_HID, "PNP0D10")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000402280000,
                    0x000000040228FFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 740 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00200000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (XHC1)
        {
            Name (_HID, "PNP0D10")
            Name (_UID, 1)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040A280000,
                    0x000000040A28FFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 704 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00008000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (AINP)
        {
            Name (_HID, "APPL0004")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000394B14000,
                    0x0000000394B17FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000394B30000,
                    0x0000000394B33FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000394B34000,
                    0x0000000394B37FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000394600000,
                    0x0000000394687FFF,
                    0x0000000000000000,
                    0x0000000000088000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 723 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (ANS0)
        {
            Name (_HID, "APPL8132")
            Name (_CID, "APPL0003")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000004C5CC0000,
                    0x00000004C5D1FFFF,
                    0x0000000000000000,
                    0x0000000000060000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000481608000,
                    0x000000048160BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 712 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (AGX0)
        {
            Name (_HID, "APG08132")
            Name (_CID, "APPL0002")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000300000000,
                    0x00000003025FFFFF,
                    0x0000000000000000,
                    0x0000000002600000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000302600000,
                    0x0000000302687FFF,
                    0x0000000000000000,
                    0x0000000000088000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 714 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 718 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00010000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (AUD0)
        {
            Name (_HID, "APA08132")
            Name (_CID, "APPL0005")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000393800000,
                    0x0000000393833FFF,
                    0x0000000000000000,
                    0x0000000000034000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000393300000,
                    0x0000000393333FFF,
                    0x0000000000000000,
                    0x0000000000034000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003AD014000,
                    0x00000003AD017FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003AD01C000,
                    0x00000003AD01FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 475 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 478 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00040000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (PEP0)
        {
            Name (_HID, "APP08132")
            Name (_CID, "APPL0006")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000210E00000,
                    0x0000000210E7FFFF,
                    0x0000000000000000,
                    0x0000000000080000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000211E00000,
                    0x0000000211E7FFFF,
                    0x0000000000000000,
                    0x0000000000080000)
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00020000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (SMC0)
        {
            Name (_HID, "APPL0007")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000038C600000,
                    0x000000038C687FFF,
                    0x0000000000000000,
                    0x0000000000088000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000038C050000,
                    0x000000038C053FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 725 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00020000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (UCM0)
        {
            Name (_HID, "APPL0008")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000388908000,
                    0x000000038890BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000388A08000,
                    0x0000000388A0BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00020000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
            Name (_UPC, Package (0x04)
            {
                0xFF,
                0x09,
                0x00000000,
                0x00000000
            })
            Name (_PLD, Package (0x01)
            {
                ToPLD (
                    PLD_Revision           = 0x2,
                    PLD_IgnoreColor        = 0x1,
                    PLD_Red                = 0x0,
                    PLD_Green              = 0x0,
                    PLD_Blue               = 0x0,
                    PLD_Width              = 0x0,
                    PLD_Height             = 0x0,
                    PLD_UserVisible        = 0x1,
                    PLD_Dock               = 0x0,
                    PLD_Lid                = 0x0,
                    PLD_Panel              = "LEFT",
                    PLD_VerticalPosition   = "CENTER",
                    PLD_HorizontalPosition = "LEFT",
                    PLD_Shape              = "OVAL",
                    PLD_GroupOrientation   = 0x0,
                    PLD_GroupToken         = 0x0,
                    PLD_GroupPosition      = 0x1,
                    PLD_Bay                = 0x0,
                    PLD_Ejectable          = 0x0,
                    PLD_EjectRequired      = 0x0,
                    PLD_CabinetNumber      = 0x0,
                    PLD_CardCageNumber     = 0x0,
                    PLD_Reference          = 0x0,
                    PLD_Rotation           = 0x0,
                    PLD_Order              = 0x0)
            })
            Device (CON0)
            {
                Name (_ADR, 0x00000000)
                Name (_UPC, Package (0x04)
                {
                    0xFF,
                    0x09,
                    0x00000000,
                    0x00000000
                })
                Name (_PLD, Package (0x01)
                {
                    ToPLD (
                        PLD_Revision           = 0x2,
                        PLD_IgnoreColor        = 0x1,
                        PLD_Red                = 0x0,
                        PLD_Green              = 0x0,
                        PLD_Blue               = 0x0,
                        PLD_Width              = 0x0,
                        PLD_Height             = 0x0,
                        PLD_UserVisible        = 0x1,
                        PLD_Dock               = 0x0,
                        PLD_Lid                = 0x0,
                        PLD_Panel              = "LEFT",
                        PLD_VerticalPosition   = "CENTER",
                        PLD_HorizontalPosition = "LEFT",
                        PLD_Shape              = "OVAL",
                        PLD_GroupOrientation   = 0x0,
                        PLD_GroupToken         = 0x0,
                        PLD_GroupPosition      = 0x1,
                        PLD_Bay                = 0x0,
                        PLD_Ejectable          = 0x0,
                        PLD_EjectRequired      = 0x0,
                        PLD_CabinetNumber      = 0x0,
                        PLD_CardCageNumber     = 0x0,
                        PLD_Reference          = 0x0,
                        PLD_Rotation           = 0x0,
                        PLD_Order              = 0x0)
                })
            }
            Device (CON1)
            {
                Name (_ADR, 0x00000001)
                Name (_UPC, Package (0x04)
                {
                    0xFF,
                    0x09,
                    0x00000000,
                    0x00000000
                })
                Name (_PLD, Package (0x01)
                {
                    ToPLD (
                        PLD_Revision           = 0x2,
                        PLD_IgnoreColor        = 0x1,
                        PLD_Red                = 0x0,
                        PLD_Green              = 0x0,
                        PLD_Blue               = 0x0,
                        PLD_Width              = 0x0,
                        PLD_Height             = 0x0,
                        PLD_UserVisible        = 0x1,
                        PLD_Dock               = 0x0,
                        PLD_Lid                = 0x0,
                        PLD_Panel              = "LEFT",
                        PLD_VerticalPosition   = "CENTER",
                        PLD_HorizontalPosition = "RIGHT",
                        PLD_Shape              = "OVAL",
                        PLD_GroupOrientation   = 0x0,
                        PLD_GroupToken         = 0x0,
                        PLD_GroupPosition      = 0x2,
                        PLD_Bay                = 0x0,
                        PLD_Ejectable          = 0x0,
                        PLD_EjectRequired      = 0x0,
                        PLD_CabinetNumber      = 0x0,
                        PLD_CardCageNumber     = 0x0,
                        PLD_Reference          = 0x0,
                        PLD_Rotation           = 0x0,
                        PLD_Order              = 0x0)
                })
            }
        }

        Device (CAM0)
        {
            Name (_HID, "APC08132")
            Name (_CID, "APPL000B")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000048C000000,
                    0x000000048E8BFFFF,
                    0x0000000000000000,
                    0x00000000028C0000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000380700000,
                    0x0000000380717FFF,
                    0x0000000000000000,
                    0x0000000000018000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000048E920000,
                    0x000000048E927FFF,
                    0x0000000000000000,
                    0x0000000000008000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000048E8C0000,
                    0x000000048E8CBFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000048E8E0000,
                    0x000000048E8EBFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000048E900000,
                    0x000000048E90BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 715 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00080000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (ATC0)
        {
            Name (_HID, "APPL000C")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000402A90000,
                    0x0000000402A93FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000402800000,
                    0x0000000402803FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040304C000,
                    0x000000040304FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
            })
            Method (_STA, 0, NotSerialized) { Return (0x00) }
        }

        Device (ATC1)
        {
            Name (_HID, "APPL000C")
            Name (_UID, 1)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040AA90000,
                    0x000000040AA93FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040A800000,
                    0x000000040A803FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040B04C000,
                    0x000000040B04FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040B000000,
                    0x000000040B03FFFF,
                    0x0000000000000000,
                    0x0000000000040000)
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00100000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (MED0)
        {
            Name (_HID, "APM08132")
            Name (_CID, "APPL000E")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A0000000,
                    0x00000003A101FFFF,
                    0x0000000000000000,
                    0x0000000001020000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A1020000,
                    0x00000003A103FFFF,
                    0x0000000000000000,
                    0x0000000000020000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A1040000,
                    0x00000003A1403FFF,
                    0x0000000000000000,
                    0x00000000003C4000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000421100000,
                    0x000000042155BFFF,
                    0x0000000000000000,
                    0x000000000045C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000421800000,
                    0x0000000421FFFFFF,
                    0x0000000000000000,
                    0x0000000000800000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000421050000,
                    0x0000000421053FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000421080000,
                    0x000000042108BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000004210A0000,
                    0x00000004210ABFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A5000000,
                    0x00000003A5003FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A5020000,
                    0x00000003A502BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A5060000,
                    0x00000003A5063FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003A5080000,
                    0x00000003A508BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 719 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 720 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 721 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00400000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (ANE0)
        {
            Name (_HID, "APN08132")
            Name (_CID, "APPL000F")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000500000000,
                    0x00000005017FFFFF,
                    0x0000000000000000,
                    0x0000000001800000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000501800000,
                    0x000000050180BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000501820000,
                    0x000000050182BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000501840000,
                    0x000000050184BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000501810000,
                    0x0000000501813FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000380724000,
                    0x0000000380727FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000501850000,
                    0x0000000501FFFFFF,
                    0x0000000000000000,
                    0x00000000007B0000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 722 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00800000) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (TPM0)
        {
            Name (_HID, "MSFT0101")
            Name (_UID, 0)
            Name (_STR, Unicode ("Apple Silicon CRB TPM 2.0"))
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000000F4000000,
                    0x00000000F4004FFF,
                    0x0000000000000000,
                    0x0000000000005000)
            })
            Name (TPMF, 0x54504D31)
            Method (_STA, 0, NotSerialized)
            {
                If (TPMF == 0x54504D31)
                {
                    Return (0x0F)
                }
                Return (0x00)
            }
            Name (PPRQ, 0)
            Name (PPRM, 0)
            Name (LPPR, 0)
            Name (PPRP, 0)
            Name (TPM2, Package (2) { 0, 0 })
            Name (TPM3, Package (3) { 0, 0, 0 })
            Name (TPMN, Package (1) { 0x00 })
            Name (TPMV, Package (2) { 0x01, Package (2) { 0x02, 0x00 } })
            Method (_DSM, 4, Serialized)
            {
                /* TCG Physical Presence Interface Specification 1.30 */
                If (Arg0 == ToUUID ("3DDDFAA6-361B-4EB4-A424-8D10089D1653"))
                {
                    Switch (ToInteger (Arg2))
                    {
                        Case (0)
                        {
                            /* Standard Query: Functions 0..8 supported (0x01FF) */
                            Return (Buffer () { 0xFF, 0x01 })
                        }
                        Case (1)
                        {
                            /* Get Physical Presence Interface Version */
                            Return ("1.3")
                        }
                        Case (2)
                        {
                            /* Submit TPM Operation Request to Pre-OS Environment */
                            If (ObjectType (Arg3) == 4)
                            {
                                If (SizeOf (Arg3) >= 1)
                                {
                                    PPRQ = DerefOf (Index (Arg3, 0))
                                }
                            }
                            ElseIf (ObjectType (Arg3) == 1)
                            {
                                PPRQ = Arg3
                            }
                            ElseIf (ObjectType (Arg3) == 3)
                            {
                                If (SizeOf (Arg3) >= 1)
                                {
                                    PPRQ = ToInteger (Arg3)
                                }
                            }
                            PPRM = 0
                            Return (0)
                        }
                        Case (3)
                        {
                            /* Get Pending TPM Operation Requested By the OS */
                            If (ToInteger (Arg1) == 2)
                            {
                                Store (0, Index (TPM3, 0))
                                Store (PPRQ, Index (TPM3, 1))
                                Store (PPRM, Index (TPM3, 2))
                                Return (TPM3)
                            }
                            Store (0, Index (TPM2, 0))
                            Store (PPRQ, Index (TPM2, 1))
                            Return (TPM2)
                        }
                        Case (4)
                        {
                            /* Get Platform-Specific Action to Transition to Pre-OS: 2=Reboot */
                            Return (2)
                        }
                        Case (5)
                        {
                            /* Return TPM Operation Response to OS Environment */
                            Store (0, Index (TPM3, 0))
                            Store (LPPR, Index (TPM3, 1))
                            Store (PPRP, Index (TPM3, 2))
                            Return (TPM3)
                        }
                        Case (6)
                        {
                            /* Submit Preferred User Language: 3=Not Implemented */
                            Return (3)
                        }
                        Case (7)
                        {
                            /* Submit TPM Operation Request to Pre-OS Environment 2 */
                            If (ObjectType (Arg3) == 4)
                            {
                                If (SizeOf (Arg3) >= 1)
                                {
                                    PPRQ = DerefOf (Index (Arg3, 0))
                                }
                                If ((ToInteger (Arg1) == 2) && (SizeOf (Arg3) >= 2))
                                {
                                    PPRM = DerefOf (Index (Arg3, 1))
                                }
                                Else
                                {
                                    PPRM = 0
                                }
                            }
                            ElseIf (ObjectType (Arg3) == 1)
                            {
                                PPRQ = Arg3
                                PPRM = 0
                            }
                            ElseIf (ObjectType (Arg3) == 3)
                            {
                                If (SizeOf (Arg3) >= 1)
                                {
                                    PPRQ = ToInteger (Arg3)
                                }
                                PPRM = 0
                            }
                            Return (0)
                        }
                        Case (8)
                        {
                            /* Get User Confirmation Status: 4=Allowed, no user confirmation */
                            Return (4)
                        }
                        Default
                        {
                            Return (1)
                        }
                    }
                }
                /* TCG Platform Reset Attack Mitigation (Memory Clear / MOR) */
                If (Arg0 == ToUUID ("376054ED-CC13-4675-901C-4756D7F2D45D"))
                {
                    Switch (ToInteger (Arg2))
                    {
                        Case (0)
                        {
                            /* Standard Query: Functions 0..1 supported (0x03) */
                            Return (Buffer () { 0x03 })
                        }
                        Case (1)
                        {
                            /* Memory Clear Request: 0=Success (accepts Package or Integer Arg3) */
                            Return (0)
                        }
                        Default
                        {
                            Return (1)
                        }
                    }
                }
                /* TCG Hardware Information */
                If (Arg0 == ToUUID ("CF8E16A5-C1E8-4E25-B712-4F54A96702C8"))
                {
                    Switch (ToInteger (Arg2))
                    {
                        Case (0)
                        {
                            Return (Buffer () { 0x03 })
                        }
                        Case (1)
                        {
                            If (_STA () == 0x00)
                            {
                                Return (TPMN)
                            }
                            Return (TPMV)
                        }
                        Default
                        {
                            Return (Buffer () { 0x00 })
                        }
                    }
                }
                Return (Buffer () { 0x00 })
            }
        }

        ThermalZone (TZ00)
        {
            Name (_TZP, 50)
            Name (_CRT, 3982)
            Name (_HOT, 3932)
            Name (_PSV, 3732)
            Name (_TC1, 1)
            Name (_TC2, 2)
            Name (_TSP, 50)
            Name (_PSL, Package ()
            {
                \_SB.DIE0.CLU0.CPU0,
                \_SB.DIE0.CLU0.CPU1,
                \_SB.DIE0.CLU0.CPU2,
                \_SB.DIE0.CLU0.CPU3,
                \_SB.DIE0.CLU0.CPU4,
                \_SB.DIE0.CLU0.CPU5,
                \_SB.DIE0.CLU1.CPU6,
                \_SB.DIE0.CLU1.CPU7,
                \_SB.DIE0.CLU1.CPU8,
                \_SB.DIE0.CLU1.CPU9
            })
            Method (_TMP, 0, NotSerialized)
            {
                Local0 = \_SB.TMPC
                If ((Local0 < 2732) || (Local0 > 4032))
                {
                    Return (3082)
                }
                Return (Local0)
            }
        }

        Device (LID0)
        {
            Name (_HID, "PNP0C0D")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Method (_LID, 0, NotSerialized)
            {
                If (\_SB.LIDC == 1)
                {
                    Return (0)
                }
                Return (1)
            }
        }

        Device (PWRB)
        {
            Name (_HID, "PNP0C0C")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (ADP0)
        {
            Name (_HID, "ACPI0003")
            Name (_UID, 0)
            Name (_PCL, Package () { \_SB })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Method (_PSR, 0, NotSerialized)
            {
                If (\_SB.ACON != 0)
                {
                    Return (1)
                }
                Return (0)
            }
        }

        Device (GED0)
        {
            Name (_HID, "ACPI0013")
            Name (_UID, 0)
            Name (_CRS, ResourceTemplate ()
            {
                Interrupt (ResourceConsumer, Edge, ActiveHigh, ExclusiveAndWake) { 716 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Method (_EVT, 1, Serialized)
            {
                If (Arg0 == 716)
                {
                    Local0 = \_SB.EVTS
                    \_SB.EVTS = Local0
                    If ((Local0 & 0x01) != 0)
                    {
                        Notify (\_SB.LID0, 0x80)
                    }
                    If ((Local0 & 0x02) != 0)
                    {
                        Notify (\_SB.ADP0, 0x80)
                        If ((\_SB.AWFL & 0x00020000) != 0)
                        {
                            Notify (\_SB.SMC0, 0x80)
                        }
                    }
                    If ((Local0 & 0x04) != 0)
                    {
                        Notify (\_SB.TZ00, 0x80)
                    }
                    If ((Local0 & 0x08) != 0)
                    {
                        Notify (\_SB.PWRB, 0x80)
                    }
                }
            }
        }
    }
}
