/* Auto-generated dynamic DSDT for Apple M4 (T8132, 10-core 6E+4P) */
DefinitionBlock ("DSDT.aml", "DSDT", 2, "APPLE", "T813210C", 0x8132)
{
    Scope (\_SB)
    {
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
                        2890,
                        2890,
                        1320,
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
                        2890,
                        2890,
                        1320,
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
                        4408,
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
                        4408,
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
                        4408,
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
                        4408,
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
                    0x00000003AD200FFF,
                    0x0000000000000000,
                    0x0000000000001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 1046 }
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

        Device (AINP)
        {
            Name (_HID, "APPL0001")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x00000003AD100000,
                    0x00000003AD103FFF,
                    0x0000000000000000,
                    0x0000000000004000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 1047 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (AGX0)
        {
            Name (_HID, "APPL0002")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000386000000,
                    0x000000038603FFFF,
                    0x0000000000000000,
                    0x0000000000040000)
            })
            Method (_STA, 0, NotSerialized) { Return (0x00) }
        }

        Device (ANS0)
        {
            Name (_HID, "APPL0003")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000081600000,
                    0x000000008160FFFF,
                    0x0000000000000000,
                    0x0000000000010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 1004 }
            })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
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
    }
}
