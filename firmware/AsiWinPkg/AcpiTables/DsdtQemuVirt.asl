/* Auto-generated dynamic DSDT for QEMU virt bench (M4 Max 16c 4E+6P+6P topology) */
DefinitionBlock ("DSDT.aml", "DSDT", 2, "APPLE", "QEMUM4MX", 0x6041)
{
    Scope (\_SB)
    {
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
                }
                Device (CPU1)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 1)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPU2)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 2)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPU3)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 3)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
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
                }
                Device (CPU5)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 5)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPU6)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 6)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPU7)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 7)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPU8)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 8)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPU9)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 9)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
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
                }
                Device (CPUB)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 11)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPUC)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 12)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPUD)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 13)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPUE)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 14)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
                Device (CPUF)
                {
                    Name (_HID, "ACPI0007")
                    Name (_UID, 15)
                    Method (_STA, 0, NotSerialized) { Return (0x0F) }
                }
            }
        }

        Device (COM0)
        {
            Name (_HID, "ARMH0011")
            Name (_UID, 0)
            Name (_CRS, ResourceTemplate ()
            {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000009000000,
                    0x0000000009000FFF,
                    0x0000000000000000,
                    0x0000000000001000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 33 }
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
            Method (_CBA, 0, NotSerialized) { Return (0x0000004010000000) }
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
                    0x00FF,
                    0x0000,
                    0x0100)
                QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000000010000000,
                    0x000000003EFEFFFF,
                    0x0000000000000000,
                    0x000000002EFF0000)
                QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x0000000000000000,
                    0x0000008000000000,
                    0x000000FFFFFFFFFF,
                    0x0000000000000000,
                    0x0000008000000000)
            })
            Device (RES0)
            {
                Name (_HID, "PNP0C02")
                Name (_UID, 0)
                Name (_CRS, ResourceTemplate ()
                {
                    QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                        0x0000000000000000,
                        0x0000004010000000,
                        0x000000401FFFFFFF,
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
            Method (_STA, 0, NotSerialized) { Return (0x00) }
        }

        Device (AGX0)
        {
            Name (_HID, "APPL0002")
            Name (_UID, 0)
            Name (_CCA, 1)
            Method (_STA, 0, NotSerialized) { Return (0x00) }
        }

        Device (ANS0)
        {
            Name (_HID, "APPL0003")
            Name (_UID, 0)
            Name (_CCA, 1)
            Method (_STA, 0, NotSerialized) { Return (0x00) }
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
