/* Auto-generated dynamic DSDT for Apple M4 Max (T6041, 16-core 4E+6P+6P) */
DefinitionBlock ("DSDT.aml", "DSDT", 2, "APPLE", "T604116C", 0x6041)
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
            CreateDWordField (Arg3, 0, CDW1)
            If (Arg0 == ToUUID ("0811B06E-4A27-44F9-8D60-3CBBC22E7B48"))
            {
                If (Arg1 != 1)
                {
                    CDW1 |= 0x08
                }
                ElseIf (SizeOf (Arg3) >= 8)
                {
                    CreateDWordField (Arg3, 4, CDW2)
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
                        2890,
                        2890,
                        1320,
                        700,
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
                        2890,
                        700,
                        2890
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
                        2890,
                        2890,
                        1320,
                        700,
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
                        2890,
                        700,
                        2890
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
                        2890,
                        2890,
                        1320,
                        700,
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
                        2890,
                        700,
                        2890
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
                        2890,
                        2890,
                        1320,
                        700,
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
                        2890,
                        700,
                        2890
                    })
                }
            }
            Device (CLU1)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 2)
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
                        4512,
                        2890,
                        1668,
                        700,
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
                        2890,
                        700,
                        2890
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
                        4512,
                        2890,
                        1668,
                        700,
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
                        2890,
                        700,
                        2890
                    })
                }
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
                        4512,
                        2890,
                        1668,
                        700,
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
                        2890,
                        700,
                        2890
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
                        4512,
                        2890,
                        1668,
                        700,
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
                        2890,
                        700,
                        2890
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
                        4512,
                        2890,
                        1668,
                        700,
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
                        2890,
                        700,
                        2890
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
                        4512,
                        2890,
                        1668,
                        700,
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
                        2890,
                        700,
                        2890
                    })
                }
            }
            Device (CLU2)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 3)
                Device (CPUA)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 10)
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
                        4512,
                        2890,
                        1668,
                        700,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009280, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092A8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092AC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009288, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009290, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092B4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092B0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2890,
                        700,
                        2890
                    })
                }
                Device (CPUB)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 11)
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
                        4512,
                        2890,
                        1668,
                        700,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092C0, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092E8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092EC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40092C8, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40092D0, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092F4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40092F0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2890,
                        700,
                        2890
                    })
                }
                Device (CPUC)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 12)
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
                        4512,
                        2890,
                        1668,
                        700,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009300, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009328, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400932C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009308, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009310, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009334, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009330, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2890,
                        700,
                        2890
                    })
                }
                Device (CPUD)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 13)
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
                        4512,
                        2890,
                        1668,
                        700,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009340, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009368, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F400936C, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009348, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009350, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009374, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009370, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2890,
                        700,
                        2890
                    })
                }
                Device (CPUE)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 14)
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
                        4512,
                        2890,
                        1668,
                        700,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F4009380, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093A8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093AC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009388, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F4009390, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093B4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093B0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2890,
                        700,
                        2890
                    })
                }
                Device (CPUF)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 15)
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
                        4512,
                        2890,
                        1668,
                        700,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093C0, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093E8, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093EC, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40093C8, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x40, 0x00, 0x00000000F40093D0, 0x04) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093F4, 0x03) },
                        ResourceTemplate () { Register (SystemMemory, 0x20, 0x00, 0x00000000F40093F0, 0x03) },
                        0,
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        ResourceTemplate () { Register (SystemMemory, 0x00, 0x00, 0x0000000000000000, ) },
                        2890,
                        700,
                        2890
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
                    0x0000000429200000,
                    0x0000000429203FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 713 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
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

        Device (XHC1)
        {
            Name (_HID, "PNP0D10")
            Name (_UID, 1)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000038A280000,
                    0x000000038A28FFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 704 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (XHC2)
        {
            Name (_HID, "PNP0D10")
            Name (_UID, 2)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000392280000,
                    0x000000039228FFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 708 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00000002) == 0)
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
                    0x0000000514B14000,
                    0x0000000514B17FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000514B30000,
                    0x0000000514B33FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000514B34000,
                    0x0000000514B37FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000514600000,
                    0x0000000514687FFF,
                    0x0000000000000000,
                    0x0000000000088000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 776 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00000008) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (ANS0)
        {
            Name (_HID, "APPL6041")
            Name (_CID, "APPL0003")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000044DCC0000,
                    0x000000044DCCFFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040DCC0000,
                    0x000000040DD2000F,
                    0x0000000000000000,
                    0x0000000000060010)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000409600000,
                    0x0000000409687FFF,
                    0x0000000000000000,
                    0x0000000000088000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000040DC50000,
                    0x000000040DC5BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 712 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If ((\_SB.AWFL & 0x00000004) == 0)
                {
                    Return (0x00)
                }
                Return (0x0F)
            }
        }

        Device (AGX0)
        {
            Name (_HID, "APG06041")
            Name (_CID, "APPL0002")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000288000000,
                    0x000000028B757FFF,
                    0x0000000000000000,
                    0x0000000003758000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 714 }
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
            Name (_HID, "APA06041")
            Name (_CID, "APPL0005")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000513800000,
                    0x0000000513833FFF,
                    0x0000000000000000,
                    0x0000000000034000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000513300000,
                    0x0000000513333FFF,
                    0x0000000000000000,
                    0x0000000000034000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 754 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 757 }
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
            Name (_HID, "APPL0006")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000210E00000,
                    0x0000000210E3FFFF,
                    0x0000000000000000,
                    0x0000000000040000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000211E00000,
                    0x0000000211E3FFFF,
                    0x0000000000000000,
                    0x0000000000040000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000212E00000,
                    0x0000000212E3FFFF,
                    0x0000000000000000,
                    0x0000000000040000)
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
                    0x000000050C600000,
                    0x000000050C687FFF,
                    0x0000000000000000,
                    0x0000000000088000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 999 }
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
                    0x0000000509188000,
                    0x000000050918BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000509184000,
                    0x0000000509187FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000509180000,
                    0x0000000509183FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000509198000,
                    0x000000050919BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000509194000,
                    0x0000000509197FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000509190000,
                    0x0000000509193FFF,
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
            Name (_HID, "APC06041")
            Name (_CID, "APPL000B")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000580000000,
                    0x0000000583FEFFFF,
                    0x0000000000000000,
                    0x0000000003FF0000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000502280000,
                    0x000000050228402B,
                    0x0000000000000000,
                    0x000000000000402C)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000005022A0000,
                    0x00000005022A3FFF,
                    0x0000000000000000,
                    0x0000000000004000)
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
                    0x0000000382A90000,
                    0x0000000382A93FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000382800000,
                    0x0000000382803FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000038324C000,
                    0x000000038324FFFF,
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
                    0x000000038AA90000,
                    0x000000038AA93FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000038A800000,
                    0x000000038A803FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000038B24C000,
                    0x000000038B24FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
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
            Name (_HID, "APM06041")
            Name (_CID, "APPL000E")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000280000000,
                    0x000000028101FFFF,
                    0x0000000000000000,
                    0x0000000001020000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000281020000,
                    0x000000028102BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000028102C000,
                    0x0000000281403FFF,
                    0x0000000000000000,
                    0x00000000003D8000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000283100000,
                    0x000000028355BFFF,
                    0x0000000000000000,
                    0x000000000045C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000283800000,
                    0x0000000283FFFFFF,
                    0x0000000000000000,
                    0x0000000000800000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000283050000,
                    0x0000000283053FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000002830A0000,
                    0x00000002830ABFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000283080000,
                    0x000000028308BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000487000000,
                    0x000000048701FFFF,
                    0x0000000000000000,
                    0x0000000000020000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000487020000,
                    0x000000048702BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000487060000,
                    0x000000048707FFFF,
                    0x0000000000000000,
                    0x0000000000020000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000487080000,
                    0x000000048708BFFF,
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
            Name (_HID, "APN06041")
            Name (_CID, "APPL8900")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000484000000,
                    0x00000004857FFFFF,
                    0x0000000000000000,
                    0x0000000001800000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000485800000,
                    0x000000048580BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000485820000,
                    0x000000048582BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000485840000,
                    0x000000048584BFFF,
                    0x0000000000000000,
                    0x000000000000C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000485810000,
                    0x0000000485813FFF,
                    0x0000000000000000,
                    0x0000000000004000)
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
            Name (TPMF, 0x54504D30)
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
            Name (_CRT, 3832)
            Name (_HOT, 3782)
            Name (_PSV, 3682)
            Name (_TC1, 1)
            Name (_TC2, 2)
            Name (_TSP, 50)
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
