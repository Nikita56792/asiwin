/* Auto-generated dynamic DSDT for Apple M2 (T8112, 8-core 4E+4P) */
DefinitionBlock ("DSDT.aml", "DSDT", 2, "APPLE", "T81128C", 0x8112)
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
                        2424,
                        2424,
                        1284,
                        600,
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
                        2424,
                        600,
                        2424
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            4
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
                        2424,
                        2424,
                        1284,
                        600,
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
                        2424,
                        600,
                        2424
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            4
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
                        2424,
                        2424,
                        1284,
                        600,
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
                        2424,
                        600,
                        2424
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            4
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
                        2424,
                        2424,
                        1284,
                        600,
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
                        2424,
                        600,
                        2424
                    })
                    Name (_PSD, Package (0x01)
                    {
                        Package (0x05)
                        {
                            5,
                            0,
                            0,
                            0xFE,
                            4
                        }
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
                        3492,
                        2424,
                        1452,
                        660,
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
                        2424,
                        660,
                        2424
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
                        3492,
                        2424,
                        1452,
                        660,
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
                        2424,
                        660,
                        2424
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
                        3492,
                        2424,
                        1452,
                        660,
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
                        2424,
                        660,
                        2424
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
                        3492,
                        2424,
                        1452,
                        660,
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
                        2424,
                        660,
                        2424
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
                    0x0000000235200000,
                    0x0000000235203FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 739 }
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
            Method (_CBA, 0, NotSerialized) { Return (0x0000000690000000) }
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
                    0x00000000C0000000,
                    0x00000000FFFFFFFF,
                    0x0000000600000000,
                    0x0000000040000000)
                QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000006A0000000,
                    0x00000006BFFFFFFF,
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
                        0x0000000690000000,
                        0x000000069FFFFFFF,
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
                    0x0000000382280000,
                    0x000000038228FFFF,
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
                    0x0000000502280000,
                    0x000000050228FFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 704 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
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
                    0x000000024EB14000,
                    0x000000024EB17FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000024EB30000,
                    0x000000024EB33FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000024EB34000,
                    0x000000024EB37FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 850 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (ANS0)
        {
            Name (_HID, "APPL8112")
            Name (_CID, "APPL0003")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000027BCC0000,
                    0x000000027BD1FFFF,
                    0x0000000000000000,
                    0x0000000000060000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000277408000,
                    0x000000027740BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 724 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (AGX0)
        {
            Name (_HID, "APG08112")
            Name (_CID, "APPL0002")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000204000000,
                    0x00000002063FFFFF,
                    0x0000000000000000,
                    0x0000000002400000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000206400000,
                    0x000000020643FFFF,
                    0x0000000000000000,
                    0x0000000000040000)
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
            Name (_HID, "APA08112")
            Name (_CID, "APPL0005")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000238200000,
                    0x0000000238233FFF,
                    0x0000000000000000,
                    0x0000000000034000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000238400000,
                    0x0000000238417FFF,
                    0x0000000000000000,
                    0x0000000000018000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000235014000,
                    0x0000000235017FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000023501C000,
                    0x000000023501FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000024A980000,
                    0x000000024A9B3FFF,
                    0x0000000000000000,
                    0x0000000000034000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000238300000,
                    0x000000023832FFFF,
                    0x0000000000000000,
                    0x0000000000030000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 760 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 359 }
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
                    0x000000023E400000,
                    0x000000023E46BFFF,
                    0x0000000000000000,
                    0x000000000006C000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 501 }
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
                    0x0000000235010000,
                    0x0000000235013FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 761 }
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
            Name (_HID, "APC08112")
            Name (_CID, "APPL000B")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000022A000000,
                    0x000000022C4A7FFF,
                    0x0000000000000000,
                    0x00000000024A8000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000023B700000,
                    0x000000023B717FFF,
                    0x0000000000000000,
                    0x0000000000018000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000023C260000,
                    0x000000023C263FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000022C4C4000,
                    0x000000022C4C7FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000022C4A8000,
                    0x000000022C4ABFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000022C4B4000,
                    0x000000022C4B7FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000022C4BC000,
                    0x000000022C4BFFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 269 }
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
                    0x000000038304C000,
                    0x000000038304FFFF,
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
                    0x0000000502A90000,
                    0x0000000502A93FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000502800000,
                    0x0000000502803FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000050304C000,
                    0x000000050304FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000503000000,
                    0x000000050303FFFF,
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
            Name (_HID, "APM08112")
            Name (_CID, "APPL000E")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000268000000,
                    0x000000026900FFFF,
                    0x0000000000000000,
                    0x0000000001010000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000269010000,
                    0x0000000269013FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000269014000,
                    0x0000000269403FFF,
                    0x0000000000000000,
                    0x00000000003F0000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000267100000,
                    0x000000026755BFFF,
                    0x0000000000000000,
                    0x000000000045C000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000267800000,
                    0x0000000267FFFFFF,
                    0x0000000000000000,
                    0x0000000000800000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000267050000,
                    0x0000000267057FFF,
                    0x0000000000000000,
                    0x0000000000008000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000267030000,
                    0x0000000267033FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000267040000,
                    0x0000000267043FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000265000000,
                    0x0000000265003FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000265004000,
                    0x0000000265007FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000265008000,
                    0x000000026500BFFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000026500C000,
                    0x000000026500FFFF,
                    0x0000000000000000,
                    0x0000000000004000)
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
            Name (_HID, "APN08112")
            Name (_CID, "APPL8900")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000026A000000,
                    0x000000026B7FFFFF,
                    0x0000000000000000,
                    0x0000000001800000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000026B800000,
                    0x000000026B803FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000026B810000,
                    0x000000026B813FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000026B820000,
                    0x000000026B823FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000026B804000,
                    0x000000026B807FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x000000023B724000,
                    0x000000023B727FFF,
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
            Name (_CRT, 3832)
            Name (_HOT, 3782)
            Name (_PSV, 3682)
            Name (_TC1, 1)
            Name (_TC2, 2)
            Name (_TSP, 50)
            Name (_PSL, Package ()
            {
                \_SB.DIE0.CLU0.CPU0,
                \_SB.DIE0.CLU0.CPU1,
                \_SB.DIE0.CLU0.CPU2,
                \_SB.DIE0.CLU0.CPU3,
                \_SB.DIE0.CLU1.CPU4,
                \_SB.DIE0.CLU1.CPU5,
                \_SB.DIE0.CLU1.CPU6,
                \_SB.DIE0.CLU1.CPU7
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
