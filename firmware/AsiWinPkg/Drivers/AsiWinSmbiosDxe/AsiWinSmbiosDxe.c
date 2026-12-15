/** @file
  AsiWinSmbiosDxe: Complete SMBIOS 3.4 tables (Types 0, 1, 2, 3, 4, 7, 16, 17,
  19, 32) for Native Windows 11 ARM64 on Apple Silicon (T8112 M2 / T8132 M4 / T6041 M4 Max).

  Derives a deterministic RFC 4122 UUIDv5 (SHA-1) System UUID from the real Mac's
  FDT /serial-number (with deterministic /chosen or /compatible+/model fallback;
  never random per boot) so Windows 11 activation, BitLocker, and machine identity
  remain stable across every reboot.

  MdeModulePkg's SmbiosDxe appends the Type 127 end-of-table record and publishes
  the 64-bit SMBIOS 3.4 entry point table.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/FdtHob.h>
#include <IndustryStandard/SmBios.h>
#include <Protocol/Smbios.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <AsiWinSocConfig.h>

#define MAX_STRINGS         10U
#define MAX_IDENTITY_BYTES  192U
#define MAX_SERIAL_CHARS    64U

#pragma pack (1)
//
// SMBIOS 2.7+/3.4 Type 3 layout with 0 contained elements (SKUNumber at offset 0x15).
//
typedef struct {
  SMBIOS_STRUCTURE       Hdr;
  SMBIOS_TABLE_STRING    Manufacturer;
  UINT8                  Type;
  SMBIOS_TABLE_STRING    Version;
  SMBIOS_TABLE_STRING    SerialNumber;
  SMBIOS_TABLE_STRING    AssetTag;
  UINT8                  BootupState;
  UINT8                  PowerSupplyState;
  UINT8                  ThermalState;
  UINT8                  SecurityStatus;
  UINT8                  OemDefined[4];
  UINT8                  Height;
  UINT8                  NumberofPowerCords;
  UINT8                  ContainedElementCount;
  UINT8                  ContainedElementRecordLength;
  SMBIOS_TABLE_STRING    SKUNumber;
} ASI_SMBIOS_TABLE_TYPE3;
#pragma pack ()

STATIC_ASSERT (sizeof (ASI_SMBIOS_TABLE_TYPE3) == 22, "SMBIOS Type 3 (0 contained elements) must be 22 bytes");

//
// Fixed RFC 4122 UUIDv5 namespace for AsiWinPkg Apple Silicon platforms
// (4e2a9c15-8f30-4b71-a6e2-0d5b9c31784a in network byte order).
//
STATIC CONST UINT8  mAsiWinUuidNamespace[16] = {
  0x4E, 0x2A, 0x9C, 0x15, 0x8F, 0x30, 0x4B, 0x71,
  0xA6, 0xE2, 0x0D, 0x5B, 0x9C, 0x31, 0x78, 0x4A
};

//
// Freestanding RFC 3174 SHA-1 implementation for deterministic UUIDv5 generation.
//
typedef struct {
  UINT32    State[5];
  UINT64    BitCount;
  UINT8     Buffer[64];
} SHA1_CTX;

STATIC
UINT32
Rotl32 (
  IN UINT32  Value,
  IN UINTN   Bits
  )
{
  return (Value << Bits) | (Value >> (32U - Bits));
}

STATIC
VOID
Sha1Transform (
  IN OUT UINT32       State[5],
  IN     CONST UINT8  Block[64]
  )
{
  UINT32  W[80];
  UINT32  A;
  UINT32  B;
  UINT32  C;
  UINT32  D;
  UINT32  E;
  UINT32  F;
  UINT32  K;
  UINT32  Temp;
  UINTN   Idx;

  for (Idx = 0; Idx < 16; Idx++) {
    W[Idx] = ((UINT32)Block[Idx * 4 + 0] << 24) |
             ((UINT32)Block[Idx * 4 + 1] << 16) |
             ((UINT32)Block[Idx * 4 + 2] << 8)  |
             ((UINT32)Block[Idx * 4 + 3]);
  }

  for (Idx = 16; Idx < 80; Idx++) {
    W[Idx] = Rotl32 (W[Idx - 3] ^ W[Idx - 8] ^ W[Idx - 14] ^ W[Idx - 16], 1);
  }

  A = State[0];
  B = State[1];
  C = State[2];
  D = State[3];
  E = State[4];

  for (Idx = 0; Idx < 80; Idx++) {
    if (Idx < 20) {
      F = (B & C) | ((~B) & D);
      K = 0x5A827999U;
    } else if (Idx < 40) {
      F = B ^ C ^ D;
      K = 0x6ED9EBA1U;
    } else if (Idx < 60) {
      F = (B & C) | (B & D) | (C & D);
      K = 0x8F1BBCDCU;
    } else {
      F = B ^ C ^ D;
      K = 0xCA62C1D6U;
    }

    Temp = Rotl32 (A, 5) + F + E + K + W[Idx];
    E    = D;
    D    = C;
    C    = Rotl32 (B, 30);
    B    = A;
    A    = Temp;
  }

  State[0] += A;
  State[1] += B;
  State[2] += C;
  State[3] += D;
  State[4] += E;
}

STATIC
VOID
Sha1Init (
  OUT SHA1_CTX  *Ctx
  )
{
  Ctx->State[0] = 0x67452301U;
  Ctx->State[1] = 0xEFCDAB89U;
  Ctx->State[2] = 0x98BADCFEU;
  Ctx->State[3] = 0x10325476U;
  Ctx->State[4] = 0xC3D2E1F0U;
  Ctx->BitCount = 0;
  ZeroMem (Ctx->Buffer, sizeof (Ctx->Buffer));
}

STATIC
VOID
Sha1Update (
  IN OUT SHA1_CTX     *Ctx,
  IN     CONST UINT8  *Data,
  IN     UINTN        Len
  )
{
  UINTN  BufIdx;
  UINTN  Offset;

  BufIdx         = (UINTN)((Ctx->BitCount >> 3) & 63ULL);
  Ctx->BitCount += ((UINT64)Len << 3);
  Offset         = 0;

  while (Offset < Len) {
    Ctx->Buffer[BufIdx++] = Data[Offset++];
    if (BufIdx == 64U) {
      Sha1Transform (Ctx->State, Ctx->Buffer);
      BufIdx = 0;
    }
  }
}

STATIC
VOID
Sha1Final (
  IN OUT SHA1_CTX  *Ctx,
  OUT    UINT8     Digest[20]
  )
{
  UINT64  TotalBits;
  UINT8   Pad;
  UINT8   LenBytes[8];
  UINTN   BufIdx;
  UINTN   Idx;

  TotalBits = Ctx->BitCount;
  Pad       = 0x80;
  Sha1Update (Ctx, &Pad, 1);

  Pad    = 0x00;
  BufIdx = (UINTN)((Ctx->BitCount >> 3) & 63ULL);
  while (BufIdx != 56U) {
    Sha1Update (Ctx, &Pad, 1);
    BufIdx = (UINTN)((Ctx->BitCount >> 3) & 63ULL);
  }

  for (Idx = 0; Idx < 8; Idx++) {
    LenBytes[Idx] = (UINT8)((TotalBits >> (56U - Idx * 8U)) & 0xFFU);
  }

  Sha1Update (Ctx, LenBytes, 8);

  for (Idx = 0; Idx < 5; Idx++) {
    Digest[Idx * 4 + 0] = (UINT8)((Ctx->State[Idx] >> 24) & 0xFFU);
    Digest[Idx * 4 + 1] = (UINT8)((Ctx->State[Idx] >> 16) & 0xFFU);
    Digest[Idx * 4 + 2] = (UINT8)((Ctx->State[Idx] >> 8) & 0xFFU);
    Digest[Idx * 4 + 3] = (UINT8)(Ctx->State[Idx] & 0xFFU);
  }
}

//
// Derive an RFC 4122 UUIDv5 (SHA-1) encoded into SMBIOS 2.6+ EFI_GUID format.
//
STATIC
VOID
DeriveUuidV5 (
  IN  CONST UINT8  *Seed,
  IN  UINTN        SeedLen,
  OUT EFI_GUID     *UuidOut
  )
{
  SHA1_CTX  Ctx;
  UINT8     Digest[20];

  Sha1Init (&Ctx);
  Sha1Update (&Ctx, mAsiWinUuidNamespace, sizeof (mAsiWinUuidNamespace));
  Sha1Update (&Ctx, Seed, SeedLen);
  Sha1Final (&Ctx, Digest);

  //
  // RFC 4122 Section 4.3: version = 5 (0101), variant = RFC 4122 (10xx).
  //
  Digest[6] = (UINT8)((Digest[6] & 0x0FU) | 0x50U);
  Digest[8] = (UINT8)((Digest[8] & 0x3FU) | 0x80U);

  //
  // SMBIOS spec Section 7.2.1 wire order: Data1/Data2/Data3 little-endian,
  // Data4[0..7] big-endian (matches EDK2 EFI_GUID layout on AArch64).
  //
  UuidOut->Data1 = ((UINT32)Digest[0] << 24) |
                   ((UINT32)Digest[1] << 16) |
                   ((UINT32)Digest[2] << 8)  |
                   ((UINT32)Digest[3]);
  UuidOut->Data2 = (UINT16)(((UINT16)Digest[4] << 8) | (UINT16)Digest[5]);
  UuidOut->Data3 = (UINT16)(((UINT16)Digest[6] << 8) | (UINT16)Digest[7]);
  CopyMem (UuidOut->Data4, &Digest[8], 8);
}

STATIC
UINT64
ReadBe64 (
  IN CONST VOID  *Ptr
  )
{
  CONST UINT8  *Bytes;
  UINT32       Hi;
  UINT32       Lo;

  Bytes = (CONST UINT8 *)Ptr;
  Hi    = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(Bytes + 0)));
  Lo    = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(Bytes + 4)));
  return LShiftU64 ((UINT64)Hi, 32) | (UINT64)Lo;
}

STATIC
VOID *
GetFdtBase (
  VOID
  )
{
  VOID  *Hob;
  VOID  *Fdt;

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if (Hob == NULL) {
    return NULL;
  }

  Fdt = (VOID *)(UINTN)(*(UINT64 *)GET_GUID_HOB_DATA (Hob));
  if ((Fdt == NULL) || (FdtCheckHeader (Fdt) != 0)) {
    return NULL;
  }

  return Fdt;
}

STATIC
BOOLEAN
CopyFdtAsciiProp (
  IN  VOID         *FdtBase,
  IN  INT32        NodeOffset,
  IN  CONST CHAR8  *PropName,
  OUT CHAR8        *OutBuf,
  IN  UINTN        OutCap
  )
{
  CONST CHAR8  *Prop;
  INT32        PropLen;
  UINTN        Idx;
  UINTN        OutIdx;

  if ((FdtBase == NULL) || (NodeOffset < 0) || (OutCap < 2)) {
    return FALSE;
  }

  Prop = (CONST CHAR8 *)FdtGetProp (FdtBase, NodeOffset, PropName, &PropLen);
  if ((Prop == NULL) || (PropLen <= 0)) {
    return FALSE;
  }

  OutIdx = 0;
  for (Idx = 0; Idx < (UINTN)PropLen && OutIdx + 1 < OutCap; Idx++) {
    CHAR8  Ch;

    Ch = Prop[Idx];
    if (Ch == '\0') {
      break;
    }

    if ((Ch >= 0x20) && (Ch <= 0x7E)) {
      if ((OutIdx == 0) && (Ch == ' ')) {
        continue;
      }

      OutBuf[OutIdx++] = Ch;
    }
  }

  while ((OutIdx > 0) && (OutBuf[OutIdx - 1] == ' ')) {
    OutIdx--;
  }

  OutBuf[OutIdx] = '\0';
  return (OutIdx > 0);
}

STATIC
BOOLEAN
FdtRootHasCompatible (
  IN VOID         *FdtBase,
  IN CONST CHAR8  *Compat
  )
{
  CONST CHAR8  *Prop;
  INT32        PropLen;
  INT32        Pos;
  UINTN        CompatLen;

  if ((FdtBase == NULL) || (Compat == NULL)) {
    return FALSE;
  }

  CompatLen = AsciiStrLen (Compat);
  if (CompatLen == 0) {
    return FALSE;
  }

  Prop = (CONST CHAR8 *)FdtGetProp (FdtBase, 0, "compatible", &PropLen);
  if ((Prop == NULL) || (PropLen <= 0)) {
    return FALSE;
  }

  Pos = 0;
  while (Pos < PropLen) {
    INT32    Start;
    INT32    End;
    UINTN    Idx;
    BOOLEAN  Match;

    Start = Pos;
    End   = Start;
    while ((End < PropLen) && (Prop[End] != '\0')) {
      End++;
    }

    if ((UINTN)(End - Start) == CompatLen) {
      Match = TRUE;
      for (Idx = 0; Idx < CompatLen; Idx++) {
        CHAR8  A;
        CHAR8  B;

        A = Prop[Start + (INT32)Idx];
        B = Compat[Idx];
        if ((A >= 'A') && (A <= 'Z')) {
          A = (CHAR8)(A - 'A' + 'a');
        }

        if ((B >= 'A') && (B <= 'Z')) {
          B = (CHAR8)(B - 'A' + 'a');
        }

        if (A != B) {
          Match = FALSE;
          break;
        }
      }

      if (Match) {
        return TRUE;
      }
    }

    Pos = End + 1;
  }

  return FALSE;
}

STATIC
BOOLEAN
AsciiContainsTokenNoCase (
  IN CONST CHAR8  *Haystack,
  IN CONST CHAR8  *Needle,
  IN BOOLEAN      RequireNonDigitAfter
  )
{
  UINTN  HayLen;
  UINTN  NeedLen;
  UINTN  Pos;
  UINTN  Idx;

  if ((Haystack == NULL) || (Needle == NULL)) {
    return FALSE;
  }

  HayLen  = AsciiStrLen (Haystack);
  NeedLen = AsciiStrLen (Needle);
  if ((NeedLen == 0) || (NeedLen > HayLen)) {
    return FALSE;
  }

  for (Pos = 0; Pos + NeedLen <= HayLen; Pos++) {
    BOOLEAN  Match;

    Match = TRUE;
    for (Idx = 0; Idx < NeedLen; Idx++) {
      CHAR8  A;
      CHAR8  B;

      A = Haystack[Pos + Idx];
      B = Needle[Idx];
      if ((A >= 'A') && (A <= 'Z')) {
        A = (CHAR8)(A - 'A' + 'a');
      }

      if ((B >= 'A') && (B <= 'Z')) {
        B = (CHAR8)(B - 'A' + 'a');
      }

      if (A != B) {
        Match = FALSE;
        break;
      }
    }

    if (Match) {
      if (RequireNonDigitAfter && ((Pos + NeedLen) < HayLen)) {
        CHAR8  Next;

        Next = Haystack[Pos + NeedLen];
        if ((Next >= '0') && (Next <= '9')) {
          continue;
        }
      }

      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
FdtHasModelToken (
  IN VOID         *FdtBase,
  IN CONST CHAR8  *Token,
  IN BOOLEAN      RequireNonDigitAfter
  )
{
  CHAR8  Buf[160];
  INT32  ProductOffset;

  if ((FdtBase == NULL) || (Token == NULL)) {
    return FALSE;
  }

  if (CopyFdtAsciiProp (FdtBase, 0, "model", Buf, sizeof (Buf)) &&
      AsciiContainsTokenNoCase (Buf, Token, RequireNonDigitAfter))
  {
    return TRUE;
  }

  if (CopyFdtAsciiProp (FdtBase, 0, "product-name", Buf, sizeof (Buf)) &&
      AsciiContainsTokenNoCase (Buf, Token, RequireNonDigitAfter))
  {
    return TRUE;
  }

  ProductOffset = FdtSubnodeOffset (FdtBase, 0, "product");
  if ((ProductOffset >= 0) &&
      CopyFdtAsciiProp (FdtBase, ProductOffset, "product-name", Buf, sizeof (Buf)) &&
      AsciiContainsTokenNoCase (Buf, Token, RequireNonDigitAfter))
  {
    return TRUE;
  }

  return FALSE;
}

STATIC
VOID
ExtractSystemIdentity (
  IN  VOID         *FdtBase,
  IN  CONST CHAR8  *FallbackSerial,
  IN  CONST CHAR8  *FallbackModel,
  OUT CHAR8        *SerialOut,
  IN  UINTN        SerialCap,
  OUT CHAR8        *SeedOut,
  IN  UINTN        SeedCap,
  OUT CONST CHAR8  **SourceLabelOut
  )
{
  INT32  ChosenOffset;
  CHAR8  CompatBuf[96];
  CHAR8  ModelBuf[96];
  BOOLEAN  HaveCompat;
  BOOLEAN  HaveModel;

  //
  // 1. Real Mac hardware serial number from FDT root /serial-number (copied from ADT by m1n1).
  //
  if (CopyFdtAsciiProp (FdtBase, 0, "serial-number", SerialOut, SerialCap)) {
    AsciiSPrint (SeedOut, SeedCap, "apple-serial:%a", SerialOut);
    *SourceLabelOut = "fdt:/serial-number";
    return;
  }

  //
  // 2. FDT /chosen serial properties (never random /chosen/kaslr-seed!).
  //
  if (FdtBase != NULL) {
    ChosenOffset = FdtSubnodeOffset (FdtBase, 0, "chosen");
    if ((ChosenOffset >= 0) &&
        (CopyFdtAsciiProp (FdtBase, ChosenOffset, "serial-number", SerialOut, SerialCap) ||
         CopyFdtAsciiProp (FdtBase, ChosenOffset, "apple,serial-number", SerialOut, SerialCap) ||
         CopyFdtAsciiProp (FdtBase, ChosenOffset, "system-serial", SerialOut, SerialCap)))
    {
      AsciiSPrint (SeedOut, SeedCap, "apple-serial:%a", SerialOut);
      *SourceLabelOut = "fdt:/chosen/serial";
      return;
    }
  }

  //
  // 3. Deterministic fallback from FDT root compatible + model.
  //
  AsciiStrCpyS (SerialOut, SerialCap, FallbackSerial);
  HaveCompat = CopyFdtAsciiProp (FdtBase, 0, "compatible", CompatBuf, sizeof (CompatBuf));
  HaveModel  = CopyFdtAsciiProp (FdtBase, 0, "model", ModelBuf, sizeof (ModelBuf));
  if (HaveCompat || HaveModel) {
    AsciiSPrint (
      SeedOut,
      SeedCap,
      "apple-fdt:%a:%a:%a",
      HaveCompat ? CompatBuf : FallbackSerial,
      HaveModel ? ModelBuf : FallbackModel,
      FallbackSerial
      );
    *SourceLabelOut = "fdt:compatible+model";
    return;
  }

  //
  // 4. Static deterministic SoC fallback (never random).
  //
  AsciiSPrint (SeedOut, SeedCap, "apple-soc:%a:%a", FallbackModel, FallbackSerial);
  *SourceLabelOut = "soc-fallback";
}

STATIC
UINT32
DiscoverFdtCoreCount (
  IN VOID    *FdtBase,
  IN UINT32  FallbackCores
  )
{
  INT32       CpusOffset;
  INT32       NodeOffset;
  CONST VOID  *Prop;
  INT32       PropLen;
  UINT32      Count;

  if (FdtBase == NULL) {
    return FallbackCores;
  }

  CpusOffset = FdtSubnodeOffset (FdtBase, 0, "cpus");
  if (CpusOffset < 0) {
    return FallbackCores;
  }

  Count = 0;
  for (NodeOffset = FdtFirstSubnode (FdtBase, CpusOffset);
       NodeOffset >= 0 && Count < ASI_MAX_CORES;
       NodeOffset = FdtNextSubnode (FdtBase, NodeOffset))
  {
    Prop = FdtGetProp (FdtBase, NodeOffset, "device_type", &PropLen);
    if ((Prop != NULL) && (PropLen >= 4) && (CompareMem (Prop, "cpu", 4) == 0)) {
      Count++;
    }
  }

  return (Count > 0) ? Count : FallbackCores;
}

STATIC
VOID
DiscoverSystemMemory (
  IN  VOID    *FdtBase,
  IN  UINT32  SocTarget,
  OUT UINT64  *BaseOut,
  OUT UINT64  *SizeOut
  )
{
  INT32       NodeOffset;
  CONST VOID  *Prop;
  INT32       PropLen;
  UINT64      LowestBase;
  UINT64      TotalSize;
  INT32       Offset;

  LowestBase = MAX_UINT64;
  TotalSize  = 0;

  if (FdtBase != NULL) {
    for (NodeOffset = FdtFirstSubnode (FdtBase, 0);
         NodeOffset >= 0;
         NodeOffset = FdtNextSubnode (FdtBase, NodeOffset))
    {
      Prop = FdtGetProp (FdtBase, NodeOffset, "device_type", &PropLen);
      if ((Prop == NULL) || (PropLen < 7) || (CompareMem (Prop, "memory", 7) != 0)) {
        continue;
      }

      Prop = FdtGetProp (FdtBase, NodeOffset, "reg", &PropLen);
      if ((Prop == NULL) || (PropLen < 16)) {
        continue;
      }

      for (Offset = 0; Offset + 16 <= PropLen; Offset += 16) {
        UINT64  RegBase;
        UINT64  RegSize;

        RegBase = ReadBe64 ((CONST UINT8 *)Prop + Offset);
        RegSize = ReadBe64 ((CONST UINT8 *)Prop + Offset + 8);
        if (RegSize == 0) {
          continue;
        }

        if (RegBase < LowestBase) {
          LowestBase = RegBase;
        }

        if (RegSize <= (MAX_UINT64 - TotalSize)) {
          TotalSize += RegSize;
        } else {
          TotalSize = MAX_UINT64;
        }
      }
    }
  }

  if (TotalSize == 0) {
    LowestBase = PcdGet64 (PcdSystemMemoryBase);
    TotalSize  = PcdGet64 (PcdSystemMemorySize);
  }

  if (TotalSize == 0) {
    if ((SocTarget == ASI_SOC_T8112) || FdtRootHasCompatible (FdtBase, "apple,t8103")) {
      LowestBase = 0x800000000ULL;
      TotalSize  = 16ULL * SIZE_1GB;
    } else if ((SocTarget == ASI_SOC_T8132) || FdtRootHasCompatible (FdtBase, "apple,t8132")) {
      LowestBase = 0x10000000000ULL;
      TotalSize  = 16ULL * SIZE_1GB;
    } else {
      LowestBase = 0x10000000000ULL;
      TotalSize  = 48ULL * SIZE_1GB;
    }
  }

  *BaseOut = (LowestBase == MAX_UINT64) ? 0ULL : LowestBase;
  *SizeOut = TotalSize;
}

STATIC
EFI_STATUS
AddRecord (
  IN  EFI_SMBIOS_PROTOCOL  *Smbios,
  IN  VOID                 *Formal,
  IN  UINTN                FormalSize,
  IN  CONST CHAR8          *Strings[MAX_STRINGS],
  OUT EFI_SMBIOS_HANDLE    *HandleOut OPTIONAL
  )
{
  EFI_STATUS               Status;
  EFI_SMBIOS_HANDLE        Handle;
  EFI_SMBIOS_TABLE_HEADER  *Record;
  UINTN                    Total;
  UINTN                    Index;
  UINT8                    *Cursor;
  UINTN                    Len;
  UINTN                    StringCount;

  Total       = FormalSize;
  StringCount = 0;
  for (Index = 0; Index < MAX_STRINGS; Index++) {
    if (Strings[Index] != NULL) {
      //
      // SMBIOS spec Section 6.1.3 forbids zero-length strings inside the string-set
      // because an empty string produces 00h 00h and prematurely terminates the record.
      //
      Len = AsciiStrLen (Strings[Index]);
      if (Len == 0) {
        return EFI_INVALID_PARAMETER;
      }

      Total += Len + 1;
      StringCount++;
    }
  }

  //
  // SMBIOS spec Section 6.1.3: formatted area followed by strings (each NUL-terminated)
  // and a final NUL byte; if 0 strings, followed by two NUL bytes (00h 00h).
  //
  Total += (StringCount == 0) ? 2U : 1U;

  Record = AllocateZeroPool (Total);
  if (Record == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (Record, Formal, FormalSize);
  Cursor = (UINT8 *)Record + FormalSize;
  for (Index = 0; Index < MAX_STRINGS; Index++) {
    if (Strings[Index] != NULL) {
      Len = AsciiStrLen (Strings[Index]) + 1;
      CopyMem (Cursor, Strings[Index], Len);
      Cursor += Len;
    }
  }

  Handle = SMBIOS_HANDLE_PI_RESERVED;
  Status = Smbios->Add (Smbios, NULL, &Handle, Record);
  FreePool (Record);
  if (!EFI_ERROR (Status) && (HandleOut != NULL)) {
    *HandleOut = Handle;
  }

  return Status;
}

STATIC
VOID
ClearStrings (
  OUT CONST CHAR8  *Strings[MAX_STRINGS]
  )
{
  UINTN  Idx;

  for (Idx = 0; Idx < MAX_STRINGS; Idx++) {
    Strings[Idx] = NULL;
  }
}

STATIC
EFI_STATUS
InstallCacheRecord (
  IN  EFI_SMBIOS_PROTOCOL  *Smbios,
  IN  CONST CHAR8          *SocketDesignation,
  IN  UINT8                LevelMinusOne,
  IN  UINT32               SizeKiB,
  IN  UINT8                SystemCacheType,
  IN  UINT8                Associativity,
  OUT EFI_SMBIOS_HANDLE    *HandleOut
  )
{
  SMBIOS_TABLE_TYPE7  T7;
  CONST CHAR8         *S[MAX_STRINGS];

  ZeroMem (&T7, sizeof (T7));
  T7.Hdr.Type          = SMBIOS_TYPE_CACHE_INFORMATION;
  T7.Hdr.Length        = sizeof (SMBIOS_TABLE_TYPE7);
  T7.SocketDesignation = 1;

  //
  // CacheConfiguration:
  //   Bits 2..0: Cache Level - 1 (0=L1, 1=L2)
  //   Bit 3:     Not Socketed (0)
  //   Bits 6..5: Internal (00)
  //   Bit 7:     Enabled (1)
  //   Bits 9..8: Write-Back (01)
  //
  T7.CacheConfiguration = (UINT16)(0x0180U | (LevelMinusOne & 0x07U));

  if (SizeKiB <= 0x7FFFU) {
    T7.MaximumCacheSize.Granularity64K = 0;
    T7.MaximumCacheSize.Size           = (UINT16)SizeKiB;
    T7.InstalledSize.Granularity64K    = 0;
    T7.InstalledSize.Size              = (UINT16)SizeKiB;
  } else {
    UINT16  Units64K;

    Units64K                           = (UINT16)((SizeKiB + 63U) / 64U);
    T7.MaximumCacheSize.Granularity64K = 1;
    T7.MaximumCacheSize.Size           = Units64K;
    T7.InstalledSize.Granularity64K    = 1;
    T7.InstalledSize.Size              = Units64K;
  }

  T7.MaximumCacheSize2.Granularity64K = 0;
  T7.MaximumCacheSize2.Size           = SizeKiB;
  T7.InstalledSize2.Granularity64K    = 0;
  T7.InstalledSize2.Size              = SizeKiB;

  T7.SupportedSRAMType.Synchronous = 1;
  T7.CurrentSRAMType.Synchronous   = 1;
  T7.CacheSpeed                    = 0;
  T7.ErrorCorrectionType           = CacheErrorSingleBit;
  T7.SystemCacheType               = SystemCacheType;
  T7.Associativity                 = Associativity;

  ClearStrings (S);
  S[0] = SocketDesignation;
  return AddRecord (Smbios, &T7, sizeof (SMBIOS_TABLE_TYPE7), S, HandleOut);
}

EFI_STATUS
EFIAPI
AsiWinSmbiosEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS              Status;
  EFI_SMBIOS_PROTOCOL     *Smbios;
  VOID                    *FdtBase;
  UINT32                  SocTarget;
  UINT32                  DefaultCores;
  UINT32                  CoreCount;
  UINT32                  ECores;
  UINT32                  PCores;
  UINT32                  L1iKiB;
  UINT32                  L1dKiB;
  UINT32                  L2KiB;
  UINT64                  MemBase;
  UINT64                  MemSize;
  UINT64                  MemKiB;
  UINT64                  MemMiB;
  UINT64                  MemEnd;
  UINT64                  MidrVal;
  CONST CHAR8             *ProductName;
  CONST CHAR8             *ModelId;
  CONST CHAR8             *SkuNumber;
  CONST CHAR8             *FamilyName;
  CONST CHAR8             *BoardProduct;
  CONST CHAR8             *BoardVersion;
  CONST CHAR8             *CpuVersion;
  CONST CHAR8             *CpuPartNumber;
  CONST CHAR8             *MemPartNumber;
  CONST CHAR8             *FallbackSerial;
  BOOLEAN                 IsT8103;
  BOOLEAN                 IsT8132;
  UINT16                  CpuMaxSpeedMHz;
  UINT16                  CpuCurrentSpeedMHz;
  UINT16                  CpuFamily2;
  UINT8                   MemType;
  UINT16                  MemSpeedMTs;
  UINT16                  MemBusWidth;
  CHAR8                   SerialBuf[MAX_SERIAL_CHARS];
  CHAR8                   SeedBuf[MAX_IDENTITY_BYTES];
  CONST CHAR8             *UuidSource;
  EFI_GUID                SystemUuid;
  EFI_SMBIOS_HANDLE       ChassisHandle;
  EFI_SMBIOS_HANDLE       L1iHandle;
  EFI_SMBIOS_HANDLE       L1dHandle;
  EFI_SMBIOS_HANDLE       L2Handle;
  EFI_SMBIOS_HANDLE       MemArrayHandle;
  SMBIOS_TABLE_TYPE0      T0;
  SMBIOS_TABLE_TYPE1      T1;
  SMBIOS_TABLE_TYPE2      T2;
  ASI_SMBIOS_TABLE_TYPE3  T3;
  SMBIOS_TABLE_TYPE4      T4;
  SMBIOS_TABLE_TYPE16     T16;
  SMBIOS_TABLE_TYPE17     T17;
  SMBIOS_TABLE_TYPE19     T19;
  SMBIOS_TABLE_TYPE32     T32;
  UINT8                   VoltageByte;
  CONST CHAR8             *S[MAX_STRINGS];
  CHAR8                   LogLine[256];
  UINTN                   LogLen;

  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&Smbios);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  FdtBase      = GetFdtBase ();
  SocTarget    = FixedPcdGet32 (PcdAsiWinSocTarget);
  IsT8103      = FdtRootHasCompatible (FdtBase, "apple,t8103");
  IsT8132      = (SocTarget == ASI_SOC_T8132) || FdtRootHasCompatible (FdtBase, "apple,t8132");
  DefaultCores = FixedPcdGet32 (PcdAsiWinDefaultCoreCount);
  if (DefaultCores == 0) {
    if (IsT8132) {
      DefaultCores = 10U;
    } else if ((SocTarget == ASI_SOC_T8112) || IsT8103) {
      DefaultCores = 8U;
    } else {
      DefaultCores = 16U;
    }
  }

  CoreCount = DiscoverFdtCoreCount (FdtBase, DefaultCores);
  DiscoverSystemMemory (FdtBase, SocTarget, &MemBase, &MemSize);

  if (IsT8103) {
    //
    // Apple M1 (T8103): 4E (Icestorm up to 2064 MHz) + 4P (Firestorm up to 3204 MHz).
    //
    if (FdtRootHasCompatible (FdtBase, "apple,j293")) {
      ProductName    = "MacBook Pro (13-inch, M1, 2020)";
      ModelId        = "MacBookPro17,1";
      SkuNumber      = "J293";
      FamilyName     = "MacBook Pro";
      FallbackSerial = "ASI8103J2931";
    } else {
      ProductName    = "MacBook Air (M1, 2020)";
      ModelId        = "MacBookAir10,1";
      SkuNumber      = "J313";
      FamilyName     = "MacBook Air";
      FallbackSerial = "ASI8103M1001";
    }

    BoardProduct       = "T8103";
    BoardVersion       = "Apple M1";
    CpuVersion         = "Apple M1";
    CpuPartNumber      = "APL1102";
    CpuMaxSpeedMHz     = 3204U;
    CpuCurrentSpeedMHz = 2064U;
    CpuFamily2         = ProcessorFamilyARMv8;
    MemType            = MemoryTypeLpddr4;
    MemSpeedMTs        = 4266U;
    MemBusWidth        = 128U;
    MemPartNumber      = "LPDDR4X-4266";
  } else if (SocTarget == ASI_SOC_T8112) {
    //
    // Apple M2 (T8112): 4E (Blizzard up to 2424 MHz) + 4P (Avalanche up to 3492 MHz).
    //
    if (FdtRootHasCompatible (FdtBase, "apple,j415")) {
      ProductName    = "MacBook Air (15-inch, M2, 2023)";
      ModelId        = "Mac14,15";
      SkuNumber      = "J415";
      FallbackSerial = "ASI8112J4151";
    } else {
      ProductName    = "MacBook Air (M2, 2022)";
      ModelId        = "Mac14,2";
      SkuNumber      = "J413";
      FallbackSerial = "ASI8112M2001";
    }

    FamilyName         = "MacBook Air";
    BoardProduct       = "T8112";
    BoardVersion       = "Apple M2";
    CpuVersion         = "Apple M2";
    CpuPartNumber      = "APL1109";
    CpuMaxSpeedMHz     = 3492U;
    CpuCurrentSpeedMHz = 2424U;
    CpuFamily2         = ProcessorFamilyARMv8;
    MemType            = MemoryTypeLpddr5;
    MemSpeedMTs        = 6400U;
    MemBusWidth        = 128U;
    MemPartNumber      = "LPDDR5-6400";
  } else if (IsT8132) {
    //
    // Apple M4 (T8132 / Donan): 6E (up to 2892 MHz) + 4P (up to 4464 MHz),
    // aligned with live Mac16,13 ADT /arm-io/pmgr voltage-states{1,5}-sram.
    //
    if (FdtRootHasCompatible (FdtBase, "apple,j623") ||
        FdtRootHasCompatible (FdtBase, "apple,j623ap") ||
        FdtRootHasCompatible (FdtBase, "apple,j624") ||
        FdtRootHasCompatible (FdtBase, "apple,j624ap") ||
        FdtHasModelToken (FdtBase, "Mac16,3", TRUE) ||
        FdtHasModelToken (FdtBase, "Mac16,2", TRUE) ||
        FdtHasModelToken (FdtBase, "J623", FALSE) ||
        FdtHasModelToken (FdtBase, "J624", FALSE))
    {
      ProductName    = "iMac (24-inch, M4, 2024)";
      ModelId        = "Mac16,3";
      SkuNumber      = "J624";
      FamilyName     = "iMac";
      FallbackSerial = "ASI8132J6241";
    } else if (FdtRootHasCompatible (FdtBase, "apple,j773g") ||
               FdtRootHasCompatible (FdtBase, "apple,j773gap") ||
               FdtHasModelToken (FdtBase, "Mac16,10", TRUE) ||
               FdtHasModelToken (FdtBase, "J773", FALSE))
    {
      ProductName    = "Mac mini (M4, 2024)";
      ModelId        = "Mac16,10";
      SkuNumber      = "J773g";
      FamilyName     = "Mac mini";
      FallbackSerial = "ASI8132J7731";
    } else if (FdtRootHasCompatible (FdtBase, "apple,j715") ||
               FdtRootHasCompatible (FdtBase, "apple,j715ap") ||
               FdtHasModelToken (FdtBase, "Mac16,13", TRUE) ||
               FdtHasModelToken (FdtBase, "J715", FALSE))
    {
      ProductName    = "MacBook Air (15-inch, M4, 2025)";
      ModelId        = "Mac16,13";
      SkuNumber      = "J715";
      FamilyName     = "MacBook Air";
      FallbackSerial = "ASI8132J7151";
    } else if (FdtRootHasCompatible (FdtBase, "apple,j713") ||
               FdtRootHasCompatible (FdtBase, "apple,j713ap") ||
               FdtHasModelToken (FdtBase, "Mac16,12", TRUE) ||
               FdtHasModelToken (FdtBase, "J713", FALSE) ||
               FdtHasModelToken (FdtBase, "MacBook Air", FALSE))
    {
      ProductName    = "MacBook Air (M4, 2025)";
      ModelId        = "Mac16,12";
      SkuNumber      = "J713";
      FamilyName     = "MacBook Air";
      FallbackSerial = "ASI8132J7131";
    } else {
      ProductName    = "MacBook Pro (14-inch, M4)";
      ModelId        = "Mac16,1";
      SkuNumber      = "J604";
      FamilyName     = "MacBook Pro";
      FallbackSerial = "ASI8132M4001";
    }

    BoardProduct       = "T8132";
    BoardVersion       = "Apple M4";
    CpuVersion         = "Apple M4";
    CpuPartNumber      = "APL1124";
    CpuMaxSpeedMHz     = 4464U;
    CpuCurrentSpeedMHz = 2892U;
    CpuFamily2         = ProcessorFamilyARMv9;
    MemType            = MemoryTypeLpddr5;
    MemSpeedMTs        = 7500U;
    MemBusWidth        = 128U;
    MemPartNumber      = "LPDDR5X-7500";
  } else {
    //
    // T6041 (M4 Max): 4E (up to 2890 MHz) + 12P (up to 4512 MHz) —
    // also used for virtual bench builds (zero "QEMU" strings).
    //
    ProductName        = "MacBook Pro (M4 Max)";
    ModelId            = "Mac16,5";
    SkuNumber          = "J616";
    FamilyName         = "MacBook Pro";
    BoardProduct       = "T6041";
    BoardVersion       = "Apple M4 Max";
    CpuVersion         = "Apple M4 Max";
    CpuPartNumber      = "APL1126";
    CpuMaxSpeedMHz     = 4512U;
    CpuCurrentSpeedMHz = 2890U;
    CpuFamily2         = ProcessorFamilyARMv9;
    MemType            = MemoryTypeLpddr5;
    MemSpeedMTs        = 8533U;
    MemBusWidth        = 512U;
    MemPartNumber      = "LPDDR5X-8533";
    FallbackSerial     = "ASI6041M4001";
  }

  //
  // Compute aggregate Apple Silicon cache sizes for Type 7.
  //
  if (IsT8132 && (CoreCount >= 8U)) {
    PCores = 4U;
    ECores = CoreCount - 4U; // 6E+4P (10c), 5E+4P (9c), 4E+4P (8c)
  } else if (CoreCount >= 4U) {
    ECores = 4U;
    PCores = CoreCount - 4U;
  } else {
    ECores = CoreCount;
    PCores = 0U;
  }

  L1iKiB = (ECores * 128U) + (PCores * 192U);
  L1dKiB = (ECores * 64U) + (PCores * 128U);
  if (IsT8103) {
    L2KiB = (4U + ((PCores > 0) ? 12U : 0U)) * 1024U; // 4 MiB E + 12 MiB P = 16 MiB
  } else if ((SocTarget == ASI_SOC_T8112) || IsT8132) {
    L2KiB = (4U + ((PCores > 0) ? 16U : 0U)) * 1024U; // 4 MiB E + 16 MiB P = 20 MiB
  } else {
    UINT32  PClusters;

    PClusters = (PCores > 6U) ? 2U : ((PCores > 0U) ? 1U : 0U);
    L2KiB     = (4U + (PClusters * 16U)) * 1024U; // 4 MiB E + 2x16 MiB P = 36 MiB
  }

  ExtractSystemIdentity (
    FdtBase,
    FallbackSerial,
    ProductName,
    SerialBuf,
    sizeof (SerialBuf),
    SeedBuf,
    sizeof (SeedBuf),
    &UuidSource
    );
  DeriveUuidV5 ((CONST UINT8 *)SeedBuf, AsciiStrLen (SeedBuf), &SystemUuid);

  //
  // Type 0: BIOS Information.
  //
  ZeroMem (&T0, sizeof (T0));
  T0.Hdr.Type                                      = SMBIOS_TYPE_BIOS_INFORMATION;
  T0.Hdr.Length                                    = sizeof (SMBIOS_TABLE_TYPE0);
  T0.Vendor                                        = 1;
  T0.BiosVersion                                   = 2;
  T0.BiosReleaseDate                               = 3;
  T0.BiosSize                                      = 0xFF;
  T0.BiosCharacteristics.PciIsSupported            = 1;
  T0.BiosCharacteristics.BiosIsUpgradable          = 1;
  T0.BiosCharacteristics.SelectableBootIsSupported = 1;
  T0.BIOSCharacteristicsExtensionBytes[0]          = 0x01; // ACPI supported
  T0.BIOSCharacteristicsExtensionBytes[1]          = 0x0C; // Targeted content + UEFI spec supported
  T0.SystemBiosMajorRelease                        = 1;
  T0.SystemBiosMinorRelease                        = 0;
  T0.EmbeddedControllerFirmwareMajorRelease        = 0xFF;
  T0.EmbeddedControllerFirmwareMinorRelease        = 0xFF;
  T0.ExtendedBiosSize.Size                         = 3;
  T0.ExtendedBiosSize.Unit                         = 0;

  ClearStrings (S);
  S[0]   = "Apple Inc.";
  S[1]   = "AsiWinPkg 1.0 (Apple Silicon UEFI)";
  S[2]   = "12/03/2026";
  Status = AddRecord (Smbios, &T0, sizeof (SMBIOS_TABLE_TYPE0), S, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 1: System Information (with deterministic RFC 4122 UUIDv5).
  //
  ZeroMem (&T1, sizeof (T1));
  T1.Hdr.Type     = SMBIOS_TYPE_SYSTEM_INFORMATION;
  T1.Hdr.Length   = sizeof (SMBIOS_TABLE_TYPE1);
  T1.Manufacturer = 1;
  T1.ProductName  = 2;
  T1.Version      = 3;
  T1.SerialNumber = 4;
  CopyMem (&T1.Uuid, &SystemUuid, sizeof (EFI_GUID));
  T1.WakeUpType = SystemWakeupTypePowerSwitch;
  T1.SKUNumber  = 5;
  T1.Family     = 6;

  ClearStrings (S);
  S[0]   = "Apple Inc.";
  S[1]   = ProductName;
  S[2]   = ModelId;
  S[3]   = SerialBuf;
  S[4]   = SkuNumber;
  S[5]   = FamilyName;
  Status = AddRecord (Smbios, &T1, sizeof (SMBIOS_TABLE_TYPE1), S, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 3: System Enclosure / Chassis (Laptop) — installed before Type 2
  // so Type 2 links the real ChassisHandle.
  //
  ZeroMem (&T3, sizeof (T3));
  T3.Hdr.Type                     = SMBIOS_TYPE_SYSTEM_ENCLOSURE;
  T3.Hdr.Length                   = sizeof (ASI_SMBIOS_TABLE_TYPE3);
  T3.Manufacturer                 = 1;
  T3.Type                         = MiscChassisTypeLapTop;
  T3.Version                      = 2;
  T3.SerialNumber                 = 3;
  T3.AssetTag                     = 4;
  T3.BootupState                  = ChassisStateSafe;
  T3.PowerSupplyState             = ChassisStateSafe;
  T3.ThermalState                 = ChassisStateSafe;
  T3.SecurityStatus               = ChassisSecurityStatusNone;
  T3.Height                       = 0;
  T3.NumberofPowerCords           = 1;
  T3.ContainedElementCount        = 0;
  T3.ContainedElementRecordLength = 0;
  T3.SKUNumber                    = 5;

  ClearStrings (S);
  S[0]          = "Apple Inc.";
  S[1]          = FamilyName;
  S[2]          = SerialBuf;
  S[3]          = "Laptop Enclosure";
  S[4]          = SkuNumber;
  ChassisHandle = SMBIOS_HANDLE_PI_RESERVED;
  Status        = AddRecord (Smbios, &T3, sizeof (ASI_SMBIOS_TABLE_TYPE3), S, &ChassisHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 2: Baseboard Information.
  //
  ZeroMem (&T2, sizeof (T2));
  T2.Hdr.Type                       = SMBIOS_TYPE_BASEBOARD_INFORMATION;
  T2.Hdr.Length                     = (UINT8)OFFSET_OF (SMBIOS_TABLE_TYPE2, ContainedObjectHandles);
  T2.Manufacturer                   = 1;
  T2.ProductName                    = 2;
  T2.Version                        = 3;
  T2.SerialNumber                   = 4;
  T2.AssetTag                       = 5;
  T2.FeatureFlag.Motherboard        = 1;
  T2.LocationInChassis              = 6;
  T2.ChassisHandle                  = ChassisHandle;
  T2.BoardType                      = BaseBoardTypeMotherBoard;
  T2.NumberOfContainedObjectHandles = 0;

  ClearStrings (S);
  S[0]   = "Apple Inc.";
  S[1]   = BoardProduct;
  S[2]   = BoardVersion;
  S[3]   = SerialBuf;
  S[4]   = "Apple Silicon Logic Board";
  S[5]   = "Main Logic Board";
  Status = AddRecord (
             Smbios,
             &T2,
             OFFSET_OF (SMBIOS_TABLE_TYPE2, ContainedObjectHandles),
             S,
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 7: Cache Information (L1 Instruction, L1 Data, L2 Unified) —
  // installed before Type 4 so Type 4 references valid L1/L2 cache handles.
  //
  L1iHandle = 0xFFFF;
  L1dHandle = 0xFFFF;
  L2Handle  = 0xFFFF;

  Status = InstallCacheRecord (
             Smbios,
             "L1 Instruction Cache",
             0,
             L1iKiB,
             CacheTypeInstruction,
             CacheAssociativity8Way,
             &L1iHandle
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = InstallCacheRecord (
             Smbios,
             "L1 Data Cache",
             0,
             L1dKiB,
             CacheTypeData,
             CacheAssociativity8Way,
             &L1dHandle
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = InstallCacheRecord (
             Smbios,
             "L2 Unified Cache",
             1,
             L2KiB,
             CacheTypeUnified,
             CacheAssociativity16Way,
             &L2Handle
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 4: Processor Information (SMBIOS 3.4 formatted length = 0x30 = 48 bytes).
  //
  ZeroMem (&T4, sizeof (T4));
  T4.Hdr.Type              = SMBIOS_TYPE_PROCESSOR_INFORMATION;
  T4.Hdr.Length            = (UINT8)OFFSET_OF (SMBIOS_TABLE_TYPE4, ThreadEnabled);
  T4.Socket                = 1;
  T4.ProcessorType         = CentralProcessor;
  T4.ProcessorFamily       = ProcessorFamilyIndicatorFamily2;
  T4.ProcessorManufacturer = 2;
  MidrVal                  = (UINT64)ArmReadMidr ();
  CopyMem (&T4.ProcessorId, &MidrVal, sizeof (T4.ProcessorId));
  T4.ProcessorVersion      = 3;
  VoltageByte              = 0x89; // 0.9V (legacy bit 7 | 9 * 0.1V)
  CopyMem (&T4.Voltage, &VoltageByte, sizeof (T4.Voltage));
  T4.ExternalClock         = 24U; // Apple Silicon 24 MHz reference crystal
  T4.MaxSpeed              = CpuMaxSpeedMHz;
  T4.CurrentSpeed          = CpuCurrentSpeedMHz;
  T4.Status                = 0x41; // Socket populated (0x40) | CPU enabled (0x01)
  T4.ProcessorUpgrade      = ProcessorUpgradeNone;
  T4.L1CacheHandle         = L1dHandle;
  T4.L2CacheHandle         = L2Handle;
  T4.L3CacheHandle         = 0xFFFF;
  T4.SerialNumber          = 4;
  T4.AssetTag              = 5;
  T4.PartNumber            = 6;
  T4.CoreCount             = (CoreCount > 0xFFU) ? 0xFFU : (UINT8)CoreCount;
  T4.EnabledCoreCount      = (CoreCount > 0xFFU) ? 0xFFU : (UINT8)CoreCount;
  T4.ThreadCount           = (CoreCount > 0xFFU) ? 0xFFU : (UINT8)CoreCount;
  //
  // Characteristics: 64-bit (bit 2) | Multi-Core (bit 3) | Execute Protection (bit 5) |
  // Enhanced Virtualization (bit 6) | Power/Performance Control (bit 7).
  //
  T4.ProcessorCharacteristics = 0x00EC;
  T4.ProcessorFamily2         = CpuFamily2;
  T4.CoreCount2               = (UINT16)CoreCount;
  T4.EnabledCoreCount2        = (UINT16)CoreCount;
  T4.ThreadCount2             = (UINT16)CoreCount;

  ClearStrings (S);
  S[0]   = "Apple Silicon SoC";
  S[1]   = "Apple Inc.";
  S[2]   = CpuVersion;
  S[3]   = SerialBuf;
  S[4]   = "SoC-0";
  S[5]   = CpuPartNumber;
  Status = AddRecord (
             Smbios,
             &T4,
             OFFSET_OF (SMBIOS_TABLE_TYPE4, ThreadEnabled),
             S,
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 16: Physical Memory Array.
  //
  MemKiB = RShiftU64 (MemSize, 10);
  MemMiB = RShiftU64 (MemSize, 20);
  if (MemMiB == 0) {
    MemMiB = 1;
  }

  ZeroMem (&T16, sizeof (T16));
  T16.Hdr.Type                     = SMBIOS_TYPE_PHYSICAL_MEMORY_ARRAY;
  T16.Hdr.Length                   = sizeof (SMBIOS_TABLE_TYPE16);
  T16.Location                     = MemoryArrayLocationSystemBoard;
  T16.Use                          = MemoryArrayUseSystemMemory;
  T16.MemoryErrorCorrection        = MemoryErrorCorrectionNone;
  T16.MemoryErrorInformationHandle = 0xFFFE;
  T16.NumberOfMemoryDevices        = 1;
  if (MemKiB < 0x80000000ULL) {
    T16.MaximumCapacity         = (UINT32)MemKiB;
    T16.ExtendedMaximumCapacity = 0;
  } else {
    T16.MaximumCapacity         = 0x80000000U;
    T16.ExtendedMaximumCapacity = MemSize;
  }

  ClearStrings (S);
  MemArrayHandle = SMBIOS_HANDLE_PI_RESERVED;
  Status         = AddRecord (Smbios, &T16, sizeof (SMBIOS_TABLE_TYPE16), S, &MemArrayHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 17: Memory Device (Unified LPDDR5 / LPDDR5X, SMBIOS 3.4 length = 0x5C = 92 bytes).
  //
  ZeroMem (&T17, sizeof (T17));
  T17.Hdr.Type                                     = SMBIOS_TYPE_MEMORY_DEVICE;
  T17.Hdr.Length                                   = (UINT8)OFFSET_OF (SMBIOS_TABLE_TYPE17, Pmic0ManufacturerID);
  T17.MemoryArrayHandle                            = MemArrayHandle;
  T17.MemoryErrorInformationHandle                 = 0xFFFE;
  T17.TotalWidth                                   = MemBusWidth;
  T17.DataWidth                                    = MemBusWidth;
  if (MemMiB >= 0x7FFFULL) {
    T17.Size         = 0x7FFFU;
    T17.ExtendedSize = (UINT32)MemMiB;
  } else {
    T17.Size         = (UINT16)MemMiB;
    T17.ExtendedSize = 0;
  }

  T17.FormFactor                                   = MemoryFormFactorRowOfChips;
  T17.DeviceSet                                    = 0;
  T17.DeviceLocator                                = 1;
  T17.BankLocator                                  = 2;
  T17.MemoryType                                   = MemType;
  T17.TypeDetail.Synchronous                       = 1;
  T17.TypeDetail.Unbuffered                        = 1;
  T17.Speed                                        = MemSpeedMTs;
  T17.Manufacturer                                 = 3;
  T17.SerialNumber                                 = 4;
  T17.AssetTag                                     = 5;
  T17.PartNumber                                   = 6;
  T17.Attributes                                   = 1;
  T17.ConfiguredMemoryClockSpeed                   = MemSpeedMTs;
  T17.MinimumVoltage                               = 500;
  T17.MaximumVoltage                               = 1100;
  T17.ConfiguredVoltage                            = 500;
  T17.MemoryTechnology                             = MemoryTechnologyDram;
  T17.MemoryOperatingModeCapability.Bits.VolatileMemory = 1;
  T17.FirmwareVersion                              = 7;
  T17.NonVolatileSize                              = 0;
  T17.VolatileSize                                 = MemSize;
  T17.CacheSize                                    = 0;
  T17.LogicalSize                                  = 0;
  T17.ExtendedSpeed                                = MemSpeedMTs;
  T17.ExtendedConfiguredMemorySpeed                = MemSpeedMTs;

  ClearStrings (S);
  S[0]   = "Unified Memory";
  S[1]   = "SoC Package";
  S[2]   = "Apple Inc.";
  S[3]   = SerialBuf;
  S[4]   = IsT8103 ? "Unified LPDDR4X" : "Unified LPDDR5";
  S[5]   = MemPartNumber;
  S[6]   = "1.0";
  Status = AddRecord (
             Smbios,
             &T17,
             OFFSET_OF (SMBIOS_TABLE_TYPE17, Pmic0ManufacturerID),
             S,
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 19: Memory Array Mapped Address.
  //
  MemEnd = (MemSize > 0 && MemBase <= (MAX_UINT64 - MemSize))
             ? (MemBase + MemSize - 1ULL)
             : MAX_UINT64;
  ZeroMem (&T19, sizeof (T19));
  T19.Hdr.Type          = SMBIOS_TYPE_MEMORY_ARRAY_MAPPED_ADDRESS;
  T19.Hdr.Length        = sizeof (SMBIOS_TABLE_TYPE19);
  T19.MemoryArrayHandle = MemArrayHandle;
  T19.PartitionWidth    = 1;
  if (RShiftU64 (MemEnd, 10) >= 0xFFFFFFFFULL) {
    T19.StartingAddress         = 0xFFFFFFFFU;
    T19.EndingAddress           = 0xFFFFFFFFU;
    T19.ExtendedStartingAddress = MemBase;
    T19.ExtendedEndingAddress   = MemEnd;
  } else {
    T19.StartingAddress         = (UINT32)RShiftU64 (MemBase, 10);
    T19.EndingAddress           = (UINT32)RShiftU64 (MemEnd, 10);
    T19.ExtendedStartingAddress = 0;
    T19.ExtendedEndingAddress   = 0;
  }

  ClearStrings (S);
  Status = AddRecord (Smbios, &T19, sizeof (SMBIOS_TABLE_TYPE19), S, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Type 32: System Boot Information.
  //
  ZeroMem (&T32, sizeof (T32));
  T32.Hdr.Type   = SMBIOS_TYPE_SYSTEM_BOOT_INFORMATION;
  T32.Hdr.Length = sizeof (SMBIOS_TABLE_TYPE32);
  T32.BootStatus = BootInformationStatusNoError;

  ClearStrings (S);
  Status = AddRecord (Smbios, &T32, sizeof (SMBIOS_TABLE_TYPE32), S, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!FixedPcdGetBool (PcdAsiWinQuietBoot)) {
    LogLen = AsciiSPrint (
               LogLine,
               sizeof (LogLine),
               "[ASIWIN-SMBIOS] Installed SMBIOS 3.4 (Types 0,1,2,3,4,7,16,17,19,32) "
               "product=\"%a\" model=\"%a\" sku=\"%a\" cpu=\"%a\" %uC@%u/%uMHz ram=%luMiB uuid=%g src=%a\r\n",
               ProductName,
               ModelId,
               SkuNumber,
               CpuVersion,
               CoreCount,
               CpuCurrentSpeedMHz,
               CpuMaxSpeedMHz,
               MemMiB,
               &SystemUuid,
               UuidSource
               );
    SerialPortWrite ((UINT8 *)LogLine, LogLen);
  }
  return EFI_SUCCESS;
}
